/*
 * audio_mic.c -- miniaudio 麦克风采集 + 状态化重采样 + RMS 电平 + WAV 落盘
 *
 * ============================ 音频层红线 ============================
 * 1) 硬件回调线程（mic_on_data）里绝对只允许 whispr_ringbuf_write()：
 *    没有 malloc、没有互斥锁、没有 printf、没有事件推送、没有重计算。
 *    连设备名都不在这里碰 —— 全部放到消费线程做。
 *
 * 2) 重采样绝不逐块线性插值。这里让 ma_device 直接把回调格式要求成
 *    16000 Hz / mono / f32：miniaudio 自己的 ma_data_converter ->
 *    ma_resampler 在设备线程里做转换，滤波器状态（含 8 阶抗混叠低通）
 *    跨回调连续维护，块边界不会产生断层，也不会把 8~24 kHz 的能量
 *    折叠进语音频带（那是 ASR 幻觉的主要来源之一）。
 *
 * 3) 开流前显式检查 TCC 权限，DENIED / RESTRICTED 一律拒绝开录。
 * ===================================================================
 *
 * 消费线程职责（非 RT 上下文，可以随便分配/写文件/跑 ASR）：
 *   - 从 SPSC 环形缓冲读 16 kHz f32
 *   - 可选：用 ma_encoder 同步写 16 kHz mono float32 WAV（save_audio_path）
 *   - 每 100 ms 算一次 RMS 电平，平方根压缩到 0..1 后回调出去
 *   - 把 PCM 块交给 streaming 调度器（ASR 推理也在这条线程上）
 */
#include "audio_mic.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_capture.h"
#include "farfield_dsp.h"
#include "miniaudio.h"
#include "ringbuf.h"

/* 环形缓冲容量：2^19 样点 = 32.7 s @16 kHz。
 * 一帧 ASR 推理通常几十到几百毫秒，这个容量足以吸收任何推理抖动，
 * 正常运行时 overflow 计数必须恒为 0。 */
#define MIC_RING_CAPACITY (1u << 19)

/* 消费线程每次最多读的帧数（100 ms） */
#define MIC_READ_FRAMES   ((WHISPR_SAMPLE_RATE * WHISPR_FRAME_MS) / 1000 * 5)

/* 没数据多久之后把电平打回 0（设备被拔出/静音时 UI 不要停在旧值） */
#define MIC_LEVEL_IDLE_MS 250

/* 原始 PCM 全零判定阈值：Apple Silicon 合盖时硬件推的是精确 0.00000f，
 * 留 1e-7 的容差只为挡住极少数驱动的非规格化残余。 */
#define MIC_ZERO_EPSILON 1e-7f

/* 连续真实非零音频达到该样点数（200 ms @16 kHz）才把全零计数清零。
 * 迟滞的目的：单样本毛刺不能把一条已经成立的断流告警清掉。 */
#define MIC_VALID_RESET_FRAMES ((WHISPR_SAMPLE_RATE * 200) / 1000)

/* 溢出只在消费线程里检查并打印（RT 回调线程里绝不做这种判断） */
#define MIC_WARN(...)                                                           \
    do {                                                                        \
        fprintf(stderr, "whisper-core: " __VA_ARGS__);                          \
        fputc('\n', stderr);                                                    \
    } while (0)

struct whispr_mic {
    /* ---- miniaudio 设备 ---- */
    ma_device device;
    bool      device_inited;

    /* ---- 无锁环形缓冲（硬件回调 -> 消费线程） ---- */
    whispr_ringbuf_t *ring;

    /* ---- 消费线程 ---- */
    pthread_t     thread;
    bool          thread_started;
    _Atomic bool  stop;
    _Atomic bool  paused;

    /* on_block 互斥：消费线程持锁调用 on_block（ASR 推理就在里面），
     * 事件线程要 flush 下游状态时先锁一次再放开，即可保证“此刻没有任何
     * on_block 正在执行”，从而不会与 whispr_stream_feed 并发访问
     * streaming 的句缓冲 / sherpa recognizer。
     * 锁顺序固定为 cb_lock -> streaming 内部锁，绝不反向持有。 */
    pthread_mutex_t cb_lock;
    bool            cb_lock_inited;

    float  *scratch;
    size_t  scratch_cap;

