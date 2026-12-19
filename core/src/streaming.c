/*
 * streaming.c -- VAD 切句 + SenseVoice 推送 partial/final 的滑窗调度器
 *
 * 时间轴只用累计样点数（cum）推导，不读 wall clock：
 *
 *   cum            已经喂进调度器的总样点数（单调递增，永不清零）
 *   utt_start      当前句第一个样点在 cum 坐标系里的位置（含 pre-roll）
 *   last_voice_cum 最近一次 VAD 判为语音时的 cum
 *
 * 句子结束的判定（三种，任一满足就 final）：
 *   1) 静音时长 >= vad_min_silence_ms        -> 自然句末
 *   2) 句子时长 >= 8 s 后静音阈值收紧到 200 ms -> 软断句，避免拖到硬上限
 *   3) 句子时长 >= vad_max_speech_ms (默认 12 s) -> 硬上限，防长句无限增长
 *   4) 外部 flush（pause / stop / EOF）
 *
 * 句子的首尾用的是**样点索引**而不是块边界，所以 start/end 不会因为
 * 320/512/1600 样点这类块大小差异而漂移。
 */
#include "streaming.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "farfield_dsp.h"

/* 单调时钟（秒），仅用于 WHISPR_DEBUG 下的阶段耗时统计 */
static double stream_now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* 排障日志：只有 WHISPR_DEBUG=1 时输出。绝不放在音频回调线程上。 */
#define STREAM_DEBUG(...)                                                       \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-stream: " __VA_ARGS__);                     \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/*
 * V5-2a：句内停顿谷（候选换轮切分点）。
 * [start_utt, end_utt] 是相对“当前句起点 s->utt_start”的样点偏移；
 * voiced_before 是谷开始时本句**净语音**样点累计（不含 pre-roll、不含静音），
 * 拆轮资格必须按净语音而非墙钟时长判定（否则 800 ms pre-roll 与句内
 * 多次静音会让单侧真实语音不足 1.6 s 也被当成换轮点）。
 * 只有持续 >= 240 ms 且已经回到语音的谷才会被记入固定数组（最多 8 个），
 * 因此热路径零堆分配。
 */
typedef struct {
    size_t start_utt;
    size_t end_utt;
    size_t voiced_before;   /* 谷开始时刻的 s->utt_voiced_samples 快照 */
} stream_valley_t;

#define WHISPR_STREAM_MAX_VALLEYS 8
/* 句内停顿谷的最短持续时间：短于此的只是字间/音节间隙，不是说话人换轮点 */
#define WHISPR_STREAM_VALLEY_MIN_MS 240
/* 谷两侧净语音下限：太短的一半无法可靠提取 CAM++ 声纹 */
#define WHISPR_STREAM_SPLIT_MIN_SIDE_MS 1600

struct whispr_stream {
    whispr_asr_engine_t *asr;
    whispr_vad_iface_t   vad;
    whispr_denoiser_t   *denoiser;   /* GTCRN VAD 侧链（可空 = 优雅降级） */
    bool                 owns_denoiser; /* true = enable_denoiser 创建，由 stream 销毁 */
    float               *vad_denoise_buf; /* 预分配复用的整批降噪输出 */
    size_t               vad_denoise_cap;
    /*
     * 侧链底噪镜像（float 位模式，_Atomic uint32_t 存取）。
     * 由侧链线程（离线 = 生产者线程）在每次 pregain 后发布，消费线程在句末
     * Stage-B 均衡时读取，用来判断“哪些帧是环境底噪、不该被放大”。
     * 用位模式而不是 _Atomic float：C11 只保证整型/指针的原子性。
     * 0 表示“还没有底噪估计” -> `_ex` 接口自动关闭相对门限。
     */
    _Atomic uint32_t     noise_floor_bits;
    /* 只在侧链线程上使用的底噪估计器（与 farfield 开关无关，永远在跑） */
    whispr_farfield_dsp_t noise_dsp;
    bool                  noise_dsp_inited;
    bool                 dbg_timing;        /* WHISPR_DEBUG：累计耗时开关 */
    double               dbg_denoise_sec;   /* 累计 GTCRN 耗时（仅排障） */
    double               dbg_vad_sec;       /* 累计 Silero VAD 耗时（仅排障） */

    /* ---- V4：两级远场 DSP（默认关闭，保证既有行为零偏移） ---- */
    _Atomic bool          farfield_agc;
    /* 打开远场时的一次性重置请求：由 IPC 线程置位，消费线程在
     * stream_feed_locked() 内执行真正的 whispr_farfield_dsp_reset()。
     * farfield_dsp 的状态只由消费线程独占读写，避免跨线程数据竞争。 */
    _Atomic bool          farfield_reset_pending;
    whispr_farfield_dsp_t farfield_dsp;   /* Stage-A VAD 预增益状态（跨句连续） */
    float                *vad_pregain_buf;/* 预分配复用的预增益侧链副本 */
    size_t               vad_pregain_cap;

    float                *asr_norm_buf;   /* Stage-B 句末均衡输出（按需复用） */
    size_t               asr_norm_cap;

    /* 可选真流式预览器（借用，不拥有）。非空时语音中的 partial 直接由它
     * 增量产出，离线 s->asr 只在句末 final 跑一次完整原始句。 */
    whispr_online_asr_t *online_preview;
    size_t   preview_interval_samples;
    uint64_t last_preview_emit_cum;
    char     last_preview_text[WHISPR_ASR_TEXT_MAX];

    bool     sliding_window;      /* 引擎是“整窗解码”型（whisper） */
    size_t   window_step_samples;/* 滑窗步长（1.25 s） */
    uint64_t last_decode_cum;     /* 上次整窗解码时的 cum */
    whispr_la_t *la;            /* Local Agreement 状态（仅滑动窗模式） */

    int    sample_rate;
    size_t pre_roll_samples;
    size_t min_speech_samples;
    size_t min_silence_samples;
    size_t max_speech_samples;
    size_t partial_interval_samples;
    size_t min_partial_samples;
    size_t head_pad_samples;    /* 句首静音垫（常驻在 utt[0..head_pad)） */
    size_t tail_keep_samples;   /* final 时额外带给 ASR 的句尾余量 */
    /* V5-2a：会议对话切句画像（默认值与旧宏完全一致，保证零偏移） */
    size_t soft_break_samples;  /* 满该时长后收紧静音阈值，默认 8 s */
    size_t soft_silence_samples;/* 收紧后的静音阈值，默认 200 ms */
    size_t valley_min_samples;  /* 候选停顿谷的最短长度，默认 240 ms */

    float   *utt;           /* [静音垫][当前句音频]，真实样点从 utt+head_pad 开始 */
    size_t   utt_len;
    size_t   utt_cap;
    /* V5-2a：本句累计**净语音**样点数（只累加 VAD 判定为语音的块，
     * 不含 pre-roll 与句内/句末静音），用于停顿谷换轮的严格资格判定。 */
    size_t   utt_voiced_samples;
    uint64_t utt_start;
    uint64_t cum;

    bool     in_speech;
    uint64_t last_voice_cum;
    uint64_t last_partial_cum;
    bool     have_partial;

    uint64_t next_id;
    uint64_t seq;
    int64_t  last_end_ms;

    /* ---- V5-2a：句内停顿谷 + 说话人换轮拆分 ---- */
    stream_valley_t valleys[WHISPR_STREAM_MAX_VALLEYS];
    size_t          valley_count;
    bool            valley_active;      /* 正在计时的静音区间 */
    size_t          valley_start_utt;   /* 相对 utt_start 的样点偏移 */
    size_t          valley_end_utt;
    size_t          valley_voiced_before;/* 谷开始时刻的净语音量快照 */
    whispr_stream_turn_split_fn turn_split_fn;  /* NULL = 不拆轮（默认） */
    void                       *turn_split_ctx;
    float                      *split_buf;      /* 拆轮时两半段的复用缓冲 */
    size_t                      split_cap;

    /* 互斥：feed（消费线程）与 flush/reset（事件线程）互斥，
     * 保证句缓冲的 realloc/读写和不可重入的 sherpa recognizer 不被并发访问。
     * 音频回调线程（RT）绝不进这里 —— 本模块只在消费线程与事件线程使用。 */
    pthread_mutex_t lock;
    bool            lock_inited;

    whispr_stream_event_fn on_event;
    void                   *cb_ctx;
};

/* 底噪镜像：float <-> uint32 位模式（C11 只保证整型的原子性） */
static void stream_publish_noise_floor(whispr_stream_t *s, float v)
{
    if (s == NULL || !(v > 0.0f)) {
        return;
    }
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    atomic_store_explicit(&s->noise_floor_bits, bits, memory_order_relaxed);
}

static float stream_noise_floor(const whispr_stream_t *s)
{
    if (s == NULL) {
        return 0.0f;
    }
    uint32_t bits = atomic_load_explicit(&s->noise_floor_bits, memory_order_relaxed);
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return v > 0.0f ? v : 0.0f;
}

static size_t ms_to_samples(int ms, int rate)
{
    if (ms <= 0) {
        return 0;
    }
    return (size_t)(((int64_t)ms * rate) / 1000);
}

