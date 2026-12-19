/*
 * mixer.c -- 双流弹性混音、双轨 RMS 时间轴与说话人推断
 *
 * 主时钟 = 麦克风。每收到一块麦克风 PCM 就产出同样长度的输出块；
 * 系统音频只从内部弹性 FIFO 里按可变步长“取”，步长由水位 PI 控制器
 * 决定，因此系统音频的时钟漂移被吸收在 FIFO 水位里，永远不会让两路
 * 相对延迟线性拉大。
 *
 * 详细约束见 core/include/mixer.h 的文件头注释。
 */
#include "mixer.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "miniaudio.h"

/* 时间轴初始容量：20 ms 一片时约 20 秒，之后翻倍（1 小时约 18 万片） */
#define MIXER_SLICE_INIT_CAP 1024u

/* 一次从系统音频源最多要多少帧（避免临时栈过大） */
#define MIXER_PULL_CHUNK 1024u

/* 电平（UI）的每块平滑系数：约 60 ms 时间常数，10 Hz 推送下不闪烁 */
#define MIXER_LEVEL_SMOOTH 0.35

struct whispr_mixer {
    /* ---- 配置 ---- */
    double sample_rate;
    size_t block_frames;
    double mic_gain;
    double sys_gain;
    double target_frames;
    double deadband_frames;
    double max_adjust;
    double kp;
    double ki;
    double smooth;
    double threshold;
    double ratio;

    /* ---- 系统音频弹性 FIFO（绝对读写计数 + 环形数据区） ---- */
    float *fifo;
    size_t fifo_cap;
    uint64_t fifo_head;     /* 累计写入帧数 */
    uint64_t fifo_tail;     /* 累计消费帧数 */
    double   phase;         /* 连续相位：相对 tail 的小数偏移，跨块保留 */

    /* ---- PI 水位控制器 ---- */
    double ema_fill;        /* 平滑后的水位（帧），上一块消费后的值 */
    double integral;        /* 积分项（直接叠加到 ratio 上） */
    double rate_ratio;      /* 当前系统音频读取步长 */
    uint64_t underrun_events;
    uint64_t underrun_frames;
    uint64_t overflow_events;
    uint64_t overflow_frames;

    /* ---- 系统音频源 ---- */
    whispr_mixer_sys_read_fn sys_read;
    void                    *sys_read_ctx;
    float                   *sys_block;   /* block_frames 个系统音频样本 */

    /* ---- 混音输出暂存（out 为空或容量不足时用） ---- */
    float *scratch;

    /* ---- 电平 ---- */
    float mic_level;
    float sys_level;

    /* ---- 热静音（事件线程写、消费线程读，必须是原子量） ---- */
    _Atomic bool mic_muted;
    _Atomic bool sys_muted;

    /* ---- RMS 时间轴（可增长，绝不截断） ---- */
    whispr_mixer_slice_t *slices;
    size_t slice_count;
    size_t slice_cap;
    bool   timeline_oom;

    uint64_t total_frames;  /* 累计输出样点数（= 时间轴样点坐标） */

    /* ---- 同步 WAV ---- */
    ma_encoder encoder;
    bool       encoder_inited;
    char       audio_path[WHISPR_PATH_MAX];
};

/* ============================== 默认配置 ============================== */

void whispr_mixer_config_defaults(whispr_mixer_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->mic_gain            = 1.0;
    cfg->sys_gain            = 1.0;
    cfg->target_level_ms     = 40.0;
    cfg->deadband_ms         = 8.0;
    cfg->max_rate_adjust     = 0.005;
    cfg->kp                  = 0.001;
    cfg->ki                  = 0.0002;
    cfg->smooth              = 0.05;
    cfg->block_ms            = (double)WHISPR_FRAME_MS;
    cfg->sys_buffer_seconds  = 2.5;
    cfg->speaker_threshold   = 0.003;
    cfg->speaker_ratio       = 1.15;
    cfg->save_audio_path     = NULL;
    cfg->sys_read            = NULL;
    cfg->sys_read_ctx        = NULL;
}

