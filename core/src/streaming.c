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
 *   2) 句子时长 >= vad_max_speech_ms (15 s)  -> 硬上限，防长句无限增长
 *   3) 外部 flush（pause / stop / EOF）
 *
 * 句子的首尾用的是**样点索引**而不是块边界，所以 start/end 不会因为
 * 320/512/1600 样点这类块大小差异而漂移。
 */
#include "streaming.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 排障日志：只有 WHISPR_DEBUG=1 时输出。绝不放在音频回调线程上。 */
#define STREAM_DEBUG(...)                                                       \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-stream: " __VA_ARGS__);                     \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

struct whispr_stream {
    whispr_asr_engine_t *asr;
    whispr_vad_iface_t   vad;

    int    sample_rate;
    size_t pre_roll_samples;
    size_t min_speech_samples;
    size_t min_silence_samples;
    size_t max_speech_samples;
    size_t partial_interval_samples;
    size_t min_partial_samples;
    size_t head_pad_samples;    /* 句首静音垫（常驻在 utt[0..head_pad)） */
    size_t tail_keep_samples;   /* final 时额外带给 ASR 的句尾余量 */

    float   *utt;           /* [静音垫][当前句音频]，真实样点从 utt+head_pad 开始 */
    size_t   utt_len;
    size_t   utt_cap;
    uint64_t utt_start;
    uint64_t cum;

    bool     in_speech;
    uint64_t last_voice_cum;
    uint64_t last_partial_cum;
    bool     have_partial;

    uint64_t next_id;
    uint64_t seq;
    int64_t  last_end_ms;

    /* 互斥：feed（消费线程）与 flush/reset（事件线程）互斥，
     * 保证句缓冲的 realloc/读写和不可重入的 sherpa recognizer 不被并发访问。
     * 音频回调线程（RT）绝不进这里 —— 本模块只在消费线程与事件线程使用。 */
    pthread_mutex_t lock;
    bool            lock_inited;

    whispr_stream_event_fn on_event;
    void                   *cb_ctx;
};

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
        defaults.vad_max_speech_ms  = 15000;
        cfg = &defaults;
    }

    whispr_stream_t *s = (whispr_stream_t *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }

    s->asr         = asr;
    s->vad         = *vad;
    s->sample_rate = WHISPR_SAMPLE_RATE;

    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        free(s);
        return NULL;
    }
    s->lock_inited = true;

    int min_silence_ms = cfg->vad_min_silence_ms > 0 ? cfg->vad_min_silence_ms : 500;
    int min_speech_ms  = cfg->vad_min_speech_ms  > 0 ? cfg->vad_min_speech_ms  : 250;
    int max_speech_ms  = cfg->vad_max_speech_ms  > 0 ? cfg->vad_max_speech_ms  : 15000;

    s->pre_roll_samples        = ms_to_samples(WHISPR_STREAM_PRE_ROLL_MS, s->sample_rate);
    s->min_speech_samples      = ms_to_samples(min_speech_ms, s->sample_rate);
    s->min_silence_samples     = ms_to_samples(min_silence_ms, s->sample_rate);
    s->max_speech_samples      = ms_to_samples(max_speech_ms, s->sample_rate);
    s->partial_interval_samples = ms_to_samples(900, s->sample_rate);
    s->min_partial_samples     = ms_to_samples(400, s->sample_rate);
    s->head_pad_samples        = ms_to_samples(WHISPR_STREAM_ASR_HEAD_PAD_MS, s->sample_rate);
    s->tail_keep_samples       = ms_to_samples(WHISPR_STREAM_ASR_TAIL_MS, s->sample_rate);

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
    s->utt_len   = 0;
    s->utt_start = 0;
    s->cum       = 0;
    return s;
}