whispr_stream_t *whispr_stream_create(whispr_asr_engine_t *asr,
                                      const whispr_vad_iface_t *vad,
                                      const whispr_vad_config_t *cfg)
{
    if (asr == NULL || vad == NULL || vad->accept == NULL) {
        return NULL;
    }

    whispr_vad_config_t defaults;
    if (cfg == NULL) {
        memset(&defaults, 0, sizeof(defaults));
        defaults.vad_threshold      = 0.5f;
        defaults.vad_min_silence_ms = 500;
        defaults.vad_min_speech_ms  = 250;
        defaults.vad_max_speech_ms  = 12000;
        cfg = &defaults;
    }

    whispr_stream_t *s = (whispr_stream_t *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }

    s->asr         = asr;
    s->vad         = *vad;
    s->sample_rate = WHISPR_SAMPLE_RATE;
    atomic_init(&s->farfield_agc, false);
    atomic_init(&s->farfield_reset_pending, false);
    whispr_farfield_dsp_init(&s->farfield_dsp, s->sample_rate);

    /* 引擎自己声明流式策略：whisper = 滑窗 + Local Agreement，sensevoice = VAD 切句 */
    s->sliding_window     = (asr->sliding_window);
    s->last_decode_cum    = 0;
    s->window_step_samples = ms_to_samples(1250, s->sample_rate);

    if (s->sliding_window) {
        whispr_la_config_t lcfg;
        memset(&lcfg, 0, sizeof(lcfg));
        lcfg.holdback_ms        = 400;   /* 距窗口尾部 0.4 s 内不提交 */
        lcfg.cjk_holdback_units = 2;     /* 中文再退回 2 个单元防腰斩 */
        s->la = whispr_la_create(&lcfg);
        if (s->la == NULL) {
            pthread_mutex_destroy(&s->lock);
            free(s);
            return NULL;
        }
    }

    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        free(s);
        return NULL;
    }
    s->lock_inited = true;

    int min_silence_ms = cfg->vad_min_silence_ms > 0 ? cfg->vad_min_silence_ms : 500;
    int min_speech_ms  = cfg->vad_min_speech_ms  > 0 ? cfg->vad_min_speech_ms  : 250;
    int max_speech_ms  = cfg->vad_max_speech_ms  > 0 ? cfg->vad_max_speech_ms  : 12000;

    /*
     * whisper 的单次整窗解码成本随窗口长度线性增长（large-v3-turbo-q8_0 在
     * M2 Pro 上约 0.1~0.2 倍实时），而滑窗是每 1.25 s 解一次。若窗口一直增长
     * 到 15 s，单次解码就会追不上音频到达速度，partial 反而卡顿。这里把
     * 滑窗引擎的强制断句上限收到 8 s：既让单次解码稳定低于 1.25 s，
     * 又只影响“一句不停说 8 s 以上”的极端情况（断句不影响音频完整性，
     * final 送的是整段样点）。
     */
    if (s->sliding_window && max_speech_ms > WHISPR_STREAM_WHISPER_MAX_SPEECH_MS) {
        max_speech_ms = WHISPR_STREAM_WHISPER_MAX_SPEECH_MS;
    }

    s->pre_roll_samples        = ms_to_samples(WHISPR_STREAM_PRE_ROLL_MS, s->sample_rate);
    s->preview_interval_samples = ms_to_samples(300, s->sample_rate);
    s->min_speech_samples      = ms_to_samples(min_speech_ms, s->sample_rate);
    s->min_silence_samples     = ms_to_samples(min_silence_ms, s->sample_rate);
    s->max_speech_samples      = ms_to_samples(max_speech_ms, s->sample_rate);
    s->partial_interval_samples = ms_to_samples(900, s->sample_rate);
    s->min_partial_samples     = ms_to_samples(400, s->sample_rate);
    s->head_pad_samples        = ms_to_samples(WHISPR_STREAM_ASR_HEAD_PAD_MS, s->sample_rate);
    s->tail_keep_samples       = ms_to_samples(WHISPR_STREAM_ASR_TAIL_MS, s->sample_rate);
    /* V5-2a：默认软断句画像与旧宏逐字相同（8 s / 200 ms），
     * whispr_stream_set_tuning 可在创建后覆盖为会议对话切句画像。 */
    s->soft_break_samples      = ms_to_samples(WHISPR_STREAM_SOFT_BREAK_MS, s->sample_rate);
    s->soft_silence_samples    = ms_to_samples(WHISPR_STREAM_SOFT_SILENCE_MS, s->sample_rate);
    s->valley_min_samples      = ms_to_samples(WHISPR_STREAM_VALLEY_MIN_MS, s->sample_rate);

    /* 预分配：[句首静音垫] + 最长一句 + pre-roll + 一个 VAD 窗口的余量。
     * 此后热路径零分配（静音垫区域永远保持全零，不需要每次重填）。 */
    s->utt_cap = s->head_pad_samples + s->max_speech_samples + s->pre_roll_samples
                 + 2 * WHISPR_VAD_WINDOW_SAMPLES;
    /* calloc 而不是 malloc：句首静音垫区域必须一开始就是真正的 0.0f。
     * 塞给 SenseVoice 一段未初始化的垃圾 float（NaN/1e38）会直接毁掉整句识别，
     * 而且这种 bug 的表现是「有时识别不出东西」，极难复现 —— 必须在这里挡住。 */
    s->utt = (float *)calloc(s->utt_cap, sizeof(float));
    if (s->utt == NULL) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NULL;
    }

    /* 降噪侧链整批输出缓冲：预分配 4 个 VAD 窗口（常见 100 ms 块够用），
     * 更大批次按需扩容但跨 feed 复用，热路径不反复分配。 */
    s->vad_denoise_cap = 4 * WHISPR_VAD_WINDOW_SAMPLES;
    s->vad_denoise_buf = (float *)malloc(s->vad_denoise_cap * sizeof(float));
    if (s->vad_denoise_buf == NULL) {
        free(s->utt);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NULL;
    }
    s->utt_len   = 0;
    s->utt_start = 0;
    s->cum       = 0;
    whispr_farfield_dsp_init(&s->noise_dsp, s->sample_rate);
    s->noise_dsp_inited = true;
    s->dbg_timing = getenv("WHISPR_DEBUG") != NULL;
    return s;
}

void whispr_stream_destroy(whispr_stream_t *s)
{
    if (s == NULL) {
        return;
    }
    if (s->dbg_timing) {
        STREAM_DEBUG("累计耗时: denoise=%.0f ms vad=%.0f ms",
                     s->dbg_denoise_sec * 1000.0, s->dbg_vad_sec * 1000.0);
    }
    whispr_la_destroy(&s->la);
    if (s->owns_denoiser) {
        whispr_denoiser_destroy(s->denoiser);
    }
    s->denoiser = NULL;
    s->owns_denoiser = false;
    free(s->vad_denoise_buf);
    s->vad_denoise_buf = NULL;
    s->vad_denoise_cap = 0;
    free(s->vad_pregain_buf);
    s->vad_pregain_buf = NULL;
    s->vad_pregain_cap = 0;

    free(s->asr_norm_buf);
    s->asr_norm_buf = NULL;
    s->asr_norm_cap = 0;
    free(s->split_buf);
    s->split_buf = NULL;
    s->split_cap = 0;
    free(s->utt);
    if (s->lock_inited) {
        pthread_mutex_destroy(&s->lock);
        s->lock_inited = false;
    }
    free(s);
}

void whispr_stream_set_online_preview(whispr_stream_t *s,
                                      whispr_online_asr_t *online_preview)
{
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->lock);
    s->online_preview        = online_preview;
    s->last_preview_emit_cum = 0;
    s->last_preview_text[0]  = '\0';
    if (online_preview != NULL) {
        whispr_online_asr_reset(online_preview);
    }
    pthread_mutex_unlock(&s->lock);
}

void whispr_stream_set_event_fn(whispr_stream_t *s, whispr_stream_event_fn fn, void *ctx)
{
    if (s == NULL) {
        return;
    }
    s->on_event = fn;
    s->cb_ctx   = ctx;
}

void whispr_stream_set_tuning(whispr_stream_t *s, const whispr_stream_tuning_t *tuning)
{
    if (s == NULL || tuning == NULL) {
        return;
    }
    if (tuning->partial_interval_ms > 0) {
        s->partial_interval_samples = ms_to_samples(tuning->partial_interval_ms, s->sample_rate);
    }
    if (tuning->min_partial_ms > 0) {
        s->min_partial_samples = ms_to_samples(tuning->min_partial_ms, s->sample_rate);
    }
    if (tuning->pre_roll_ms > 0) {
        s->pre_roll_samples = ms_to_samples(tuning->pre_roll_ms, s->sample_rate);
    }
    if (tuning->window_step_ms > 0) {
        s->window_step_samples = ms_to_samples(tuning->window_step_ms, s->sample_rate);
    }
    /* V5-2a：会议对话切句画像（0 = 保持默认，零初始化向后兼容） */
    if (tuning->soft_break_ms > 0) {
        s->soft_break_samples = ms_to_samples(tuning->soft_break_ms, s->sample_rate);
    }
    if (tuning->soft_silence_ms > 0) {
        s->soft_silence_samples = ms_to_samples(tuning->soft_silence_ms, s->sample_rate);
    }
    if (tuning->tail_keep_ms > 0) {
        s->tail_keep_samples = ms_to_samples(tuning->tail_keep_ms, s->sample_rate);
    }
    if (s->la != NULL) {
        /* 单测/调参用：重建一份 Local Agreement 配置（此前已提交的前缀丢掉） */
        whispr_la_config_t lcfg;
        memset(&lcfg, 0, sizeof(lcfg));
        lcfg.holdback_ms = tuning->la_holdback_ms > 0 ? tuning->la_holdback_ms : 400;
        /*
         * streaming.h 契约：`la_cjk_holdback_units == 0`（以及任何非正值）
         * 都表示“未设置”，必须退回默认 2 个中文单元。会议模式传的是
         * 零初始化 tuning，绝不能把 Whisper 中文 LA 退回误清零。
         */
        lcfg.cjk_holdback_units = tuning->la_cjk_holdback_units > 0
                                      ? tuning->la_cjk_holdback_units
                                      : -1;   /* -1 = whispr_la_create 内部默认 2 */
        whispr_la_destroy(&s->la);
        s->la = whispr_la_create(&lcfg);
    }
}

bool whispr_stream_uses_sliding_window(const whispr_stream_t *s)
{
    return s != NULL && s->sliding_window;
}

void whispr_stream_set_turn_splitter(whispr_stream_t *s,
                                     whispr_stream_turn_split_fn fn,
                                     void *ctx)
{
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->lock);
    s->turn_split_fn  = fn;
    s->turn_split_ctx = fn != NULL ? ctx : NULL;
    pthread_mutex_unlock(&s->lock);
}

whispr_error_t whispr_stream_enable_denoiser(whispr_stream_t *s, const char *model_path)
{
    if (s == NULL || model_path == NULL || model_path[0] == '\0') {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_denoiser_t *d = whispr_denoiser_create(model_path, s->sample_rate);
    if (d == NULL) {
        return WHISPR_ERR_MODEL_LOAD;
    }
    pthread_mutex_lock(&s->lock);
    if (s->owns_denoiser) {
        whispr_denoiser_destroy(s->denoiser);
    }
    s->denoiser      = d;
    s->owns_denoiser = true;
    pthread_mutex_unlock(&s->lock);
    STREAM_DEBUG("GTCRN 降噪 VAD 侧链已启用：%s", model_path);
    return WHISPR_OK;
}

void whispr_stream_set_denoiser(whispr_stream_t *s, whispr_denoiser_t *denoiser)
{
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->lock);
    if (s->owns_denoiser && s->denoiser != NULL && s->denoiser != denoiser) {
        whispr_denoiser_destroy(s->denoiser);
    }
    s->denoiser      = denoiser;
    s->owns_denoiser = false;
    pthread_mutex_unlock(&s->lock);
}

bool whispr_stream_has_denoiser(const whispr_stream_t *s)
{
    return s != NULL && s->denoiser != NULL;
}

void whispr_stream_set_farfield_agc(whispr_stream_t *s, bool enabled)
{
    if (s == NULL) {
        return;
    }
    /* 先置重置标记，再原子发布开关：消费线程只要看到 farfield_agc == true，
     * 就必然也能看到该标记（recovery 语义），从而在 feed 内先 reset 再用。 */
    bool prev = atomic_load_explicit(&s->farfield_agc, memory_order_acquire);
    if (enabled && !prev) {
        /* 刚打开时从干净的底噪跟踪 / 增益开始，不让上一段的增益余量
         * 淋到新打开的第一句上。reset 本体放到消费线程做（见
         * stream_feed_locked），因为 farfield_dsp 的状态由它独占。 */
        atomic_store_explicit(&s->farfield_reset_pending, true,
                              memory_order_release);
        atomic_store_explicit(&s->farfield_agc, true, memory_order_release);
        return;
    }
    atomic_store_explicit(&s->farfield_agc, enabled, memory_order_release);
}

bool whispr_stream_farfield_agc(const whispr_stream_t *s)
{
    if (s == NULL) {
        return false;
    }
    return atomic_load_explicit(&s->farfield_agc, memory_order_acquire);
}

size_t whispr_stream_pending_samples(const whispr_stream_t *s)
{
    if (s == NULL) {
        return 0;
    }
    /* 只是诊断读数：不加锁（避免 const 接口拿可变锁），
     * 读到的是某一个瞬间的值，允许轻微陈旧。 */
    return s->utt_len;
}