/* ============================== FIFO ============================== */

static size_t fifo_fill(const whispr_mixer_t *m)
{
    uint64_t used = m->fifo_head - m->fifo_tail;
    return used > (uint64_t)m->fifo_cap ? m->fifo_cap : (size_t)used;
}

static float fifo_peek(const whispr_mixer_t *m, size_t offset)
{
    return m->fifo[(size_t)((m->fifo_tail + (uint64_t)offset) % (uint64_t)m->fifo_cap)];
}

/* 写入；满了就丢（只计数，绝不阻塞消费线程） */
static void fifo_write(whispr_mixer_t *m, const float *src, size_t n)
{
    size_t space = m->fifo_cap - fifo_fill(m);
    size_t write = n < space ? n : space;
    if (write < n) {
        m->overflow_events++;
        m->overflow_frames += (uint64_t)(n - write);
    }
    for (size_t i = 0; i < write; i++) {
        size_t idx = (size_t)(m->fifo_head % (uint64_t)m->fifo_cap);
        m->fifo[idx] = src[i];
        m->fifo_head++;
    }
}

/* 把系统音频源里当前可用的帧尽量搬进 FIFO（不会无限循环） */
static void mixer_pull_sys(whispr_mixer_t *m)
{
    if (m->sys_read == NULL || m->fifo == NULL) {
        return;
    }

    float chunk[MIXER_PULL_CHUNK];
    int guard = 0;
    for (;;) {
        size_t space = m->fifo_cap - fifo_fill(m);
        if (space == 0) {
            return;
        }
        size_t want = space < MIXER_PULL_CHUNK ? space : MIXER_PULL_CHUNK;
        size_t got = m->sys_read(m->sys_read_ctx, chunk, want);
        if (got == 0) {
            return;
        }
        if (got > want) {
            got = want;   /* 源实现违约时保护自己 */
        }
        fifo_write(m, chunk, got);
        /* 源可能按较小的分块投递（硬件回调 10 ms 一批）：只有返回 0 才
         * 代表“当前真的没有更多”，不能因为 got < want 就停下。
         * guard 只是防御病态源无限供货（64 x 1024 = 4 s/块）。 */
        if (++guard >= 64) {
            return;
        }
    }
}

/*
 * 按当前步长从 FIFO 取 frames 个系统音频样本（连续相位线性插值）。
 * 欠载时补零并记录；一旦欠载就把相位归零，避免永久追不上。
 */
static void mixer_read_sys(whispr_mixer_t *m, size_t frames)
{
    if (m->sys_block == NULL) {
        return;
    }
    if (m->sys_read == NULL || m->fifo == NULL) {
        memset(m->sys_block, 0, frames * sizeof(float));
        return;
    }

    size_t avail = fifo_fill(m);
    double pos   = m->phase;
    size_t missing = 0;

    for (size_t i = 0; i < frames; i++) {
        size_t i0 = (size_t)pos;
        double frac = pos - (double)i0;
        float sample;
        if (i0 + 1 < avail) {
            float a = fifo_peek(m, i0);
            float b = fifo_peek(m, i0 + 1);
            sample = (float)((double)a + ((double)b - (double)a) * frac);
        } else if (i0 < avail) {
            sample = fifo_peek(m, i0);   /* 最后一个可用样本，没有右邻 */
        } else {
            sample = 0.0f;
            missing++;
        }
        m->sys_block[i] = sample;
        pos += m->rate_ratio;
    }

    size_t consume = (size_t)pos;
    if (missing > 0 || consume > avail) {
        /* 欠载：消费掉现有全部数据（时间不等人），相位归零 */
        m->underrun_events++;
        m->underrun_frames += (uint64_t)missing;
        consume  = avail;
        m->phase = 0.0;
    } else {
        m->phase = pos - (double)consume;
    }
    m->fifo_tail += (uint64_t)consume;

    /* 数值安全：极端参数下也不允许相位跑出 [0, 1) 太多 */
    if (m->phase < 0.0) {
        m->phase = 0.0;
    } else if (m->phase >= 1.0) {
        m->phase = 0.0;
    }
}

