/*
 * streaming.h -- 流式转写调度器（两种策略 + 反幻觉后处理）
 *
 * 职责：
 *   1. 接收 16 kHz float32 单声道音频块（来自 audio_mic 的消费线程，
 *      或 transcribe_file 的解码循环）。
 *   2. 以 512 样点为窗口驱动 VAD，并自己用**累计样点数**维护句子边界，
 *      从而保证 start/end 精确到样点、不会因块边界漂移。
 *   3. 按引擎声明的 `sliding_window` 选择推送策略（M3）：
 *
 *      ── SenseVoice（sliding_window = false）超低延迟 VAD 切句 ──
 *        语音进行中每约 0.9 s 对“当前句到目前为止”跑一次 ASR，推 partial；
 *        VAD 判定句末 / 超时 / 收到 flush 时把整句跑一遍 ASR 推 final。
 *
 *      ── whisper.cpp（sliding_window = true）1.25 s 滑窗 + Local Agreement ──
 *        Whisper 是整体编码-解码、没有增量 logits，只能反复解码一整个窗口。
 *        每 1.25 s 新音频就把“当前句”整窗解码一次，用 Local Agreement 把
 *        “连续两轮解码一致”的前缀冻结成**稳定前缀**（且要求该单元距窗口尾部
 *        > 0.4 s；中文再退回 2 个单元防腰斩双字词）。partial 永远是
 *        [稳定前缀][未稳定尾部]，已冻结部分不会被后续解码改写；
 *        句末仍由 VAD 判定，那时对整个句子重跑一次整窗解码并推 final。
 *
 *   4. 清洗文本（剥特殊标签、压空白），再跑一遍纯 C 的反幻觉/死循环过滤
 *      （whispr_suppress_hallucinations），空串不推送。
 *
 * 不变量：
 *   - 峰值内存有界：当前句最多 max_speech_ms（默认 12 s）+ pre-roll，
 *     超过就强制断句，绝不无限增长；8 s 后遇 200 ms 静音软断句。
 *   - 结构体创建后热路径零分配（句子缓冲按需扩容到上限一次；
 *     Local Agreement 的单元表也预分配）。
 *   - 所有时间戳都由 cum（累计喂入样点数）推导，不使用 wall clock，
 *     因此离线 WAV 转写与实时采集得到的时间轴行为完全一致。
 */
#ifndef WHISPR_STREAMING_H
#define WHISPR_STREAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "asr_engine.h"
#include "denoiser.h"
#include "online_asr.h"
#include "vad_silero.h"
#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WHISPR_STREAM_PARTIAL = 0,  /* 未定稿，Emacs 侧用灰色 overlay 渲染 */
    WHISPR_STREAM_FINAL,        /* 已定稿，写入正文 */
} whispr_stream_kind_t;

typedef struct {
    whispr_stream_kind_t kind;
    uint64_t    seq;            /* 单调递增事件序号 */
    uint64_t    id;             /* 段 id：同一句的 partial 与 final 相同 */
    int64_t     start_ms;       /* 相对会话起点（首个样点）的毫秒偏移 */
    int64_t     end_ms;
    const char *text;           /* UTF-8，仅供回调期间使用 */
    size_t      text_len;
    /*
     * 定稿句的 16 kHz mono float32 PCM。
     * 仅 WHISPR_STREAM_FINAL 回调期间非 NULL，长度 = audio_len 样点：
     *   - 远场增强关闭（默认）：指向 streaming 内部 s->utt（含 ASR 句首静音垫
     *     与句尾余量，原始未降噪、未均衡）；
     *   - 远场增强打开：指向内部 Stage-B 句末均衡缓冲（与送给 ASR 的是同一
     *     份音频，声纹能拿到同样清晰均衡的远场人声），句首静音垫仍为 0.0f。
     * 回调返回后下一次 feed / flush 可能改写或 realloc，调用方不得保存该指针。
     * WHISPR_STREAM_PARTIAL 恒为 NULL / 0。
     */
    const float *audio_samples;
    size_t       audio_len;
} whispr_stream_event_t;