int64_t whispr_stream_last_end_ms(const whispr_stream_t *s)
{
    return s != NULL ? s->last_end_ms : 0;
}

/* ============================== 缓冲管理 ============================== */

static bool stream_append(whispr_stream_t *s, const float *samples, size_t n)
{
    if (n == 0) {
        return true;
    }
    if (s->head_pad_samples + s->utt_len + n > s->utt_cap) {
        size_t cap = s->utt_cap != 0 ? s->utt_cap : 4096;
        while (cap < s->head_pad_samples + s->utt_len + n) {
            cap *= 2;
        }
        float *grown = (float *)realloc(s->utt, cap * sizeof(float));
        if (grown == NULL) {
            return false;
        }
        s->utt = grown;
        s->utt_cap = cap;
    }
    memcpy(s->utt + s->head_pad_samples + s->utt_len, samples, n * sizeof(float));
    s->utt_len += n;
    return true;
}

/* 还没进入语音时只保留最近 pre_roll 的音频，作为句首辅音的缓冲 */
static void stream_trim_to_preroll(whispr_stream_t *s)
{
    if (s->utt_len <= s->pre_roll_samples) {
        return;
    }
    size_t drop = s->utt_len - s->pre_roll_samples;
    float *base = s->utt + s->head_pad_samples;
    memmove(base, base + drop, s->pre_roll_samples * sizeof(float));
    s->utt_len = s->pre_roll_samples;
}

/* V5-2a：记下一个已结束的停顿谷（固定数组，零分配）。
 * voiced_before 是谷开始时刻的**净语音**快照（本句累计，不含 pre-roll/静音）。
 * 数组已满时覆盖现有的最窄谷（保留最宽/最深的谷，它们才可能是轮次边界）。 */
static void stream_record_valley(whispr_stream_t *s, size_t start_utt, size_t end_utt,
                                 size_t voiced_before)
{
    if (s == NULL || end_utt <= start_utt) {
        return;
    }
    if (s->valley_count < WHISPR_STREAM_MAX_VALLEYS) {
        s->valleys[s->valley_count].start_utt     = start_utt;
        s->valleys[s->valley_count].end_utt       = end_utt;
        s->valleys[s->valley_count].voiced_before = voiced_before;
        s->valley_count++;
        return;
    }
    size_t narrow   = 0;
    size_t narrow_w = s->valleys[0].end_utt - s->valleys[0].start_utt;
    for (size_t i = 1; i < s->valley_count; i++) {
        size_t w = s->valleys[i].end_utt - s->valleys[i].start_utt;
        if (w < narrow_w) {
            narrow_w = w;
            narrow   = i;
        }
    }
    if ((end_utt - start_utt) > narrow_w) {
        s->valleys[narrow].start_utt     = start_utt;
        s->valleys[narrow].end_utt       = end_utt;
        s->valleys[narrow].voiced_before = voiced_before;
    }
}

static void stream_reset_utterance(whispr_stream_t *s)
{
    s->in_speech        = false;
    s->utt_len          = 0;
    s->utt_start        = s->cum;
    s->last_partial_cum = 0;
    s->have_partial     = false;
    s->last_decode_cum  = 0;
    s->last_preview_emit_cum = 0;
    s->last_preview_text[0]  = '\0';
    /* V5-2a：句内停顿谷表与净语音累计一起清零 */
    s->valley_count         = 0;
    s->valley_active        = false;
    s->valley_start_utt     = 0;
    s->valley_end_utt       = 0;
    s->valley_voiced_before = 0;
    s->utt_voiced_samples   = 0;
    if (s->online_preview != NULL) {
        whispr_online_asr_reset(s->online_preview);
    }
    /* V5-1a：句间**不**重置降噪器。OnlineSpeechDenoiser 的 GRU/STFT 记忆
     * 跨句连续才有效（旧实现每句定稿就清零，等于每秒清空 50 次记忆）。
     * 显式会话重置（whispr_stream_reset）与长静音（降噪器内部 1.5 s）
     * 才会真正 Reset 模型。 */
    whispr_la_reset(s->la);
}

/* ============================== 事件 ============================== */

/*
 * 发一条事件。时间戳只用累计样点推导，静音垫不会污染 start/end。
 */
static void stream_emit(whispr_stream_t *s, whispr_stream_kind_t kind,
                        const char *text, size_t len,
                        uint64_t start_abs, uint64_t end_abs,
                        const float *audio_samples, size_t audio_len)
{
    if (text == NULL || len == 0) {
        return;
    }
    int64_t start_ms = (int64_t)((start_abs * 1000ull) / (uint64_t)s->sample_rate);
    int64_t end_ms   = (int64_t)((end_abs * 1000ull) / (uint64_t)s->sample_rate);
    if (end_ms < start_ms) {
        end_ms = start_ms;
    }

    STREAM_DEBUG("%s start=%llu -> [%lld ms, %lld ms] len=%zu text=%s",
                 kind == WHISPR_STREAM_FINAL ? "FINAL" : "partial",
                 (unsigned long long)start_abs,
                 (long long)start_ms, (long long)end_ms, len, text);

    whispr_stream_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind     = kind;
    ev.seq      = ++s->seq;
    ev.id       = s->next_id;
    ev.start_ms = start_ms;
    ev.end_ms   = end_ms;
    ev.text     = text;
    ev.text_len = len;
    ev.audio_samples = (kind == WHISPR_STREAM_FINAL) ? audio_samples : NULL;
    ev.audio_len     = (kind == WHISPR_STREAM_FINAL) ? audio_len : 0;

    if (kind == WHISPR_STREAM_FINAL) {
        s->last_end_ms = end_ms;
        s->next_id++;
    }
    if (s->on_event != NULL) {
        s->on_event(s->cb_ctx, &ev);
    }
}

/* 定义在文件下方（缓冲管理段）；提前声明因为 stream_run_asr 要用 */
static bool stream_reserve_norm(whispr_stream_t *s, size_t need);
static bool stream_reserve_split(whispr_stream_t *s, size_t need);

/*
 * 跑一次 ASR。
 *   audio          完整送入模型的缓冲区（含 [0..head_pad) 的静止垫）
 *   voiced_samples 真正属于这句话的样点数（决定 end_ms）
 *   audio_samples  实际送进模型的样点数（= 静音垫 + voiced + 句尾余量）
 * 时间戳只用 voiced_samples 推导，静音垫不会污染 start/end。
 *
 * audio 既可以是常驻的 s->utt，也可以是拆轮路径的临时复用缓冲；两种情况
 * 都**只读**该缓冲、结果写进独立的 s->asr_norm_buf，绝不改动入参。
 */
static whispr_error_t stream_run_asr_buf(whispr_stream_t *s, const float *audio,
                                         size_t voiced_samples, size_t audio_samples,
                                         uint64_t start_abs,
                                         whispr_stream_kind_t kind)
{
    whispr_asr_result_t res;
    whispr_asr_result_init(&res);

    /*
     * Stage-B（仅句末定稿且远场开关打开）：对整句跑 150 ms × 11 抽头对称
     * 高斯窗动态音量均衡。
     *
     * 关键不变量：入参音频永远保持原始洁净内容（已录 WAV / 声纹回放 / 离线
     * 重转写都靠它），均衡结果写进独立的 s->asr_norm_buf；句首 ASR 静音垫
     * 区域保持 0.0f，只均衡真实语音段。均衡后的缓冲同时作为 FINAL 事件的
     * audio_samples，让 CAM++ 拿到与 ASR 完全一致的清晰远场人声。
     */
    const float *asr_audio = audio;
    if (kind == WHISPR_STREAM_FINAL
        && atomic_load_explicit(&s->farfield_agc, memory_order_acquire)
        && audio_samples > s->head_pad_samples) {
        if (stream_reserve_norm(s, audio_samples)) {
            float *dst = s->asr_norm_buf;
            if (s->head_pad_samples > 0) {
                memset(dst, 0, s->head_pad_samples * sizeof(float));
            }
            (void)whispr_farfield_normalize_utterance_ex(
                audio + s->head_pad_samples, dst + s->head_pad_samples,
                audio_samples - s->head_pad_samples, s->sample_rate,
                stream_noise_floor(s));
            asr_audio = dst;
        }
    }

    /* 引擎返回的文本一定会再过一遍 whispr_suppress_hallucinations：
     * 静音片尾幻觉、异常复读、重复标点都在这里被清掉；清完为空就当没说话。 */
    whispr_error_t rc = s->asr->transcribe(s->asr, asr_audio, audio_samples,
                                           s->sample_rate, &res);

    STREAM_DEBUG("%s start=%llu voiced=%zu audio=%zu rc=%d raw=%s",
                 kind == WHISPR_STREAM_FINAL ? "FINAL" : "partial",
                 (unsigned long long)start_abs, voiced_samples, audio_samples,
                 (int)rc, res.text != NULL ? res.text : "(null)");

    bool emitted = false;
    if (rc == WHISPR_OK && res.text != NULL && res.len > 0) {
        char clean[WHISPR_ASR_TEXT_MAX];
        size_t cl = whispr_suppress_hallucinations(res.text, clean, sizeof(clean));
        if (cl > 0) {
            /* FINAL 借用原始 s->utt（未降噪、未改动；开启远场时则是均衡后的
             * asr_norm_buf）；partial 恒 NULL/0。指针仅在回调期间有效。 */
            const float *ev_audio =
                (kind == WHISPR_STREAM_FINAL) ? asr_audio : NULL;
            size_t ev_audio_len =
                (kind == WHISPR_STREAM_FINAL) ? audio_samples : 0;
            stream_emit(s, kind, clean, cl, start_abs,
                        start_abs + voiced_samples, ev_audio, ev_audio_len);
            emitted = true;

            /* V5-3b R1：滚动上文**只**在真正的 FINAL 定稿后交给引擎。
             * partial / 滑窗预览（stream_run_window_decode）与被
             * whispr_suppress_hallucinations() 清空的幻觉结果都不会走到这里，
             * 因此不完整/不稳定的预览文本绝不会污染下一句的 prompt。 */
            if (kind == WHISPR_STREAM_FINAL && s->asr->on_final_text != NULL) {
                s->asr->on_final_text(s->asr, clean, cl);
            }
        }
    }

    if (kind == WHISPR_STREAM_FINAL && !emitted) {
        /* 这一句没识别出内容（纯噪声/幻觉被清空）：id 依然要推进 */
        s->next_id++;
    }

    if (s->asr->free_result != NULL) {
        s->asr->free_result(s->asr, &res);
    }
    return rc == WHISPR_OK ? WHISPR_OK : (kind == WHISPR_STREAM_FINAL ? rc : WHISPR_OK);
}

/* 常规路径：直接以常驻句缓冲 s->utt 作为 ASR 输入 */
static whispr_error_t stream_run_asr(whispr_stream_t *s,
                                     size_t voiced_samples, size_t audio_samples,
                                     uint64_t start_abs, whispr_stream_kind_t kind)
{
    return stream_run_asr_buf(s, s->utt, voiced_samples, audio_samples,
                              start_abs, kind);
}