/* ============================== 时间轴 ============================== */

static void timeline_append(whispr_mixer_t *m, double start_sec, double end_sec,
                            float mic_rms, float sys_rms)
{
    if (m->timeline_oom) {
        return;
    }
    if (m->slice_count == m->slice_cap) {
        size_t cap = m->slice_cap == 0 ? MIXER_SLICE_INIT_CAP : m->slice_cap * 2;
        /* 溢出保护：1 小时 20 ms 才 18 万片，这里只是防病态长跑 */
        if (cap > (SIZE_MAX / sizeof(whispr_mixer_slice_t))) {
            m->timeline_oom = true;
            return;
        }
        whispr_mixer_slice_t *grown =
            (whispr_mixer_slice_t *)realloc(m->slices, cap * sizeof(*grown));
        if (grown == NULL) {
            m->timeline_oom = true;
            return;
        }
        m->slices     = grown;
        m->slice_cap  = cap;
    }
    whispr_mixer_slice_t *s = &m->slices[m->slice_count++];
    s->start_sec = start_sec;
    s->end_sec   = end_sec;
    s->mic_rms   = mic_rms;
    s->sys_rms   = sys_rms;
}

/* ============================== 单块处理 ============================== */

/*
 * V5 软膝点限幅：|x| <= 0.90 严格线性（零失真），超过后平滑压向 0.995 上限。
 * 旧实现对每样点无条件 tanh(raw)：近讲说话人峰值 0.90 会被压成 tanh(0.90)
 * = 0.716，产生明显谐波失真（谐波落到 440 Hz 的整数倍上，ASR 也跟着退化）。
 * 现在只有真正叠声过载（|x| > 0.90，例如两路 0.9 + 0.9）才介入。
 *   |x| <= 0.90 : y = x
 *   |x| >  0.90 : y = sign(x) * (0.90 + 0.095 * tanh((|x| - 0.90) / 0.095))
 * 该函数 C^1 连续，且恒在 (-0.995, 0.995) 内。
 */
#define MIXER_SOFT_KNEE   0.90
#define MIXER_SOFT_WIDTH  0.095

static double mixer_soft_clip(double x)
{
    double a = fabs(x);
    if (a <= MIXER_SOFT_KNEE) {
        return x;
    }
    return copysign(MIXER_SOFT_KNEE
                    + MIXER_SOFT_WIDTH
                          * tanh((a - MIXER_SOFT_KNEE) / MIXER_SOFT_WIDTH),
                    x);
}

static float block_rms(const float *samples, size_t n)
{
    if (samples == NULL || n == 0) {
        return 0.0f;
    }
    double acc = 0.0;
    for (size_t i = 0; i < n; i++) {
        acc += (double)samples[i] * (double)samples[i];
    }
    return (float)sqrt(acc / (double)n);
}