typedef void (*whispr_stream_event_fn)(void *ctx, const whispr_stream_event_t *ev);

/*
 * 送给 ASR 的“句首静音垫”与“句尾余量”。
 *
 * SenseVoice 是 LFR(25 ms 帧 + 低帧率) 的非自回归 CTC 模型：如果音频正好从
 * 第一个音素开始，第一个字经常被吞掉（实测「你好」会变成「好」）。在句首
 * 垫 300 ms 数字静音能稳定修好这个问题 —— 和把录音前静音一起喂进去是
 * 等效的，但不需要依赖录音里恰好有静音。
 *
 * 句尾同理：final 的时间戳严格停在“最后一个被判为语音的样点”，但送给
 * ASR 的音频会多带 100 ms 尾巴，避免把最后一个字的韵尾切掉。
 *
 * 这两个量都不影响 start/end（它们只用于 ASR 输入，时间轴仍由累计样点算）。
 */
#define WHISPR_STREAM_ASR_HEAD_PAD_MS 300
#define WHISPR_STREAM_ASR_TAIL_MS     100

/*
 * 句首 pre-roll：进入语音后，句子里往前多保留的音频。
 *
 * 必须大于 VAD 的判定延迟。Silero 需要约 0.5 s 上下文才会把某个窗口标成
 * 语音，所以“检测到语音的那一刻”往往已经晚于真实起音 0.3~0.6 s：
 * 只留 300 ms 会正好把第一个字切掉（实测「你好」-> 「好」）。800 ms 能
 * 覆盖这个延迟，代价只是每句多几百毫秒音频。
 */
#define WHISPR_STREAM_PRE_ROLL_MS 800

/*
 * 滑窗引擎（whisper）的强制断句上限。
 *
 * whisper 每 1.25 s 要把“当前句”整窗解码一次，而解码耗时随窗口长度线性
 * 增长。15 s 窗口在 large-v3-turbo-q8_0 上单次约 1 s 以上，会追不上音频
 * 到达速度；8 s 窗口能把单次解码稳定压在 1 s 以下。断句不影响音频完整性
 * （final 送的是整段样点），只是把长独白切成 8 s 一段。
 */
#define WHISPR_STREAM_WHISPER_MAX_SPEECH_MS 8000

/*
 * 软断句：句子讲满 8 s 之后，把句末静音判定阈值收紧到 200 ms。
 * 这样长句会在自然的短暂停顿处切开，而不必等到 500 ms 静音或 12 s 硬上限。
 */
#define WHISPR_STREAM_SOFT_BREAK_MS   8000
#define WHISPR_STREAM_SOFT_SILENCE_MS 200

typedef struct whispr_stream whispr_stream_t;

/* 调度参数（一般不用改；单测用它把节奏调快） */
typedef struct {
    int partial_interval_ms;    /* 两次 partial 的最小间隔，0 = 900 */
    int min_partial_ms;         /* 短于此长度的句子不做 partial，0 = 400 */
    int pre_roll_ms;            /* 句子起点前保留的音频，0 = 300 */

    /* ---- 以下只对 sliding_window 引擎（whisper）生效 ---- */
    int window_step_ms;         /* 滑窗步长，0 = 1250（1.25 s） */
    int la_holdback_ms;         /* Local Agreement 尾部禁提交距离，0 = 400 */
    int la_cjk_holdback_units;  /* 中文尾部额外退回的单元数，<=0（=未设置）表示 2；
                                 * 绝不能靠传 0 关掉中文退回（会议零初始化 tuning 会误清零） */

    /* ---- V5-2a：会议对话级切句画像（0 = 沿用原默认值，零初始化向后兼容） ---- */
    int soft_break_ms;          /* 0 = WHISPR_STREAM_SOFT_BREAK_MS (8000) */
    int soft_silence_ms;        /* 0 = WHISPR_STREAM_SOFT_SILENCE_MS (200) */
    int tail_keep_ms;           /* 0 = WHISPR_STREAM_ASR_TAIL_MS (100) */
} whispr_stream_tuning_t;