/*
 * whisper 滑窗路径（M3）：对“当前句到目前为止”整窗解码一次，
 * 交给 Local Agreement 冻结稳定前缀，然后把 [稳定前缀][未稳定尾部]
 * 作为 partial 推给上层。
 *
 * 引擎给了段级时间戳（res.seg_start_ms / seg_end_ms，相对送入音频的起点）时，
 * 用它把“窗口里的语音跨度”告诉 Local Agreement，让“距窗口尾部 0.4 s”这条
 * 时间阀基于真实语音边界而不是整窗长度；没有时间戳时退回线性外推。
 */
static whispr_error_t stream_run_window_decode(whispr_stream_t *s)
{
    size_t audio_samples = s->head_pad_samples + s->utt_len;
    s->last_decode_cum   = s->cum;
    s->have_partial      = true;

    whispr_asr_result_t res;
    whispr_asr_result_init(&res);
    whispr_error_t rc = s->asr->transcribe(s->asr, s->utt, audio_samples,
                                           s->sample_rate, &res);
    if (rc != WHISPR_OK || res.text == NULL || res.len == 0) {
        /* partial 失败不打断采集，只丢这一次预览 */
        if (s->asr->free_result != NULL) {
            s->asr->free_result(s->asr, &res);
        }
        return WHISPR_OK;
    }

    char cleaned[WHISPR_ASR_TEXT_MAX];
    size_t cl = whispr_asr_clean_text(res.text, cleaned, sizeof(cleaned));

    int64_t audio_end_ms = (int64_t)((audio_samples * 1000ull)
                                     / (uint64_t)s->sample_rate);
    int64_t window_end_ms = audio_end_ms;
    int64_t span_ms = 0;
    if (res.seg_end_ms >= 0 && res.seg_start_ms >= 0 && res.seg_end_ms > res.seg_start_ms) {
        window_end_ms = res.seg_end_ms + s->head_pad_samples * 1000 / s->sample_rate;
        span_ms       = res.seg_end_ms - res.seg_start_ms;
    }

    STREAM_DEBUG("window decode: audio=%zu end=%lldms seg=[%lld,%lld] words=%zu text=%s",
                 audio_samples, (long long)window_end_ms,
                 (long long)res.seg_start_ms, (long long)res.seg_end_ms,
                 res.word_count, cleaned);

    if (cl > 0 && s->la != NULL) {
        whispr_la_decode_t dec;
        memset(&dec, 0, sizeof(dec));
        dec.text          = cleaned;
        dec.window_end_ms = window_end_ms;
        dec.span_ms       = span_ms;

        whispr_la_result_t la_out;
        if (whispr_la_feed(s->la, &dec, &la_out) == WHISPR_OK) {
            char composed[WHISPR_ASR_TEXT_MAX];
            size_t cn = whispr_la_compose(s->la, composed, sizeof(composed));
            if (cn > 0) {
                char final_text[WHISPR_ASR_TEXT_MAX];
                size_t fn = whispr_suppress_hallucinations(composed, final_text,
                                                           sizeof(final_text));
                if (fn > 0) {
                    uint64_t end_abs = s->last_voice_cum > s->utt_start
                                           ? s->last_voice_cum : s->cum;
                    stream_emit(s, WHISPR_STREAM_PARTIAL, final_text, fn,
                                s->utt_start, end_abs, NULL, 0);
                }
            }
        }
    }

    if (s->asr->free_result != NULL) {
        s->asr->free_result(s->asr, &res);
    }
    return WHISPR_OK;
}

/*
 * V5-2a：在候选停顿谷中找一个真正的说话人换轮点。
 *
 * 资格判定严格按**净语音**（不是墙钟时长）：谷开始前本句已检出 >= 1.6 s
 * 净语音，且谷结束后本句又新增 >= 1.6 s 净语音（voiced_before 与
 * s->utt_voiced_samples - voiced_before 两侧均 >= min_side_samples）。
 * 这样 800 ms pre-roll、句内多次静音、句尾静音都不会把“实际只说了一秒多”
 * 的一侧误当成可靠声纹样本。
 * 候选按谷宽从宽到窄，最多尝试前 2 个；任一次 turn_split_fn 返回 true
 * （确认不同说话人）就返回 true 并写出拆点（两半交界处的样点偏移）
 * 与谷尾（给第一半段做句尾余量的上限）。
 * 全部返回 false（同一人呼吸停顿）时返回 false，调用方照常整句定稿。
 */
static bool stream_find_turn_split(whispr_stream_t *s, size_t n,
                                   size_t *out_split, size_t *out_valley_end)
{
    if (s->turn_split_fn == NULL || s->valley_count == 0
        || out_split == NULL || out_valley_end == NULL) {
        return false;
    }
    const size_t min_side = ms_to_samples(WHISPR_STREAM_SPLIT_MIN_SIDE_MS,
                                          s->sample_rate);

    size_t best[2] = { SIZE_MAX, SIZE_MAX };
    size_t best_w[2] = { 0, 0 };
    for (size_t i = 0; i < s->valley_count; i++) {
        size_t vs = s->valleys[i].start_utt;
        size_t ve = s->valleys[i].end_utt;
        if (ve > n || vs >= ve) {
            continue;               /* 超出有效语音区间（含句末静音） */
        }
        size_t mid = vs + (ve - vs) / 2;
        if (mid == 0 || mid >= n) {
            continue;               /* 拆点越界保护 */
        }
        /* 严格侧依净语音：pre-roll / 句内静音 / 句尾静音都不算 */
        size_t before = s->valleys[i].voiced_before;
        if (before < min_side) {
            continue;               /* 左侧真实语音不足 1.6 s */
        }
        size_t after = s->utt_voiced_samples > before
                           ? s->utt_voiced_samples - before : 0;
        if (after < min_side) {
            continue;               /* 右侧真实语音不足 1.6 s */
        }
        size_t w = ve - vs;
        if (w > best_w[0]) {
            best_w[1] = best_w[0];
            best[1]   = best[0];
            best_w[0] = w;
            best[0]   = i;
        } else if (w > best_w[1]) {
            best_w[1] = w;
            best[1]   = i;
        }
    }

    const float *base = s->utt + s->head_pad_samples;
    for (int k = 0; k < 2; k++) {
        if (best[k] == SIZE_MAX) {
            continue;
        }
        size_t vs = s->valleys[best[k]].start_utt;
        size_t ve = s->valleys[best[k]].end_utt;
        size_t mid = vs + (ve - vs) / 2;
        bool split = s->turn_split_fn(s->turn_split_ctx, base, mid,
                                      base + mid, n - mid, s->sample_rate);
        if (split) {
            STREAM_DEBUG("turn split: valley=[%zu,%zu] split=%zu n=%zu",
                         vs, ve, mid, n);
            *out_split      = mid;
            *out_valley_end = ve;
            return true;
        }
    }
    return false;
}

/*
 * V5-2a：把当前句在 split_off 处拆成两半段，依次独立跑 ASR 定稿。
 *
 * 送 ASR 的两半段先拷进独立的复用缓冲 s->split_buf（各自重新铺 head_pad
 * 静音垫），**绝不改动 s->utt**；每半段都享有：
 *   - 自己的句首静音垫（head_pad）与句尾余量（tail_keep）；
 *   - 独立的 Stage-B 远场均衡（若开启）；
 *   - 独立的准确 [start_abs, end_abs] 时间戳；
 *   - 独立的 final 事件 audio_samples（供上层 CAM++ 各自归属说话人）。
 */
static whispr_error_t stream_finalize_split(whispr_stream_t *s, size_t n,
                                            size_t split_off, size_t valley_end)
{
    size_t tail = s->utt_len > n ? s->utt_len - n : 0;
    if (tail > s->tail_keep_samples) {
        tail = s->tail_keep_samples;
    }
    if (split_off == 0 || split_off >= n
        || !stream_reserve_split(s, s->head_pad_samples + s->utt_len)) {
        /* 缓冲区扩容失败：退回整句定稿（不丢音频，只是不拆轮） */
        return stream_run_asr(s, n, s->head_pad_samples + n + tail,
                              s->utt_start, WHISPR_STREAM_FINAL);
    }

    const float *src = s->utt + s->head_pad_samples;
    if (s->head_pad_samples > 0) {
        memset(s->split_buf, 0, s->head_pad_samples * sizeof(float));
    }

    /* ---- 第一半段：[utt_start, utt_start + split_off) ----
     * 句尾余量只取谷剩下的静音（不越到下一位说话人的起音），最多 tail_keep */
    size_t left_voiced = split_off;
    size_t left_tail   = valley_end > split_off ? valley_end - split_off : 0;
    if (left_tail > s->tail_keep_samples) {
        left_tail = s->tail_keep_samples;
    }
    if (split_off + left_tail > s->utt_len) {
        left_tail = s->utt_len - split_off;
    }
    size_t left_audio = split_off + left_tail;
    memcpy(s->split_buf + s->head_pad_samples, src, left_audio * sizeof(float));
    whispr_error_t rc = stream_run_asr_buf(s, s->split_buf, left_voiced,
                                           s->head_pad_samples + left_audio,
                                           s->utt_start, WHISPR_STREAM_FINAL);

    /* ---- 第二半段：[utt_start + split_off, end_abs) ---- */
    if (s->head_pad_samples > 0) {
        memset(s->split_buf, 0, s->head_pad_samples * sizeof(float));
    }
    size_t right_voiced = n - split_off;
    size_t right_avail  = s->utt_len - split_off;
    size_t right_audio  = right_voiced + tail;
    if (right_audio > right_avail) {
        right_audio = right_avail;
    }
    memcpy(s->split_buf + s->head_pad_samples, src + split_off,
           right_audio * sizeof(float));
    whispr_error_t rc2 = stream_run_asr_buf(s, s->split_buf, right_voiced,
                                            s->head_pad_samples + right_audio,
                                            s->utt_start + split_off,
                                            WHISPR_STREAM_FINAL);
    return rc != WHISPR_OK ? rc : rc2;
}

/*
 * 收尾当前句：end_abs 是“有效语音结束”的绝对样点位置（不含尾部静音）。
 */
static whispr_error_t stream_finalize(whispr_stream_t *s, uint64_t end_abs)
{
    size_t n = 0;
    if (end_abs > s->utt_start && s->utt_len > 0) {
        uint64_t avail = s->utt_len;
        uint64_t want  = end_abs - s->utt_start;
        n = (size_t)(want < avail ? want : avail);
    }

    whispr_error_t rc = WHISPR_OK;
    if (n >= s->min_speech_samples && n > 0) {
        size_t split_off = 0;
        size_t valley_end = 0;
        if (stream_find_turn_split(s, n, &split_off, &valley_end)) {
            /* 确认不同说话人换轮：在谷底中点一分为二，各自独立定稿 */
            rc = stream_finalize_split(s, n, split_off, valley_end);
        } else {
            /* 句尾再带 100 ms 真实缓冲（多半是静音），防止最后一个字的韵尾被切 */
            size_t tail = s->utt_len > n ? s->utt_len - n : 0;
            if (tail > s->tail_keep_samples) {
                tail = s->tail_keep_samples;
            }
            rc = stream_run_asr(s, n, s->head_pad_samples + n + tail, s->utt_start,
                                WHISPR_STREAM_FINAL);
        }
    } else {
        s->next_id++;   /* 太短，按噪声丢弃，但段 id 继续走 */
    }

    stream_reset_utterance(s);
    return rc;
}