static void mixer_process_block(whispr_mixer_t *m, const float *mic, size_t frames)
{
    double dt = (double)frames / m->sample_rate;
    bool   has_sys = (m->sys_read != NULL && m->sys_block != NULL);
    /* 静音开关来自事件循环线程：每块取一次快照，本块内保持一致 */
    bool mic_muted = atomic_load_explicit(&m->mic_muted, memory_order_relaxed);
    bool sys_muted = atomic_load_explicit(&m->sys_muted, memory_order_relaxed);

    /* 1) 把系统音频源当前可用的帧搬进弹性 FIFO。
     * FIFO 容量（默认 2.5 s）大于系统音频环（默认 2 s），所以一次
     * 长时间 ASR 推理造成的积压也能完整装下，既不丢样本也不失配；
     * 积压的额外延迟由 PI 以 ±0.5% 的步长慢慢消化（听感无感知）。 */
    mixer_pull_sys(m);

    /* 2) 平滑 PI：用上一块“消费后”的水位决定这一块的读取步长 */
    {
        double err = m->ema_fill - m->target_frames;
        double e   = 0.0;
        if (fabs(err) > m->deadband_frames) {
            e = (err - copysign(m->deadband_frames, err)) / m->target_frames;
        }
        m->integral += m->ki * e * dt;
        if (m->integral > m->max_adjust) {
            m->integral = m->max_adjust;
        } else if (m->integral < -m->max_adjust) {
            m->integral = -m->max_adjust;
        }
        double ratio = 1.0 + m->kp * e + m->integral;
        if (ratio > 1.0 + m->max_adjust) {
            ratio = 1.0 + m->max_adjust;
        } else if (ratio < 1.0 - m->max_adjust) {
            ratio = 1.0 - m->max_adjust;
        }
        m->rate_ratio = ratio;
    }

    /* 3) 按步长取系统音频（连续相位插值，跨块连续） */
    if (has_sys) {
        mixer_read_sys(m, frames);
    }

    /* 4) 双轨 RMS（时间轴用原始能量，静音时记 0 以免误判说话人） */
    float mic_rms = mic_muted ? 0.0f : block_rms(mic, frames);
    float sys_rms = (has_sys && !sys_muted) ? block_rms(m->sys_block, frames) : 0.0f;

    /* 5) 混音：每路独立增益 -> 相加 -> 0.90 软膝点限幅，恒在 (-0.995, 0.995) */
    double start_sec = (double)m->total_frames / m->sample_rate;
    double end_sec   = (double)(m->total_frames + frames) / m->sample_rate;

    for (size_t i = 0; i < frames; i++) {
        double mic_sample = (mic != NULL && !mic_muted) ? (double)mic[i] : 0.0;
        double sys_sample = (has_sys && !sys_muted) ? (double)m->sys_block[i] : 0.0;
        double mixed = mixer_soft_clip(m->mic_gain * mic_sample
                                       + m->sys_gain * sys_sample);
        if (mixed > 1.0) {
            mixed = 1.0;
        } else if (mixed < -1.0) {
            mixed = -1.0;
        }
        m->scratch[i] = (float)mixed;
    }

    /* 6) 电平（sqrt 压缩，与 audio_mic 的 0..1 口径一致） */
    float mic_lv = sqrtf(mic_rms);
    float sys_lv = sqrtf(sys_rms);
    if (mic_lv > 1.0f) {
        mic_lv = 1.0f;
    }
    if (sys_lv > 1.0f) {
        sys_lv = 1.0f;
    }
    m->mic_level += (float)MIXER_LEVEL_SMOOTH * (mic_lv - m->mic_level);
    m->sys_level += (float)MIXER_LEVEL_SMOOTH * (sys_lv - m->sys_level);

    /* 7) 同步落盘（WAV 头在 close 时回填） */
    if (m->encoder_inited) {
        ma_uint64 written = 0;
        (void)ma_encoder_write_pcm_frames(&m->encoder, m->scratch, frames, &written);
    }

    /* 8) 时间轴：按累计输出样点数切片，永不 300 秒截断 */
    timeline_append(m, start_sec, end_sec, mic_rms, sys_rms);
    m->total_frames += (uint64_t)frames;

    /* 9) 更新水位 EMA（消费后的真实水位，避免“拉取瞬间”的锯齿偏置） */
    double post_fill = (double)fifo_fill(m);
    m->ema_fill += m->smooth * (post_fill - m->ema_fill);
}

/* ============================== 生命周期 ============================== */

void whispr_mixer_close(whispr_mixer_t *m)
{
    if (m == NULL || !m->encoder_inited) {
        return;
    }
    /* ma_encoder 的 dr_wav 在 uninit 时 seek 回头部写入真实长度 */
    ma_encoder_uninit(&m->encoder);
    m->encoder_inited = false;
}

void whispr_mixer_destroy(whispr_mixer_t *m)
{
    if (m == NULL) {
        return;
    }
    whispr_mixer_close(m);
    free(m->fifo);
    free(m->sys_block);
    free(m->scratch);
    free(m->slices);
    free(m);
}