/*
 * 创建调度器。
 *   asr   必须已 init，生命周期由调用方持有（streaming 不 destroy 它）
 *   vad   接口视图；生命周期由调用方持有（streaming 不 destroy 它）
 *   cfg   VAD/滑窗参数；NULL 时用 whispr_config_defaults 的默认值
 */
whispr_stream_t *whispr_stream_create(whispr_asr_engine_t *asr,
                                      const whispr_vad_iface_t *vad,
                                      const whispr_vad_config_t *cfg);

void whispr_stream_destroy(whispr_stream_t *s);

/*
 * 挂载可选的 480 ms 真流式预览器（例如 FireRedASR-2 定稿 + 流式预览的组合）。
 *
 * online_preview 为借用指针（生命周期仍由调用方持有，stream 不 destroy）。
 * 非 NULL 且处于语音中时，音频块直接增量喂给 online_preview，文本变化
 * 且 defer_partial == false 时立即推 partial（按 ~300 ms 节流），不再用
 * 离线引擎反复重跑整句；句末 final 仍由 s->asr 高精度解码完整原始句，
 * 随后调用 whispr_online_asr_reset(online_preview) 清空预览器。
 * 传入 NULL 恢复默认的离线引擎 partial 策略。
 */
void whispr_stream_set_online_preview(whispr_stream_t *s,
                                      whispr_online_asr_t *online_preview);

void whispr_stream_set_event_fn(whispr_stream_t *s, whispr_stream_event_fn fn, void *ctx);

/* 只在开始喂音频之前调用 */
void whispr_stream_set_tuning(whispr_stream_t *s, const whispr_stream_tuning_t *tuning);

/*
 * 句内停顿谷说话人换轮拆分回调（V5-2a，默认未挂载 = 既有行为零偏移）。
 *
 * 句末定稿前，若当前句里存在持续 >= 240 ms 的句内静音谷，且谷两侧净语音
 * 都 >= 1.6 s，streaming 会把左右两半段（各自纯语音区间，不含句首静音垫）
 * 交给回调判断是否**换了个说话人**：
 *   返回 true  -> 在谷底中点把这一句一分为二，两半各自独立跑 ASR 定稿
 *                 （各自带句首静音垫 / 独立 Stage-B / 独立 [start,end] 时间戳 /
 *                  独立 final audio_samples，段 id 顺序递增）；
 *   返回 false -> 视为同一人的句中呼吸停顿，整句照常作为一个 final。
 *
 * 回调在消费线程（stream_finalize）里同步执行，必须足够快且不得重入 stream。
 * 最多尝试 2 个候选谷（从宽到窄），任一次返回 true 立即停止尝试。
 * ctx 由调用方持有（main.c 传 whispr_session_t*，内部用 CAM++ 余弦比较器）。
 */
typedef bool (*whispr_stream_turn_split_fn)(void *ctx,
                                           const float *left_pcm, size_t left_len,
                                           const float *right_pcm, size_t right_len,
                                           int sample_rate);

/* 挂载/卸载（fn == NULL 即卸载）停顿谷换轮拆分回调 */
void whispr_stream_set_turn_splitter(whispr_stream_t *s,
                                     whispr_stream_turn_split_fn fn,
                                     void *ctx);

/*
 * 喂入音频。内部自己切片（VAD 窗口 512 样点），然后按需触发 partial/final。
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_ENGINE。
 *
 * 线程约束：feed 只能由一个生产者线程调用（实时路径 = 采集消费线程，
 * 离线路径 = transcribe_file 解码循环）。feed 与 flush/reset 之间由内部
 * 互斥锁串行化，但 **flush 仍应在"不会有 feed 并发进来"的时机调用**
 * （实时路径：先 whispr_mic_pause_and_sync() 或 whispr_mic_stop()），
 * 这样 final 的句子边界才是确定的。
 */