    /* ---- WAV ---- */
    ma_encoder encoder;
    bool       encoder_inited;
    char       save_path[WHISPR_PATH_MAX];

    /* ---- 回调 ---- */
    whispr_mic_block_fn on_block;
    whispr_mic_level_fn on_level;
    void               *cb_ctx;

    /* ---- 电平统计 ---- */
    int     level_hz;
    size_t  level_frames_target;
    double  rms_acc;
    size_t  rms_frames;
    int64_t last_data_ms;
    bool    level_zeroed;

    /* ---- 信息 ---- */
    uint64_t last_overflow; /* 上一次上报的溢出计数（用于只报增量） */

    /* ---- V4：远场 DSP 与物理流健康（全部原子热开关） ---- */
    whispr_farfield_dsp_t dsp;              /* Stage-A 100 Hz 高通状态 */
    _Atomic bool          farfield_enabled; /* Stage-A/-B 远场增强（默认 false） */
    _Atomic bool          hpf_enabled;      /* 100 Hz 高通（默认 true） */
    _Atomic bool          muted;            /* 热静音：抑制全零看门狗 */
    _Atomic uint64_t      zero_run_frames;  /* 连续原始全零样点数 */
    _Atomic uint64_t      valid_run_frames; /* 连续真实非零样点数 */
    _Atomic bool          ever_received_audio; /* 当前会话是否收到过任何 PCM */

    /* ---- 可选 VoiceProcessingIO 后端（cfg->voice_processing） ---- */
    whispr_vp_mic_t   *vp;
    bool               use_voice_processing;
    _Atomic int        transport;           /* whispr_transport_t 原子的快照 */

    uint32_t sample_rate;   /* 回调采样率（恒为 16000） */
    uint32_t native_rate;   /* 硬件原生采样率 */
    char     uid[WHISPR_UID_MAX];
    char     device_name[WHISPR_NAME_MAX];
};

static int64_t mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ============================ 硬件回调（RT） ============================ */

/*
 * RT 安全：只有一次环形缓冲写入。任何在这里加锁/分配/打印的改动都是
 * 对音频延迟的破坏，请勿添加。frame_count 是已经转换好的 16 kHz 帧数。
 */
static void mic_on_data(ma_device *device, void *output, const void *input,
                        ma_uint32 frame_count)
{
    (void)output;
    whispr_mic_t *mic = (whispr_mic_t *)device->pUserData;
    if (mic == NULL || input == NULL || frame_count == 0 || mic->ring == NULL) {
        return;
    }
    (void)whispr_ringbuf_write(mic->ring, (const float *)input, (size_t)frame_count);
}

/* ============================ 消费线程 ============================ */

static void mic_emit_level(whispr_mic_t *mic, float level)
{
    if (mic->on_level == NULL) {
        return;
    }
    if (level < 0.0f) {
        level = 0.0f;
    } else if (level > 1.0f) {
        level = 1.0f;
    }
    mic->on_level(mic->cb_ctx, level);
}

/*
 * 两个采集后端统一读取接口：
 *   - 默认 miniaudio AUHAL：直接从无锁 SPSC 环形缓冲取 16 kHz f32；
 *   - 可选 VoiceProcessingIO：whispr_vp_mic_read_16k 内部已完成下混与重采样。
 * *avail 只在默认后端有意义（VP 后端的环形缓冲不对外暴露），返回 0 即
 * 表示“无从判断积压”，下游不会因此 defer partial。
 */
static size_t mic_backend_read(whispr_mic_t *mic, float *dst, size_t cap,
                               size_t *avail)
{
    if (avail != NULL) {
        *avail = 0;
    }
    if (mic->vp != NULL) {
        return whispr_vp_mic_read_16k(mic->vp, dst, cap);
    }
    if (mic->ring == NULL) {
        return 0;
    }
    if (avail != NULL) {
        *avail = whispr_ringbuf_available(mic->ring);
    }
    return whispr_ringbuf_read(mic->ring, dst, cap);
}

/*
 * 原始 PCM 全零看门狗（必须在 100 Hz 高通**之前**统计）。
 *
 * 为什么不能放在高通之后：IIR 滤波器对精确全零输入的响应是 0，本身不会
 * 直接掩盖全零；但它会把“极低底噪”抬成非零尾音，而合盖断流恰恰先以
 * 极低/精确零出现。把判据落在硬件交付的原始样点上最不容易误判。
 *
 * 语义（与 blueprint 2.3 逐条对应）：
 *   - pause / mute        -> 两个计数都清零，用户静音永不报硬件故障；
 *   - 本块 max|x| <= 1e-7 -> zero += n, valid = 0；
 *   - 存在真实非零信号    -> valid += n，且仅当 valid >= 3200（200 ms）时
 *                            zero = 0（迟滞，防毛刺误恢复）。
 */