whispr_mixer_t *whispr_mixer_create(const whispr_mixer_config_t *cfg,
                                    whispr_error_t *out_error)
{
    if (out_error != NULL) {
        *out_error = WHISPR_OK;
    }

    whispr_mixer_config_t defaults;
    if (cfg == NULL) {
        whispr_mixer_config_defaults(&defaults);
        cfg = &defaults;
    }

    whispr_mixer_t *m = (whispr_mixer_t *)calloc(1, sizeof(*m));
    if (m == NULL) {
        if (out_error != NULL) {
            *out_error = WHISPR_ERR_OOM;
        }
        return NULL;
    }

    m->sample_rate = (double)WHISPR_SAMPLE_RATE;
    m->mic_gain    = cfg->mic_gain > 0.0 ? cfg->mic_gain : 1.0;
    m->sys_gain    = cfg->sys_gain > 0.0 ? cfg->sys_gain : 1.0;
    m->max_adjust  = cfg->max_rate_adjust > 0.0 ? cfg->max_rate_adjust : 0.005;
    if (m->max_adjust > 0.05) {
        m->max_adjust = 0.05;   /* 再大就不是“听感无感知”了 */
    }
    m->kp = cfg->kp >= 0.0 ? cfg->kp : 0.001;
    m->ki = cfg->ki >= 0.0 ? cfg->ki : 0.0002;
    m->smooth = (cfg->smooth > 0.0 && cfg->smooth <= 1.0) ? cfg->smooth : 0.05;
    m->threshold = cfg->speaker_threshold > 0.0 ? cfg->speaker_threshold : 0.003;
    m->ratio     = cfg->speaker_ratio > 1.0 ? cfg->speaker_ratio : 1.15;

    double block_ms = cfg->block_ms > 0.0 ? cfg->block_ms : (double)WHISPR_FRAME_MS;
    size_t block = (size_t)(block_ms * m->sample_rate / 1000.0 + 0.5);
    if (block < 32) {
        block = 32;
    } else if (block > 4096) {
        block = 4096;
    }
    m->block_frames = block;

    double target_ms = cfg->target_level_ms > 0.0 ? cfg->target_level_ms : 40.0;
    m->target_frames = target_ms * m->sample_rate / 1000.0;
    if (m->target_frames < (double)block) {
        m->target_frames = (double)block;   /* 水位至少一块，否则必欠载 */
    }
    double dead_ms = cfg->deadband_ms >= 0.0 ? cfg->deadband_ms : 8.0;
    m->deadband_frames = dead_ms * m->sample_rate / 1000.0;
    if (m->deadband_frames > m->target_frames / 2.0) {
        m->deadband_frames = m->target_frames / 2.0;
    }

    m->sys_read     = cfg->sys_read;
    m->sys_read_ctx = cfg->sys_read_ctx;

    m->scratch = (float *)calloc(m->block_frames, sizeof(float));
    if (m->scratch == NULL) {
        whispr_mixer_destroy(m);
        if (out_error != NULL) {
            *out_error = WHISPR_ERR_OOM;
        }
        return NULL;
    }

    if (m->sys_read != NULL) {
        double seconds = cfg->sys_buffer_seconds > 0.0 ? cfg->sys_buffer_seconds : 2.5;
        double min_frames = m->target_frames + 4.0 * (double)m->block_frames;
        double max_frames = 10.0 * m->sample_rate;
        double want = seconds * m->sample_rate;
        if (want < min_frames) {
            want = min_frames;
        }
        if (want > max_frames) {
            want = max_frames;
        }
        m->fifo_cap = (size_t)(want + 0.5);
        m->fifo = (float *)calloc(m->fifo_cap, sizeof(float));
        m->sys_block = (float *)calloc(m->block_frames, sizeof(float));
        if (m->fifo == NULL || m->sys_block == NULL) {
            whispr_mixer_destroy(m);
            if (out_error != NULL) {
                *out_error = WHISPR_ERR_OOM;
            }
            return NULL;
        }
    }

    m->ema_fill   = m->target_frames;
    m->integral   = 0.0;
    m->rate_ratio = 1.0;
    m->mic_level  = 0.0f;
    m->sys_level  = 0.0f;

    /* ---- 可选同步 WAV ---- */
    if (cfg->save_audio_path != NULL && cfg->save_audio_path[0] != '\0') {
        if (whispr_expand_path(cfg->save_audio_path, m->audio_path,
                               sizeof(m->audio_path)) != WHISPR_OK) {
            whispr_mixer_destroy(m);
            if (out_error != NULL) {
                *out_error = WHISPR_ERR_INVALID_ARG;
            }
            return NULL;
        }
        ma_encoder_config ecfg = ma_encoder_config_init(ma_encoding_format_wav,
                                                        ma_format_f32,
                                                        WHISPR_CHANNELS,
                                                        WHISPR_SAMPLE_RATE);
        if (ma_encoder_init_file(m->audio_path, &ecfg, &m->encoder) != MA_SUCCESS) {
            m->audio_path[0] = '\0';
            whispr_mixer_destroy(m);
            if (out_error != NULL) {
                *out_error = WHISPR_ERR_AUDIO_OPEN;
            }
            return NULL;
        }
        m->encoder_inited = true;
    }

    return m;
}