void whispr_stream_destroy(whispr_stream_t *s)
{
    if (s == NULL) {
        return;
    }
    free(s->utt);
    if (s->lock_inited) {
        pthread_mutex_destroy(&s->lock);
        s->lock_inited = false;
    }
    free(s);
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

static void stream_reset_utterance(whispr_stream_t *s)
{
    s->in_speech        = false;
    s->utt_len          = 0;
    s->utt_start        = s->cum;
    s->last_partial_cum = 0;
    s->have_partial     = false;
}

/* ============================== 事件 ============================== */

/*
 * 跑一次 ASR。
 *   voiced_samples 真正属于这句话的样点数（决定 end_ms）
 *   audio_samples  实际送进模型的样点数（= 静音垫 + voiced + 句尾余量）
 * 时间戳只用 voiced_samples 推导，静音垫不会污染 start/end。
 */
static whispr_error_t stream_run_asr(whispr_stream_t *s,
                                     size_t voiced_samples, size_t audio_samples,
                                     uint64_t start_abs, whispr_stream_kind_t kind)
{
    whispr_asr_result_t res;
    whispr_asr_result_init(&res);

    whispr_error_t rc = s->asr->transcribe(s->asr, s->utt, audio_samples,
                                           s->sample_rate, &res);

    int64_t start_ms = (int64_t)((start_abs * 1000ull) / (uint64_t)s->sample_rate);
    int64_t end_ms   = (int64_t)(((start_abs + voiced_samples) * 1000ull)
                                 / (uint64_t)s->sample_rate);

    STREAM_DEBUG("%s start=%llu voiced=%zu audio=%zu -> [%lld ms, %lld ms] rc=%d text=%s",
                 kind == WHISPR_STREAM_FINAL ? "FINAL" : "partial",
                 (unsigned long long)start_abs, voiced_samples, audio_samples,
                 (long long)start_ms, (long long)end_ms, (int)rc,
                 res.text != NULL ? res.text : "(null)");

    if (rc == WHISPR_OK && res.text != NULL && res.len > 0) {
        whispr_stream_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind     = kind;
        ev.seq      = ++s->seq;
        ev.id       = s->next_id;
        ev.start_ms = start_ms;
        ev.end_ms   = end_ms;
        ev.text     = res.text;
        ev.text_len = res.len;

        if (kind == WHISPR_STREAM_FINAL) {
            s->last_end_ms = end_ms;
            s->next_id++;
        }
        if (s->on_event != NULL) {
            s->on_event(s->cb_ctx, &ev);
        }
        rc = WHISPR_OK;
    } else if (kind == WHISPR_STREAM_FINAL) {
        /* 这一句没识别出内容（纯噪声/呼吸声）：id 依然要推进 */
        s->next_id++;
    } else if (rc != WHISPR_OK) {
        /* partial 失败不打断采集，只丢这一次预览 */
        rc = WHISPR_OK;
    }

    if (s->asr->free_result != NULL) {
        s->asr->free_result(s->asr, &res);
    }
    return rc;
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
        /* 句尾再带 100 ms 真实缓冲（多半是静音），防止最后一个字的韵尾被切 */
        size_t tail = s->utt_len > n ? s->utt_len - n : 0;
        if (tail > s->tail_keep_samples) {
            tail = s->tail_keep_samples;
        }
        rc = stream_run_asr(s, n, s->head_pad_samples + n + tail, s->utt_start,
                            WHISPR_STREAM_FINAL);
    } else {
        s->next_id++;   /* 太短，按噪声丢弃，但段 id 继续走 */
    }

    stream_reset_utterance(s);
    return rc;
}

/* ============================== 主循环 ============================== */

static whispr_error_t stream_maybe_emit(whispr_stream_t *s)
{
    if (!s->in_speech) {
        return WHISPR_OK;
    }

    uint64_t voiced_end = s->last_voice_cum;
    if (voiced_end < s->utt_start) {
        voiced_end = s->utt_start;
    }
    uint64_t silence = s->cum - voiced_end;

    if (s->min_silence_samples > 0 && silence >= s->min_silence_samples) {
        return stream_finalize(s, voiced_end);
    }
    if (s->max_speech_samples > 0 && (s->cum - s->utt_start) >= s->max_speech_samples) {
        return stream_finalize(s, s->cum);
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

static whispr_error_t stream_feed_locked(whispr_stream_t *s, const float *samples, size_t n)
{
    if (n == 0) {
        return WHISPR_OK;
    }

    const size_t window = WHISPR_VAD_WINDOW_SAMPLES;
    whispr_error_t last_rc = WHISPR_OK;

    while (n > 0) {
        size_t take = n < window ? n : window;

        s->vad.accept(s->vad.ctx, samples, take);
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

        samples += take;
        n       -= take;

        /* 每个 VAD 窗口检查一次：既控制延迟，也保证缓冲不会越过上限 */
        whispr_error_t rc = stream_maybe_emit(s);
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

whispr_error_t whispr_stream_feed(whispr_stream_t *s, const float *samples, size_t n)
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
    whispr_error_t rc = stream_feed_locked(s, samples, n);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

void whispr_stream_reset(whispr_stream_t *s)
{
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->lock);
    stream_reset_utterance(s);
    if (s->vad.clear != NULL) {
        s->vad.clear(s->vad.ctx);
    }
    pthread_mutex_unlock(&s->lock);
}