/* ============================== 主循环 ============================== */

static whispr_error_t stream_maybe_emit(whispr_stream_t *s, bool defer_partial)
{
    if (!s->in_speech) {
        return WHISPR_OK;
    }

    uint64_t voiced_end = s->last_voice_cum;
    if (voiced_end < s->utt_start) {
        voiced_end = s->utt_start;
    }
    uint64_t silence = s->cum - voiced_end;

    uint64_t speech_dur = s->cum - s->utt_start;
    size_t silence_threshold = s->min_silence_samples;
    if (speech_dur >= (uint64_t)s->soft_break_samples
        && silence_threshold > s->soft_silence_samples) {
        /* 软断句（听写默认 8 s 后收紧到 200 ms；会议画像 12 s / 320 ms） */
        silence_threshold = s->soft_silence_samples;
    }
    if (silence_threshold > 0 && silence >= silence_threshold) {
        return stream_finalize(s, voiced_end);
    }
    if (s->max_speech_samples > 0 && speech_dur >= s->max_speech_samples) {
        return stream_finalize(s, s->cum);
    }

    /* 积压时只保留 VAD 切句与最终定稿，跳过所有中间 partial 推理 */
    if (defer_partial) {
        return WHISPR_OK;
    }

    /* 挂了真流式预览器：partial 已在 feed 循环里直接由 online_preview 增量
     * 产出，这里绝不再用离线引擎反复重跑整句；只有上面的句末 final 走 s->asr。 */
    if (s->online_preview != NULL) {
        return WHISPR_OK;
    }

    /* ---- 滑窗引擎（whisper）：1.25 s 步长整窗解码 + Local Agreement ---- */
    if (s->sliding_window) {
        bool due;
        if (!s->have_partial) {
            /* 第一轮至少等满一个步长：whisper 对 <1 s 的窗口只能瞎猜 */
            due = s->utt_len >= s->window_step_samples;
        } else {
            due = (s->cum - s->last_decode_cum) >= s->window_step_samples;
        }
        if (!due) {
            return WHISPR_OK;
        }
        return stream_run_window_decode(s);
    }

    if ((s->cum - s->utt_start) >= s->min_partial_samples) {
        if (!s->have_partial
            || (s->cum - s->last_partial_cum) >= s->partial_interval_samples) {
            s->last_partial_cum = s->cum;
            s->have_partial     = true;
            return stream_run_asr(s, s->utt_len, s->head_pad_samples + s->utt_len,
                                  s->utt_start, WHISPR_STREAM_PARTIAL);
        }
    }
    return WHISPR_OK;
}

static bool stream_reserve_denoise(whispr_stream_t *s, size_t need)
{
    if (need <= s->vad_denoise_cap) {
        return true;
    }
    size_t cap = s->vad_denoise_cap != 0 ? s->vad_denoise_cap
                                         : 4 * WHISPR_VAD_WINDOW_SAMPLES;
    while (cap < need) {
        cap *= 2;
    }
    float *grown = (float *)realloc(s->vad_denoise_buf, cap * sizeof(float));
    if (grown == NULL) {
        return false;
    }
    s->vad_denoise_buf = grown;
    s->vad_denoise_cap = cap;
    return true;
}

/* VAD 侧链预增益副本缓冲：一次 feed 一次扩容，之后零分配 */
static bool stream_reserve_pregain(whispr_stream_t *s, size_t need)
{
    if (need <= s->vad_pregain_cap) {
        return true;
    }
    size_t cap = s->vad_pregain_cap != 0 ? s->vad_pregain_cap
                                         : 4 * WHISPR_VAD_WINDOW_SAMPLES;
    while (cap < need) {
        cap *= 2;
    }
    float *grown = (float *)realloc(s->vad_pregain_buf, cap * sizeof(float));
    if (grown == NULL) {
        return false;
    }
    s->vad_pregain_buf = grown;
    s->vad_pregain_cap = cap;
    return true;
}

/* Stage-B 句末均衡输出缓冲。只在句末使用一次，最大句长有界，扩容后复用。 */
static bool stream_reserve_norm(whispr_stream_t *s, size_t need)
{
    if (need <= s->asr_norm_cap) {
        return true;
    }
    size_t cap = s->asr_norm_cap != 0 ? s->asr_norm_cap : 4096;
    while (cap < need) {
        cap *= 2;
    }
    float *grown = (float *)realloc(s->asr_norm_buf, cap * sizeof(float));
    if (grown == NULL) {
        return false;
    }
    s->asr_norm_buf = grown;
    s->asr_norm_cap = cap;
    return true;
}

/* V5-2a 拆轮缓冲：两半段各自的 [head_pad][纯段][尾余量] 拷贝目标，扩容后复用。 */
static bool stream_reserve_split(whispr_stream_t *s, size_t need)
{
    if (need <= s->split_cap) {
        return true;
    }
    size_t cap = s->split_cap != 0 ? s->split_cap : 4096;
    while (cap < need) {
        cap *= 2;
    }
    float *grown = (float *)realloc(s->split_buf, cap * sizeof(float));
    if (grown == NULL) {
        return false;
    }
    s->split_buf = grown;
    s->split_cap = cap;
    return true;
}

/*
 * 侧链计算层（Stage-A 远场预增益 + GTCRN 降噪）：只产出“给 VAD 看的信号”，
 * 返回值可以是本批输入的指针（无需降噪/降噪失败）或内部复用缓冲。
 *
 * **刻意与窗口消费层拆开**：transcribe_file 的离线路径把这一层放生产者线程
 * （GTCRN 吃 CPU），消费线程同时用 ANE 转写上一句，两条互不依赖的流水线才
 * 能真正重叠；实时路径仍由 stream_feed_locked 在单线程里串起两层。
 */
static whispr_error_t stream_side_locked(whispr_stream_t *s, const float *samples,
                                         size_t n, const float **out_side)
{
    *out_side = NULL;
    /*
     * Stage-A 远场唤醒预增益（远场开关关闭时完全跳过，零行为偏移）。
     *
     * 顺序严格按 blueprint：“在喂给 GTCRN / Silero VAD 之前”先放大侧链副本，
     * 于是无论有没有挂降噪器，Silero 拿到的都是被唤醒后的远场弱语音。
     * in 只读：s->utt 永远拿到原始 samples，送入 ASR 的句缓冲绝不叠加快速
     * 因果增益（防音节抽吸）。
     */
    /*
     * 底噪观察与远场开关**无关**：Stage-B 在任何模式下都需要知道本场环境
     * 底噪，才能判断“哪些帧只是底噪、不该放大”。这里只做 RMS + 慢跟踪。
     */
    if (s->noise_dsp_inited) {
        whispr_farfield_noise_observe(&s->noise_dsp, samples, n);
        stream_publish_noise_floor(s, whispr_farfield_noise_floor(&s->noise_dsp));
    }

    const float *pregain_base = NULL;
    if (atomic_load_explicit(&s->farfield_agc, memory_order_acquire)) {
        /* 重置在本线程执行：farfield_dsp 只由侧链线程访问。 */
        if (atomic_exchange_explicit(&s->farfield_reset_pending, false,
                                     memory_order_acq_rel)) {
            whispr_farfield_dsp_reset(&s->farfield_dsp);
        }
        if (stream_reserve_pregain(s, n)) {
            whispr_farfield_vad_pregain(&s->farfield_dsp, samples,
                                        s->vad_pregain_buf, n);
            /* 远场开着时用侧链自身的底噪（同一份音频、同一套跟踪），
             * 比独立观察器更贴近实际送进 VAD 的信号。 */
            stream_publish_noise_floor(s, whispr_farfield_noise_floor(&s->farfield_dsp));
            pregain_base = s->vad_pregain_buf;
        }
    }

    /* 降噪侧链：整批输入一次送进 GTCRN（内部有 256 样点左上下文），
     * 输出写入预分配复用缓冲，再按 VAD 窗口切片喂给 Silero。 */
    const float *side = pregain_base;
    if (s->denoiser != NULL) {
        if (!stream_reserve_denoise(s, n)) {
            /* 侧链缓冲扩容失败是**真正的 OOM**：调用方必须看到错误，不能把
             * “没有降噪的音频”静默当成正常结果（V3 语义）。 */
            return WHISPR_ERR_OOM;
        }
        const float *denoise_in = pregain_base != NULL ? pregain_base : samples;
        double _t0 = s->dbg_timing ? stream_now_sec() : 0.0;
        whispr_error_t drc = whispr_denoiser_process(s->denoiser, denoise_in, n,
                                                    s->vad_denoise_buf, n);
        if (s->dbg_timing) {
            s->dbg_denoise_sec += stream_now_sec() - _t0;
        }
        if (drc == WHISPR_OK) {
            side = s->vad_denoise_buf;
        }
        /* 单次降噪失败（模型/推理错误）保持 V3 语义：本批退回未降噪样点，
         * VAD 继续工作，不打断整场录音。 */
    }
    *out_side = side;
    return WHISPR_OK;
}

/*
 * 窗口消费层：samples 是原始 PCM（原样进 s->utt / ASR / 声纹），side 是给 VAD
 * 的侧链（NULL = VAD 直接看原始样点，按窗口 offset 切片）。
 */