/* ============================== 处理入口 ============================== */

size_t whispr_mixer_process(whispr_mixer_t *m, const float *mic, size_t n,
                            float *out, size_t out_cap)
{
    if (m == NULL || n == 0 || (mic == NULL)) {
        return 0;
    }

    size_t done = 0;
    while (done < n) {
        size_t take = n - done;
        if (take > m->block_frames) {
            take = m->block_frames;
        }

        mixer_process_block(m, mic + done, take);

        if (out != NULL) {
            size_t room = out_cap > done ? out_cap - done : 0;
            size_t copy = take < room ? take : room;
            if (copy > 0) {
                memcpy(out + done, m->scratch, copy * sizeof(float));
            }
        }
        done += take;
    }
    return n;
}

/* ============================== 静音 ============================== */

void whispr_mixer_set_mic_muted(whispr_mixer_t *m, bool muted)
{
    if (m != NULL) {
        atomic_store_explicit(&m->mic_muted, muted, memory_order_relaxed);
    }
}

void whispr_mixer_set_sys_muted(whispr_mixer_t *m, bool muted)
{
    if (m != NULL) {
        atomic_store_explicit(&m->sys_muted, muted, memory_order_relaxed);
    }
}

bool whispr_mixer_mic_muted(const whispr_mixer_t *m)
{
    return m != NULL
        && atomic_load_explicit(&((whispr_mixer_t *)m)->mic_muted,
                                memory_order_relaxed);
}

bool whispr_mixer_sys_muted(const whispr_mixer_t *m)
{
    return m != NULL
        && atomic_load_explicit(&((whispr_mixer_t *)m)->sys_muted,
                                memory_order_relaxed);
}

/* ============================== 时间轴查询 ============================== */

size_t whispr_mixer_slice_count(const whispr_mixer_t *m)
{
    return m != NULL ? m->slice_count : 0;
}

bool whispr_mixer_slice_at(const whispr_mixer_t *m, size_t index,
                           whispr_mixer_slice_t *out)
{
    if (m == NULL || out == NULL || index >= m->slice_count) {
        return false;
    }
    *out = m->slices[index];
    return true;
}

uint64_t whispr_mixer_output_frames(const whispr_mixer_t *m)
{
    return m != NULL ? m->total_frames : 0;
}