static void mic_update_stream_health(whispr_mic_t *mic, size_t n)
{
    if (mic == NULL || n == 0) {
        return;
    }
    bool paused = atomic_load_explicit(&mic->paused, memory_order_acquire);
    bool muted  = atomic_load_explicit(&mic->muted, memory_order_acquire);
    if (paused || muted) {
        atomic_store_explicit(&mic->zero_run_frames, 0, memory_order_release);
        atomic_store_explicit(&mic->valid_run_frames, 0, memory_order_release);
        return;
    }

    atomic_store_explicit(&mic->ever_received_audio, true, memory_order_release);

    float max_abs = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float a = fabsf(mic->scratch[i]);
        if (a > max_abs) {
            max_abs = a;
        }
    }

    if (max_abs <= MIC_ZERO_EPSILON) {
        atomic_fetch_add_explicit(&mic->zero_run_frames, (uint64_t)n,
                                  memory_order_acq_rel);
        atomic_store_explicit(&mic->valid_run_frames, 0, memory_order_release);
        return;
    }

    uint64_t valid = atomic_fetch_add_explicit(&mic->valid_run_frames, (uint64_t)n,
                                               memory_order_acq_rel) + (uint64_t)n;
    if (valid >= (uint64_t)MIC_VALID_RESET_FRAMES) {
        atomic_store_explicit(&mic->zero_run_frames, 0, memory_order_release);
    }
}

static void *mic_thread_main(void *arg)
{
    whispr_mic_t *mic = (whispr_mic_t *)arg;
    struct timespec nap = { 0, 12 * 1000 * 1000 };  /* 12 ms：降低空闲轮询唤醒频率 */

    while (!atomic_load_explicit(&mic->stop, memory_order_acquire)) {
        size_t avail = 0;
        size_t got = mic_backend_read(mic, mic->scratch, mic->scratch_cap, &avail);
        int64_t now = mono_ms();

        if (got == 0) {
            /* 设备停止出数据：把电平归零一次，然后轻睡等下一批 */
            if (!mic->level_zeroed && (now - mic->last_data_ms) >= MIC_LEVEL_IDLE_MS) {
                mic->level_zeroed = true;
                mic->rms_acc      = 0.0;
                mic->rms_frames   = 0;
                mic_emit_level(mic, 0.0f);
            }
            nanosleep(&nap, NULL);
            continue;
        }

        mic->level_zeroed = false;
        mic->last_data_ms = now;

        /* SPSC 写满导致丢帧时上报（正常应永远为 0；非 0 说明消费线程被
         * ASR 或磁盘 I/O 拖住了，需要调大缓冲或减少推理频率） */
        uint64_t overflow = mic->ring != NULL ? whispr_ringbuf_overflow(mic->ring)
                                              : whispr_vp_mic_overflow_samples(mic->vp);
        if (overflow != mic->last_overflow) {
            MIC_WARN("环形缓冲溢出：累计丢弃 %llu 帧（本次新增 %llu）",
                     (unsigned long long)overflow,
                     (unsigned long long)(overflow - mic->last_overflow));
            mic->last_overflow = overflow;
        }

        /* 1) 原始 PCM 全零看门狗（**必须在高通之前**，见函数注释） */
        mic_update_stream_health(mic, got);

        /* 2) Stage-A：100 Hz 二阶 Butterworth 高通（切空调/敲桌低频）。
         *    听写模式也开；只有显式 whispr_mic_set_hpf(false) 才旁路。 */
        if (atomic_load_explicit(&mic->hpf_enabled, memory_order_acquire)) {
            whispr_farfield_hpf_process(&mic->dsp, mic->scratch, got);
        }

        /* 3) 可选：同步落盘 16 kHz mono WAV（ma_encoder 会自己回填 header） */
        if (mic->encoder_inited) {
            ma_uint64 written = 0;
            (void)ma_encoder_write_pcm_frames(&mic->encoder, mic->scratch, got, &written);
        }

        /* 4) RMS 电平：先平方和，再开方（RMS），再开方压缩到 0..1 */
        double acc = mic->rms_acc;
        for (size_t i = 0; i < got; i++) {
            double v = (double)mic->scratch[i];
            acc += v * v;
        }
        mic->rms_acc = acc;
        mic->rms_frames += got;

        if (mic->level_frames_target > 0
            && mic->rms_frames >= mic->level_frames_target) {
            double rms = sqrt(mic->rms_acc / (double)mic->rms_frames);
            /* 平方根压缩：把 -60 dB 级的轻声也映射到可见区间 */
            mic_emit_level(mic, (float)sqrt(rms));
            mic->rms_acc    = 0.0;
            mic->rms_frames = 0;
        }

        /* 5) 交付给滑窗调度器（暂停时丢弃，但电平照推）。
         * 先持锁再复查 paused：pause 侧在拿到锁之前已经把 paused 置 true，
         * 所以这里一旦持锁看到 paused 就绝不会再进 on_block，而 pause 侧
         * 拿到锁即证明本次 on_block（若有）已经收尾。 */
        if (mic->on_block != NULL) {
            /* 消费线程（绝非 RT 回调线程）查询环形缓冲剩余可读帧数：
             * 积压 > 400 ms 时通知下游跳过陈旧 partial，优先追平实时时钟；
             * 积压降到阈值以下后自动恢复 partial。 */
            bool defer_partial =
                avail > (size_t)WHISPR_MIC_DEFER_PARTIAL_FRAMES;
            pthread_mutex_lock(&mic->cb_lock);
            if (!atomic_load_explicit(&mic->paused, memory_order_acquire)) {
                mic->on_block(mic->cb_ctx, mic->scratch, got, defer_partial);
            }
            pthread_mutex_unlock(&mic->cb_lock);
        }
    }
    return NULL;
}