static whispr_error_t stream_feed_side_locked(whispr_stream_t *s,
                                              const float *samples,
                                              const float *side,
                                              size_t n, bool defer_partial)
{
    const size_t window = WHISPR_VAD_WINDOW_SAMPLES;
    whispr_error_t last_rc = WHISPR_OK;
    size_t offset = 0;

    while (n > 0) {
        size_t take = n < window ? n : window;

        /* VAD 侧链：只把降噪/预增益后的块送给 VAD；原始 samples 保持不动，
         * 随后原样追加到 s->utt 交给 ASR / 声纹（绝不破坏音色）。 */
        const float *vad_samples = side != NULL ? side + offset : samples;
        double _tv0 = s->dbg_timing ? stream_now_sec() : 0.0;
        s->vad.accept(s->vad.ctx, vad_samples, take);
        if (s->dbg_timing) {
            s->dbg_vad_sec += stream_now_sec() - _tv0;
        }
        if (!stream_append(s, samples, take)) {
            return WHISPR_ERR_OOM;
        }
        s->cum += take;

        bool detected = (s->vad.detected != NULL) ? s->vad.detected(s->vad.ctx) : false;
        if (detected) {
            if (!s->in_speech) {
                /* 句首：把 pre-roll 一起算进这一句，避免吞掉首辅音 */
                s->in_speech = true;
                s->utt_start = s->cum - s->utt_len;
                STREAM_DEBUG("语音开始 cum=%llu utt_len=%zu utt_start=%llu",
                             (unsigned long long)s->cum, s->utt_len,
                             (unsigned long long)s->utt_start);
            }
            s->last_voice_cum = s->cum;
        } else if (!s->in_speech) {
            stream_trim_to_preroll(s);
            s->utt_start = s->cum - s->utt_len;
        }

        /*
         * V5-2a：句内停顿谷追踪（零堆分配：固定 8 项数组）+ 净语音累计。
         * 只关心“已经开口之后又重新陷入静音、随后又回到语音”的完整谷；
         * 谷的两端都是相对当前句起点 s->utt_start 的样点偏移。
         * 句末静音（定稿前的尾静音）永远不会被记为候选谷。
         * 本块的 take 尚未计入 utt_voiced_samples，所以这里的快照正好是
         * 谷开始时刻的净语音量（pre-roll 与静音不算）。
         */
        if (s->in_speech) {
            size_t off_prev = (size_t)(s->cum - take - s->utt_start);
            size_t off_now  = (size_t)(s->cum - s->utt_start);
            if (!detected) {
                if (!s->valley_active) {
                    s->valley_active    = true;
                    s->valley_start_utt = off_prev;
                    s->valley_voiced_before = s->utt_voiced_samples;
                }
                s->valley_end_utt = off_now;
            } else if (s->valley_active) {
                s->valley_active = false;
                if (s->valley_end_utt > s->valley_start_utt
                    && (s->valley_end_utt - s->valley_start_utt)
                           >= s->valley_min_samples) {
                    stream_record_valley(s, s->valley_start_utt,
                                         s->valley_end_utt,
                                         s->valley_voiced_before);
                }
            }
        }
        /* 净语音累计：只有 VAD 判定为语音的块才算（不含 pre-roll/静音） */
        if (s->in_speech && detected) {
            s->utt_voiced_samples += take;
        }

        /* 真流式预览：语音中音频块直接增量喂给 online_preview，文本有变化
         * 且超过节流间隔（~300 ms）就立即推 partial；defer_partial 时不推。
         * 注意用尚未前进的 samples/take 喂指针，随后再消费掉这一段。 */
        if (s->online_preview != NULL && s->in_speech) {
            char online_text[WHISPR_ASR_TEXT_MAX];
            online_text[0] = '\0';
            bool changed = whispr_online_asr_accept(s->online_preview, samples,
                                                    take, online_text,
                                                    sizeof(online_text));
            (void)changed;
            if (!defer_partial && online_text[0] != '\0'
                && (s->last_preview_emit_cum == 0
                    || (s->cum - s->last_preview_emit_cum)
                           >= (uint64_t)s->preview_interval_samples)) {
                char preview_clean[WHISPR_ASR_TEXT_MAX];
                size_t pl = whispr_suppress_hallucinations(
                    online_text, preview_clean, sizeof(preview_clean));
                if (pl > 0 && strcmp(preview_clean, s->last_preview_text) != 0) {
                    uint64_t end_abs = s->last_voice_cum > s->utt_start
                                           ? s->last_voice_cum
                                           : s->cum;
                    stream_emit(s, WHISPR_STREAM_PARTIAL, preview_clean, pl,
                                s->utt_start, end_abs, NULL, 0);
                    snprintf(s->last_preview_text, sizeof(s->last_preview_text),
                             "%s", preview_clean);
                    s->last_preview_emit_cum = s->cum;
                }
            }
        }

        samples += take;
        n       -= take;
        offset  += take;

        /* 每个 VAD 窗口检查一次：既控制延迟，也保证缓冲不会越过上限 */
        whispr_error_t rc = stream_maybe_emit(s, defer_partial);
        if (rc != WHISPR_OK) {
            last_rc = rc;
        }

        /* 我们自己用累计样点切句，sherpa 的段队列只用于判断语音/静音，
         * 每轮都清空，否则它会为每段音频留一份副本，长会话内存无上限。 */
        if (s->vad.drain != NULL) {
            s->vad.drain(s->vad.ctx);
        }
    }

    return last_rc;
}

/* 实时路径：单线程算侧链 + 消费窗口（与 V3 逐字节同行为） */
static whispr_error_t stream_feed_locked(whispr_stream_t *s, const float *samples,
                                         size_t n, bool defer_partial)
{
    if (n == 0) {
        return WHISPR_OK;
    }
    const float *side = NULL;
    whispr_error_t rc = stream_side_locked(s, samples, n, &side);
    if (rc != WHISPR_OK) {
        return rc;              /* OOM：与 V3 一致，调用方按错误处理 */
    }
    return stream_feed_side_locked(s, samples, side, n, defer_partial);
}

whispr_error_t whispr_stream_flush(whispr_stream_t *s)
{
    if (s == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&s->lock);
    whispr_error_t rc = WHISPR_OK;
    if (s->in_speech) {
        uint64_t end = s->last_voice_cum;
        if (end <= s->utt_start) {
            end = s->cum;
        }
        rc = stream_finalize(s, end);
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

whispr_error_t whispr_stream_feed_side_ex(whispr_stream_t *s, const float *samples,
                                         const float *side, size_t n,
                                         bool defer_partial)
{
    if (s == NULL || (samples == NULL && n > 0) || (side == NULL && n > 0)) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n == 0) {
        return WHISPR_OK;
    }
    pthread_mutex_lock(&s->lock);
    whispr_error_t rc = stream_feed_side_locked(s, samples, side, n, defer_partial);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

whispr_error_t whispr_stream_compute_side(whispr_stream_t *s, const float *samples,
                                          size_t n, float *out, size_t out_cap)
{
    if (s == NULL || samples == NULL || out == NULL || out_cap < n) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n == 0) {
        return WHISPR_OK;
    }
    const float *side = NULL;
    whispr_error_t rc = stream_side_locked(s, samples, n, &side);
    if (rc != WHISPR_OK) {
        return rc;
    }
    if (side != out) {
        memcpy(out, side != NULL ? side : samples, n * sizeof(float));
    }
    return WHISPR_OK;
}

whispr_error_t whispr_stream_feed_ex(whispr_stream_t *s, const float *samples,
                                     size_t n, bool defer_partial)
{
    if (s == NULL || (samples == NULL && n > 0)) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n == 0) {
        return WHISPR_OK;
    }

    /* feed 只在单一生产者线程上调用（消费线程或 transcribe_file 解码循环）；
     * 这把锁只是和事件线程上的 flush/reset 互斥。 */
    pthread_mutex_lock(&s->lock);
    whispr_error_t rc = stream_feed_locked(s, samples, n, defer_partial);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

whispr_error_t whispr_stream_feed(whispr_stream_t *s, const float *samples, size_t n)
{
    return whispr_stream_feed_ex(s, samples, n, false);
}

void whispr_stream_reset(whispr_stream_t *s)
{
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->lock);
    stream_reset_utterance(s);
    /* V5-3b R1：会话重置 = 上文语义断裂，通知引擎清空自己的滚动上文
     * （whisper 的 prev_tail），否则上一场/暂停前的句子会作为下一句的
     * initial_prompt 被带回来。传空串即“清空”约定。 */
    if (s->asr != NULL && s->asr->on_final_text != NULL) {
        s->asr->on_final_text(s->asr, "", 0);
    }
    /* 显式会话重置/暂停恢复：这里才清空降噪器的流式记忆 */
    if (s->denoiser != NULL) {
        whispr_denoiser_reset(s->denoiser);
    }
    if (s->vad.clear != NULL) {
        s->vad.clear(s->vad.ctx);
    }
    pthread_mutex_unlock(&s->lock);
}

/* ======================================================================== */
/* Local Agreement（M3，whisper 滑窗稳定确认）                                */
/* ======================================================================== */

/* 单元描述。text 最长 WHISPR_ASR_TEXT_MAX(4096) 字节，uint16 偏移够用。 */
typedef struct {
    uint16_t off;           /* 相对本轮文本开头的字节偏移 */
    uint16_t len;
    uint8_t  is_latin;      /* 1 = 拉丁词，0 = 非拉丁字符（中文/日文/全角标点） */
    uint8_t  is_ideo;       /* 1 = CJK 表意文字（中文防腰斩只看它） */
    uint8_t  space_before;  /* 该单元前面原本有空白（拼回文本时要补空格） */
} la_unit_t;

/* 一轮解码最多多少个单元。4096 字节文本最坏情况按 3 字节一个汉字算约 1365，
 * 拉丁词更少；1600 是安全上限。 */
#define LA_MAX_UNITS 1600

struct whispr_la {
    int64_t holdback_ms;         /* 距窗口尾部不足该值不提交 */
    int     cjk_holdback_units;  /* 中文尾部退回单元数 */
    int     last;                /* 最近一轮解码所在的缓冲区下标；-1 = 还没有 */
    int     scratch;             /* 本轮写入的缓冲区下标 */

    la_unit_t *units[2];
    char      *text[2];
    size_t     count[2];
    size_t     cap[2];

    char    stable[WHISPR_ASR_TEXT_MAX];   /* 已提交的稳定前缀（只增不减） */
    size_t  stable_len;
    size_t  committed_units;               /* 稳定前缀覆盖了本轮前多少个单元 */
    int64_t stable_end_ms;
};

/* 放在 struct whispr_la 之后：需要读 la->stable_len（结构体在此处才完整） */
size_t whispr_stream_stable_len(const whispr_stream_t *s)
{
    if (s == NULL || s->la == NULL) {
        return 0;
    }
    /* 与 pending_samples 一样是诊断读数：不加锁，允许轻微陈旧 */
    return s->la->stable_len;
}

static bool la_is_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool la_is_ascii_punct(unsigned char c)
{
    if (c >= 0x80) {
        return false;
    }
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        return false;
    }
    return c != '_';
}