whispr_error_t whispr_stream_feed(whispr_stream_t *s, const float *samples, size_t n);

/*
 * 同 whispr_stream_feed，但可显式要求跳过中间 partial 推理（反延迟雪崩）。
 *
 * defer_partial == true 时：
 *   - 照常推进 VAD、累加原始未降噪的 s->utt、检测静音/上限并触发 final；
 *   - 跳过 partial（whisper 滑窗整窗解码与 SenseVoice 的定时 partial 都不跑）；
 *   - 追平后下一次传入 false 会自动恢复 partial。
 * 采集侧用它应对推理积压：环形缓冲积压超过 400 ms 时 defer，避免陈旧
 * partial 把消费线程拖入延迟雪崩；离线 transcribe_file 也总是 defer。
 */
whispr_error_t whispr_stream_feed_ex(whispr_stream_t *s, const float *samples,
                                     size_t n, bool defer_partial);

/*
 * ---- 离线重叠路径（transcribe_file 专用，V4-3 R2）----
 *
 * `transcribe_file` 转 60 s 文件时，GTCRN 侧链（CPU，RTF≈0.043）与 ANE 转写
 * （声纹/标点紧随其后）是两条互不依赖的流水线，串行跑会把端到端耗时直接相加。
 * 这两 个入口把它们拆到两个线程上：
 *
 *   生产者线程：decode ─► whispr_stream_compute_side() ─► 把 (raw, side) 投队列
 *   消费者线程：whispr_stream_feed_side_ex() ─► VAD / 切句 / ASR / 声纹
 *
 * 两者产生的 VAD 窗口序列、送进 s->utt 的内容、ASR 入参与单线程 feed 路径
 * 逐样点一致（chunk 划分与侧链批次不变），只是执行顺序重叠了。
 *
 * 线程约束：同一 stream 上 compute_side 只能由一个侧链线程调用，且不得与
 * feed/feed_ex 并发；feed_side_ex 仍由唯一消费线程调用（内部锁同 feed）。
 */
whispr_error_t whispr_stream_compute_side(whispr_stream_t *s, const float *samples,
                                          size_t n, float *out, size_t out_cap);

/*
 * 喂入“已算好侧链”的音频：samples 是原始 PCM（原样进 s->utt / ASR / 声纹），
 * side 是给 VAD 的侧链（长度 >= n），行为与 whispr_stream_feed_ex 完全一致。
 */
whispr_error_t whispr_stream_feed_side_ex(whispr_stream_t *s, const float *samples,
                                         const float *side, size_t n,
                                         bool defer_partial);

/*
 * 启用 GTCRN 神经降噪 VAD 侧链（模型存在时才应调用）。
 * 降噪结果只送进 VAD；s->utt 中送 ASR/声纹的永远是原始未降噪音频。
 * 句柄由 stream 持有并在 destroy 时释放；失败返回错误且 stream 保持无降噪降级。
 */
whispr_error_t whispr_stream_enable_denoiser(whispr_stream_t *s, const char *model_path);

/*
 * 挂载外部持有的 GTCRN 降噪器（借用指针，stream 不 destroy 它）。
 * 调用方负责生命周期，并在每次新一轮会话前调用 whispr_denoiser_reset()。
 * 传入 NULL 解除挂载；若此前挂载的是 enable_denoiser 创建的所有权实例，
 * 则先按所有权规则销毁旧实例，避免泄漏。
 */
void whispr_stream_set_denoiser(whispr_stream_t *s, whispr_denoiser_t *denoiser);

bool whispr_stream_has_denoiser(const whispr_stream_t *s);