/* ============================ 生命周期 ============================ */

whispr_mic_t *whispr_mic_create(const whispr_config_t *cfg)
{
    whispr_mic_t *mic = (whispr_mic_t *)calloc(1, sizeof(*mic));
    if (mic == NULL) {
        return NULL;
    }
    atomic_init(&mic->stop, false);
    atomic_init(&mic->paused, false);
    atomic_init(&mic->farfield_enabled, false);
    atomic_init(&mic->hpf_enabled, true);
    atomic_init(&mic->muted, false);
    atomic_init(&mic->zero_run_frames, 0);
    atomic_init(&mic->valid_run_frames, 0);
    atomic_init(&mic->ever_received_audio, false);
    atomic_init(&mic->transport, WHISPR_TRANSPORT_UNKNOWN);
    whispr_farfield_dsp_init(&mic->dsp, WHISPR_SAMPLE_RATE);
    if (pthread_mutex_init(&mic->cb_lock, NULL) != 0) {
        free(mic);
        return NULL;
    }
    mic->cb_lock_inited = true;
    mic->sample_rate = WHISPR_SAMPLE_RATE;
    mic->level_hz    = (cfg != NULL && cfg->level_hz > 0) ? cfg->level_hz : 10;
    if (mic->level_hz > 100) {
        mic->level_hz = 100;
    }
    mic->level_frames_target = (size_t)(WHISPR_SAMPLE_RATE / mic->level_hz);
    mic->last_data_ms = mono_ms();
    mic->level_zeroed = true;

    if (cfg != NULL) {
        snprintf(mic->uid, sizeof(mic->uid), "%s", cfg->mic_uid);
        snprintf(mic->save_path, sizeof(mic->save_path), "%s", cfg->save_audio_path);
        mic->use_voice_processing = cfg->voice_processing;
    }
    return mic;
}

static void mic_release_pipeline(whispr_mic_t *mic)
{
    if (mic->encoder_inited) {
        ma_encoder_uninit(&mic->encoder);
        mic->encoder_inited = false;
    }
    if (mic->vp != NULL) {
        whispr_vp_mic_stop(mic->vp);
        whispr_vp_mic_destroy(mic->vp);
        mic->vp = NULL;
    }
    if (mic->device_inited) {
        ma_device_uninit(&mic->device);
        mic->device_inited = false;
    }
    free(mic->scratch);
    mic->scratch     = NULL;
    mic->scratch_cap = 0;
    whispr_ringbuf_destroy(mic->ring);
    mic->ring = NULL;
}