static size_t la_utf8_len(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

/*
 * 是否是 CJK 表意文字（汉字）。
 *   U+4000..U+9FFF  ：首字节 E4..E9（扩展 A + 基本区）
 *   U+F900..U+FAFF  ：首字节 EF，次字节 A4..A7（兼容表意）
 * 中文标点（U+3000..U+303F，首字节 E3）不算表意文字：稳定前缀停在一个
 * 逗号/句号后面是安全的，不需要再退回两个字。
 */
static bool la_is_ideograph(const char *s)
{
    unsigned char c0 = (unsigned char)s[0];
    if (c0 == 0xEF) {
        unsigned char c1 = (unsigned char)s[1];
        return c1 >= 0xA4 && c1 <= 0xA8;
    }
    return c0 >= 0xE4 && c0 <= 0xE9;
}

/*
 * 切分单元：
 *   - 空白跳过（记到下一个单元的 space_before 上）
 *   - ASCII 标点不算单元，但会并入前一个单元（保留 “hello,” 里的逗号）
 *   - ASCII 字母/数字连续段 = 一个拉丁词
 *   - 非 ASCII（UTF-8 多字节）每个字符 = 一个单元
 */
static size_t la_tokenize(const char *text, size_t n, la_unit_t *units, size_t cap)
{
    size_t count = 0;
    bool space_before = false;
    size_t i = 0;

    while (i < n) {
        unsigned char c = (unsigned char)text[i];

        if (la_is_space(c)) {
            space_before = true;
            i++;
            continue;
        }

        if (la_is_ascii_punct(c)) {
            /* 标点并入前一个单元（保留原文），没有前一个单元就丢弃 */
            if (count > 0) {
                la_unit_t *prev = &units[count - 1];
                if ((size_t)prev->off + prev->len == i) {
                    prev->len = (uint16_t)(prev->len + 1);
                }
            }
            i++;
            continue;
        }

        la_unit_t unit;
        memset(&unit, 0, sizeof(unit));
        unit.off          = (uint16_t)i;
        unit.space_before = space_before ? 1 : 0;
        space_before      = false;

        if (c < 0x80) {
            size_t j = i;
            while (j < n) {
                unsigned char d = (unsigned char)text[j];
                if (d >= 0x80 || la_is_space(d) || la_is_ascii_punct(d)) {
                    break;
                }
                j++;
            }
            unit.len      = (uint16_t)(j - i);
            unit.is_latin = 1;
            i = j;
        } else {
            size_t len = la_utf8_len(text + i);
            if (i + len > n) {
                len = n - i;
            }
            unit.len     = (uint16_t)len;
            unit.is_latin = 0;
            unit.is_ideo  = la_is_ideograph(text + i) ? 1 : 0;
            i += len;
        }

        if (count < cap) {
            units[count++] = unit;
        } else {
            break;      /* 超出上限：后续文本不进稳定前缀，宁可少提交也不越界 */
        }
    }
    return count;
}

/* 单元文本相等（ASCII 大小写不敏感；不比较空白） */
static bool la_unit_equal(const char *ta, const la_unit_t *a,
                          const char *tb, const la_unit_t *b)
{
    size_t la = a->len, lb = b->len;
    /* 去掉尾部的 ASCII 标点参与比较，"hello," 与 "hello" 视为同一个词 */
    while (la > 0 && la_is_ascii_punct((unsigned char)ta[a->off + la - 1])) {
        la--;
    }
    while (lb > 0 && la_is_ascii_punct((unsigned char)tb[b->off + lb - 1])) {
        lb--;
    }
    if (la != lb) {
        return false;
    }
    for (size_t i = 0; i < la; i++) {
        unsigned char x = (unsigned char)ta[a->off + i];
        unsigned char y = (unsigned char)tb[b->off + i];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x - 'A' + 'a');
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y - 'A' + 'a');
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

static bool la_reserve(whispr_la_t *la, int slot, size_t text_len)
{
    size_t want_units = text_len / 2 + 16;
    if (want_units > LA_MAX_UNITS) {
        want_units = LA_MAX_UNITS;
    }
    if (want_units > la->cap[slot]) {
        la_unit_t *grown = (la_unit_t *)realloc(la->units[slot], want_units * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        la->units[slot] = grown;
        la->cap[slot]   = want_units;
    }
    /* text 缓冲按 WHISPR_ASR_TEXT_MAX 一次性分配，避免每轮 realloc */
    if (la->text[slot] == NULL) {
        la->text[slot] = (char *)malloc(WHISPR_ASR_TEXT_MAX);
        if (la->text[slot] == NULL) {
            return false;
        }
    }
    return true;
}

whispr_la_t *whispr_la_create(const whispr_la_config_t *cfg)
{
    whispr_la_t *la = (whispr_la_t *)calloc(1, sizeof(*la));
    if (la == NULL) {
        return NULL;
    }
    la->holdback_ms        = (cfg != NULL && cfg->holdback_ms > 0) ? cfg->holdback_ms : 400;
    la->cjk_holdback_units = (cfg != NULL && cfg->cjk_holdback_units >= 0)
                                 ? cfg->cjk_holdback_units
                                 : 2;
    la->last    = -1;
    la->scratch = 0;
    la->stable_end_ms = -1;
    return la;
}

void whispr_la_reset(whispr_la_t *la)
{
    if (la == NULL) {
        return;
    }
    la->last          = -1;
    la->scratch       = 0;
    la->stable_len    = 0;
    la->stable[0]     = '\0';
    la->committed_units = 0;
    la->stable_end_ms = -1;
}

void whispr_la_destroy(whispr_la_t **la_ptr)
{
    if (la_ptr == NULL || *la_ptr == NULL) {
        return;
    }
    whispr_la_t *la = *la_ptr;
    for (int i = 0; i < 2; i++) {
        free(la->units[i]);
        free(la->text[i]);
    }
    free(la);
    *la_ptr = NULL;
}

/* 把一个单元追加到稳定前缀（拉丁词之间补空格，中文直接拼） */
static void la_append_unit(whispr_la_t *la, const char *text, const la_unit_t *u)
{
    if (u->space_before && la->stable_len > 0
        && la->stable[la->stable_len - 1] != ' '
        && !(u->is_latin == 0)) {
        if (la->stable_len + 1 < sizeof(la->stable)) {
            la->stable[la->stable_len++] = ' ';
        }
    }
    for (size_t i = 0; i < u->len; i++) {
        if (la->stable_len + 1 >= sizeof(la->stable)) {
            break;
        }
        la->stable[la->stable_len++] = text[u->off + i];
    }
    la->stable[la->stable_len] = '\0';
}

whispr_error_t whispr_la_feed(whispr_la_t *la, const whispr_la_decode_t *dec,
                              whispr_la_result_t *out)
{
    if (la == NULL || dec == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->stable_end_ms = -1;
    }

    const char *text = dec->text != NULL ? dec->text : "";
    size_t text_len = strlen(text);
    if (text_len >= WHISPR_ASR_TEXT_MAX) {
        text_len = WHISPR_ASR_TEXT_MAX - 1;
    }

    int slot = (la->last == 0) ? 1 : 0;
    if (!la_reserve(la, slot, text_len)) {
        return WHISPR_ERR_OOM;
    }
    memcpy(la->text[slot], text, text_len);
    la->text[slot][text_len] = '\0';

    la_unit_t *units = la->units[slot];
    size_t n = la_tokenize(la->text[slot], text_len, units, la->cap[slot]);
    la->count[slot] = n;

    /* ---- 1. 连续两轮解码的最长公共前缀 ---- */
    size_t agree = 0;
    if (la->last >= 0) {
        const la_unit_t *prev = la->units[la->last];
        const char      *prev_text = la->text[la->last];
        size_t prev_n = la->count[la->last];
        while (agree < n && agree < prev_n
               && la_unit_equal(la->text[slot], &units[agree],
                                prev_text, &prev[agree])) {
            agree++;
        }
    }
    size_t cand = agree;

    /* ---- 2. 时间阀：距窗口尾部 < holdback_ms 的单元一律不算稳定 ---- */
    int64_t ends[LA_MAX_UNITS];
    bool have_times = false;
    size_t total_bytes = 0;
    for (size_t i = 0; i < n; i++) {
        total_bytes += units[i].len;
    }
    if (dec->unit_end_ms != NULL && dec->unit_end_count > 0) {
        for (size_t i = 0; i < n; i++) {
            ends[i] = (i < dec->unit_end_count) ? dec->unit_end_ms[i] : -1;
            if (ends[i] >= 0) {
                have_times = true;
            }
        }
    } else if (dec->span_ms > 0 && dec->window_end_ms > 0 && total_bytes > 0) {
        /* 线性外推：把单元按字节长度铺在 [end - span, end] 上 */
        int64_t start_ms = dec->window_end_ms - dec->span_ms;
        size_t acc = 0;
        for (size_t i = 0; i < n; i++) {
            acc += units[i].len;
            ends[i] = start_ms + (int64_t)(((double)acc / (double)total_bytes)
                                           * (double)dec->span_ms);
        }
        have_times = true;
    } else {
        for (size_t i = 0; i < n; i++) {
            ends[i] = -1;
        }
    }

    if (have_times) {
        int64_t limit = dec->window_end_ms - la->holdback_ms;
        while (cand > 0 && ends[cand - 1] >= 0 && ends[cand - 1] > limit) {
            cand--;
        }
    }

    /* ---- 3. 中文安全退回：稳定前缀不落在“半个词”上 ---- */
    if (cand > la->committed_units && cand > 0 && cand <= n && units[cand - 1].is_ideo) {
        int back = la->cjk_holdback_units;
        while (back > 0 && cand > la->committed_units) {
            cand--;
            back--;
        }
    }

    /* ---- 4. 提交（单调增长，绝不改短已提交前缀） ---- */
    bool grew = false;
    if (cand > la->committed_units && cand <= n) {
        for (size_t i = la->committed_units; i < cand; i++) {
            la_append_unit(la, la->text[slot], &units[i]);
        }
        la->committed_units = cand;
        if (ends[cand - 1] >= 0) {
            la->stable_end_ms = ends[cand - 1];
        }
        grew = true;
    }
    if (la->committed_units > n) {
        /* 本轮解码比已提交前缀还短（模型改口/窗口收缩）：保留已提交前缀，
         * 但把单元下标记住，下轮不会重复提交。 */
        la->committed_units = n;
    }

    la->last = slot;

    if (out != NULL) {
        out->stable         = la->stable;
        out->stable_len     = la->stable_len;
        out->stable_end_ms  = la->stable_end_ms;
        out->committed_units = la->committed_units;
        out->grew           = grew;
    }
    return WHISPR_OK;
}

size_t whispr_la_compose(const whispr_la_t *la, char *out, size_t cap)
{
    if (la == NULL || out == NULL || cap == 0) {
        return 0;
    }
    size_t o = 0;
    for (size_t i = 0; i < la->stable_len && o + 1 < cap; i++) {
        out[o++] = la->stable[i];
    }

    if (la->last >= 0) {
        const la_unit_t *units = la->units[la->last];
        const char *text = la->text[la->last];
        size_t n = la->count[la->last];
        for (size_t i = la->committed_units; i < n; i++) {
            const la_unit_t *u = &units[i];
            if (u->space_before && o > 0 && out[o - 1] != ' ' && u->is_latin
                && !(o >= 3 && ((unsigned char)out[o - 1] >= 0x80))) {
                if (o + 1 < cap) {
                    out[o++] = ' ';
                }
            }
            for (size_t j = 0; j < u->len && o + 1 < cap; j++) {
                out[o++] = text[u->off + j];
            }
        }
    }
    out[o] = '\0';
    return o;
}

/* ======================================================================== */
/* 反幻觉 / 死循环抑制（纯 C）                                                */
/* ======================================================================== */

/* 整句就是“静音幻觉”时整体丢弃。比较前会把空白与标点去掉并小写。 */
static const char *const kSilenceArtifacts[] = {
    "thank you",
    "thanks for watching",
    "thank you for watching",
    "thank you so much",
    "please subscribe",
    "subscribe to my channel",
    "谢谢观看",
    "谢谢收看",
    "感谢观看",
    "感谢收看",
    "字幕由amara.org社区提供",
    "amara.org社区提供",
    "字幕组",
    "请不吝点赞订阅转发打赏支持明镜与点点栏目",
    NULL,
};

/* 句子里嵌着的片尾字幕 / 推广语：整段剥掉 */
static const char *const kSubtitlePhrases[] = {
    "请不吝点赞",
    "订阅转发",
    "打赏支持明镜与点点栏目",
    "明镜与点点栏目",
    "点点栏目",
    "字幕由amara.org社区提供",
    "amara.org社区提供",
    "字幕志愿者",
    "中文字幕志愿者",
    "中文字幕提供",
    "字幕组",
    "点赞订阅",
    "订阅我们的频道",
    "订阅频道",
    "subtitlesbytheamara.orgcommunity",
    "subtitlesbyamara.org",
    "transcribedby",
    "www.youtube.com",
    "pleasesubscribe",
    "likeandsubscribe",
    NULL,
};

static bool sup_is_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool sup_is_ascii_punct(unsigned char c)
{
    return la_is_ascii_punct(c);
}

/*
 * 紧凑化：去掉空白与 ASCII 标点，ASCII 转小写。返回长度。
 * map[i] 记录紧凑串第 i 个字节在原串里的偏移（用于把命中区间映射回原文）。
 *
 * 去标点是为了让 "Thank you." 与 "thank you!" 都能命中；中文标点
 * （。，、）不动 —— 它们在原文里往往有语义，且不需要做这种归一化。
 */
static size_t sup_compact(const char *t, size_t n, char *compact, size_t cap, uint16_t *map)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)t[i];
        if (sup_is_space(c) || sup_is_ascii_punct(c)) {
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        compact[o] = (char)c;
        if (map != NULL) {
            map[o] = (uint16_t)(i < 65535 ? i : 65535);
        }
        o++;
    }
    compact[o] = '\0';
    return o;
}