/* 二分找第一片 end_sec > start 的下标 */
static size_t timeline_lower_bound(const whispr_mixer_t *m, double start_sec)
{
    size_t lo = 0;
    size_t hi = m->slice_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (m->slices[mid].end_sec <= start_sec) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

const char *whispr_mixer_infer_speaker(const whispr_mixer_t *m,
                                       double start_sec, double end_sec,
                                       const char *prev_speaker)
{
    const char *fallback = (prev_speaker != NULL) ? prev_speaker : "";
    if (m == NULL || end_sec <= start_sec || m->slice_count == 0) {
        return fallback;
    }

    double mic_energy = 0.0;
    double sys_energy = 0.0;
    double total      = 0.0;

    for (size_t i = timeline_lower_bound(m, start_sec); i < m->slice_count; i++) {
        const whispr_mixer_slice_t *s = &m->slices[i];
        if (s->start_sec >= end_sec) {
            break;
        }
        double a = s->start_sec > start_sec ? s->start_sec : start_sec;
        double b = s->end_sec < end_sec ? s->end_sec : end_sec;
        if (b <= a) {
            continue;
        }
        double w = b - a;
        mic_energy += w * (double)s->mic_rms * (double)s->mic_rms;
        sys_energy += w * (double)s->sys_rms * (double)s->sys_rms;
        total      += w;
    }

    if (total <= 0.0) {
        return fallback;
    }

    double mic_rms = sqrt(mic_energy / total);
    double sys_rms = sqrt(sys_energy / total);

    /* 两路都没过门限（纯静音/底噪）：保留上一句的标签，别乱猜 */
    if (mic_rms < m->threshold && sys_rms < m->threshold) {
        return fallback;
    }
    if (sys_rms >= m->threshold && sys_rms >= mic_rms * m->ratio) {
        return "system";
    }
    if (mic_rms >= m->threshold && mic_rms >= sys_rms * m->ratio) {
        return "me";
    }
    /* 灰区 / 势均力敌：沿用上一句，避免边界处来回抖动 */
    return fallback;
}

bool whispr_mixer_segment_rms(const whispr_mixer_t *m,
                              double start_sec, double end_sec,
                              float *out_mic_rms, float *out_sys_rms)
{
    if (out_mic_rms != NULL) {
        *out_mic_rms = 0.0f;
    }
    if (out_sys_rms != NULL) {
        *out_sys_rms = 0.0f;
    }
    if (m == NULL || end_sec <= start_sec || m->slice_count == 0) {
        return false;
    }

    double mic_energy = 0.0;
    double sys_energy = 0.0;
    double total      = 0.0;
    for (size_t i = timeline_lower_bound(m, start_sec); i < m->slice_count; i++) {
        const whispr_mixer_slice_t *s = &m->slices[i];
        if (s->start_sec >= end_sec) {
            break;
        }
        double a = s->start_sec > start_sec ? s->start_sec : start_sec;
        double b = s->end_sec < end_sec ? s->end_sec : end_sec;
        if (b <= a) {
            continue;
        }
        double w = b - a;
        mic_energy += w * (double)s->mic_rms * (double)s->mic_rms;
        sys_energy += w * (double)s->sys_rms * (double)s->sys_rms;
        total      += w;
    }
    if (total <= 0.0) {
        return false;
    }
    if (out_mic_rms != NULL) {
        *out_mic_rms = (float)sqrt(mic_energy / total);
    }
    if (out_sys_rms != NULL) {
        *out_sys_rms = (float)sqrt(sys_energy / total);
    }
    return true;
}

/* ============================== 读数 ============================== */

float whispr_mixer_mic_level(const whispr_mixer_t *m)
{
    return m != NULL ? m->mic_level : 0.0f;
}

float whispr_mixer_sys_level(const whispr_mixer_t *m)
{
    return m != NULL ? m->sys_level : 0.0f;
}

double whispr_mixer_sys_level_ms(const whispr_mixer_t *m)
{
    if (m == NULL || m->fifo == NULL) {
        return 0.0;
    }
    return (double)fifo_fill(m) * 1000.0 / m->sample_rate;
}

double whispr_mixer_rate_ratio(const whispr_mixer_t *m)
{
    return m != NULL ? m->rate_ratio : 1.0;
}

uint64_t whispr_mixer_sys_underruns(const whispr_mixer_t *m)
{
    return m != NULL ? m->underrun_events : 0;
}

uint64_t whispr_mixer_sys_overflows(const whispr_mixer_t *m)
{
    return m != NULL ? m->overflow_events : 0;
}

const char *whispr_mixer_audio_path(const whispr_mixer_t *m)
{
    return m != NULL ? m->audio_path : "";
}