/*
 * 两级远场增强开关（默认 false，保证既有单测的样点偏移 0 变化）。
 *
 *   true 时：
 *   - VAD 侧链（喂给 GTCRN / Silero 的副本）先过 Stage-A 慢速唤醒预增益，
 *     把 3~4 米外的微弱人声平滑抬到 VAD 门限之上；s->utt 仍保存干净未抽吸的
 *     原始输入 PCM（ASR / 声纹拿到的不被快速 AGC 破坏）；
 *   - 句末定稿（WHISPR_STREAM_FINAL）在送 s->asr->transcribe 之前，对
 *     s->utt[head_pad..] 跑 Stage-B 对称高斯窗动态音量均衡，并把均衡后的
 *     缓冲同时交给 FINAL 回调（CAM++ 声纹也能拿到清晰均衡的远场人声）。
 *
 * 线程安全：内部是 _Atomic bool，0 ms 热切换；可在采集过程中随时开关，
 * 不重启设备、不重置时间轴、不影响正在录制的 WAV。
 *
 * 实现细节：刚打开时的 DSP 状态清零不在调用线程里做，而是置一个
 * _Atomic 重置标记，由消费线程在下一次 feed（持有 stream 锁）内执行，
 * 因为 farfield_dsp 的内部状态只由消费线程独占读写。
 */
void whispr_stream_set_farfield_agc(whispr_stream_t *s, bool enabled);
bool whispr_stream_farfield_agc(const whispr_stream_t *s);

/*
 * 排空当前句：把已有语音作为 final 推出去（pause / stop / EOF 用）。
 * 没有进行中的语音时是空操作。
 */
whispr_error_t whispr_stream_flush(whispr_stream_t *s);

/* 丢弃当前句（不推事件），VAD 队列与累计时间轴保持连续 */
void whispr_stream_reset(whispr_stream_t *s);

/* 当前句已缓存的样点数（调试/断言用） */
size_t whispr_stream_pending_samples(const whispr_stream_t *s);

/*
 * 当前句“已冻结”前缀的字节数（Local Agreement 的 committed 部分；
 * 非滑窗引擎恒为 0）。调试/断言用。
 *
 * 这是 partial 文本里唯一保证不改写的部分 —— 稳定性契约只有两条：
 *   1) 该值只增不减；
 *   2) 之后每个 partial 的正文都以此刻的 text[0..返回值) 开头。
 * 返回值之后的尾部是**未定稿**的，下一轮整窗解码可以合法改写它
 * （实测 large-v3-turbo-q8_0 会把 "The travel" 改成 "The tribal"），
 * 因此不能拿整段 partial 文本去做前缀断言。
 */
size_t whispr_stream_stable_len(const whispr_stream_t *s);

/* 最近一次 final 的结束时间（毫秒）；没有则 0 */
int64_t whispr_stream_last_end_ms(const whispr_stream_t *s);

/* 当前调度策略是否走“整窗解码 + Local Agreement”（whisper） */
bool whispr_stream_uses_sliding_window(const whispr_stream_t *s);

/* ========================================================================
 * Local Agreement（M3）
 *
 * 为什么需要：Whisper 每次解码整个窗口，窗口尾部（尤其是最后一个词）
 * 天然不稳定 —— 同一个词的两种写法会在连续两轮之间闪烁。Local Agreement
 * 用“连续两轮解码的最长公共前缀”作为稳定依据：只有两轮都出现的单元才可能
 * 被提交；再加上两条安全阀：
 *
 *   1) 时间阀：单元距窗口尾部还不到 `holdback_ms`（默认 400 ms）就不提交，
 *      因为那部分音频还没说完，换一轮解码可能就变了。
 *   2) 中文阀：提交后的最后一个单元是汉字时，再退回 `cjk_holdback_units`
 *      （默认 2）个单元。中文词多为双字，只提交到“关”就提交了“关键”的一半，
 *      下一轮模型很可能给出“键”，于是前半句被腰斩。
 *
 * 单元（unit）的定义：
 *   - 中文/日文：一个 UTF-8 字符（含中文标点）算一个单元；
 *   - 拉丁文：一个以空白分隔的词算一个单元（大小写不敏感比较）。
 * ======================================================================== */