/* 剥掉已知片尾字幕/推广语（空白不敏感：匹配在紧凑串上做） */
static void sup_strip_phrases(char *t, size_t *n)
{
    char compact[WHISPR_ASR_TEXT_MAX];
    uint16_t map[WHISPR_ASR_TEXT_MAX];
    uint8_t drop[WHISPR_ASR_TEXT_MAX];

    size_t len = *n;
    if (len == 0) {
        return;
    }
    memset(drop, 0, len);
    size_t cn = sup_compact(t, len, compact, sizeof(compact), map);
    if (cn == 0) {
        return;
    }

    bool any = false;
    for (size_t p = 0; kSubtitlePhrases[p] != NULL; p++) {
        char needle[256];
        size_t nn = sup_compact(kSubtitlePhrases[p], strlen(kSubtitlePhrases[p]),
                                needle, sizeof(needle), NULL);
        if (nn == 0) {
            continue;
        }
        for (size_t i = 0; i + nn <= cn; ) {
            if (memcmp(compact + i, needle, nn) != 0) {
                i++;
                continue;
            }
            /* 命中区间映射回原文：把 [首字节, 末字节] 整段都删掉，
             * 包括中间被紧凑化跳过的空格与标点（否则会留下空洞）。 */
            size_t from = map[i];
            size_t to   = map[i + nn - 1];
            for (size_t k = from; k <= to && k < len; k++) {
                drop[k] = 1;
            }
            any = true;
            i += nn;
        }
    }
    if (!any) {
        return;
    }

    /* 重建：跳过被删字节；紧邻被删区的空白一并吞掉，避免留下空洞 */
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (drop[i]) {
            continue;
        }
        t[o++] = t[i];
    }
    t[o] = '\0';
    *n = o;
}

/*
 * 找下一个单元（与 Local Agreement 同粒度：ASCII 词 / 单个非 ASCII 字符）。
 * 返回 false 表示没有更多单元。
 * 标点在此处只作为分隔符跳过（重复标点由 tidy 单独处理）。
 */
static bool sup_scan_unit(const char *t, size_t n, size_t from, size_t *start, size_t *end)
{
    size_t i = from;
    while (i < n) {
        unsigned char c = (unsigned char)t[i];
        if (sup_is_space(c) || sup_is_ascii_punct(c)) {
            i++;
            continue;
        }
        size_t s = i, e;
        if (c < 0x80) {
            while (i < n) {
                unsigned char d = (unsigned char)t[i];
                if (d >= 0x80 || sup_is_space(d) || sup_is_ascii_punct(d)) {
                    break;
                }
                i++;
            }
            e = i;
        } else {
            size_t len = la_utf8_len(t + i);
            if (i + len > n) {
                len = n - i;
            }
            e = i + len;
            i = e;
        }
        *start = s;
        *end   = e;
        return true;
    }
    return false;
}

/* 两个单元文本相等（忽略空白/ASCII 标点，ASCII 大小写不敏感） */
static bool sup_unit_equal(const char *t, size_t as, size_t ae, size_t bs, size_t be)
{
    size_t i = as, j = bs;
    for (;;) {
        while (i < ae && (sup_is_space((unsigned char)t[i])
                          || sup_is_ascii_punct((unsigned char)t[i]))) {
            i++;
        }
        while (j < be && (sup_is_space((unsigned char)t[j])
                          || sup_is_ascii_punct((unsigned char)t[j]))) {
            j++;
        }
        if (i >= ae || j >= be) {
            return (i >= ae) == (j >= be);
        }
        unsigned char x = (unsigned char)t[i];
        unsigned char y = (unsigned char)t[j];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x - 'A' + 'a');
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y - 'A' + 'a');
        }
        if (x != y) {
            return false;
        }
        i++;
        j++;
    }
}

/* 单轮：检测并折叠所有“单元/短语异常重复”的循环 */
static bool sup_collapse_pass(const char *in, size_t n, char *out, size_t cap, size_t *out_len)
{
    enum { MAX_BLOCKS = 64 };
    size_t o = 0;
    size_t pos = 0;
    bool changed = false;

    while (pos < n) {
        size_t s0 = 0, e0 = 0;
        if (!sup_scan_unit(in, n, pos, &s0, &e0)) {
            break;
        }

        bool collapsed = false;
        for (int k = 1; k <= 8 && !collapsed; k++) {
            size_t blk[MAX_BLOCKS + 1];
            int reps = 0;
            size_t cursor = s0;
            /* 逐块记录起点：blk[i] = 第 i+1 块的第一个单元起点 */
            size_t block_end = 0;
            for (int b = 0; b < MAX_BLOCKS; b++) {
                size_t c = cursor;
                size_t first = 0, last = 0;
                for (int j = 0; j < k; j++) {
                    size_t us = 0, ue = 0;
                    if (!sup_scan_unit(in, n, c, &us, &ue)) {
                        last = 0;
                        break;
                    }
                    if (j == 0) {
                        first = us;
                    }
                    last = ue;
                    c = ue;
                }
                if (last == 0) {
                    break;      /* 这块不完整 */
                }
                if (b > 0 && !sup_unit_equal(in, s0, block_end, first, last)) {
                    break;      /* 与第一块不同，循环到此为止 */
                }
                if (b == 0) {
                    block_end = last;
                }
                blk[reps++] = first;
                cursor = last;
            }

            int threshold = (k == 1) ? 4 : 3;
            if (reps >= threshold && reps >= 3) {
                /* 保留前两块，丢掉第 3 块到第 reps 块 */
                size_t keep_until = blk[2];
                size_t drop_until = blk[reps - 1];
                /* 找到第 reps 块的结束位置 */
                size_t c = drop_until;
                for (int j = 0; j < k; j++) {
                    size_t us = 0, ue = 0;
                    if (!sup_scan_unit(in, n, c, &us, &ue)) {
                        break;
                    }
                    c = ue;
                }
                drop_until = c;

                for (size_t i = pos; i < keep_until && o + 1 < cap; i++) {
                    out[o++] = in[i];
                }
                changed = true;
                pos = drop_until;
                collapsed = true;
            }
        }

        if (!collapsed) {
            for (size_t i = pos; i < e0 && o + 1 < cap; i++) {
                out[o++] = in[i];
            }
            pos = e0;
        }
    }

    out[o] = '\0';
    if (out_len != NULL) {
        *out_len = o;
    }
    return changed;
}

/* 折叠重复标点（“，，，”->“，”）与多余空白 */
static size_t sup_tidy(char *t, size_t n)
{
    size_t o = 0;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)t[i];
        if (sup_is_space(c)) {
            if (o > 0 && t[o - 1] != ' ') {
                t[o++] = ' ';
            }
            i++;
            continue;
        }
        if (c < 0x80) {
            /* 相同 ASCII 标点连续出现只保留一个 */
            if (sup_is_ascii_punct(c)) {
                if (o > 0 && t[o - 1] == (char)c) {
                    i++;
                    continue;
                }
            }
            t[o++] = (char)c;
            i++;
            continue;
        }
        /* 多字节：相同字符连续（如“。。。”）折叠 */
        size_t len = la_utf8_len(t + i);
        if (i + len > n) {
            len = n - i;
        }
        if (o >= len && memcmp(t + o - len, t + i, len) == 0
            && (c == 0xE3 || c == 0xEF)) {
            i += len;
            continue;
        }
        memcpy(t + o, t + i, len);
        o += len;
        i += len;
    }
    while (o > 0 && t[o - 1] == ' ') {
        o--;
    }
    t[o] = '\0';
    return o;
}

/* 是否还剩“真正的字”（字母/数字/CJK 汉字）——只剩标点就算空 */
static bool sup_has_content(const char *t, size_t n)
{
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)t[i];
        if (c < 0x80) {
            if (!sup_is_space(c) && !sup_is_ascii_punct(c)) {
                return true;
            }
            i++;
            continue;
        }
        size_t len = la_utf8_len(t + i);
        if (i + len > n) {
            break;
        }
        /* 中文标点（。，、等 U+3000..U+303F）与全角标点（U+FF00..U+FFEF）
         * 都不算内容；其余非 ASCII（汉字/假名/韩文）算内容。 */
        bool punct = (c == 0xE3)
                     || (c == 0xEF && ((unsigned char)t[i + 1] == 0xBC
                                       || (unsigned char)t[i + 1] == 0xBD));
        if (!punct) {
            return true;
        }
        i += len;
    }
    return false;
}

size_t whispr_suppress_hallucinations(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (in == NULL) {
        return 0;
    }

    size_t len = strlen(in);
    if (len >= cap) {
        len = cap - 1;
    }
    if (len >= WHISPR_ASR_TEXT_MAX) {
        len = WHISPR_ASR_TEXT_MAX - 1;
    }
    memcpy(out, in, len);
    out[len] = '\0';

    /* 首尾空白先去掉，便于整句比较 */
    size_t b = 0;
    while (b < len && sup_is_space((unsigned char)out[b])) {
        b++;
    }
    size_t e = len;
    while (e > b && sup_is_space((unsigned char)out[e - 1])) {
        e--;
    }
    if (b > 0) {
        memmove(out, out + b, e - b);
    }
    len = e - b;
    out[len] = '\0';
    if (len == 0) {
        return 0;
    }

    /* ---- 1. 整句静音幻觉 ---- */
    {
        char compact[WHISPR_ASR_TEXT_MAX];
        size_t cn = sup_compact(out, len, compact, sizeof(compact), NULL);
        for (size_t p = 0; kSilenceArtifacts[p] != NULL; p++) {
            char needle[256];
            size_t nn = sup_compact(kSilenceArtifacts[p], strlen(kSilenceArtifacts[p]),
                                    needle, sizeof(needle), NULL);
            if (nn > 0 && cn == nn && memcmp(compact, needle, nn) == 0) {
                out[0] = '\0';
                return 0;
            }
        }
    }

    /* ---- 2. 片尾字幕 / 推广语 ---- */
    sup_strip_phrases(out, &len);
    if (len == 0) {
        out[0] = '\0';
        return 0;
    }

    /* ---- 3. 单元/短语异常重复（迭代到不动点，最多 4 轮） ---- */
    {
        char buf[WHISPR_ASR_TEXT_MAX];
        for (int pass = 0; pass < 4; pass++) {
            size_t out_len = 0;
            if (!sup_collapse_pass(out, len, buf, sizeof(buf), &out_len)) {
                break;
            }
            memcpy(out, buf, out_len + 1);
            len = out_len;
        }
    }

    /* ---- 4. 收尾：重复标点 + 空白 ---- */
    len = sup_tidy(out, len);
    if (len == 0 || !sup_has_content(out, len)) {
        out[0] = '\0';
        return 0;
    }
    return len;
}