void whispr_mic_stop(whispr_mic_t *mic)
{
    if (mic == NULL) {
        return;
    }

    if (mic->thread_started) {
        atomic_store_explicit(&mic->stop, true, memory_order_release);
        pthread_join(mic->thread, NULL);
        mic->thread_started = false;
    }
    if (mic->device_inited) {
        ma_device_stop(&mic->device);
    }
    mic_release_pipeline(mic);
}

void whispr_mic_destroy(whispr_mic_t *mic)
{
    if (mic == NULL) {
        return;
    }
    whispr_mic_stop(mic);
    if (mic->cb_lock_inited) {
        pthread_mutex_destroy(&mic->cb_lock);
        mic->cb_lock_inited = false;
    }
    free(mic);
}

whispr_error_t whispr_mic_start(whispr_mic_t *mic,
                                whispr_mic_block_fn on_block,
                                whispr_mic_level_fn on_level,
                                void *ctx)
{
    if (mic == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (mic->device_inited || mic->thread_started) {
        return WHISPR_ERR_BUSY;
    }

    /* ---- 红线 3：开流前先看 TCC。被拒绝就绝不开流 ---- */
    whispr_perm_status_t perm = whispr_mac_mic_permission();
    if (perm == WHISPR_PERM_DENIED || perm == WHISPR_PERM_RESTRICTED) {
        return WHISPR_ERR_PERM_MIC;
    }

    mic->on_block = on_block;
    mic->on_level = on_level;
    mic->cb_ctx   = ctx;

    /* 默认后端（miniaudio AUHAL）需要无锁环形缓冲；VoiceProcessingIO 后端
     * 在下面尝试成功后不再创建它（VP 内部自带 ringbuf）。 */
    if (!mic->use_voice_processing) {
        mic->ring = whispr_ringbuf_create(MIC_RING_CAPACITY);
        if (mic->ring == NULL) {
            return WHISPR_ERR_OOM;
        }
    }
    mic->scratch_cap = MIC_READ_FRAMES;
    mic->scratch     = (float *)malloc(mic->scratch_cap * sizeof(float));
    if (mic->scratch == NULL) {
        mic_release_pipeline(mic);
        return WHISPR_ERR_OOM;
    }
    atomic_store_explicit(&mic->stop, false, memory_order_release);
    atomic_store_explicit(&mic->paused, false, memory_order_release);
    atomic_store_explicit(&mic->zero_run_frames, 0, memory_order_release);
    atomic_store_explicit(&mic->valid_run_frames, 0, memory_order_release);
    atomic_store_explicit(&mic->ever_received_audio, false, memory_order_release);
    atomic_store_explicit(&mic->transport, WHISPR_TRANSPORT_UNKNOWN, memory_order_release);
    whispr_farfield_dsp_reset(&mic->dsp);
    mic->rms_acc      = 0.0;
    mic->rms_frames   = 0;
    mic->last_data_ms = mono_ms();
    mic->level_zeroed = true;
    mic->last_overflow = 0;
    mic->native_rate  = 0;

    /* ---- 可选：同步写 WAV（16 kHz mono float32，兼容 ffmpeg/say 输出） ---- */
    if (mic->save_path[0] != '\0') {
        char path[WHISPR_PATH_MAX];
        if (whispr_expand_path(mic->save_path, path, sizeof(path)) != WHISPR_OK) {
            mic_release_pipeline(mic);
            return WHISPR_ERR_INVALID_ARG;
        }
        ma_encoder_config ecfg = ma_encoder_config_init(ma_encoding_format_wav,
                                                        ma_format_f32,
                                                        WHISPR_CHANNELS,
                                                        WHISPR_SAMPLE_RATE);
        if (ma_encoder_init_file(path, &ecfg, &mic->encoder) != MA_SUCCESS) {
            mic_release_pipeline(mic);
            return WHISPR_ERR_AUDIO_OPEN;
        }
        mic->encoder_inited = true;
    }

    /* ---- 可选后端：AVAudioEngine + VoiceProcessingIO（外放免提回声消除）----
     * 失败绝不打断录音：打印一次原因后安全回退到 miniaudio AUHAL。 */
    if (mic->use_voice_processing) {
        mic->vp = whispr_vp_mic_create();
        whispr_error_t vrc = mic->vp != NULL ? whispr_vp_mic_start(mic->vp)
                                             : WHISPR_ERR_OOM;
        if (vrc == WHISPR_OK) {
            mic->native_rate = whispr_vp_mic_native_rate(mic->vp);
            mic->sample_rate = WHISPR_SAMPLE_RATE;
            snprintf(mic->device_name, sizeof(mic->device_name),
                     "VoiceProcessingIO (AVAudioEngine)");
            atomic_store_explicit(&mic->transport,
                                  (int)whispr_mac_input_device_transport(
                                      mic->uid[0] != '\0' ? mic->uid : NULL),
                                  memory_order_release);
        } else {
            MIC_WARN("VoiceProcessingIO 后端不可用（%s），已回退 miniaudio AUHAL",
                     mic->vp != NULL ? whispr_vp_mic_detail(mic->vp)
                                     : "创建失败");
            if (mic->vp != NULL) {
                whispr_vp_mic_destroy(mic->vp);
                mic->vp = NULL;
            }
            mic->ring = whispr_ringbuf_create(MIC_RING_CAPACITY);
            if (mic->ring == NULL) {
                mic_release_pipeline(mic);
                return WHISPR_ERR_OOM;
            }
        }
    }

    if (mic->vp == NULL) {
        /* ---- 默认后端：打开硬件（miniaudio AUHAL） ---- */
        ma_device_config dc = ma_device_config_init(ma_device_type_capture);
        ma_device_id dev_id;
        memset(&dev_id, 0, sizeof(dev_id));
        if (mic->uid[0] != '\0') {
            snprintf(dev_id.coreaudio, sizeof(dev_id.coreaudio), "%s", mic->uid);
            dc.capture.pDeviceID = &dev_id;
        }
        dc.capture.format   = ma_format_f32;
        dc.capture.channels = WHISPR_CHANNELS;
        dc.sampleRate       = WHISPR_SAMPLE_RATE;
        dc.periodSizeInMilliseconds = WHISPR_FRAME_MS;
        dc.performanceProfile       = ma_performance_profile_low_latency;
        dc.dataCallback             = mic_on_data;
        dc.pUserData                = mic;

        /*
         * 显式要求线性相位以外的抗混叠能力：miniaudio 的 ma_linear_resampler
         * 在下采样时会先过 lpfOrder 阶低通，默认 4 阶，这里拉到上限 8 阶，
         * 48k -> 16k 的阻带更陡，8 kHz 以上的能量不会折回语音带。
         */
        dc.resampling.algorithm      = ma_resample_algorithm_linear;
        dc.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

        ma_result mr = ma_device_init(NULL, &dc, &mic->device);
        if (mr != MA_SUCCESS) {
            mic_release_pipeline(mic);
            if (mr == MA_NO_DEVICE || mr == MA_INVALID_ARGS) {
                return WHISPR_ERR_AUDIO_DEVICE;   /* uid 不存在 / 设备已拔出 */
            }
            return WHISPR_ERR_AUDIO_OPEN;
        }
        mic->device_inited = true;

        mic->native_rate = mic->device.capture.internalSampleRate;
        mic->sample_rate = (uint32_t)mic->device.sampleRate;
        mic->device_name[0] = '\0';
        (void)ma_device_get_name(&mic->device, ma_device_type_capture,
                                 mic->device_name, sizeof(mic->device_name), NULL);

        /* 内置麦 / 外接 USB / 蓝牙 的传输类型：hw_monitor 用它区分“合盖时
         * 只有内置麦会被硬件切断”，外接麦合盖有真实音频时严禁误报。 */
        atomic_store_explicit(&mic->transport,
                              (int)whispr_mac_input_device_transport(
                                  mic->uid[0] != '\0' ? mic->uid : NULL),
                              memory_order_release);
    }

    if (pthread_create(&mic->thread, NULL, mic_thread_main, mic) != 0) {
        mic_release_pipeline(mic);
        return WHISPR_ERR_INTERNAL;
    }
    mic->thread_started = true;

    if (mic->vp != NULL) {
        return WHISPR_OK;
    }

    ma_result mr = ma_device_start(&mic->device);
    if (mr != MA_SUCCESS) {
        whispr_mic_stop(mic);
        return WHISPR_ERR_AUDIO_OPEN;
    }
    return WHISPR_OK;
}

void whispr_mic_set_paused(whispr_mic_t *mic, bool paused)
{
    if (mic == NULL) {
        return;
    }
    atomic_store_explicit(&mic->paused, paused, memory_order_release);
}

void whispr_mic_pause_and_sync(whispr_mic_t *mic)
{
    if (mic == NULL) {
        return;
    }

    /* 1) 先关闸：消费线程此后不会再进入 on_block */
    atomic_store_explicit(&mic->paused, true, memory_order_release);

    if (!mic->thread_started || !mic->cb_lock_inited) {
        return;
    }

    /* 2) 再等闸门内那一次 on_block 走完。
     *    acquire 到锁即说明消费线程不在 on_block 里（它持锁调用 on_block），
     *    而且它再持锁时会看到 paused=true 而直接跳过 —— 所以返回之后，
     *    调用者对 streaming 做 flush 时绝对没有并发的 feed/ASR 推理。 */
    pthread_mutex_lock(&mic->cb_lock);
    pthread_mutex_unlock(&mic->cb_lock);
}

uint64_t whispr_mic_overflow_samples(const whispr_mic_t *mic)
{
    if (mic == NULL) {
        return 0;
    }
    if (mic->ring == NULL) {
        return mic->vp != NULL ? whispr_vp_mic_overflow_samples(mic->vp) : 0;
    }
    return whispr_ringbuf_overflow(mic->ring);
}

const char *whispr_mic_device_name(const whispr_mic_t *mic)
{
    return mic != NULL ? mic->device_name : "";
}

uint32_t whispr_mic_native_sample_rate(const whispr_mic_t *mic)
{
    return mic != NULL ? mic->native_rate : 0;
}

/* ================== V4：远场增强 / 静音 / 物理流健康 ================== */

void whispr_mic_set_farfield(whispr_mic_t *mic, bool enabled)
{
    if (mic == NULL) {
        return;
    }
    /* 纯原子存储：0 ms 生效，不重启设备、不断 WAV、不重置时间轴。
     * 真正消费这个开关的是上游 streaming（VAD 侧链预增益 + 句末均衡）；
     * mic 自己只保留一份镜像。
     *
     * 注意：这里绝不重置 Stage-A 100 Hz 高通状态（whispr_farfield_dsp_reset）。
     * 那个状态由消费线程 mic_thread_main() 独占读写，从 IPC 线程重置会与
     * whispr_farfield_hpf_process() 构成数据竞争（C11 UB）；而且高通本就该
     * 跨模式连续，重置只会制造一次瞬态爆音。 */
    atomic_store_explicit(&mic->farfield_enabled, enabled, memory_order_release);
}

void whispr_mic_set_muted(whispr_mic_t *mic, bool muted)
{
    if (mic == NULL) {
        return;
    }
    atomic_store_explicit(&mic->muted, muted, memory_order_release);
    /* 立即清零看门狗计数：避免静音前累积的旧计数在恢复时被误当成断流。 */
    if (muted) {
        atomic_store_explicit(&mic->zero_run_frames, 0, memory_order_release);
        atomic_store_explicit(&mic->valid_run_frames, 0, memory_order_release);
    }
}

void whispr_mic_set_hpf(whispr_mic_t *mic, bool enabled)
{
    if (mic == NULL) {
        return;
    }
    atomic_store_explicit(&mic->hpf_enabled, enabled, memory_order_release);
}

uint64_t whispr_mic_zero_run_ms(const whispr_mic_t *mic)
{
    if (mic == NULL) {
        return 0;
    }
    uint64_t frames = atomic_load_explicit(&mic->zero_run_frames,
                                           memory_order_acquire);
    return (frames * 1000ull) / (uint64_t)WHISPR_SAMPLE_RATE;
}

uint64_t whispr_mic_valid_run_ms(const whispr_mic_t *mic)
{
    if (mic == NULL) {
        return 0;
    }
    uint64_t frames = atomic_load_explicit(&mic->valid_run_frames,
                                           memory_order_acquire);
    return (frames * 1000ull) / (uint64_t)WHISPR_SAMPLE_RATE;
}

whispr_transport_t whispr_mic_transport(const whispr_mic_t *mic)
{
    if (mic == NULL) {
        return WHISPR_TRANSPORT_UNKNOWN;
    }
    return (whispr_transport_t)atomic_load_explicit(&mic->transport,
                                                    memory_order_acquire);
}