typedef struct whispr_la whispr_la_t;

typedef struct {
    int64_t holdback_ms;        /* 距窗口尾部不足该值的单元不提交；<=0 用默认 400 */
    int     cjk_holdback_units; /* 中文尾部退回单元数；<0 用默认 2 */
} whispr_la_config_t;

typedef struct {
    const char *text;            /* 本轮窗口的完整解码文本（已清洗） */
    int64_t     window_end_ms;   /* 本轮窗口的尾部时间点 */
    /*
     * 可选的逐单元结束时间（长度 >= 文本单元数；同一时间轴）。
     * NULL 时用“窗口语音跨度线性外推”：把单元按字节长度均匀铺在
     * [window_end_ms - span_ms, window_end_ms] 上。whisper 引擎给了
     * 段级/词级时间戳时，调用方可以直接把词时间整理成这个数组。
     */
    const int64_t *unit_end_ms;
    size_t         unit_end_count;
    int64_t        span_ms;      /* 线性外推时窗口内语音跨越的毫秒数；<=0 表示无法外推 */
} whispr_la_decode_t;

typedef struct {
    const char *stable;         /* 累计稳定前缀（LA 内部缓冲，下次 feed 前有效） */
    size_t      stable_len;
    int64_t     stable_end_ms;  /* 稳定前缀末单元的时间；未知 = -1 */
    size_t      committed_units;
    bool        grew;           /* 本轮是否新提交了单元 */
} whispr_la_result_t;

whispr_la_t *whispr_la_create(const whispr_la_config_t *cfg);
void whispr_la_destroy(whispr_la_t **la);

/* 清空一轮句子：稳定前缀、上一轮解码全部丢掉（句子边界处调用） */
void whispr_la_reset(whispr_la_t *la);

/*
 * 喂一轮窗口解码结果，计算稳定前缀。
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_OOM。
 * 稳定性单调：已经提交过的前缀不会被后续轮次改短（最多保持不变）。
 */
whispr_error_t whispr_la_feed(whispr_la_t *la, const whispr_la_decode_t *dec,
                              whispr_la_result_t *out);

/*
 * 组装 partial 文本：[已稳定的黑字前缀][本轮未稳定的灰字尾部]。
 * 保证输出永远以最近一次的稳定前缀开头，不会因为模型改口而缩水。
 * 返回写入字节数（不含 '\0'）。
 */
size_t whispr_la_compose(const whispr_la_t *la, char *out, size_t cap);

/* ========================================================================
 * 反幻觉 / 死循环抑制（纯 C，无第三方依赖，M3）
 *
 * Whisper 在静音、噪声、片尾处会吐出训练数据里的字幕/推广语，或者陷入
 * 单元级复读（“的的的的的的”“yes yes yes yes”）。这个函数做四件事：
 *
 *   1) 整句就是一个已知静音幻觉（"Thank you." / "谢谢观看" /
 *      "字幕由 Amara.org 社区提供" …）-> 整体丢弃，返回 0；
 *   2) 句子里嵌着的常见片尾字幕/推广语整段剥除（含中文“请不吝点赞 订阅
 *      转发 打赏支持明镜与点点栏目”与英文 “Subtitles by the Amara.org
 *      community”）；
 *   3) 单元级异常重复：同一单元连续超过 3 次、或 2~8 单元短语连续超过 3 次
 *      -> 折成 2 次（正常叠词“对对”“哈哈哈”“yes yes”保留）；
 *   4) 清理重复标点与多余空白，并去掉首尾空白。
 *
 * in / out 不可重叠（out 可与 in 是同一块内存以外的缓冲区，cap 足够即可）。
 * 返回写入 out 的字节数（不含 '\0'）。
 * ======================================================================== */
size_t whispr_suppress_hallucinations(const char *in, char *out, size_t cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_STREAMING_H */
