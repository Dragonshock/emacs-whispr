/*
 * main.c -- whisper-core 守护进程入口
 *
 * 职责边界：
 *   - 解析 CLI（--stdio / --socket / --idle-timeout / --version）
 *   - 处理 SIGINT / SIGTERM，优雅退出并让 ipc_server 删掉自己的 socket 文件
 *   - 把 NDJSON 命令翻译成业务动作
 *
 * M1 新增的命令（都在本文件里接线）：
 *   start            开麦克风流：TCC 检查 -> 加载模型 -> VAD -> streaming -> mic
 *   pause / resume   暂停时先把当前句收尾成 final，恢复后继续
 *   stop             收尾当前句、停设备、释放 VAD/streaming
 *   toggle           没跑就 start，在跑就 stop
 *   transcribe_file  离线解码本地 WAV/MP3/FLAC -> 同一套 VAD + SenseVoice
 *
 * M2-B 新增（双流混音，详见 mixer.h）：
 *   start 的 system_audio / system_audio_pid   开系统音频内录并与麦克风弹性混音
 *   mute 命令                                录音中热静音麦克风或系统音频
 *   final 事件的 speaker                     由双轨 RMS 时间轴推断 me / system
 *   level 事件同时带 mic / sys                mode-line 双电平条
 *   save_audio_path                          落盘的是“混音后”的 16 kHz WAV
 *
 * 线程边界：
 *   - 事件循环线程（本文件所有 handler）只做命令解析与状态机切换
 *   - 音频消费线程（audio_mic 内部）跑 ASR 并通过 whispr_ipc_post_json()
 *     线程安全地把 partial/final/level 投递给事件循环
 *
 * stdout 一行只允许出现 NDJSON 事件（--version/--help 除外），
 * 排障信息全部走 stderr。
 */
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "apple_speech_bridge.h"
#include "asr_engine.h"
#include "call_app_match.h"
#include "audio_capture.h"
#include "audio_mic.h"
#include "denoiser.h"
#include "diarizer.h"
#include "farfield_dsp.h"
#include "ipc_server.h"
#include "miniaudio.h"
#include "mixer.h"
#include "online_asr.h"
#include "streaming.h"
#include "vad_silero.h"
#include "whispr_types.h"
#include "yyjson.h"

/* 信号处理器只置位标志 + 写服务器 stop 标志（都是异步信号安全的操作） */
static whispr_ipc_server_t *volatile g_server = NULL;
static volatile sig_atomic_t g_signal_number = 0;

/*
 * 设备热插拔事件的目标服务器。监听回调跑在 CoreAudio 的 dispatch 队列线程上，
 * 不能直接碰 g_server（它同时被信号处理器访问）。退出时先把它清零再注销监听，
 * 这样哪怕有一个 block 正在执行，也只会看到一个空目标然后直接返回。
 */
static _Atomic(whispr_ipc_server_t *) g_device_target;

static void on_devices_changed(void *ctx)
{
    (void)ctx;
    whispr_ipc_server_t *srv = atomic_load_explicit(&g_device_target, memory_order_acquire);
    if (srv == NULL) {
        return;
    }
    /* 线程安全投递（互斥队列 + self-pipe 唤醒事件循环）：
     * 不重启音频流、不阻塞 HAL 回调，只推一条事件。 */
    static const char kEvent[] = "{\"ev\":\"devices_changed\"}";
    (void)whispr_ipc_post_json(srv, kEvent, sizeof(kEvent) - 1);
}

/*
 * 成对撤销热插拔监听：先置空目标（在飞回调只会读到 NULL 立刻返回），
 * 再注销监听。whispr_mac_remove_device_listener() 内部会 dispatch_sync
 * 排空监听队列，返回后保证没有回调还在用 g_device_target / server，
 * 因此调用方可以安全地紧接着释放 server。
 *
 * 所有退出路径（启动失败 / 正常运行结束）都必须走这里，不能只在正常
 * 退出时清理：注册监听早于 listen/attach，若失败路径直接 free(server)，
 * 监听仍指向已释放的 server，任意热插拔都会 UAF。
 */
static void release_device_listener(uint64_t token)
{
    atomic_store_explicit(&g_device_target, NULL, memory_order_release);
    whispr_mac_remove_device_listener(token);   /* 令牌为 0 时静默返回 */
}

static void on_fatal_signal(int signo)
{
    g_signal_number = signo;
    if (g_server != NULL) {
        whispr_ipc_server_stop(g_server);
    }
}

/* ============================== 会话 ============================== */

/*
 * 整个进程只有一份会话。模型（237 MB INT8）加载一次就一直缓存到退出，
 * 避免每次 start 都阻塞几秒；VAD 与 streaming 有内部状态，则每次 start
 * 都新建、stop 时销毁 —— 这样第二次开录不会带着上一次的语音/静音计数。
 */
typedef struct {
    whispr_ipc_server_t *srv;
    whispr_run_mode_t    run_mode;
    whispr_config_t      cfg;

    /*
     * 引擎缓存：按 kind 懒加载并缓存引擎实例（V5 起 5 槽位）。
     * 模型加载很贵（SenseVoice 237 MB / Whisper 几百 MB / FireRedASR-2 ~1.2 GB /
     * apple 0 MB / Qwen3-ASR-0.6B-INT8 ~957 MB），所以进程内只加载一次；
     * 切 engine 只改 s->asr 指向。
     *   idx 0 = sensevoice, idx 1 = whisper, idx 2 = firered, idx 3 = apple,
     *   idx 4 = qwen3。
     * 仍然坚持**单槽位驻留**：切到 "apple" 时会先销毁 firered（连同
     * online_preview），瞬间归还 ~1.5 GB ONNX 内存。
     *   asr_failed 只记录上一次加载失败（诊断/日志用）：失败不缓存成“永久失败”，
     *   下一条命令仍会重试（用户可能刚跑完 fetch-models.sh）。
     */
    whispr_asr_engine_t *asr_cache[WHISPR_ENGINE_COUNT];
    bool                 asr_failed[WHISPR_ENGINE_COUNT];
    whispr_asr_engine_t *asr;       /* 当前引擎 = asr_cache[idx]，可能为 NULL */
    /*
     * V2-3 真流式预览器（480 ms Zipformer）：engine == "firered" 时懒加载，
     * 与 FireRedASR-2 高精度定稿组成「流式预览 + 整句定稿」流水线。
     * 流式模型缺失时保持 NULL，优雅降级为只用 FireRedASR-2 定稿。
     */
    whispr_online_asr_t *online_preview;
    whispr_vad_t        *vad_cache;      /* 进程级复用 VAD，仅 unload/退出时销毁 */
    /*
     * V5-2a：vad_cache 创建时的参数快照。Silero 的 threshold / 静音时长 /
     * 最长语音在实例内部固定，所以从听写（500 ms）切到会议（750 ms）
     * 或反向切换时必须销毁重建，否则会残留上一场的切句参数。
     */
    float                vad_cache_threshold;
    int                  vad_cache_min_silence_ms;
    int                  vad_cache_min_speech_ms;
    int                  vad_cache_max_speech_ms;
    char                 vad_cache_model[WHISPR_PATH_MAX];
    whispr_denoiser_t   *denoiser_cache; /* 进程级复用 GTCRN，仅 unload/退出时销毁 */
    whispr_stream_t     *stream;    /* 每会话 */
    whispr_mic_t        *mic;       /* 每会话 */
    whispr_sys_audio_t  *sys;       /* 每会话：系统音频内录（可空） */
    whispr_mixer_t      *mixer;     /* 每会话：双流混音（sys 打开时才建） */
    /* V2-4 CAM++ 声纹识别器：会话中懒加载、进程内缓存，模型缺失时保持 NULL
     * 并优雅降级回 mixer 说话人推断（绝不阻断录音）。 */
    whispr_diarizer_t   *diarizer;
    bool                 diarizer_warned;
    /* online_preview 创建时使用的热词文件（变化时重建以生效） */
    char                 preview_hotwords_file[WHISPR_PATH_MAX];

    /* 混音输出缓冲区：麦克风主时钟交付的块最大 100 ms（1600 帧），
     * 这里给足余量，热路径零分配。 */
    float  *mix_buf;
    size_t  mix_cap;

    /* 上一句 final 的说话人标签：灰区/平局时沿用它，避免标签抖动。
     * 容量必须能容纳声纹注册的中文/长名字（WHISPR_DIARIZER_LABEL_MAX）。 */
    char    prev_speaker[WHISPR_DIARIZER_LABEL_MAX];

    bool    mic_muted;              /* 用户热静音麦克风 */
    bool    sys_muted;              /* 用户热静音系统音频 */
    bool    running;                /* 麦克风流是否开着 */
    bool    paused;

    /* ---- V4：防休眠守护、硬件监控、当前生效的远场开关 ---- */
    whispr_power_guard_t *power_guard;   /* pause 释放 / resume 重获 / teardown 最后释放 */
    whispr_hw_monitor_t  *hw_monitor;    /* 自建串行队列：500 ms 定时器 + KVO */
    bool                  farfield_active; /* 本次会话实际生效的 farfield_agc */

    /* 离线 transcribe_file 专用的延迟声纹工作线程（NULL = 直通，实时路径恒为 NULL） */
    struct tf_diar_worker *tf_diar;
} whispr_session_t;

static whispr_session_t g_session;

/* ============================== 事件构造 ============================== */

static void post_doc(whispr_session_t *s, yyjson_mut_doc *doc)
{
    if (s->srv != NULL && doc != NULL) {
        if (whispr_ipc_post_doc(s->srv, doc) != WHISPR_OK) {
            /* 队列满了就丢这一条：音频线程绝不能因此阻塞 */
        }
    }
}

static void emit_status(whispr_session_t *s, const char *state)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "status");
    yyjson_mut_obj_add_str(doc, root, "state", state);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/* ============================== 音频回调 ============================== */

/* 系统音频源：mixer 在消费线程上把 Tap 里已经就绪的帧取走 */
static size_t session_sys_read(void *ctx, float *dst, size_t max_frames)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s == NULL || s->sys == NULL) {
        return 0;
    }
    return whispr_sys_audio_read_16k(s->sys, dst, max_frames);
}

/*
 * 消费线程：一块 16 kHz f32 PCM 到手。
 *
 * 有系统音频时先走 mixer：麦克风是主时钟，mixer 产出同样帧数的混音块；
 * 没有系统音频时直接交给滑窗调度器（热静音麦克风则喂等长零样本，主时钟
 * 与时间轴照常推进）。
 */
static void on_mic_block(void *ctx, const float *samples, size_t n_frames,
                         bool defer_partial)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s->stream == NULL || samples == NULL || n_frames == 0) {
        return;
    }

    if (s->mixer != NULL) {
        if (s->mix_buf == NULL || s->mix_cap < n_frames) {
            /* 理论上到不了：只推进时钟/落盘，不交付这一块 */
            (void)whispr_mixer_process(s->mixer, samples, n_frames, NULL, 0);
            return;
        }
        (void)whispr_mixer_process(s->mixer, samples, n_frames,
                                   s->mix_buf, s->mix_cap);
        (void)whispr_stream_feed_ex(s->stream, s->mix_buf, n_frames, defer_partial);
        return;
    }

    if (s->mic_muted) {
        if (s->mix_buf == NULL || s->mix_cap < n_frames) {
            return;
        }
        memset(s->mix_buf, 0, n_frames * sizeof(float));
        (void)whispr_stream_feed_ex(s->stream, s->mix_buf, n_frames, defer_partial);
        return;
    }

    (void)whispr_stream_feed_ex(s->stream, samples, n_frames, defer_partial);
}

/* 消费线程：10 Hz 音量电平（平方根压缩后的 0..1） */
static void on_mic_level(void *ctx, float level)
{
    whispr_session_t *s = (whispr_session_t *)ctx;

    float mic = level;
    float sys = 0.0f;
    if (s->mixer != NULL) {
        /* 混音口径：热静音的那一路电平会迅速衰减到 0，UI 不会说谎 */
        mic = whispr_mixer_mic_level(s->mixer);
        sys = whispr_mixer_sys_level(s->mixer);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "level");
    yyjson_mut_obj_add_real(doc, root, "mic", (double)mic);
    yyjson_mut_obj_add_real(doc, root, "sys", (double)sys);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/*
 * 说话人解析（partial / final / 延迟声纹线程共用同一份逻辑，保证两条路径
 * 逐字节一致）：返回的指针要么是常量串，要么指向 s->prev_speaker 或 caller
 * 提供的 buf。
 */
static const char *resolve_speaker(whispr_session_t *s, bool is_final,
                                   const float *audio, size_t audio_len,
                                   int64_t start_ms, int64_t end_ms,
                                   char *buf, size_t cap)
{
    /*
     * 说话人：
     *   - 定稿句优先走 CAM++ 声纹识别（单麦会议 / transcribe_file 也输出
     *     spk1 / spk2 / 已注册人名）；
     *   - 声纹模型不可用或提取失败时才退回 mixer 双轨 RMS 推断；
     *   - 双轨开启时用区间 RMS 判断本机麦克风是否绝对主导（mic_rms >=
     *     sys_rms * 2.0 且 mic_rms >= 0.01），作为 mic_dominant_hint。
     */
    bool have_diar_label = false;
    if (is_final && s->diarizer != NULL && audio != NULL && audio_len > 0) {
        bool mic_hint = false;
        if (s->mixer != NULL) {
            float mic_rms = 0.0f;
            float sys_rms = 0.0f;
            double start_sec = (double)start_ms / 1000.0;
            double end_sec   = (double)end_ms / 1000.0;
            if (whispr_mixer_segment_rms(s->mixer, start_sec, end_sec,
                                         &mic_rms, &sys_rms)) {
                mic_hint = (mic_rms >= sys_rms * 2.0f && mic_rms >= 0.01f);
            }
        }
        char diar_label[WHISPR_DIARIZER_LABEL_MAX];
        diar_label[0] = '\0';
        struct timespec d0, d1;
        clock_gettime(CLOCK_MONOTONIC, &d0);
        whispr_error_t drc = whispr_diarizer_identify(
            s->diarizer, audio, audio_len, WHISPR_SAMPLE_RATE,
            mic_hint, diar_label, sizeof(diar_label));
        clock_gettime(CLOCK_MONOTONIC, &d1);
        if (getenv("WHISPR_DEBUG") != NULL) {
            fprintf(stderr, "whisper-core: diarizer: %.1f ms audio=%.2f s\n",
                    (double)(d1.tv_sec - d0.tv_sec) * 1000.0
                    + (double)(d1.tv_nsec - d0.tv_nsec) / 1e6,
                    (double)audio_len / (double)WHISPR_SAMPLE_RATE);
        }
        if (drc == WHISPR_OK && diar_label[0] != '\0') {
            snprintf(buf, cap, "%s", diar_label);
            snprintf(s->prev_speaker, sizeof(s->prev_speaker), "%s", buf);
            return s->prev_speaker;
        }
    }

    if (!have_diar_label && s->mixer != NULL) {
        double start_sec = (double)start_ms / 1000.0;
        double end_sec   = (double)end_ms / 1000.0;
        const char *prev = s->prev_speaker[0] != '\0' ? s->prev_speaker : NULL;
        const char *inferred = whispr_mixer_infer_speaker(s->mixer, start_sec,
                                                           end_sec, prev);
        if (inferred == NULL) {
            inferred = "";
        }
        /* 先把结果拷到本地：inferred 可能就指向 s->prev_speaker，
         * 直接 snprintf 回同一块缓冲是重叠拷贝（UB）。 */
        snprintf(buf, cap, "%s", inferred);
        if (is_final) {
            snprintf(s->prev_speaker, sizeof(s->prev_speaker), "%s", buf);
            return s->prev_speaker;
        }
        return buf;
    }
    return "me";
}

/* ==========================================================================
 * 离线转写的延迟声纹工作线程（V4-3 R2，RTF 达标）
 *
 * CAM++ 每句 20~110 ms，60 s 文件累计 ≈0.43 s，全部串在消费线程上会直接顶到
 * RTF 门禁线。离线路径没有实时性要求，于是把「CAM++ 取声纹 + 组装 final JSON」
 * 整体搬到独立线程：消费线程只管 VAD + ANE 转写，事件顺序由 FIFO 队列保证
 * （与原先逐句同步发送完全一致）。
 * ========================================================================== */

typedef struct tf_diar_job {
    float    *audio;
    size_t    audio_len;
    size_t    audio_cap;   /* 槽位音频缓冲容量（跨批复用，避免反复 realloc） */
    char      text[WHISPR_ASR_TEXT_MAX];
    uint64_t  seq;
    uint64_t  id;
    int64_t   start_ms;
    int64_t   end_ms;
} tf_diar_job_t;

/* 队列容量。R2 时取 8，正好等于 60 s 门禁样本的定稿条数，没有任何余量：
 * 长会议里连续短句（"嗯""对""好"）很容易一次涌进来十几条，一旦满就会触发
 * 回退/背压。32 条给足余量（32 × ~4.2 KB 文本 + 按需分配的音频 = ~130 KB）。*/
#define TF_DIAR_QUEUE 32

struct tf_diar_worker {
    whispr_session_t *s;
    tf_diar_job_t     jobs[TF_DIAR_QUEUE];
    size_t            head;
    size_t            tail;
    size_t            count;
    bool              quit;
    pthread_t         th;
    pthread_mutex_t   mu;
    pthread_cond_t    not_empty;
    pthread_cond_t    not_full;
};
typedef struct tf_diar_worker tf_diar_worker_t;

/* final / partial 事件 JSON 投递（延迟声纹线程与直通路径共用） */
static void post_stream_event(whispr_session_t *s, uint64_t seq, uint64_t id,
                              int64_t start_ms, int64_t end_ms, const char *text,
                              const char *speaker, bool is_final)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", is_final ? "final" : "partial");
    yyjson_mut_obj_add_uint(doc, root, "seq", seq);
    yyjson_mut_obj_add_uint(doc, root, "id", id);
    yyjson_mut_obj_add_real(doc, root, "start", (double)start_ms / 1000.0);
    yyjson_mut_obj_add_real(doc, root, "end", (double)end_ms / 1000.0);
    yyjson_mut_obj_add_strcpy(doc, root, "speaker", speaker);
    yyjson_mut_obj_add_bool(doc, root, "final", is_final);
    yyjson_mut_obj_add_str(doc, root, "text", text);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

static void *tf_diar_main(void *arg)
{
    tf_diar_worker_t *w = (tf_diar_worker_t *)arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (w->count == 0 && !w->quit) {
            pthread_cond_wait(&w->not_empty, &w->mu);
        }
        if (w->count == 0) {              /* quit 且已排空 */
            pthread_mutex_unlock(&w->mu);
            break;
        }
        tf_diar_job_t job = w->jobs[w->head];   /* 浅拷贝：audio 指针随槽位转移 */
        pthread_mutex_unlock(&w->mu);

        char speaker_buf[WHISPR_DIARIZER_LABEL_MAX];
        const char *speaker = resolve_speaker(w->s, true, job.audio,
                                              job.audio_len, job.start_ms,
                                              job.end_ms, speaker_buf,
                                              sizeof(speaker_buf));
        post_stream_event(w->s, job.seq, job.id, job.start_ms, job.end_ms,
                          job.text, speaker, true);

        pthread_mutex_lock(&w->mu);
        w->head = (w->head + 1) % TF_DIAR_QUEUE;
        w->count--;
        pthread_cond_signal(&w->not_full);
        pthread_mutex_unlock(&w->mu);
    }
    return NULL;
}

/*
 * 入队（**阻塞背压，没有直通回退**）。
 *
 * R2 版本在队列满时 return false，让消费线程内联算声纹 —— 那会带来三个真
 * bug：与 worker 并发写 s->prev_speaker、并发使用非线程安全的 CAM++ 实例、
 * 并且破坏 final 事件的 FIFO 顺序。离线路径没有任何实时约束，正确做法就是
 * 阻塞等一个空槽：worker 只会出队不会入队，所以不会死锁，只是让消费线程
 * （VAD + ANE）稍等 CAM++。
 *
 * 内存紧张时（realloc 失败）先等队列排空再重试，最后才退化为“无音频的 final”
 * ——那种情况下队列必然是空的，worker 一定处于等待状态，因此这次内联调用
 * resolve_speaker 不会与 worker 并发（顺序也不会乱）。
 */
static void tf_diar_enqueue(tf_diar_worker_t *w, const whispr_stream_event_t *ev)
{
    if (w == NULL || ev == NULL || ev->audio_samples == NULL || ev->audio_len == 0) {
        return;
    }
    pthread_mutex_lock(&w->mu);

    /* 队列满 → 阻塞背压 */
    while (w->count >= TF_DIAR_QUEUE) {
        pthread_cond_wait(&w->not_full, &w->mu);
    }

    tf_diar_job_t *job = &w->jobs[w->tail];
    if (job->audio_cap < ev->audio_len) {
        float *grown = (float *)realloc(job->audio, ev->audio_len * sizeof(float));
        /* 分配失败：等整个队列排空后再试（内存紧张时不再叠加新的音频副本） */
        while (grown == NULL && w->count > 0) {
            pthread_cond_wait(&w->not_full, &w->mu);
            if (job->audio_cap >= ev->audio_len) {
                grown = job->audio;
            } else {
                grown = (float *)realloc(job->audio, ev->audio_len * sizeof(float));
            }
        }
        if (grown == NULL) {
            /* 队列已空仍然拿不到内存：退化为“无音频的 final”，保住事件与顺序，
             * 说话人走 mixer 推断（离线路径 s->mixer 为 NULL → "me"）。 */
            pthread_mutex_unlock(&w->mu);
            fprintf(stderr, "whisper-core: 声纹排队内存不足，本条打分为 me\n");
            char speaker_buf[WHISPR_DIARIZER_LABEL_MAX];
            const char *speaker = resolve_speaker(w->s, true, NULL, 0,
                                                  ev->start_ms, ev->end_ms,
                                                  speaker_buf, sizeof(speaker_buf));
            post_stream_event(w->s, ev->seq, ev->id, ev->start_ms, ev->end_ms,
                              ev->text, speaker, true);
            return;
        }
        job->audio     = grown;
        job->audio_cap = ev->audio_len;
    }
    job->audio_len = ev->audio_len;
    memcpy(job->audio, ev->audio_samples, ev->audio_len * sizeof(float));
    snprintf(job->text, sizeof(job->text), "%s", ev->text);
    job->seq      = ev->seq;
    job->id       = ev->id;
    job->start_ms = ev->start_ms;
    job->end_ms   = ev->end_ms;
    w->tail = (w->tail + 1) % TF_DIAR_QUEUE;
    w->count++;
    pthread_cond_signal(&w->not_empty);
    pthread_mutex_unlock(&w->mu);
}

static void tf_diar_stop(whispr_session_t *s);

static tf_diar_worker_t *tf_diar_start(whispr_session_t *s)
{
    if (s == NULL) {
        return NULL;
    }
    /* 上一次 transcribe_file 若没走到 stop（异常路径 / 旧版本遗留），这里必须
     * 先把旧 worker 收干净：否则它会永久滞留，还会继续往客户端投递事件。 */
    if (s->tf_diar != NULL) {
        tf_diar_stop(s);
    }
    tf_diar_worker_t *w = (tf_diar_worker_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return NULL;
    }
    w->s = s;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->not_empty, NULL);
    pthread_cond_init(&w->not_full, NULL);
    if (pthread_create(&w->th, NULL, tf_diar_main, w) != 0) {
        pthread_cond_destroy(&w->not_full);
        pthread_cond_destroy(&w->not_empty);
        pthread_mutex_destroy(&w->mu);
        free(w);
        return NULL;
    }
    s->tf_diar = w;
    return w;
}

/* 排空并 join：调用方必须在本批事件全部投递完、且在发 transcribe_done 之前调用 */
static void tf_diar_stop(whispr_session_t *s)
{
    if (s == NULL || s->tf_diar == NULL) {
        return;
    }
    tf_diar_worker_t *w = s->tf_diar;
    s->tf_diar = NULL;                 /* 之后的新事件直接走直通路径 */
    pthread_mutex_lock(&w->mu);
    w->quit = true;
    pthread_cond_broadcast(&w->not_empty);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->th, NULL);
    for (size_t i = 0; i < TF_DIAR_QUEUE; i++) {
        free(w->jobs[i].audio);
    }
    pthread_cond_destroy(&w->not_full);
    pthread_cond_destroy(&w->not_empty);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

/* 消费线程 / 事件循环线程（transcribe_file）：partial / final */
static void on_stream_event(void *ctx, const whispr_stream_event_t *ev)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (ev == NULL || ev->text == NULL || ev->text_len == 0) {
        return;
    }

    bool is_final = (ev->kind == WHISPR_STREAM_FINAL);

    /* 离线转写：把「CAM++ 声纹 + final JSON」整体交给延迟声纹线程，
     * 消费线程的 ANE 转写不必再等 CAM++（60 s 文件累计 ~0.43 s）。
     * 入队是阻塞背压，没有内联回退：声纹状态（s->prev_speaker / CAM++）只能
     * 由 worker 单线程访问，否则会与消费线程并发写。 */
    if (is_final && s->tf_diar != NULL && ev->audio_samples != NULL
        && ev->audio_len > 0) {
        tf_diar_enqueue(s->tf_diar, ev);
        return;
    }

    char speaker_buf[WHISPR_DIARIZER_LABEL_MAX];
    const char *speaker = resolve_speaker(s, is_final, ev->audio_samples,
                                          ev->audio_len, ev->start_ms,
                                          ev->end_ms, speaker_buf,
                                          sizeof(speaker_buf));
    post_stream_event(s, ev->seq, ev->id, ev->start_ms, ev->end_ms, ev->text,
                      speaker, is_final);
}

/* ============================== 硬件告警回调 ============================== */

/* 下面四个快照读取器都在 com.emacs-whispr.hw_monitor 串行队列上被调用，
 * 只做原子读（whispr_mic_* 内部全是 _Atomic），绝不加锁、绝不阻塞。 */
static uint64_t hw_snapshot_zero_ms(void *ctx)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    return s != NULL ? whispr_mic_zero_run_ms(s->mic) : 0;
}

static uint64_t hw_snapshot_valid_ms(void *ctx)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    return s != NULL ? whispr_mic_valid_run_ms(s->mic) : 0;
}

static whispr_transport_t hw_snapshot_transport(void *ctx)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    return s != NULL ? whispr_mic_transport(s->mic) : WHISPR_TRANSPORT_UNKNOWN;
}

static bool hw_snapshot_paused_or_muted(void *ctx)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s == NULL) {
        return true;
    }
    /* 暂停 / 热静音 / 未开流：全部视为“用户主动不出声”，不报硬件断流。 */
    return s->paused || s->mic_muted || !s->running;
}

/*
 * 边沿告警投递：标准 {"ev":"warning","code":...,"active":...,"severity":...,"msg":...}。
 * 恢复事件（active == false）额外带 "clears" 告知客户端清哪几条告警。
 * 跑在 hw_monitor 队列上，但 whispr_ipc_post_doc 是线程安全的（互斥队列 +
 * self-pipe 唤醒），绝不在监控队列上直接写 socket。
 */
static void on_hw_warning(void *ctx, const whispr_hw_warning_t *w)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s == NULL || w == NULL || w->code[0] == '\0') {
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "warning");
    yyjson_mut_obj_add_strcpy(doc, root, "code", w->code);
    yyjson_mut_obj_add_bool(doc, root, "active", w->active);
    yyjson_mut_obj_add_str(doc, root, "severity",
                           w->severity != NULL ? w->severity : "warn");
    yyjson_mut_obj_add_str(doc, root, "msg", w->msg != NULL ? w->msg : "");

    /* 只有「音频流恢复」才清两条断流告警。其它恢复事件（例如
     * voice_isolation_active 的 false 是「麦克风模式切回标准」）不带 clears，
     * 否则客户端会把仍然活跃的合盖断麦 / 全零断流告警误清掉。 */
    if (!w->active && strcmp(w->code, "mic_stream_recovered") == 0) {
        yyjson_mut_val *clears = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_str(doc, clears, "clamshell_mic_cut");
        yyjson_mut_arr_add_str(doc, clears, "hardware_zero_stream");
        yyjson_mut_obj_add_val(doc, root, "clears", clears);
    }

    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/* ============================== 模型/VAD 生命周期 ============================== */

/* 引擎种类 -> 缓存下标 / 名字 */
static int engine_index(whispr_engine_t kind)
{
    switch (kind) {
    case WHISPR_ENGINE_WHISPER:  return 1;
    case WHISPR_ENGINE_FIRERED:  return 2;
    case WHISPR_ENGINE_APPLE:    return 3;
    case WHISPR_ENGINE_QWEN3:    return 4;
    case WHISPR_ENGINE_SENSEVOICE:
    default:                     return 0;
    }
}

static const char *engine_name(whispr_engine_t kind)
{
    switch (kind) {
    case WHISPR_ENGINE_WHISPER: return "whisper";
    case WHISPR_ENGINE_FIRERED: return "firered";
    case WHISPR_ENGINE_APPLE:   return "apple";
    case WHISPR_ENGINE_QWEN3:   return "qwen3";
    case WHISPR_ENGINE_SENSEVOICE:
    default:                     return "sensevoice";
    }
}

/* 模型加载失败时给用户看的提示（区分“没编进来”与“没下载模型”） */
static const char *engine_load_hint(whispr_engine_t kind)
{
    if (kind == WHISPR_ENGINE_APPLE) {
        /* 透传桥接层的可读资产下载 / 不支持原因 */
        const char *why = whispr_engine_apple_last_error();
        if (why != NULL && why[0] != '\0') {
            return why;
        }
        return "Apple SpeechAnalyzer 不可用（需要 macOS 26+ 且语种离线模型已安装；"
               "首次选择该引擎会自动在后台下载，稍后重试即可）";
    }
    if (kind == WHISPR_ENGINE_FIRERED) {
        return "FireRedASR-2 模型加载失败（检查 ~/.whispr/models/firered-asr2/，"
               "可运行 scripts/fetch-models.sh --firered --punct）";
    }
    if (kind == WHISPR_ENGINE_QWEN3) {
        /* Qwen3-ASR 自带中英标点，模型是独立大包（~838 MB） */
        return "Qwen3-ASR 模型加载失败（检查 ~/.whispr/models/qwen3-asr-0.6b-int8/ "
               "或环境变量 WHISPR_QWEN3_DIR，可运行 scripts/fetch-models.sh --qwen3）";
    }
    if (kind != WHISPR_ENGINE_WHISPER) {
        return "模型加载失败（检查 ~/.whispr/models/，可运行 scripts/fetch-models.sh）";
    }
#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
    return "Whisper 模型加载失败（跑 scripts/fetch-models.sh --whisper 或 --whisper-tiny）";
#else
    return "本构建未包含 whisper.cpp（先跑 scripts/fetch-deps.sh 再重新构建）";
#endif
}

/*
 * 懒加载真流式预览器（仅 engine == firered 时需要）。
 * 模型缺失/加载失败时返回 NULL，调用方优雅降级为只用 FireRedASR-2 定稿。
 */
static whispr_online_asr_t *session_online_preview(whispr_session_t *s)
{
    if (s == NULL || s->cfg.engine != WHISPR_ENGINE_FIRERED
        || !s->cfg.streaming_preview) {
        return NULL;
    }
    if (s->online_preview != NULL
        && strcmp(s->preview_hotwords_file, s->cfg.hotwords_file) != 0) {
        /* 热词文件配置变了：重建预览器（V3-1 起预览固定 greedy_search，
         * 仅保持配置快照一致；调用点都在旧 stream 已销毁之后）。 */
        whispr_online_asr_destroy(s->online_preview);
        s->online_preview = NULL;
        s->preview_hotwords_file[0] = '\0';
    }
    if (s->online_preview == NULL) {
        s->online_preview = whispr_online_asr_create(&s->cfg);
        if (s->online_preview == NULL) {
            fprintf(stderr,
                    "whisper-core: 流式预览模型不可用（~/.whispr/models/streaming-zh-en/），"
                    "engine=firered 将降级为仅 FireRedASR-2 定稿\n");
        } else {
            snprintf(s->preview_hotwords_file,
                     sizeof(s->preview_hotwords_file), "%s",
                     s->cfg.hotwords_file);
        }
    }
    return s->online_preview;
}

/*
 * 懒加载当前配置指定的引擎；已经有缓存时直接复用。
 *
 * 失败不缓存为“永久失败”：asr_failed 只用来让日志/状态区分，下次命令依然
 * 会再试（用户可能刚跑完 fetch-models.sh），失败时绝不把一个半初始化的
 * 引擎指针存进缓存。
 */
static void session_destroy_asr_slot(whispr_session_t *s, int idx)
{
    if (s->asr_cache[idx] != NULL) {
        if (s->asr == s->asr_cache[idx]) {
            s->asr = NULL;
        }
        whispr_asr_engine_destroy(&s->asr_cache[idx]);
    }
    s->asr_failed[idx] = false;
}

static void session_drop_online_preview(whispr_session_t *s)
{
    if (s->online_preview != NULL) {
        whispr_online_asr_destroy(s->online_preview);
        s->online_preview = NULL;
    }
    s->preview_hotwords_file[0] = '\0';
}

/*
 * 单槽位主引擎缓存：同一时刻最多只驻留 1 个主引擎。
 * 切引擎时先释放其它槽位（以及切离 firered 时的流式预览器），再加载新引擎，
 * 避免多引擎热切导致内存峰值叠加。
 */
static whispr_error_t session_ensure_asr(whispr_session_t *s)
{
    int idx = engine_index(s->cfg.engine);

    if (s->asr_cache[idx] != NULL) {
        for (int i = 0; i < WHISPR_ENGINE_COUNT; i++) {
            if (i != idx && s->asr_cache[i] != NULL) {
                session_destroy_asr_slot(s, i);
            }
        }
        if (s->cfg.engine != WHISPR_ENGINE_FIRERED
            || !s->cfg.streaming_preview) {
            session_drop_online_preview(s);
        }
        s->asr = s->asr_cache[idx];
        /* 热词/语言可能变了：带 configure 的引擎就就地更新（不重载模型） */
        if (s->asr->configure != NULL) {
            (void)s->asr->configure(s->asr, &s->cfg);
        }
        return WHISPR_OK;
    }

    /* 加载新引擎前，先清掉其它槽位里已加载的旧主引擎，保证单槽位驻留 */
    for (int i = 0; i < WHISPR_ENGINE_COUNT; i++) {
        if (i != idx && s->asr_cache[i] != NULL) {
            session_destroy_asr_slot(s, i);
        }
    }
    if (s->cfg.engine != WHISPR_ENGINE_FIRERED
        || !s->cfg.streaming_preview) {
        session_drop_online_preview(s);
    }

    whispr_asr_engine_t *engine = whispr_asr_engine_create(s->cfg.engine);
    if (engine == NULL) {
        s->asr_failed[idx] = true;
        fprintf(stderr,
                "whisper-core: 引擎 %s 不可用%s\n",
                engine_name(s->cfg.engine),
                s->cfg.engine == WHISPR_ENGINE_WHISPER
                    ? "（本构建未包含 whisper.cpp，先跑 scripts/fetch-deps.sh 再重新构建）"
                    : "");
        return WHISPR_ERR_MODEL_LOAD;
    }

    emit_status(s, "loading_model");
    whispr_error_t rc = engine->init(engine, &s->cfg);
    if (rc != WHISPR_OK) {
        engine->destroy(engine);
        s->asr_failed[idx] = true;
        fprintf(stderr, "whisper-core: 引擎 %s 模型加载失败（%s）\n",
                engine_name(s->cfg.engine), whispr_error_str(rc));
        return rc;
    }

    s->asr_failed[idx]  = false;
    s->asr_cache[idx]   = engine;
    s->asr              = engine;
    emit_status(s, "model_ready");
    return WHISPR_OK;
}

/* ------------------------- V2-4 声纹识别器 ------------------------- */

static void session_diarizer_model_raw(const whispr_session_t *s,
                                       char *out, size_t cap)
{
    const char *dir = (s != NULL && s->cfg.models_dir[0] != '\0')
                          ? s->cfg.models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    snprintf(out, cap, "%s/speaker/campplus_zh_en.onnx", dir);
}

static bool session_diarizer_available(const whispr_session_t *s)
{
    char raw[WHISPR_PATH_MAX];
    char expanded[WHISPR_PATH_MAX];
    session_diarizer_model_raw(s, raw, sizeof(raw));
    if (whispr_expand_path(raw, expanded, sizeof(expanded)) != WHISPR_OK) {
        return false;
    }
    return access(expanded, R_OK) == 0;
}

/* 会话中懒加载；模型缺失/加载失败返回 NULL（只在 stderr 警告一次，不阻断录音） */
static whispr_diarizer_t *session_ensure_diarizer(whispr_session_t *s)
{
    if (s == NULL) {
        return NULL;
    }
    if (s->diarizer != NULL) {
        return s->diarizer;
    }
    char raw[WHISPR_PATH_MAX];
    session_diarizer_model_raw(s, raw, sizeof(raw));
    s->diarizer = whispr_diarizer_create(raw, NULL);
    if (s->diarizer == NULL && !s->diarizer_warned) {
        s->diarizer_warned = true;
        fprintf(stderr,
                "whisper-core: 声纹模型不可用（~/.whispr/models/speaker/campplus_zh_en.onnx），"
                "说话人识别降级为 mixer 双轨推断\n");
    }
    return s->diarizer;
}

/* ------------------------- V5-2a 会议对话级切句 ------------------------- */

/* CAM++ 停顿谷换轮阈值：两侧声纹余弦 < 0.38 判为不同说话人 */
#define WHISPR_TURN_SPLIT_COSINE 0.38f

/* 会议对话切句画像（听写模式一律不适用，保证默认行为零偏移） */
#define WHISPR_MEETING_VAD_THRESHOLD      0.38f
#define WHISPR_MEETING_VAD_MIN_SILENCE_MS 750
#define WHISPR_MEETING_VAD_MAX_SPEECH_MS  20000
#define WHISPR_MEETING_SOFT_BREAK_MS      12000
#define WHISPR_MEETING_SOFT_SILENCE_MS    320
#define WHISPR_MEETING_TAIL_KEEP_MS       240

/*
 * 算出本次会话**真正生效**的 VAD 配置与切句 tuning。
 *
 * 只有 meeting_mode != WHISPR_MEETING_DICTATION 才套用会议对话切句画像：
 *   vad_threshold 0.38（仅当配置仍是默认 0.50 时覆写）
 *   vad_min_silence_ms 750 / vad_max_speech_ms 20000
 *   soft_break 12000 / soft_silence 320 / tail_keep 240
 * 听写模式（以及未传 meeting_mode 的 transcribe_file）两个出参保持原值 /
 * 零值，因此 500 ms 静音、8 s / 200 ms 软切、12 s 硬上限、100 ms tail
 * 与 V3/V4 逐字一致。
 */
static void session_resolve_cut_profile(const whispr_config_t *cfg,
                                        whispr_vad_config_t *out_vad,
                                        whispr_stream_tuning_t *out_tuning)
{
    if (out_vad != NULL) {
        if (cfg != NULL) {
            *out_vad = cfg->vad;
        } else {
            memset(out_vad, 0, sizeof(*out_vad));
        }
    }
    if (out_tuning != NULL) {
        /* 全零 = 沿用 streaming 内部默认（零初始化向后兼容） */
        memset(out_tuning, 0, sizeof(*out_tuning));
    }
    if (cfg == NULL || cfg->meeting_mode == WHISPR_MEETING_DICTATION) {
        return;
    }
    if (out_vad != NULL) {
        if (out_vad->vad_threshold == 0.5f) {
            out_vad->vad_threshold = WHISPR_MEETING_VAD_THRESHOLD;
        }
        out_vad->vad_min_silence_ms = WHISPR_MEETING_VAD_MIN_SILENCE_MS;
        out_vad->vad_max_speech_ms  = WHISPR_MEETING_VAD_MAX_SPEECH_MS;
    }
    if (out_tuning != NULL) {
        out_tuning->soft_break_ms   = WHISPR_MEETING_SOFT_BREAK_MS;
        out_tuning->soft_silence_ms = WHISPR_MEETING_SOFT_SILENCE_MS;
        out_tuning->tail_keep_ms    = WHISPR_MEETING_TAIL_KEEP_MS;
    }
}

/*
 * V5-2b：<models_dir>/ten-vad.onnx 的路径（展开 ~ 之后，未做可读性判定）。
 * 失败（路径过长 / ~user 不支持）返回 false。
 */
static bool models_ten_vad_path(const whispr_config_t *cfg, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    const char *dir = (cfg != NULL && cfg->models_dir[0] != '\0')
                          ? cfg->models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    char raw[WHISPR_PATH_MAX];
    const int nw = snprintf(raw, sizeof(raw), "%s/ten-vad.onnx", dir);
    /* 超长 models_dir 必须显式拒绝：绝不把被截断的路径拿去 access() */
    if (nw < 0 || (size_t)nw >= sizeof(raw)) {
        out[0] = '\0';
        return false;
    }
    return whispr_expand_path(raw, out, cap) == WHISPR_OK;
}

/* TEN-VAD 模型是否就绪（hello 只读诊断字段 + 后端解析共用） */
static bool session_ten_vad_available(const whispr_session_t *s)
{
    char path[WHISPR_PATH_MAX];
    if (!models_ten_vad_path(s != NULL ? &s->cfg : NULL, path, sizeof(path))) {
        return false;
    }
    return access(path, R_OK) == 0;
}

/*
 * V5-2b：解析本次会话真正使用的 VAD 模型路径。
 *
 * 优先级：显式 requested_backend（start / transcribe_file 的可选 JSON 字段
 * "vad_backend": "silero" | "ten"）> 环境变量 WHISPR_VAD_BACKEND
 * （"ten" | "silero"）> **默认 "silero"**。默认路径与 V4 逐字一致，
 * 因此全部既有调用方与 V4 远场门禁 100% 零漂移。
 *
 * 选中 "ten" 但 <models_dir>/ten-vad.onnx 不可读时优雅回退到
 * cfg->vad_model_path（silero_vad.onnx），绝不导致启动失败。
 */
static void session_resolve_vad_model_path(const whispr_config_t *cfg,
                                          const char *requested_backend,
                                          char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    const char *fallback = (cfg != NULL && cfg->vad_model_path[0] != '\0')
                               ? cfg->vad_model_path : "";
    snprintf(out, cap, "%s", fallback);

    const char *backend = requested_backend;
    if (backend == NULL || backend[0] == '\0') {
        backend = getenv("WHISPR_VAD_BACKEND");
    }
    if (backend == NULL || backend[0] == '\0') {
        return;     /* 默认 silero_vad.onnx */
    }

    char want[16];
    size_t i = 0;
    for (; backend[i] != '\0' && i + 1 < sizeof(want); i++) {
        want[i] = (char)tolower((unsigned char)backend[i]);
    }
    want[i] = '\0';

    const bool want_ten = strcmp(want, "ten") == 0
                          || strcmp(want, "ten-vad") == 0
                          || strcmp(want, "ten_vad") == 0;
    if (!want_ten) {
        /* "silero" 及任何未知取值一律保持 silero_vad.onnx */
        return;
    }

    char ten[WHISPR_PATH_MAX];
    if (!models_ten_vad_path(cfg, ten, sizeof(ten))) {
        return;
    }
    if (access(ten, R_OK) != 0) {
        if (getenv("WHISPR_DEBUG") != NULL) {
            fprintf(stderr,
                    "whisper-core: ten-vad.onnx 不存在，回退 silero_vad.onnx（%s）\n",
                    ten);
        }
        return;
    }
    snprintf(out, cap, "%s", ten);
    if (getenv("WHISPR_DEBUG") != NULL) {
        fprintf(stderr, "whisper-core: VAD 后端 ten-vad（%s）\n", ten);
    }
}

/*
 * 拿到与 eff 参数一致的 VAD 实例（进程级缓存）。
 * 关键：缓存里必须记录创建时的 (threshold, min_silence, min_speech,
 * max_speech, model_path) 全量参数；与新会话的有效参数不一致就销毁重建，
 * 避免从听写切到会议（或反向）时 Silero 残留上一场的切句参数。
 *
 * V5-2b：model_path 由调用方经 session_resolve_vad_model_path() 解析后传入
 * （Silero / TEN-VAD），切换后端时这里的路径比对会自动销毁重建 VAD 实例。
 * 传 NULL / 空串时退回 cfg.vad_model_path，保持既有语义。
 */
static whispr_vad_t *session_ensure_vad(whispr_session_t *s,
                                        const whispr_vad_config_t *eff,
                                        const char *model_path)
{
    if (s == NULL || eff == NULL) {
        return NULL;
    }
    const char *model = (model_path != NULL && model_path[0] != '\0')
                            ? model_path : s->cfg.vad_model_path;
    if (model == NULL) {
        model = "";
    }
    bool same = s->vad_cache != NULL
                && s->vad_cache_threshold == eff->vad_threshold
                && s->vad_cache_min_silence_ms == eff->vad_min_silence_ms
                && s->vad_cache_min_speech_ms == eff->vad_min_speech_ms
                && s->vad_cache_max_speech_ms == eff->vad_max_speech_ms
                && strcmp(s->vad_cache_model, model) == 0;
    if (!same) {
        if (s->vad_cache != NULL) {
            whispr_vad_destroy(s->vad_cache);
            s->vad_cache = NULL;
        }
        s->vad_cache_threshold      = 0.0f;
        s->vad_cache_min_silence_ms = 0;
        s->vad_cache_min_speech_ms  = 0;
        s->vad_cache_max_speech_ms  = 0;
        s->vad_cache_model[0]       = '\0';

        s->vad_cache = whispr_vad_create(eff, model, WHISPR_SAMPLE_RATE);
        if (s->vad_cache == NULL) {
            return NULL;
        }
        s->vad_cache_threshold      = eff->vad_threshold;
        s->vad_cache_min_silence_ms = eff->vad_min_silence_ms;
        s->vad_cache_min_speech_ms  = eff->vad_min_speech_ms;
        s->vad_cache_max_speech_ms  = eff->vad_max_speech_ms;
        snprintf(s->vad_cache_model, sizeof(s->vad_cache_model), "%s", model);
        if (getenv("WHISPR_DEBUG") != NULL) {
            fprintf(stderr,
                    "whisper-core: vad rebuild thr=%.2f min_sil=%d min_speech=%d "
                    "max_speech=%d\n",
                    (double)eff->vad_threshold, eff->vad_min_silence_ms,
                    eff->vad_min_speech_ms, eff->vad_max_speech_ms);
        }
    }
    whispr_vad_clear(s->vad_cache);
    return s->vad_cache;
}

/*
 * 停顿谷换轮判定回调（挂给 streaming 的 turn splitter）。
 * 纯声纹比较：compare_segments 只算余弦，不改任何会话簇/last_speaker，
 * 所以可以在消费线程（定稿）与声纹线程（identify）之间安全并发。
 */
static bool session_turn_split_cb(void *ctx, const float *left_pcm,
                                  size_t left_len, const float *right_pcm,
                                  size_t right_len, int sample_rate)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s == NULL || s->diarizer == NULL || left_pcm == NULL
        || right_pcm == NULL) {
        return false;
    }
    float cosine = 1.0f;
    if (whispr_diarizer_compare_segments(s->diarizer, left_pcm, left_len,
                                         right_pcm, right_len, sample_rate,
                                         &cosine) != WHISPR_OK) {
        return false;   /* 抽不出有效声纹：保守地不拆轮 */
    }
    if (getenv("WHISPR_DEBUG") != NULL) {
        fprintf(stderr, "whisper-core: turn split cmp cos=%.3f (thr %.2f)\n",
                (double)cosine, (double)WHISPR_TURN_SPLIT_COSINE);
    }
    return cosine < WHISPR_TURN_SPLIT_COSINE;
}

/* 会议模式且声纹已就绪时挂上 CAM++ 停顿谷换轮拆分 */
static void session_mount_turn_splitter(whispr_session_t *s, whispr_stream_t *stream)
{
    if (s == NULL || stream == NULL) {
        return;
    }
    if (s->cfg.meeting_mode == WHISPR_MEETING_DICTATION || s->diarizer == NULL) {
        return;
    }
    whispr_stream_set_turn_splitter(stream, session_turn_split_cb, s);
}

/* 进程退出时释放所有已加载的模型（空闲回收 / shutdown 共用） */
static void session_release_engines(whispr_session_t *s)
{
    for (int i = 0; i < WHISPR_ENGINE_COUNT; i++) {
        session_destroy_asr_slot(s, i);
    }
    session_drop_online_preview(s);
    if (s->diarizer != NULL) {
        whispr_diarizer_destroy(s->diarizer);
        s->diarizer = NULL;
    }
    if (s->denoiser_cache != NULL) {
        whispr_denoiser_destroy(s->denoiser_cache);
        s->denoiser_cache = NULL;
    }
    if (s->vad_cache != NULL) {
        whispr_vad_destroy(s->vad_cache);
        s->vad_cache = NULL;
    }
    s->asr = NULL;
    s->cfg.hotwords_text[0] = '\0';
    s->cfg.hotword_count    = 0;
}

static void session_teardown_audio(whispr_session_t *s)
{
    /*
     * 第一步：先停硬件监控并排空它的在飞回调。hw_monitor 的快照回调会读
     * s->mic 的原子计数器，所以必须在销毁 mic 之前先断开，绝不允许
     * “监控回调读已释放 mic”的 UAF。
     */
    if (s->hw_monitor != NULL) {
        whispr_mac_hw_monitor_stop(s->hw_monitor);
        s->hw_monitor = NULL;
    }

    if (s->mic != NULL) {
        whispr_mic_stop(s->mic);
        whispr_mic_destroy(s->mic);
        s->mic = NULL;
    }
    /* mixer 必须晚于 mic：消费线程已经 join，之后才能安全回填 WAV 头。 */
    if (s->mixer != NULL) {
        whispr_mixer_destroy(s->mixer);
        s->mixer = NULL;
    }
    if (s->sys != NULL) {
        whispr_sys_audio_stop(s->sys);
        whispr_sys_audio_destroy(s->sys);
        s->sys = NULL;
    }
    free(s->mix_buf);
    s->mix_buf = NULL;
    s->mix_cap = 0;
    if (s->stream != NULL) {
        whispr_stream_destroy(s->stream);
        s->stream = NULL;
    }
    /* 注意：vad_cache / denoiser_cache 是进程级复用组件，
     * 这里绝不销毁；只在 session_release_engines / unload_models 时释放。 */
    s->prev_speaker[0] = '\0';
    s->mic_muted      = false;
    s->sys_muted      = false;
    s->running = false;
    s->paused  = false;
    /* 松开 busy：否则空闲自动退出永远不会触发（曾经踩过的坑：stop 之后
     * busy 一直为真，进程永驻）。 */
    if (s->srv != NULL) {
        whispr_ipc_server_set_busy(s->srv, false);
    }

    /* 最后一步：释放防休眠 / 防 App Nap 守护（幂等）。放到最后是为了让
     * 前面所有可能耗时的清理（join 消费线程、回填 WAV header）都不被
     * 系统空闲休眠打断。 */
    if (s->power_guard != NULL) {
        whispr_mac_power_guard_release(s->power_guard);
        s->power_guard = NULL;
    }
    s->farfield_active = false;
}

/* ============================== 命令行参数 ============================== */

typedef struct {
    whispr_run_mode_t mode;
    char   socket_path[WHISPR_PATH_MAX];
    int    idle_timeout_sec;
} whispr_cli_t;

static void print_version(void)
{
    printf("whisper-core %s (proto %d)\n", WHISPR_VERSION, WHISPR_PROTO_VERSION);
}

static void print_usage(FILE *out)
{
    fprintf(out,
            "whisper-core %s -- emacs-whispr 本地实时语音转写核心\n"
            "\n"
            "用法: whisper-core [选项]\n"
            "\n"
            "  --stdio                  从 stdin 读 NDJSON 命令、向 stdout 写事件（测试/调试）\n"
            "  --socket <path>          监听 Unix Domain Socket（默认 %s）\n"
            "  --idle-timeout <sec>     无客户端连接时自动退出前等待的秒数（默认 60，0 = 不退出）\n"
            "  --version                打印版本后退出\n"
            "  -h, --help               显示本帮助\n"
            "\n"
            "命令: hello / list_devices / list_audio_processes / ping / shutdown / start /\n"
            "      pause / resume / mute / stop / toggle / transcribe_file /\n"
            "      unload_models / rename_speaker / enroll_speaker / list_speakers\n"
            "单行 NDJSON 上限 256 KiB；每条命令必须在同一行内。\n"
            "环境变量 WHISPR_DEBUG=1 打开 stderr 排障日志。\n",
            WHISPR_VERSION, WHISPR_DEFAULT_SOCKET);
}

static bool parse_int(const char *text, long min, long max, long *out)
{
    if (text == NULL || text[0] == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || (end != NULL && *end != '\0')) {
        return false;
    }
    if (value < min || value > max) {
        return false;
    }
    *out = value;
    return true;
}

/* 返回值：-1 = 参数错误（已打印提示），0 = 解析完成，1 = 已处理完（版本/帮助） */
static int parse_args(int argc, char **argv, whispr_cli_t *cli)
{
    memset(cli, 0, sizeof(*cli));
    cli->mode = WHISPR_RUN_SOCKET;
    cli->idle_timeout_sec = 60;
    snprintf(cli->socket_path, sizeof(cli->socket_path), "%s", WHISPR_DEFAULT_SOCKET);

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--version") == 0 || strcmp(arg, "-v") == 0) {
            print_version();
            return 1;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 1;
        }
        if (strcmp(arg, "--stdio") == 0) {
            cli->mode = WHISPR_RUN_STDIO;
            continue;
        }
        if (strcmp(arg, "--socket") == 0 || strncmp(arg, "--socket=", 9) == 0) {
            const char *value = NULL;
            if (arg[8] == '=') {
                value = arg + 9;
            } else if (i + 1 < argc) {
                value = argv[++i];
            }
            if (value == NULL || value[0] == '\0') {
                fprintf(stderr, "whisper-core: --socket 需要一个路径参数\n");
                return -1;
            }
            if (strlen(value) >= sizeof(cli->socket_path)) {
                fprintf(stderr, "whisper-core: socket 路径过长（上限 %zu 字节）\n",
                        sizeof(cli->socket_path) - 1);
                return -1;
            }
            snprintf(cli->socket_path, sizeof(cli->socket_path), "%s", value);
            continue;
        }
        if (strcmp(arg, "--idle-timeout") == 0 || strncmp(arg, "--idle-timeout=", 15) == 0) {
            const char *value = NULL;
            if (arg[14] == '=') {
                value = arg + 15;
            } else if (i + 1 < argc) {
                value = argv[++i];
            }
            long seconds = 0;
            if (!parse_int(value, 0, 86400, &seconds)) {
                fprintf(stderr, "whisper-core: --idle-timeout 需要 0..86400 的整数秒\n");
                return -1;
            }
            cli->idle_timeout_sec = (int)seconds;
            continue;
        }

        fprintf(stderr, "whisper-core: 未知参数 %s（--help 查看用法）\n", arg);
        return -1;
    }

    return 0;
}

/* ============================== 回复构造 ============================== */

static void add_permissions(yyjson_mut_doc *doc, yyjson_mut_val *root)
{
    yyjson_mut_val *permissions = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, permissions, "mic",
                           whispr_perm_status_str(whispr_mac_mic_permission()));
    yyjson_mut_obj_add_str(doc, permissions, "system",
                           whispr_perm_status_str(whispr_mac_sys_audio_permission()));
    yyjson_mut_obj_add_val(doc, root, "permissions", permissions);
}

/*
 * 系统内录能力状态（hello / list_devices / doctor 共用）。
 *
 *   api        : "process_tap"（macOS 14.2+，免 BlackHole）或 "none"
 *   permission : TCC 探测结果，仅作参考（macOS 15+ 系统音频捕获与屏幕录制
 *                权限可能解耦，真正的判据是 start 时 CreateProcessTap 的结果）
 */
static void add_system_audio_status(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                    const whispr_session_t *s)
{
    whispr_sys_audio_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    (void)whispr_mac_sys_audio_caps(&caps);

    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, obj, "supported", caps.supported);
    yyjson_mut_obj_add_str(doc, obj, "api", caps.supported ? "process_tap" : "none");
    yyjson_mut_obj_add_str(doc, obj, "permission", whispr_perm_status_str(caps.permission));
    yyjson_mut_obj_add_str(doc, obj, "min_macos", "14.2");
    /* 本进程当前的系统音频采集状态（M2-B 起真实反映） */
    yyjson_mut_obj_add_bool(doc, obj, "capturing",
                            s != NULL && s->sys != NULL
                                && whispr_sys_audio_running(s->sys));
    yyjson_mut_obj_add_val(doc, root, "system_audio", obj);
}

/*
 * 把发声 App 进程列表写成 JSON 数组（key 由调用方决定）。
 * only_running 为真时只保留当前真的在往输出设备送音频的进程。
 * 枚举失败时不报错，只是给一个空数组 —— 不能因为设备查询而把整条
 * hello / list_devices 回复弄成 error。
 */
static void add_audio_processes(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                bool only_running, const char *key)
{
    yyjson_mut_val *array = yyjson_mut_arr(doc);

    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total > 0) {
        whispr_audio_process_t *procs =
            (whispr_audio_process_t *)calloc((size_t)total, sizeof(*procs));
        if (procs != NULL) {
            int written = whispr_mac_list_audio_processes(procs, (size_t)total);
            for (int i = 0; i < written; i++) {
                if (only_running && !procs[i].is_running_output) {
                    continue;
                }
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_int(doc, item, "pid", (int64_t)procs[i].pid);
                /* strcpy 变体是必须的：yyjson 的 add_str 只存指针不复制，
                 * 而 procs 在序列化之前就被 free 了（UAF）。 */
                yyjson_mut_obj_add_strcpy(doc, item, "name", procs[i].name);
                yyjson_mut_obj_add_strcpy(doc, item, "bundle_id", procs[i].bundle_id);
                yyjson_mut_obj_add_bool(doc, item, "is_running_output",
                                       procs[i].is_running_output);
                yyjson_mut_arr_append(array, item);
            }
            free(procs);
        }
    }

    yyjson_mut_obj_add_val(doc, root, key, array);
}

/* ============================== V5-3b 活跃外放通话探测 ============================== */

/*
 * 「这个进程算不算会议 / 通话 / 音视频外放」的纯匹配逻辑在
 * core/include/call_app_match.h 里（static inline，零依赖）：
 *   * bundle_id 大小写不敏感**前缀**匹配（us.zoom.xos、com.google.Chrome.helper …）；
 *   * 无 bundle_id 时可执行名大小写不敏感**精确**匹配（Arc / Microsoft Edge /
 *     MSTeams …）。
 *
 * R2 修复：旧实现在这里用 strcasestr 对 "arc"/"edge"/"teams" 做裸子串匹配，
 * 会把 Research / Knowledge / Arcade / "Edge Cases" 这类无关进程误判成
 * 正在开会。抽成纯函数 + 精确/前缀匹配后，既能被单测逐一验证（见
 * core/tests/test_v5_pipeline_accuracy.c 的 [7e]），也不会再误命中。
 */

/*
 * V5-3b：当前是否有「会议 / 通话 / 音视频」App 正在外放（供 Emacs 的 `'auto`
 * 场景判线上/线下：有 -> online 双轨，没有 -> offline 远场单麦）。
 *
 * 工程红线：
 *   * **绝不触发 TCC 弹窗**：只读 CoreAudio 的 ProcessObjectList（与已经
 *     在用的 list_devices / list_audio_processes 同一条无权限路径）；
 *   * 排除自身进程（whisper-core 自己回放时不算「别人在开会」）；
 *   * 任何失败（枚举负数 / calloc 失败 / 无活跃发声进程）一律返回 false，
 *     绝不让一次探测把 hello / list_devices 变成 error。
 */
static bool session_detect_active_call_audio(void)
{
    /* 容量上限只用于兜底（防御 CoreAudio 返回天文数字导致超大分配），
     * 4096 远超任何真实机器的音频进程数，正常路径永远走 total + 16。 */
    enum { kMaxProbe = 4096 };

    /* 先问总数，再按总数分配：**绝不硬编码截断**（早期版本的 64 会在
     * 浏览器多 tab + 多个 helper 的机器上静默漏掉后面的进程）。 */
    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total <= 0) {
        return false;               /* 没有音频进程 / 枚举失败：绝不误判 */
    }
    size_t cap = (size_t)total + 16;        /* +16 余量容忍查询期间的抖动 */
    if (cap > (size_t)kMaxProbe) {
        cap = (size_t)kMaxProbe;
    }
    whispr_audio_process_t *procs =
        (whispr_audio_process_t *)calloc(cap, sizeof(*procs));
    if (procs == NULL) {
        return false;
    }
    int written = whispr_mac_list_audio_processes(procs, cap);
    if (written < 0) {
        free(procs);
        return false;
    }
    if ((size_t)written >= cap && cap < (size_t)kMaxProbe) {
        /* 恰好写满 = 查询期间进程数涨过了缓冲：按新的总数重试一次，
         * 免得漏掉排在末尾的“正在开会”的进程。 */
        const int total2 = whispr_mac_list_audio_processes(NULL, 0);
        if (total2 > (int)cap) {
            size_t cap2 = (size_t)total2 + 16;
            if (cap2 > (size_t)kMaxProbe) {
                cap2 = (size_t)kMaxProbe;
            }
            whispr_audio_process_t *grown =
                (whispr_audio_process_t *)realloc(procs, cap2 * sizeof(*grown));
            if (grown == NULL) {
                free(procs);
                return false;
            }
            procs = grown;
            cap   = cap2;
            written = whispr_mac_list_audio_processes(procs, cap);
            if (written < 0) {
                free(procs);
                return false;
            }
        }
    }

    const int32_t self_pid = (int32_t)getpid();
    bool detected = false;
    for (int i = 0; i < written; i++) {
        if (!procs[i].is_running_output) {
            continue;               /* 只认真的在往外送音频的进程 */
        }
        if (procs[i].pid == self_pid) {
            continue;               /* 排除自己 */
        }
        if (whispr_call_app_match(procs[i].bundle_id, procs[i].name)) {
            detected = true;
            break;
        }
    }
    free(procs);
    return detected;
}

static void reply_hello(whispr_ipc_client_t *client, whispr_session_t *s)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "ev", "hello");
    yyjson_mut_obj_add_int(doc, root, "proto", WHISPR_PROTO_VERSION);
    yyjson_mut_obj_add_str(doc, root, "version", WHISPR_VERSION);

    /* V4：Apple SpeechAnalyzer（ANE）是否可用决定了 "apple" 是否出现在
     * engines 里；运行期判定（macOS 26+ 且 SpeechTranscriber 可用），
     * 与编译期 WHISPR_HAS_APPLE_SPEECH 的 stub 双保险。 */
    const bool apple_ready = whispr_apple_is_available() == 1;

    yyjson_mut_val *engines = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, engines, "firered");
    yyjson_mut_arr_add_str(doc, engines, "sensevoice");
#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
    yyjson_mut_arr_add_str(doc, engines, "whisper");
#endif
    if (apple_ready) {
        yyjson_mut_arr_add_str(doc, engines, "apple");
    }
    /* V5：第 5 引擎 "qwen3"（Qwen3-ASR-0.6B-INT8）。是否出现在 engines 里
     * 一律带上，实际可用性由下面的 "qwen3_ready" 只读探测字段给出。 */
    yyjson_mut_arr_add_str(doc, engines, "qwen3");
    yyjson_mut_obj_add_val(doc, root, "engines", engines);

    /* V5：Qwen3-ASR 模型四件套是否就绪（纯路径探测，不加载 838 MB 模型） */
    yyjson_mut_obj_add_bool(doc, root, "qwen3_ready",
                            whispr_engine_qwen3_available(s->cfg.models_dir));

    /* 每个引擎模型是否已加载（懒加载后可能只加载了其中一个） */
    yyjson_mut_val *loaded = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, loaded, "firered", s->asr_cache[2] != NULL);
    yyjson_mut_obj_add_bool(doc, loaded, "sensevoice", s->asr_cache[0] != NULL);
    yyjson_mut_obj_add_bool(doc, loaded, "whisper", s->asr_cache[1] != NULL);
    yyjson_mut_obj_add_bool(doc, loaded, "apple", s->asr_cache[3] != NULL);
    yyjson_mut_obj_add_bool(doc, loaded, "qwen3", s->asr_cache[4] != NULL);
    yyjson_mut_obj_add_val(doc, root, "engines_loaded", loaded);

    /* 上次加载失败的引擎（Emacs 的 doctor 可以据此提示跑 fetch-models.sh） */
    yyjson_mut_val *failed = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, failed, "firered", s->asr_failed[2]);
    yyjson_mut_obj_add_bool(doc, failed, "sensevoice", s->asr_failed[0]);
    yyjson_mut_obj_add_bool(doc, failed, "whisper", s->asr_failed[1]);
    yyjson_mut_obj_add_bool(doc, failed, "apple", s->asr_failed[3]);
    yyjson_mut_obj_add_bool(doc, failed, "qwen3", s->asr_failed[4]);
    yyjson_mut_obj_add_val(doc, root, "engines_failed", failed);

    yyjson_mut_obj_add_bool(doc, root, "running", s->running);
    yyjson_mut_obj_add_bool(doc, root, "paused", s->paused);
    yyjson_mut_obj_add_bool(doc, root, "diarizer",
                            s->diarizer != NULL || session_diarizer_available(s));
    yyjson_mut_obj_add_bool(doc, root, "model_loaded", s->asr != NULL);
    yyjson_mut_obj_add_bool(doc, root, "streaming_preview", s->cfg.streaming_preview);
    yyjson_mut_obj_add_str(doc, root, "engine",
                           s->asr != NULL ? s->asr->name
                                          : engine_name(s->cfg.engine));

    add_permissions(doc, root);
    add_system_audio_status(doc, root, s);

    /* ---- V4 增量硬件/场景诊断字段（proto 1 向后兼容，纯新增） ---- */
    bool clamshell_closed = false;
    bool has_clamshell    = whispr_mac_clamshell_state(&clamshell_closed);
    yyjson_mut_obj_add_str(doc, root, "mic_mode",
                           whispr_mic_mode_str(whispr_mac_active_mic_mode()));
    yyjson_mut_obj_add_str(doc, root, "preferred_mic_mode",
                           whispr_mic_mode_str(whispr_mac_preferred_mic_mode()));
    yyjson_mut_obj_add_bool(doc, root, "clamshell_closed", clamshell_closed);
    yyjson_mut_obj_add_bool(doc, root, "has_clamshell", has_clamshell);
    yyjson_mut_obj_add_bool(doc, root, "farfield_agc", s->farfield_active);
    yyjson_mut_obj_add_bool(doc, root, "voice_processing", s->cfg.voice_processing);
    yyjson_mut_obj_add_bool(doc, root, "realtime_safe_sink_node",
                            whispr_mac_has_realtime_safe_sink_node());
    /* V5-2b：只读诊断字段——<models_dir>/ten-vad.onnx 是否可读。
     * 纯新增，不影响任何既有字段，也不改变默认 VAD 后端（仍是 silero）。 */
    yyjson_mut_obj_add_bool(doc, root, "ten_vad_ready",
                            session_ten_vad_available(s));

    /* V5-3b：是否有会议 / 通话 / 音视频 App 正在外放。
     * Emacs 的 `'auto` 场景据此决定 online（双轨混音）还是 offline（远场单麦），
     * 不再无脑默认进线上模式把远场增强关掉。纯新增布尔字段，零破坏。 */
    yyjson_mut_obj_add_bool(doc, root, "active_call_audio",
                            session_detect_active_call_audio());

    /* ---- V4：Apple SpeechAnalyzer（ANE）离线语种资产详情 ----
     * apple_speech 直接内嵌桥接层返回的规范化 JSON 对象（installed_locales /
     * zh_cn_status / en_us_status / yue_cn_status），失败时给一个最小合法对象，
     * 保证客户端拿到的永远是合法 JSON。 */
    yyjson_mut_obj_add_bool(doc, root, "apple_speech_ready", apple_ready);
    char apple_assets[8192];
    apple_assets[0] = '\0';
    if (whispr_apple_query_assets_json(apple_assets, sizeof(apple_assets)) <= 0
        || apple_assets[0] != '{') {
        snprintf(apple_assets, sizeof(apple_assets),
                 "{\"available\":%s,\"installed_locales\":[],"
                 "\"zh_cn_status\":\"unknown\",\"en_us_status\":\"unknown\","
                 "\"yue_cn_status\":\"unknown\"}",
                 apple_ready ? "true" : "false");
    }
    /* 只有能解析成 JSON 对象才内嵌，避免把坏字符串写进 NDJSON 把整条 hello 打死 */
    yyjson_doc *apple_doc = yyjson_read(apple_assets, strlen(apple_assets), 0);
    if (apple_doc != NULL
        && yyjson_is_obj(yyjson_doc_get_root(apple_doc))) {
        yyjson_mut_obj_add_val(doc, root, "apple_speech",
                               yyjson_mut_raw(doc, apple_assets));
    }
    if (apple_doc != NULL) {
        yyjson_doc_free(apple_doc);
    }

    if (whispr_ipc_send_doc(client, doc) != WHISPR_OK) {
        /* 连接已坏，调用方会在事件循环里回收 */
    }
    yyjson_mut_doc_free(doc);
}

static void reply_devices(whispr_ipc_client_t *client, whispr_session_t *s)
{
    int total = whispr_mac_list_input_devices(NULL, 0);
    if (total < 0) {
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-total)),
                              "无法枚举 CoreAudio 输入设备");
        return;
    }

    size_t capacity = (size_t)total;
    whispr_device_t *devices = NULL;
    if (capacity > 0) {
        devices = (whispr_device_t *)calloc(capacity, sizeof(*devices));
        if (devices == NULL) {
            whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
            return;
        }
    }

    int written = whispr_mac_list_input_devices(devices, capacity);
    if (written < 0) {
        free(devices);
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-written)),
                              "无法枚举 CoreAudio 输入设备");
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        free(devices);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "devices");

    yyjson_mut_val *array = yyjson_mut_arr(doc);
    const char *default_uid = NULL;
    for (int i = 0; i < written; i++) {
        const whispr_device_t *dev = &devices[i];
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, item, "uid", dev->uid);
        yyjson_mut_obj_add_str(doc, item, "name", dev->name);
        yyjson_mut_obj_add_str(doc, item, "kind", whispr_device_kind_str(dev->kind));
        yyjson_mut_obj_add_str(doc, item, "transport", whispr_transport_str(dev->transport));
        yyjson_mut_obj_add_int(doc, item, "channels", (int64_t)dev->channels);
        yyjson_mut_obj_add_int(doc, item, "sample_rate", (int64_t)dev->sample_rate);
        yyjson_mut_obj_add_bool(doc, item, "is_default", dev->is_default);
        yyjson_mut_obj_add_bool(doc, item, "is_virtual", dev->is_virtual);
        yyjson_mut_obj_add_bool(doc, item, "is_alive", dev->is_alive);
        yyjson_mut_arr_append(array, item);

        if (dev->is_default) {
            default_uid = dev->uid;   /* 指向 devices 数组，序列化期间有效 */
        }
    }
    yyjson_mut_obj_add_val(doc, root, "devices", array);

    if (default_uid != NULL) {
        yyjson_mut_obj_add_str(doc, root, "default_uid", default_uid);
    } else {
        yyjson_mut_obj_add_null(doc, root, "default_uid");
    }

    /* 协议约定：list_devices 一并返回“当前发声 App 列表”与系统内录能力，
     * 这样 Emacs 一次请求就能同时刷新设备栏与内录候选列表。 */
    add_system_audio_status(doc, root, s);
    add_audio_processes(doc, root, true, "audio_processes");

    /* V5-3b：与 hello 同源的活跃外放通话探测（Emacs 刷新设备栏时也能拿到） */
    yyjson_mut_obj_add_bool(doc, root, "active_call_audio",
                            session_detect_active_call_audio());

    (void)whispr_ipc_send_doc(client, doc);

    yyjson_mut_doc_free(doc);
    free(devices);
}

/*
 * list_audio_processes：枚举全部连着 CoreAudio 的 App 进程。
 * 供 Emacs 让用户挑选“只录这个 App”的目标（结果里的 pid 直接可以写
 * 进 start 请求的 system_audio_pid）。
 */
static void reply_audio_processes(whispr_ipc_client_t *client)
{
    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total < 0) {
        whispr_error_t err = (whispr_error_t)(-total);
        whispr_ipc_send_error(client, whispr_error_str(err),
                              err == WHISPR_ERR_AUDIO_DEVICE
                                  ? "需要 macOS 14.2+ 才能枚举 CoreAudio 进程对象"
                                  : "无法枚举 CoreAudio 进程对象");
        return;
    }

    size_t capacity = (size_t)total;
    whispr_audio_process_t *procs = NULL;
    if (capacity > 0) {
        procs = (whispr_audio_process_t *)calloc(capacity, sizeof(*procs));
        if (procs == NULL) {
            whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
            return;
        }
    }

    int written = whispr_mac_list_audio_processes(procs, capacity);
    if (written < 0) {
        free(procs);
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-written)),
                              "无法枚举 CoreAudio 进程对象");
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        free(procs);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "audio_processes");
    yyjson_mut_obj_add_int(doc, root, "count", (int64_t)written);

    yyjson_mut_val *array = yyjson_mut_arr(doc);
    for (int i = 0; i < written; i++) {
        const whispr_audio_process_t *p = &procs[i];
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, item, "pid", (int64_t)p->pid);
        /* 同上：值必须复制进 doc，不能依赖 p 的生命周期 */
        yyjson_mut_obj_add_strcpy(doc, item, "name", p->name);
        yyjson_mut_obj_add_strcpy(doc, item, "bundle_id", p->bundle_id);
        yyjson_mut_obj_add_bool(doc, item, "is_running_output", p->is_running_output);
        yyjson_mut_arr_append(array, item);
    }
    yyjson_mut_obj_add_val(doc, root, "processes", array);

    add_system_audio_status(doc, root, NULL);

    (void)whispr_ipc_send_doc(client, doc);

    yyjson_mut_doc_free(doc);
    free(procs);
}

/* ============================== 命令：start / pause / resume / stop ============================== */

/*
 * 返回 s[0..len) 中最长的“完整合法 UTF-8 前缀”字节数。
 *
 * 严格校验首字节范围 + 后续 0x80..0xBF 续字节（含 overlong / surrogate /
 * > U+10FFFF 拒绝）。hotwords_text 拿到容量上限被硬截断时，用它回退到
 * 完整码点边界：绝不把半个多字节字符交给 Whisper prompt / Qwen3 hotwords
 * （残缺字节会被 tokenizer 当成乱码词）。
 */
static size_t hotwords_utf8_safe_prefix(const char *s, size_t len)
{
    size_t i = 0;
    size_t last = 0;
    while (i < len) {
        const unsigned char c0 = (unsigned char)s[i];
        size_t n = 0;
        if (c0 < 0x80) {
            n = 1;
        } else if (c0 >= 0xC2 && c0 <= 0xDF) {
            n = 2;
        } else if (c0 >= 0xE0 && c0 <= 0xEF) {
            n = 3;
        } else if (c0 >= 0xF0 && c0 <= 0xF4) {
            n = 4;
        } else {
            return last;            /* 非法首字节（含孤立续字节）：停在上一个边界 */
        }
        if (i + n > len) {
            return last;            /* 尾部残缺序列 */
        }
        for (size_t k = 1; k < n; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) {
                return last;        /* 续字节不合法 */
            }
        }
        if (n == 3) {
            const unsigned char c1 = (unsigned char)s[i + 1];
            if ((c0 == 0xE0 && c1 < 0xA0) || (c0 == 0xED && c1 >= 0xA0)) {
                return last;        /* overlong / UTF-16 surrogate */
            }
        } else if (n == 4) {
            const unsigned char c1 = (unsigned char)s[i + 1];
            if ((c0 == 0xF0 && c1 < 0x90) || (c0 == 0xF4 && c1 >= 0x90)) {
                return last;        /* overlong / > U+10FFFF */
            }
        }
        i += n;
        last = i;
    }
    return last;
}

/*
 * 解析 start / transcribe_file 的 "hotwords" 字段并同时填好两份表示：
 *   cfg.hotwords_text  原串（逗号/顿号/换行分隔都接受），供 Whisper 拼
 *                      initial_prompt 与后续术语后处理使用
 *   cfg.hotwords[]     拆好的词表（去掉前后空白、去重、截断到上限）
 *
 * 值可以是单个字符串（"张三, Kubernetes, Emacs"）或字符串数组
 * （["张三","Kubernetes"]）—— Emacs 侧两种写法都能用。
 */
static void session_set_hotwords(whispr_session_t *s, const char *text)
{
    s->cfg.hotwords_text[0] = '\0';
    s->cfg.hotword_count    = 0;
    if (text == NULL) {
        return;
    }

    size_t o = 0;
    for (size_t i = 0; text[i] != '\0' && o + 1 < sizeof(s->cfg.hotwords_text); i++) {
        unsigned char c = (unsigned char)text[i];
        /* 顿号 "、"（E3 80 81）与换行/制表都归一化成逗号分隔符 */
        if (c == 0xE3 && (unsigned char)text[i + 1] == 0x80
            && (unsigned char)text[i + 2] == 0x81) {
            s->cfg.hotwords_text[o++] = ',';
            i += 2;
            continue;
        }
        if (c == '\n' || c == '\r' || c == '\t' || c == '|') {
            c = ',';
        }
        s->cfg.hotwords_text[o++] = (char)c;
    }
    /* 容量边界安全收口：上面是逐字节拷贝，撑满缓冲时可能把最后一个多字节
     * 字符切成两半。回退到完整 UTF-8 码点边界，绝不留下残字节。 */
    o = hotwords_utf8_safe_prefix(s->cfg.hotwords_text, o);
    s->cfg.hotwords_text[o] = '\0';

    /* 拆词：逗号 / 分号 / 空白都算分隔 */
    size_t cursor = 0;
    while (cursor < o && s->cfg.hotword_count < WHISPR_HOTWORDS_MAX) {
        while (cursor < o) {
            unsigned char c = (unsigned char)s->cfg.hotwords_text[cursor];
            if (c == ',' || c == ';' || c == ' ' || c == '\t') {
                cursor++;
                continue;
            }
            break;
        }
        size_t start = cursor;
        while (cursor < o) {
            unsigned char c = (unsigned char)s->cfg.hotwords_text[cursor];
            if (c == ',' || c == ';' || c == ' ' || c == '\t') {
                break;
            }
            cursor++;
        }
        size_t len = cursor - start;
        if (len == 0) {
            continue;
        }
        if (len >= sizeof(s->cfg.hotwords[0])) {
            len = sizeof(s->cfg.hotwords[0]) - 1;
        }
        /* 单热词 63 字节硬上限同样可能把多字节字符切成两半：回退到完整
         * UTF-8 码点边界；切完一个字都不剩（整段是残序列）就跳过该词条。 */
        len = hotwords_utf8_safe_prefix(s->cfg.hotwords_text + start, len);
        if (len == 0) {
            continue;
        }
        char word[sizeof(s->cfg.hotwords[0])];
        memcpy(word, s->cfg.hotwords_text + start, len);
        word[len] = '\0';

        bool dup = false;
        for (size_t k = 0; k < s->cfg.hotword_count; k++) {
            if (strcmp(s->cfg.hotwords[k], word) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            snprintf(s->cfg.hotwords[s->cfg.hotword_count],
                     sizeof(s->cfg.hotwords[0]), "%s", word);
            s->cfg.hotword_count++;
        }
    }
}

/* 从请求里取 hotwords（字符串或字符串数组），拼成一行可解析的文本 */
static void session_hotwords_from_request(whispr_session_t *s,
                                          const whispr_ipc_request_t *req)
{
    const yyjson_val *field = whispr_ipc_request_field(req, "hotwords");
    if (field == NULL) {
        return;     /* 没带就保留上次的：热词是用户偏好，不是一次性开关 */
    }

    if (yyjson_is_str(field)) {
        session_set_hotwords(s, yyjson_get_str(field));
        return;
    }

    if (yyjson_is_arr(field)) {
        char joined[WHISPR_TEXT_MAX];
        size_t o = 0;
        joined[0] = '\0';
        yyjson_val *item = NULL;
        yyjson_arr_iter iter = yyjson_arr_iter_with(field);
        while ((item = yyjson_arr_iter_next(&iter)) != NULL) {
            if (!yyjson_is_str(item)) {
                continue;
            }
            const char *w = yyjson_get_str(item);
            if (w == NULL || w[0] == '\0') {
                continue;
            }
            if (o > 0 && o + 1 < sizeof(joined)) {
                joined[o++] = ',';
            }
            for (size_t i = 0; w[i] != '\0' && o + 1 < sizeof(joined); i++) {
                joined[o++] = w[i];
            }
        }
        joined[o] = '\0';
        session_set_hotwords(s, joined);
        return;
    }

    /* 其它类型（null/数字…）：按“显式清空”处理 */
    session_set_hotwords(s, NULL);
}

/* 请求里的 hotwords 是否被显式清空（空串 / 空数组 / null / 非字符串） */
static bool request_hotwords_cleared(const whispr_ipc_request_t *req)
{
    const yyjson_val *field = whispr_ipc_request_field(req, "hotwords");
    if (field == NULL) {
        return false;
    }
    if (yyjson_is_str(field)) {
        const char *v = yyjson_get_str(field);
        return v == NULL || v[0] == '\0';
    }
    if (yyjson_is_arr(field)) {
        return yyjson_arr_size(field) == 0;
    }
    return true;
}

/*
 * 可选 hotwords_file：显式传入优先；否则若 ~/.whispr/hotwords.txt 存在且
 * hotwords 未被显式清空，自动填入配置。V3-1 起真流式预览引擎固定
 * greedy_search，不再加载该热词文件（字段保留兼容）。
 */
static void session_apply_hotwords_file(whispr_session_t *s,
                                        const whispr_ipc_request_t *req)
{
    const yyjson_val *field = whispr_ipc_request_field(req, "hotwords_file");
    if (field != NULL) {
        if (yyjson_is_str(field)) {
            const char *v = yyjson_get_str(field);
            if (v != NULL && v[0] != '\0') {
                snprintf(s->cfg.hotwords_file, sizeof(s->cfg.hotwords_file),
                         "%s", v);
            } else {
                s->cfg.hotwords_file[0] = '\0';
            }
        } else {
            s->cfg.hotwords_file[0] = '\0';
        }
        return;
    }
    s->cfg.hotwords_file[0] = '\0';
    if (request_hotwords_cleared(req)) {
        return;
    }
    char expanded[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/hotwords.txt", expanded,
                           sizeof(expanded)) != WHISPR_OK) {
        return;
    }
    struct stat st;
    if (stat(expanded, &st) == 0 && S_ISREG(st.st_mode)
        && access(expanded, R_OK) == 0) {
        snprintf(s->cfg.hotwords_file, sizeof(s->cfg.hotwords_file),
                 "%s", expanded);
    }
}

/* 把 V4 的三态远场设置收敛成本次会话实际生效的布尔值 */
static bool session_effective_farfield(const whispr_config_t *cfg)
{
    if (cfg == NULL) {
        return false;
    }
    switch (cfg->farfield_agc) {
    case WHISPR_FARFIELD_ON:
        return true;
    case WHISPR_FARFIELD_OFF:
        return false;
    case WHISPR_FARFIELD_AUTO:
    default:
        /* auto：仅线下圆桌远场默认开；听写/线上默认关，保证 V3 行为零偏移 */
        return cfg->meeting_mode == WHISPR_MEETING_OFFLINE;
    }
}

/* 从请求里取可选字段覆盖 cfg（只影响后续的 start） */
static void apply_start_options(whispr_session_t *s, const whispr_ipc_request_t *req)
{
    const char *value = NULL;

    /*
     * V4：单次会话选项硬复位。start 开头无条件回到默认值，防止上一次
     * 线下会议（offline + 远场）或者 system_audio 设置泄漏到下一次
     * whispr-dictate。与 V3 一致的字段（engine/lang/hotwords 等）不在此列。
     */
    s->cfg.meeting_mode     = WHISPR_MEETING_DICTATION;
    s->cfg.farfield_agc     = WHISPR_FARFIELD_AUTO;
    s->cfg.voice_processing = false;
    s->farfield_active      = false;

    /* 这两个开关是“每次 start 显式决定”的：请求里没带就回到关闭，
     * 避免上一次会议的原声路径 / 系统内录设置泄漏到下一次听写。 */
    s->cfg.save_audio_path[0] = '\0';
    s->cfg.system_audio      = false;
    s->cfg.system_audio_pid  = 0;

    value = whispr_ipc_request_str_field(req, "engine");
    if (value != NULL) {
        if (strcmp(value, "whisper") == 0) {
            s->cfg.engine = WHISPR_ENGINE_WHISPER;
        } else if (strcmp(value, "sensevoice") == 0) {
            s->cfg.engine = WHISPR_ENGINE_SENSEVOICE;
        } else if (strcmp(value, "firered") == 0) {
            s->cfg.engine = WHISPR_ENGINE_FIRERED;
        } else if (strcmp(value, "apple") == 0) {
            s->cfg.engine = WHISPR_ENGINE_APPLE;
        } else if (strcmp(value, "qwen3") == 0) {
            /* V5：第 5 引擎（自带中英标点，不挂外部标点器；也不挂 FireRed
             * 的流式预览器 —— 下面 session_online_preview 只认 firered）。 */
            s->cfg.engine = WHISPR_ENGINE_QWEN3;
        }
    }

    value = whispr_ipc_request_str_field(req, "lang");
    if (value != NULL) {
        if (strcmp(value, "zh") == 0) {
            s->cfg.lang = WHISPR_LANG_ZH;
        } else if (strcmp(value, "en") == 0) {
            s->cfg.lang = WHISPR_LANG_EN;
        } else if (strcmp(value, "auto") == 0) {
            s->cfg.lang = WHISPR_LANG_AUTO;
        }
    }

    value = whispr_ipc_request_str_field(req, "mic_uid");
    if (value != NULL) {
        snprintf(s->cfg.mic_uid, sizeof(s->cfg.mic_uid), "%s", value);
    }

    /* 热词 / 术语表（M3）：Whisper 进 initial_prompt，SenseVoice 侧留给后处理 */
    session_hotwords_from_request(s, req);
    session_apply_hotwords_file(s, req);

    value = whispr_ipc_request_str_field(req, "save_audio_path");
    if (value != NULL) {
        snprintf(s->cfg.save_audio_path, sizeof(s->cfg.save_audio_path), "%s", value);
    }

    const yyjson_val *field = NULL;

    /* 默认开启流式预览；显式传 false 时关闭。关闭后已加载的
     * online_preview 由 session_ensure_asr 在旧 stream 销毁之后统一释放。 */
    field = whispr_ipc_request_field(req, "streaming_preview");
    if (yyjson_is_bool(field)) {
        s->cfg.streaming_preview = yyjson_get_bool(field);
    } else {
        s->cfg.streaming_preview = true;
    }

    /* system_audio: true / false / 目标 App PID（>0 时定向捕获单个进程）。
     * 每次都显式重置，避免上一次会议的设置泄漏到这一次听写。 */
    field = whispr_ipc_request_field(req, "system_audio");
    if (yyjson_is_bool(field)) {
        s->cfg.system_audio = yyjson_get_bool(field);
        if (!s->cfg.system_audio) {
            s->cfg.system_audio_pid = 0;
        }
    } else if (yyjson_is_int(field)) {
        int pid = (int)yyjson_get_sint(field);
        s->cfg.system_audio_pid = pid > 0 ? pid : 0;
        s->cfg.system_audio     = pid > 0;
    }

    field = whispr_ipc_request_field(req, "system_audio_pid");
    if (yyjson_is_int(field)) {
        int pid = (int)yyjson_get_sint(field);
        s->cfg.system_audio_pid = pid > 0 ? pid : 0;
        s->cfg.system_audio     = pid > 0;
    }

    field = whispr_ipc_request_field(req, "level_hz");
    if (yyjson_is_int(field)) {
        int hz = (int)yyjson_get_sint(field);
        if (hz > 0 && hz <= 100) {
            s->cfg.level_hz = hz;
        }
    }

    field = whispr_ipc_request_field(req, "vad_threshold");
    if (yyjson_is_num(field)) {
        double v = yyjson_get_num(field);
        if (v > 0.0 && v <= 1.0) {
            s->cfg.vad.vad_threshold = (float)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_min_silence_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 50 && v <= 5000) {
            s->cfg.vad.vad_min_silence_ms = (int)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_min_speech_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 0 && v <= 5000) {
            s->cfg.vad.vad_min_speech_ms = (int)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_max_speech_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 1000 && v <= 120000) {
            s->cfg.vad.vad_max_speech_ms = (int)v;
        }
    }

    /*
     * ---- V4：会议场景（meeting_mode）----
     * 必须先于 farfield 推导，因为它决定 auto 的语义。system_audio 已经
     * 在上面解析完，因此缺省推导可以放心用 system_audio ? online : dictation。
     */
    bool mode_given = false;
    value = whispr_ipc_request_str_field(req, "meeting_mode");
    if (value != NULL) {
        if (strcmp(value, "dictation") == 0) {
            s->cfg.meeting_mode = WHISPR_MEETING_DICTATION;
            mode_given = true;
        } else if (strcmp(value, "offline") == 0) {
            s->cfg.meeting_mode = WHISPR_MEETING_OFFLINE;
            mode_given = true;
        } else if (strcmp(value, "online") == 0) {
            s->cfg.meeting_mode = WHISPR_MEETING_ONLINE;
            mode_given = true;
        }
    }
    if (!mode_given) {
        s->cfg.meeting_mode = (s->cfg.system_audio || s->cfg.system_audio_pid > 0)
                                  ? WHISPR_MEETING_ONLINE
                                  : WHISPR_MEETING_DICTATION;
    }

    /*
     * 线下圆桌硬短路：强制 system_audio = false。
     * session_start 因此绝不会创建 CATapDescription / 私有 AggregateDevice /
     * mixer，也不会触发系统音频录制权限与菜单栏紫点；会议 WAV 由 audio_mic
     * 直录单麦（高通后）流写入磁盘，说话人全交给 CAM++ 公平聚类。
     */
    if (s->cfg.meeting_mode == WHISPR_MEETING_OFFLINE) {
        s->cfg.system_audio     = false;
        s->cfg.system_audio_pid = 0;
    }

    /* farfield_agc：bool 或 "auto"（缺省 auto 仅在 offline 下生效） */
    field = whispr_ipc_request_field(req, "farfield_agc");
    if (yyjson_is_bool(field)) {
        s->cfg.farfield_agc = yyjson_get_bool(field) ? WHISPR_FARFIELD_ON
                                                     : WHISPR_FARFIELD_OFF;
    } else if (yyjson_is_str(field)) {
        const char *v = yyjson_get_str(field);
        if (v != NULL && strcmp(v, "auto") == 0) {
            s->cfg.farfield_agc = WHISPR_FARFIELD_AUTO;
        } else if (v != NULL
                   && (strcmp(v, "true") == 0 || strcmp(v, "on") == 0)) {
            s->cfg.farfield_agc = WHISPR_FARFIELD_ON;
        } else if (v != NULL
                   && (strcmp(v, "false") == 0 || strcmp(v, "off") == 0)) {
            s->cfg.farfield_agc = WHISPR_FARFIELD_OFF;
        }
    }

    /* 可选 VoiceProcessingIO 采集后端（默认 false = 轻量 miniaudio AUHAL） */
    field = whispr_ipc_request_field(req, "voice_processing");
    if (yyjson_is_bool(field)) {
        s->cfg.voice_processing = yyjson_get_bool(field);
    }

    s->farfield_active = session_effective_farfield(&s->cfg);
}

/*
 * 系统音频打不开时的**非致命**通知：会议降级为纯麦克风，但把原因如实
 * 告诉客户端（Emacs 把它显成一条提示，而不是把整场会议判死）。
 */
static void emit_system_audio_unavailable(whispr_session_t *s, whispr_error_t rc,
                                          const char *why)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "status");
    yyjson_mut_obj_add_str(doc, root, "state", "system_audio_unavailable");
    yyjson_mut_obj_add_str(doc, root, "code", whispr_error_str(rc));
    yyjson_mut_obj_add_str(doc, root, "message",
                           (why != NULL && why[0] != '\0')
                               ? why
                               : "系统音频内录不可用，本次只录麦克风");
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/*
 * GTCRN 降噪 VAD 侧链：模型存在时自动启用，缺失/加载失败时静默降级为无降噪。
 * 只影响 VAD 判定，ASR/声纹仍拿原始未降噪音频（见 streaming.c）。
 */
static void session_enable_denoiser(whispr_session_t *s, whispr_stream_t *stream)
{
    if (s == NULL || stream == NULL) {
        return;
    }
    if (s->denoiser_cache == NULL) {
        char raw[WHISPR_PATH_MAX];
        char path[WHISPR_PATH_MAX];
        snprintf(raw, sizeof(raw), "%s/denoiser/gtcrn_simple.onnx", s->cfg.models_dir);
        if (whispr_expand_path(raw, path, sizeof(path)) != WHISPR_OK) {
            return;
        }
        if (access(path, R_OK) != 0) {
            return;
        }
        s->denoiser_cache = whispr_denoiser_create(path, WHISPR_SAMPLE_RATE);
        if (s->denoiser_cache == NULL) {
            return;
        }
    }
    whispr_denoiser_reset(s->denoiser_cache);
    /* 借用指针：生命周期归 session 的 denoiser_cache 所有 */
    whispr_stream_set_denoiser(stream, s->denoiser_cache);
}

/*
 * 开流。权限检查必须排在**最前面**：
 *   denied / restricted -> 直接 error 事件并返回，绝不打开设备（否则就是
 *   静默录一段全零音频，用户以为在转写其实什么都没发生）。
 */
static whispr_error_t session_start(whispr_session_t *s, const whispr_ipc_request_t *req,
                                    const char **detail)
{
    *detail = NULL;

    whispr_perm_status_t perm = whispr_mac_mic_permission();
    if (perm == WHISPR_PERM_NOT_DETERMINED && s->run_mode == WHISPR_RUN_SOCKET) {
        perm = whispr_mac_request_mic_permission();
    }
    if (perm == WHISPR_PERM_DENIED || perm == WHISPR_PERM_RESTRICTED) {
        *detail = (perm == WHISPR_PERM_DENIED)
                      ? "麦克风权限被拒绝：请到「系统设置 > 隐私与安全性 > 麦克风」勾选 WhisperCore，然后重新 start"
                      : "麦克风被系统策略限制（家长控制 / MDM），无法开录";
        return WHISPR_ERR_PERM_MIC;
    }

    /* 先停麦并销毁旧 stream/mixer（join 消费线程），再修改 cfg：
     * apply_start_options 与后续的 session_ensure_asr 都可能释放
     * 仍被旧 stream / mic 线程借用的 online_preview 等资源。 */
    session_teardown_audio(s);

    if (req != NULL) {
        apply_start_options(s, req);
    }

    /* V2-4：每场会话重置临时簇并重新加载持久化注册声纹。模型缺失时静默降级。 */
    if (session_ensure_diarizer(s) != NULL) {
        (void)whispr_diarizer_reset_session(s->diarizer);
    }

    whispr_error_t rc = session_ensure_asr(s);
    if (rc != WHISPR_OK) {
        *detail = engine_load_hint(s->cfg.engine);
        return rc;
    }

    /* VAD：进程级复用，每次使用前 clear 掉上一次的语音/静音状态。
     * V5-2a：本次会话的有效 VAD 参数可能因会议场景而不同（滑动阈值 /
     * 静音时长），与缓存创建时不一致就重建，避免参数残留。 */
    whispr_vad_config_t vad_eff;
    whispr_stream_tuning_t cut_tuning;
    session_resolve_cut_profile(&s->cfg, &vad_eff, &cut_tuning);
    /* V5-2b：本次会话的 VAD 模型路径（默认仍是 silero_vad.onnx，
     * 只有显式 vad_backend / WHISPR_VAD_BACKEND=ten 且模型存在时才切换）。 */
    char vad_model[WHISPR_PATH_MAX];
    session_resolve_vad_model_path(&s->cfg,
                                   req != NULL
                                       ? whispr_ipc_request_str_field(req, "vad_backend")
                                       : NULL,
                                   vad_model, sizeof(vad_model));
    if (session_ensure_vad(s, &vad_eff, vad_model) == NULL) {
        *detail = "Silero VAD 加载失败（~/.whispr/models/silero_vad.onnx）";
        return WHISPR_ERR_MODEL_LOAD;
    }

    whispr_vad_iface_t iface = whispr_vad_iface(s->vad_cache);
    s->stream = whispr_stream_create(s->asr, &iface, &vad_eff);
    if (s->stream == NULL) {
        session_teardown_audio(s);
        *detail = "滑窗调度器初始化失败（内存不足？）";
        return WHISPR_ERR_OOM;
    }
    /* 会议模式：对话级切句画像（12 s / 320 ms 软切、240 ms tail）。
     * 听写模式**不调** set_tuning：保持 whispr_stream_create 的默认值
     * （8 s / 200 ms / 100 ms tail）与 Local Agreement 配置逐字不变。 */
    if (s->cfg.meeting_mode != WHISPR_MEETING_DICTATION) {
        whispr_stream_set_tuning(s->stream, &cut_tuning);
    }
    whispr_stream_set_event_fn(s->stream, on_stream_event, s);
    /* 会议模式 + CAM++ 就绪：句内停顿谷说话人换轮拆分子回调 */
    session_mount_turn_splitter(s, s->stream);
    /* 本次会话生效的远场开关同步给滑窗调度器（VAD 预增益 + 句末均衡） */
    whispr_stream_set_farfield_agc(s->stream, s->farfield_active);
    if (s->cfg.engine == WHISPR_ENGINE_FIRERED && s->cfg.streaming_preview) {
        whispr_online_asr_t *preview = session_online_preview(s);
        if (preview != NULL) {
            whispr_stream_set_online_preview(s->stream, preview);
        }
    }
    session_enable_denoiser(s, s->stream);

    /* ---- 可选：系统音频内录 + 双流弹性混音（M2-B） ----
     * 麦克风是主时钟，系统音频只被 mixer 弹性消费。
     * 任一步失败都降级为纯麦克风（发出非致命 status），不把整场会议判死。
     *
     * 线下圆桌（offline）在这里**硬短路**：即使调用方误传了 system_audio，
     * apply_start_options 已将其强制清零；这里再显式判一次，保证不进任何
     * CATap / AggregateDevice / mixer 代码（菜单栏紫点与系统开销全部为 0）。 */
    bool offline_roundtable = (s->cfg.meeting_mode == WHISPR_MEETING_OFFLINE);
    if (!offline_roundtable
        && (s->cfg.system_audio || s->cfg.system_audio_pid > 0)) {
        whispr_sys_audio_config_t scfg;
        memset(&scfg, 0, sizeof(scfg));
        scfg.target_pid = s->cfg.system_audio_pid;

        s->sys = whispr_sys_audio_create(&scfg);
        if (s->sys == NULL) {
            session_teardown_audio(s);
            *detail = "系统音频采集器初始化失败（内存不足？）";
            return WHISPR_ERR_OOM;
        }

        rc = whispr_sys_audio_start(s->sys);
        if (rc != WHISPR_OK) {
            emit_system_audio_unavailable(s, rc, whispr_sys_audio_detail(s->sys));
            whispr_sys_audio_stop(s->sys);
            whispr_sys_audio_destroy(s->sys);
            s->sys = NULL;
        }
    }

    if (s->sys != NULL) {
        whispr_mixer_config_t mcfg;
        whispr_mixer_config_defaults(&mcfg);
        mcfg.sys_read     = session_sys_read;
        mcfg.sys_read_ctx = s;
        mcfg.save_audio_path = s->cfg.save_audio_path[0] != '\0'
                                   ? s->cfg.save_audio_path
                                   : NULL;

        whispr_error_t mix_rc = WHISPR_OK;
        s->mixer = whispr_mixer_create(&mcfg, &mix_rc);
        if (s->mixer == NULL) {
            emit_system_audio_unavailable(
                s, mix_rc, "混音器 / WAV 初始化失败，已降级为纯麦克风");
            whispr_sys_audio_stop(s->sys);
            whispr_sys_audio_destroy(s->sys);
            s->sys = NULL;
        }
    }

    /* 混音输出缓冲：麦克风主时钟一块最大 100 ms（1600 帧），给足余量 */
    s->mix_cap = 4096;
    s->mix_buf = (float *)malloc(s->mix_cap * sizeof(float));
    if (s->mix_buf == NULL) {
        session_teardown_audio(s);
        *detail = "混音缓冲区分配失败（内存不足？）";
        return WHISPR_ERR_OOM;
    }
    s->prev_speaker[0] = '\0';
    s->mic_muted       = false;
    s->sys_muted       = false;

    /* 混音时 WAV 由 mixer 写（最终混音）；纯麦克风时才由 mic 层写。 */
    whispr_config_t mic_cfg = s->cfg;
    if (s->mixer != NULL) {
        mic_cfg.save_audio_path[0] = '\0';
    }

    s->mic = whispr_mic_create(&mic_cfg);
    if (s->mic == NULL) {
        session_teardown_audio(s);
        *detail = "采集器初始化失败（内存不足？）";
        return WHISPR_ERR_OOM;
    }

    rc = whispr_mic_start(s->mic, on_mic_block, on_mic_level, s);
    if (rc != WHISPR_OK) {
        session_teardown_audio(s);
        switch (rc) {
        case WHISPR_ERR_PERM_MIC:
            *detail = "麦克风权限不足，拒绝开录";
            break;
        case WHISPR_ERR_AUDIO_DEVICE:
            *detail = "找不到指定麦克风（uid 可能已失效），请重新 list_devices";
            break;
        default:
            *detail = "无法打开麦克风设备";
            break;
        }
        return rc;
    }

    s->running = true;
    s->paused  = false;
    whispr_mic_set_farfield(s->mic, s->farfield_active);
    whispr_mic_set_muted(s->mic, s->mic_muted);
    whispr_ipc_server_set_busy(s->srv, true);

    /*
     * 防休眠 / 防 App Nap 守护：录音期间阻止空闲休眠（长会议尤其重要）。
     * 必须在发 started 之前拿到；之后 pause 释放 / resume 重获。
     */
    s->power_guard = whispr_mac_power_guard_acquire(
        "emacs-whispr active audio recording");

    /* 一条信息量足够的 started 事件：设备名 + 原生采样率便于排查重采样 */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc != NULL) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "status");
        yyjson_mut_obj_add_str(doc, root, "state", "started");
        yyjson_mut_obj_add_str(doc, root, "engine", s->asr != NULL ? s->asr->name : "");
        yyjson_mut_obj_add_bool(doc, root, "sliding_window",
                                s->asr != NULL && s->asr->sliding_window);
        yyjson_mut_obj_add_int(doc, root, "hotwords", (int64_t)s->cfg.hotword_count);
        yyjson_mut_obj_add_str(doc, root, "device", whispr_mic_device_name(s->mic));
        yyjson_mut_obj_add_int(doc, root, "native_sample_rate",
                               (int64_t)whispr_mic_native_sample_rate(s->mic));
        yyjson_mut_obj_add_int(doc, root, "sample_rate", WHISPR_SAMPLE_RATE);
        yyjson_mut_obj_add_bool(doc, root, "paused", false);
        yyjson_mut_obj_add_bool(doc, root, "denoiser",
                                whispr_stream_has_denoiser(s->stream));
        yyjson_mut_obj_add_bool(doc, root, "streaming_preview",
                                s->cfg.streaming_preview);
        yyjson_mut_obj_add_bool(doc, root, "diarizer", s->diarizer != NULL);
        yyjson_mut_obj_add_bool(doc, root, "system_audio", s->mixer != NULL);
        yyjson_mut_obj_add_str(doc, root, "audio",
                               s->mixer != NULL
                                   ? whispr_mixer_audio_path(s->mixer)
                                   : s->cfg.save_audio_path);
        yyjson_mut_obj_add_bool(doc, root, "mic_muted", s->mic_muted);
        yyjson_mut_obj_add_bool(doc, root, "sys_muted", s->sys_muted);
        /* V4 回显：实际的会议场景 / 远场 / 可选采集后端 / 系统麦克风模式 */
        yyjson_mut_obj_add_str(doc, root, "meeting_mode",
                               whispr_meeting_mode_str(s->cfg.meeting_mode));
        yyjson_mut_obj_add_bool(doc, root, "farfield_agc", s->farfield_active);
        yyjson_mut_obj_add_bool(doc, root, "voice_processing",
                                s->cfg.voice_processing);
        yyjson_mut_obj_add_str(doc, root, "mic_mode",
                               whispr_mic_mode_str(whispr_mac_active_mic_mode()));
        post_doc(s, doc);
        yyjson_mut_doc_free(doc);
    }

    /*
     * 硬件监控必须在 started 之后才启动：否则首条 warning 可能早于
     * started 到达，被客户端初始化状态冲掉（blueprint 2.3 时序约束）。
     */
    if (s->srv != NULL) {
        whispr_hw_monitor_config_t mcfg;
        memset(&mcfg, 0, sizeof(mcfg));
        mcfg.zero_run_ms      = hw_snapshot_zero_ms;
        mcfg.valid_run_ms     = hw_snapshot_valid_ms;
        mcfg.transport        = hw_snapshot_transport;
        mcfg.paused_or_muted  = hw_snapshot_paused_or_muted;
        mcfg.on_warning       = on_hw_warning;
        mcfg.ctx              = s;
        mcfg.is_meeting       = (s->cfg.meeting_mode != WHISPR_MEETING_DICTATION);
        mcfg.interval_ms      = 500;
        mcfg.first_check_ms   = 250;
        s->hw_monitor = whispr_mac_hw_monitor_start(&mcfg);
    }
    return WHISPR_OK;
}

static void session_stop(whispr_session_t *s)
{
    if (s->mic != NULL) {
        /* 先关闸并等消费线程退出 on_block，再 stop（stop 自己也会 join，
         * 这里多一道同步是为了让逻辑在任何调用顺序下都成立） */
        whispr_mic_pause_and_sync(s->mic);
        whispr_mic_stop(s->mic);
    }
    if (s->stream != NULL && s->running) {
        /* 把缓冲区里剩下的语音收尾成 final（stop 也绝不丢最后一句话） */
        (void)whispr_stream_flush(s->stream);
    }
    session_teardown_audio(s);
}

/* ============================== 命令：transcribe_file ============================== */


/* ==========================================================================
 * 离线 transcribe_file 的生产者/消费者流水线（V4-3 R2，RTF 达标）
 *
 * 60 s 文件的串行流水线耗时 ≈ GTCRN 侧链 2.58 s + ANE 转写 1.67 s + CAM++
 * 0.43 s + 标点 0.09 s + Silero 0.15 s ≈ 4.9 s，全部串行相加。可是「GTCRN 侧链」
 * （只看 VAD，纯 CPU）与「ANE 转写 + 声纹」（神经引擎 / 独立 ONNX）之间没有任何
 * 数据依赖：侧链 k+1 完全可以在消费者线程转写句 k 的时候算完。
 *
 * 于是把解码+侧链放到生产者线程，VAD 切句 + ASR + 声纹留在消费者线程（主线程），
 * 中间用一个有界环形队列传递 (raw, side) 对。**VAD 窗口序列、送进 s->utt 的样点、
 * ASR 入参都与单线程路径逐样点一致**，只是执行重叠了，输出文本不变。
 * ========================================================================== */

/* 生产者解码+降噪批次：200 ms（3200 帧 @16 kHz）。GTCRN 的每调用开销在
 * 100 ms 批次上占比很高（实测 RTF 0.043 vs 0.033@300ms）；VAD 仍按 512 样点
 * 窗口切分，送进 s->utt 的样点与 1600 帧批次完全相同。 */
#define TF_CHUNK_FRAMES 4800
/* 环形队列深度：64 × 100 ms = 6.4 s 预读，足够覆盖一次最长句的 ANE 转写 */
#define TF_QUEUE_SLOTS  64

typedef struct {
    float  *raw;        /* 原始 PCM（送 s->utt / ASR / 声纹） */
    float  *side;       /* VAD 侧链（远端预增益 + GTCRN 降噪） */
    size_t  len;
} tf_slot_t;

typedef struct {
    whispr_stream_t   *stream;
    const char        *path;
    bool               farfield;
    /* V5-1b：本文件是否还需要 Stage-A 100 Hz 高通（探针判定，见
     * tf_probe_apply_hpf）。false 表示该 WAV 已经过实时采集端的高通，
     * 再滤一次只会引入多余的相位移动与低频衰减。 */
    bool               apply_hpf;
    ma_decoder_config  dcfg;

    tf_slot_t          slots[TF_QUEUE_SLOTS];
    size_t             head;             /* 消费者取 */
    size_t             tail;             /* 生产者放 */
    size_t             count;
    bool               producer_done;
    bool               abort;            /* 调用方放弃本次转写：生产者尽快退出 */
    whispr_error_t     producer_rc;

    pthread_mutex_t    mu;
    pthread_cond_t     not_empty;
    pthread_cond_t     not_full;
} tf_pipe_t;

/*
 * V5-1b：解码前的低频能量探针 —— 判断这个文件是否已经做过 Stage-A 100 Hz
 * 高通（已做过就跳过二次 HPF，保住低频相位与能量）。
 *
 * 做法：用**独立的临时解码器**扫开场最多 30 s，取第一段非静音（100 ms 帧
 * RMS >= 0.004）起的最多 2 s 真实音频，交给
 * whispr_farfield_should_apply_hpf() 算 20~60 Hz / 100~400 Hz 能量比。
 * 探针解码器用完立即销毁，生产者线程与串行兜底路径的首块数据完全不受影响；
 * 探针失败（打不开 / 分配失败）一律返回 true，保持 V4 的原有行为。
 */
static bool tf_probe_apply_hpf(const char *path, const ma_decoder_config *dcfg)
{
    if (path == NULL || dcfg == NULL) {
        return true;
    }
    const int    sr  = WHISPR_SAMPLE_RATE;
    const size_t cap = (size_t)sr * 30u;      /* 开场最多 30 s 探针扫描 */
    float *buf = (float *)malloc(cap * sizeof(float));
    if (buf == NULL) {
        return true;
    }
    ma_decoder dec;
    if (ma_decoder_init_file(path, dcfg, &dec) != MA_SUCCESS) {
        free(buf);
        return true;
    }

    size_t total = 0;
    while (total < cap) {
        ma_uint64 want = (ma_uint64)(cap - total);
        if (want > 8192u) {
            want = 8192u;
        }
        ma_uint64 got = 0;
        const ma_result mr = ma_decoder_read_pcm_frames(&dec, buf + total, want,
                                                        &got);
        total += (size_t)got;
        if (got == 0 || mr != MA_SUCCESS) {
            break;
        }
    }
    ma_decoder_uninit(&dec);

    bool apply = true;
    if (total > 0) {
        const size_t win = (size_t)sr / 10u;   /* 100 ms */
        size_t start = 0;
        bool   found = false;
        for (size_t off = 0; win > 0 && off + win <= total; off += win) {
            double sum = 0.0;
            for (size_t k = 0; k < win; k++) {
                const double v = (double)buf[off + k];
                sum += v * v;
            }
            if (sqrt(sum / (double)win) >= 0.004) {
                start = off;
                found = true;
                break;
            }
        }
        if (found) {
            size_t len = total - start;
            const size_t seg = (size_t)sr * 2u;
            if (len > seg) {
                len = seg;
            }
            apply = whispr_farfield_should_apply_hpf(buf + start, len, sr);
        }
    }
    free(buf);

    if (getenv("WHISPR_DEBUG") != NULL) {
        fprintf(stderr,
                "whisper-core: farfield Stage-A HPF %s（%s）\n",
                apply ? "启用" : "跳过：文件已含 100 Hz 高通", path);
    }
    return apply;
}

/* 生产者线程：解码 → （可选）Stage-A 高通 → 侧链计算 → 入队 */
static void *tf_producer_main(void *arg)
{
    tf_pipe_t *p = (tf_pipe_t *)arg;
    whispr_error_t rc = WHISPR_OK;
    ma_decoder decoder;
    bool opened = false;
    float *chunk = NULL;
    whispr_farfield_dsp_t hpf;
    memset(&hpf, 0, sizeof(hpf));

    if (ma_decoder_init_file(p->path, &p->dcfg, &decoder) != MA_SUCCESS) {
        rc = WHISPR_ERR_NOT_FOUND;
        goto done;
    }
    opened = true;
    chunk = (float *)malloc(TF_CHUNK_FRAMES * sizeof(float));
    if (chunk == NULL) {
        rc = WHISPR_ERR_OOM;
        goto done;
    }
    if (p->apply_hpf) {
        whispr_farfield_dsp_init(&hpf, WHISPR_SAMPLE_RATE);
    }
    for (;;) {
        ma_uint64 got = 0;
        ma_result mr = ma_decoder_read_pcm_frames(&decoder, chunk,
                                                 TF_CHUNK_FRAMES, &got);
        if (got == 0) {
            break;
        }
        if (p->apply_hpf) {
            whispr_farfield_hpf_process(&hpf, chunk, (size_t)got);
        }
        /* 先等一个空槽（只在锁内读写 count），再在锁外写入自己的槽位：
         * 槽位 tail 此时既不属于消费者也不属于填充区，独占安全。 */
        pthread_mutex_lock(&p->mu);
        while (p->count >= TF_QUEUE_SLOTS && !p->abort) {
            pthread_cond_wait(&p->not_full, &p->mu);
        }
        size_t slot = p->tail;
        bool aborted = p->abort;
        pthread_mutex_unlock(&p->mu);
        if (aborted) {
            rc = WHISPR_OK;          /* 调用方主动取消：不是错误 */
            goto done;
        }

        tf_slot_t *sl = &p->slots[slot];
        memcpy(sl->raw, chunk, (size_t)got * sizeof(float));
        rc = whispr_stream_compute_side(p->stream, sl->raw, (size_t)got,
                                       sl->side, TF_CHUNK_FRAMES);
        if (rc != WHISPR_OK) {
            goto done;               /* 侧链 OOM / 降噪失败：如实上报，不冒充 EOF */
        }
        sl->len = (size_t)got;

        pthread_mutex_lock(&p->mu);
        p->tail = (p->tail + 1) % TF_QUEUE_SLOTS;
        p->count++;
        pthread_cond_signal(&p->not_empty);
        pthread_mutex_unlock(&p->mu);

        if (mr != MA_SUCCESS && mr != MA_AT_END) {
            /* 中段硬读错误：绝不能当 EOF 处理 —— 那会把截断的文件伪装成
             * “正常转写完成”，客户端拿到的定稿数无声变少。 */
            rc = WHISPR_ERR_NOT_FOUND;
            fprintf(stderr, "whisper-core: 音频解码中断（%d），已转写部分保留\n",
                    (int)mr);
            goto done;
        }
    }

done:
    free(chunk);
    if (opened) {
        ma_decoder_uninit(&decoder);
    }
    if (getenv("WHISPR_DEBUG") != NULL) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        fprintf(stderr, "whisper-core: timing: producer_done        @%.3f s\n",
                (double)ts.tv_sec + (double)ts.tv_nsec / 1e9);
    }
    pthread_mutex_lock(&p->mu);
    p->producer_rc   = rc;
    p->producer_done = true;
    pthread_cond_signal(&p->not_empty);
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

/* 消费者侧：取一个槽（阻塞到有数据或生产者收尾）。返回 false = 流水线结束。 */
static bool tf_pipe_pop(tf_pipe_t *p, const tf_slot_t **out)
{
    pthread_mutex_lock(&p->mu);
    while (p->count == 0 && !p->producer_done && !p->abort) {
        pthread_cond_wait(&p->not_empty, &p->mu);
    }
    if (p->count == 0) {          /* 生产者已收尾 / 被取消且队列排空 */
        pthread_mutex_unlock(&p->mu);
        return false;
    }
    *out = &p->slots[p->head];
    pthread_mutex_unlock(&p->mu);
    return true;
}

/* 调用方放弃本次转写：通知生产者尽快退出（它在等空槽时必须能醒过来） */
static void tf_pipe_abort(tf_pipe_t *p)
{
    pthread_mutex_lock(&p->mu);
    p->abort = true;
    pthread_cond_broadcast(&p->not_full);
    pthread_cond_broadcast(&p->not_empty);
    pthread_mutex_unlock(&p->mu);
}

static void tf_pipe_release(tf_pipe_t *p)
{
    pthread_mutex_lock(&p->mu);
    p->head = (p->head + 1) % TF_QUEUE_SLOTS;
    p->count--;
    pthread_cond_signal(&p->not_full);
    pthread_mutex_unlock(&p->mu);
}

static whispr_ipc_reply_t cmd_transcribe_file(whispr_ipc_server_t *srv,
                                              whispr_ipc_client_t *client,
                                              whispr_session_t *s,
                                              const whispr_ipc_request_t *req)
{
    /* 阶段计时（仅 WHISPR_DEBUG）：transcribe_file 端到端耗时归因。
     * 入口打印一条 "timing:" 行，方便与上层 RTF 门禁直接对账。 */
    const bool timing = getenv("WHISPR_DEBUG") != NULL;
    double t_begin = 0.0, t_prev = 0.0;
    if (timing) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t_begin = t_prev = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
    }
#define TF_MARK(label)                                                          \
    do {                                                                        \
        if (timing) {                                                           \
            struct timespec _ts;                                                \
            clock_gettime(CLOCK_MONOTONIC, &_ts);                               \
            double _now = (double)_ts.tv_sec + (double)_ts.tv_nsec / 1e9;       \
            fprintf(stderr, "whisper-core: timing: %-22s %7.1f ms (sum %7.1f)\n", \
                    label, (_now - t_prev) * 1000.0, (_now - t_begin) * 1000.0); \
            t_prev = _now;                                                      \
        }                                                                       \
    } while (0)

    const char *path_arg = whispr_ipc_request_str_field(req, "path");
    if (path_arg == NULL || path_arg[0] == '\0') {
        whispr_ipc_send_error(client, "invalid_argument", "transcribe_file 需要 \"path\" 字段");
        return WHISPR_IPC_REPLY_OK;
    }

    if (s->running) {
        whispr_ipc_send_error(client, "busy",
                              "麦克风采集正在进行中，先 stop 再 transcribe_file");
        return WHISPR_IPC_REPLY_OK;
    }

    char path[WHISPR_PATH_MAX];
    if (whispr_expand_path(path_arg, path, sizeof(path)) != WHISPR_OK) {
        whispr_ipc_send_error(client, "invalid_argument", "path 过长或含不支持的 ~user 展开");
        return WHISPR_IPC_REPLY_OK;
    }

    apply_start_options(s, req);

    /*
     * V5-2a：transcribe_file 可选的 "meeting_mode"。
     * 只认 "dictation" | "offline" | "online"；**未传时硬默认为 dictation**，
     * 因此全部既有调用方（包括 gate-v4-farfield.sh / silence30）行为零偏移。
     * 传 "offline"/"online" 时启用会议对话切句画像 + CAM++ 停顿谷拆轮。
     */
    s->cfg.meeting_mode = WHISPR_MEETING_DICTATION;
    {
        const char *mm = whispr_ipc_request_str_field(req, "meeting_mode");
        if (mm != NULL) {
            if (strcmp(mm, "offline") == 0) {
                s->cfg.meeting_mode = WHISPR_MEETING_OFFLINE;
            } else if (strcmp(mm, "online") == 0) {
                s->cfg.meeting_mode = WHISPR_MEETING_ONLINE;
            } else {
                s->cfg.meeting_mode = WHISPR_MEETING_DICTATION;
            }
        }
    }

    /* ==================================================================
     * 从这一行起，**任何失败都必须走 fail_tf 统一出口**。
     *
     * 只有在 tf_diar_start() 之后才会创建 worker 线程（CAM++ 非线程安全、
     * 还持有 s->prev_speaker）；漏掉一次 tf_diar_stop 就会留下一个永久滞留在
     * cond_wait 的线程，而下次 transcribe_file 覆盖 s->tf_diar 后，旧 worker
     * 还会继续往客户端投递事件。统一出口保证：先 tf_diar_stop、再拆 stream、
     * 最后释放队列与槽位。
     * ================================================================== */
    whispr_stream_t *stream = NULL;
    tf_pipe_t pipe;                     /* 1.7 KB 栈上分配 */
    memset(&pipe, 0, sizeof(pipe));
    bool pipe_inited     = false;
    bool producer_started = false;
    bool producer_joined  = false;
    pthread_t producer;
    uint64_t total_frames = 0;
    whispr_error_t fail_rc = WHISPR_OK;
    const char *fail_hint = "内存不足";

    /* 离线转写也开启独立声纹会话（静音/纯单麦音频同样输出 spk1/spk2） */
    if (session_ensure_diarizer(s) != NULL) {
        (void)whispr_diarizer_reset_session(s->diarizer);
        /* 声纹 + final JSON 交给独立线程：消费线程只留 VAD + ANE。
         * tf_diar_start 内部会先 stop 任何残留 worker。 */
        (void)tf_diar_start(s);
    }
    TF_MARK("diarizer_init");

    fail_rc = session_ensure_asr(s);
    if (fail_rc != WHISPR_OK) {
        fail_hint = engine_load_hint(s->cfg.engine);
        goto fail_tf;
    }
    TF_MARK("asr_init");

    /* VAD：本次会话的有效参数（会议画像会改 750 ms / 20000 ms）。
     * 与缓存创建时不一致时由 session_ensure_vad 销毁重建。 */
    whispr_vad_config_t vad_eff;
    whispr_stream_tuning_t cut_tuning;
    session_resolve_cut_profile(&s->cfg, &vad_eff, &cut_tuning);
    char vad_model[WHISPR_PATH_MAX];
    session_resolve_vad_model_path(&s->cfg,
                                   whispr_ipc_request_str_field(req, "vad_backend"),
                                   vad_model, sizeof(vad_model));
    if (session_ensure_vad(s, &vad_eff, vad_model) == NULL) {
        fail_rc   = WHISPR_ERR_MODEL_LOAD;
        fail_hint = "Silero VAD 加载失败（~/.whispr/models/silero_vad.onnx）";
        goto fail_tf;
    }
    whispr_vad_iface_t iface = whispr_vad_iface(s->vad_cache);
    TF_MARK("vad_init");

    stream = whispr_stream_create(s->asr, &iface, &vad_eff);
    if (stream == NULL) {
        fail_rc = WHISPR_ERR_OOM;
        goto fail_tf;
    }
    /* 会议切句画像：只在 offline / online 会议模式下覆盖 tuning，
     * 未传 meeting_mode（dictation）时保持 create 的默认切句参数。 */
    if (s->cfg.meeting_mode != WHISPR_MEETING_DICTATION) {
        whispr_stream_set_tuning(stream, &cut_tuning);
    }
    whispr_stream_set_event_fn(stream, on_stream_event, s);
    /* 会议模式 + CAM++ 就绪：句内停顿谷说话人换轮拆分子回调 */
    session_mount_turn_splitter(s, stream);
    /* transcribe_file 明确 defer_partial=true，只需要高精度句末定稿；
     * 不挂真流式预览器，避免离线转写时白跑一遍流式增量解码。 */
    session_enable_denoiser(s, stream);
    TF_MARK("denoiser_init");

    /*
     * V4：离线补救转写支持 "farfield_agc": true。
     * 开启时与实时线下会议跑完全相同的两级 DSP：
     *   - 解码循环里先对输入 PCM 跑 Stage-A 100 Hz 高通（切空调低频）；
     *   - stream 内部再跑 VAD 侧链预增益与句末 Stage-B 高斯均衡。
     */
    const yyjson_val *ff_field = whispr_ipc_request_field(req, "farfield_agc");
    bool tf_farfield = yyjson_is_bool(ff_field) && yyjson_get_bool(ff_field);
    whispr_stream_set_farfield_agc(stream, tf_farfield);
    whispr_farfield_dsp_t tf_dsp;
    memset(&tf_dsp, 0, sizeof(tf_dsp));
    if (tf_farfield) {
        whispr_farfield_dsp_init(&tf_dsp, WHISPR_SAMPLE_RATE);
    }


    /* 解码配置：直接要 16 kHz mono f32，miniaudio 内部用状态化转换器
     * （同样的抗混叠重采样）把 44.1/48 kHz 的下采样一次做对。配置交给生产者
     * 线程（ma_decoder 只在那一个线程上用）。 */
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32,
                                                    WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm       = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    emit_status(s, "transcribing");
    TF_MARK("decode_open");

    /* ---- 生产者/消费者流水线：解码+GTCRN 侧链 与 ANE 转写并行 ---- */
    pipe.stream   = stream;
    pipe.path     = path;
    pipe.farfield = tf_farfield;
    pipe.dcfg     = dcfg;
    /* V5-1b：开启 farfield 时先探针判定本文件是否还需要 Stage-A 100 Hz
     * 高通（已由实时采集端滤过的 WAV 跳过二次 HPF，未滤波的空调轰鸣
     * 录音照旧切除）。探针在生产者线程启动前完成，不影响首块数据。 */
    pipe.apply_hpf = tf_farfield ? tf_probe_apply_hpf(path, &dcfg) : false;

    for (size_t i = 0; i < TF_QUEUE_SLOTS; i++) {
        pipe.slots[i].raw  = (float *)malloc(TF_CHUNK_FRAMES * sizeof(float));
        pipe.slots[i].side = (float *)malloc(TF_CHUNK_FRAMES * sizeof(float));
        if (pipe.slots[i].raw == NULL || pipe.slots[i].side == NULL) {
            fail_rc = WHISPR_ERR_OOM;
            goto fail_tf;
        }
    }

    pthread_mutex_init(&pipe.mu, NULL);
    pthread_cond_init(&pipe.not_empty, NULL);
    pthread_cond_init(&pipe.not_full, NULL);
    pipe_inited = true;

    producer_started = (pthread_create(&producer, NULL, tf_producer_main, &pipe) == 0);

    if (producer_started) {
        const tf_slot_t *sl = NULL;
        /* 离线文件转写不需要中间 partial 预览：全部 defer，只保留句末 final，
         * 消除离线转写时多余的 6-7 次重复 partial 编码。 */
        double t_wait = 0.0, t_consume = 0.0;
        struct timespec tw, tc;
        while (1) {
            clock_gettime(CLOCK_MONOTONIC, &tw);
            if (!tf_pipe_pop(&pipe, &sl)) {
                break;
            }
            clock_gettime(CLOCK_MONOTONIC, &tc);
            t_wait += (double)(tc.tv_sec - tw.tv_sec)
                      + (double)(tc.tv_nsec - tw.tv_nsec) / 1e9;
            (void)whispr_stream_feed_side_ex(stream, sl->raw, sl->side,
                                            sl->len, true);
            struct timespec te;
            clock_gettime(CLOCK_MONOTONIC, &te);
            t_consume += (double)(te.tv_sec - tc.tv_sec)
                         + (double)(te.tv_nsec - tc.tv_nsec) / 1e9;
            total_frames += sl->len;
            tf_pipe_release(&pipe);
        }
        if (timing) {
            fprintf(stderr, "whisper-core: timing: consumer_wait %.1f ms / "
                            "consumer_feed %.1f ms\n",
                    t_wait * 1000.0, t_consume * 1000.0);
        }
        pthread_join(producer, NULL);
        producer_joined = true;
        if (pipe.producer_rc != WHISPR_OK) {
            fprintf(stderr, "whisper-core: 离线转写读取失败（%s）\n",
                    whispr_error_str(pipe.producer_rc));
        }
    } else {
        /* 线程起不来就退回单线程串行路径（语义完全一致，只是慢） */
        ma_decoder decoder;
        if (ma_decoder_init_file(path, &dcfg, &decoder) != MA_SUCCESS) {
            pipe.producer_rc = WHISPR_ERR_NOT_FOUND;
        } else {
            float *chunk = (float *)malloc(TF_CHUNK_FRAMES * sizeof(float));
            if (chunk == NULL) {
                pipe.producer_rc = WHISPR_ERR_OOM;
            } else {
                for (;;) {
                    ma_uint64 got = 0;
                    ma_result mr = ma_decoder_read_pcm_frames(&decoder, chunk,
                                                              TF_CHUNK_FRAMES, &got);
                    if (got == 0) {
                        break;
                    }
                    if (pipe.apply_hpf) {
                        whispr_farfield_hpf_process(&tf_dsp, chunk, (size_t)got);
                    }
                    (void)whispr_stream_feed_ex(stream, chunk, (size_t)got, true);
                    total_frames += got;
                    if (mr != MA_SUCCESS && mr != MA_AT_END) {
                        pipe.producer_rc = WHISPR_ERR_NOT_FOUND;
                        break;
                    }
                }
                free(chunk);
            }
            ma_decoder_uninit(&decoder);
        }
    }
    TF_MARK("decode_feed");

    (void)whispr_stream_flush(stream);
    TF_MARK("flush");

    /* final 事件已全部入队：排空声纹线程再发 transcribe_done，顺序不变 */
    tf_diar_stop(s);

    if (pipe.producer_rc != WHISPR_OK) {
        fail_rc   = pipe.producer_rc;
        fail_hint = (pipe.producer_rc == WHISPR_ERR_NOT_FOUND)
                        ? "无法解码该音频文件（支持 WAV / MP3 / FLAC）"
                        : "内存不足";
        goto fail_tf;
    }

    int64_t last_end_ms = whispr_stream_last_end_ms(stream);

    whispr_stream_destroy(stream);
    stream = NULL;
    pthread_cond_destroy(&pipe.not_full);
    pthread_cond_destroy(&pipe.not_empty);
    pthread_mutex_destroy(&pipe.mu);
    pipe_inited = false;
    for (size_t i = 0; i < TF_QUEUE_SLOTS; i++) {
        free(pipe.slots[i].raw);
        free(pipe.slots[i].side);
        pipe.slots[i].raw  = NULL;
        pipe.slots[i].side = NULL;
    }
    TF_MARK("teardown");

    /* 事件是投递到队列的，这里在主线程立即排一次，保证 transcribe_file
     * 返回前客户端已经拿到全部 final（stdio 场景尤其重要）。 */
    whispr_ipc_flush_posts(srv);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc != NULL) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "status");
        yyjson_mut_obj_add_str(doc, root, "state", "transcribe_done");
        yyjson_mut_obj_add_str(doc, root, "path", path);
        yyjson_mut_obj_add_str(doc, root, "engine",
                               s->asr != NULL ? s->asr->name : "");
        yyjson_mut_obj_add_int(doc, root, "samples", (int64_t)total_frames);
        yyjson_mut_obj_add_real(doc, root, "duration",
                                (double)total_frames / (double)WHISPR_SAMPLE_RATE);
        yyjson_mut_obj_add_real(doc, root, "last_end",
                                (double)last_end_ms / 1000.0);
        yyjson_mut_obj_add_bool(doc, root, "farfield_agc", tf_farfield);
        /* V4：Apple 引擎把可读的资产下载 / 报错原因透传给客户端 */
        if (s->cfg.engine == WHISPR_ENGINE_APPLE) {
            const char *why = whispr_engine_apple_last_error();
            if (why != NULL && why[0] != '\0') {
                yyjson_mut_obj_add_str(doc, root, "engine_error", why);
            }
        }
        (void)whispr_ipc_send_doc(client, doc);
        yyjson_mut_doc_free(doc);
    }
    TF_MARK("json+flush");
    goto done_tf;

fail_tf:
    /* 防御性收尾顺序：生产者 → 声纹 worker → stream → 队列/槽位 */
    if (producer_started && !producer_joined) {
        tf_pipe_abort(&pipe);
        pthread_join(producer, NULL);
        producer_joined = true;
    }
    tf_diar_stop(s);
    if (stream != NULL) {
        whispr_stream_destroy(stream);
        stream = NULL;
    }
    if (pipe_inited) {
        pthread_cond_destroy(&pipe.not_full);
        pthread_cond_destroy(&pipe.not_empty);
        pthread_mutex_destroy(&pipe.mu);
        pipe_inited = false;
    }
    for (size_t i = 0; i < TF_QUEUE_SLOTS; i++) {
        free(pipe.slots[i].raw);
        free(pipe.slots[i].side);
        pipe.slots[i].raw  = NULL;
        pipe.slots[i].side = NULL;
    }
    TF_MARK("fail");
    whispr_ipc_send_error(client, whispr_error_str(fail_rc), fail_hint);

done_tf:
#undef TF_MARK
    return WHISPR_IPC_REPLY_OK;
}

/* ============================== 命令分发 ============================== */

static whispr_ipc_reply_t dispatch_request(whispr_ipc_server_t *srv,
                                           whispr_ipc_client_t *client,
                                           const whispr_ipc_request_t *req,
                                           void *userdata)
{
    whispr_session_t *s = (whispr_session_t *)userdata;

    if (srv == NULL || req == NULL || s == NULL) {
        return WHISPR_IPC_REPLY_OK;
    }
    s->srv = srv;

    if (strcmp(req->cmd, "hello") == 0) {
        /* proto 缺省（0）按兼容处理；显式声明了不兼容版本才报错 */
        if (req->proto != 0 && req->proto != WHISPR_PROTO_VERSION) {
            char message[WHISPR_ERRMSG_MAX];
            snprintf(message, sizeof(message),
                     "协议版本不兼容：客户端 %d，本机 %d", req->proto, WHISPR_PROTO_VERSION);
            whispr_ipc_send_error(client, "protocol_version", message);
            return WHISPR_IPC_REPLY_OK;
        }
        reply_hello(client, s);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_devices") == 0) {
        reply_devices(client, s);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_audio_processes") == 0) {
        reply_audio_processes(client);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "ping") == 0) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc == NULL) {
            return WHISPR_IPC_REPLY_OK;
        }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "pong");
        (void)whispr_ipc_send_doc(client, doc);
        yyjson_mut_doc_free(doc);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "start") == 0) {
        const char *detail = NULL;
        whispr_error_t rc = session_start(s, req, &detail);
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_PERM_MIC ? "permission_microphone"
                                                            : whispr_error_str(rc),
                                  detail != NULL ? detail : "无法开始录音");
        }
        return WHISPR_IPC_REPLY_OK;
    }

    /* 热静音单路：录音中随时切麦克风或电脑系统音频，主时钟/另一路不受影响。
     * 字段都是可选的绝对状态：{"cmd":"mute","mic":true} 只管麦克风，
     * {"cmd":"mute","sys":true} 只管系统音频；两者可以同时出现。 */
    if (strcmp(req->cmd, "mute") == 0) {
        if (!s->running) {
            whispr_ipc_send_error(client, "not_running", "当前没有正在进行的采集");
            return WHISPR_IPC_REPLY_OK;
        }

        const yyjson_val *field = whispr_ipc_request_field(req, "mic");
        if (yyjson_is_bool(field)) {
            s->mic_muted = yyjson_get_bool(field);
        }
        field = whispr_ipc_request_field(req, "sys");
        if (yyjson_is_bool(field)) {
            s->sys_muted = yyjson_get_bool(field);
        }

        if (s->mixer != NULL) {
            whispr_mixer_set_mic_muted(s->mixer, s->mic_muted);
            whispr_mixer_set_sys_muted(s->mixer, s->sys_muted);
        }
        /* 同步到采集层：热静音期间必须抑制全零看门狗，否则用户主动静音
         * 会被误判为硬件断流。 */
        if (s->mic != NULL) {
            whispr_mic_set_muted(s->mic, s->mic_muted);
        }

        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "status");
            yyjson_mut_obj_add_str(doc, root, "state", "muted");
            yyjson_mut_obj_add_bool(doc, root, "mic", s->mic_muted);
            yyjson_mut_obj_add_bool(doc, root, "sys", s->sys_muted);
            yyjson_mut_obj_add_bool(doc, root, "system_audio", s->mixer != NULL);
            post_doc(s, doc);
            yyjson_mut_doc_free(doc);
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "pause") == 0) {
        if (!s->running) {
            whispr_ipc_send_error(client, "not_running", "当前没有正在进行的采集");
            return WHISPR_IPC_REPLY_OK;
        }
        /* 暂停前先把当前句收尾成 final，避免半句话永远停在 partial。
         *
         * 关键：必须先用 pause_and_sync() 把消费线程挡在 on_block 外面，
         * 否则这里 flush 会和消费线程的 whispr_stream_feed 并发：
         *   - stream_append 的 realloc 与 flush 读句缓冲竞争 -> UAF/崩溃
         *   - 同一个 sherpa-onnx recognizer/Stream 被两个线程并发 transcribe
         * pause_and_sync 返回时保证「没有任何 on_block 在执行，且恢复前
         * 不会再进入」，此时 flush 才是单线程独占的。 */
        if (s->mic != NULL) {
            whispr_mic_pause_and_sync(s->mic);
        }
        if (s->stream != NULL) {
            (void)whispr_stream_flush(s->stream);
        }
        s->paused = true;
        /* 暂停期间消费线程仍在读环并推进时间轴，但 mic_update_stream_health
         * 看到 paused 就会把全零/非零计数清零，因此不会在恢复后拿旧计数误报。
         *
         * 暂停时临时释放防休眠守护，允许笔记本正常休眠；resume 重获。 */
        if (s->power_guard != NULL) {
            whispr_mac_power_guard_release(s->power_guard);
            s->power_guard = NULL;
        }
        emit_status(s, "paused");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "resume") == 0) {
        if (!s->running) {
            whispr_ipc_send_error(client, "not_running", "当前没有正在进行的采集");
            return WHISPR_IPC_REPLY_OK;
        }
        if (s->mic != NULL) {
            whispr_mic_set_paused(s->mic, false);
        }
        s->paused = false;
        /* 重新拿回防休眠 / 防 App Nap（失败时 power_guard 为 NULL，仅少一道保护） */
        if (s->power_guard == NULL) {
            s->power_guard = whispr_mac_power_guard_acquire(
                "emacs-whispr active audio recording");
        }
        emit_status(s, "resumed");
        return WHISPR_IPC_REPLY_OK;
    }

    /* 会中无损热切换远场增强：0 ms 原子生效，不重启设备、不断 WAV、
     * 不重置时间轴。与 start 的 farfield_agc 共用同一套三态语义。 */
    if (strcmp(req->cmd, "set_options") == 0) {
        const yyjson_val *f = whispr_ipc_request_field(req, "farfield_agc");
        bool changed = false;
        bool auto_mode = false;
        bool enabled = s->farfield_active;
        if (yyjson_is_bool(f)) {
            enabled = yyjson_get_bool(f);
            changed = true;
        } else if (yyjson_is_str(f)) {
            const char *v = yyjson_get_str(f);
            if (v != NULL && strcmp(v, "auto") == 0) {
                /* 记下 auto：先写回三态，再按当前 cfg 推导实际生效值。若此时
                 * 直接固化成 ON/OFF，后续再传 "auto" 就回不到自动推导了。 */
                auto_mode = true;
                changed = true;
            } else if (v != NULL
                       && (strcmp(v, "true") == 0 || strcmp(v, "on") == 0)) {
                enabled = true;
                changed = true;
            } else if (v != NULL
                       && (strcmp(v, "false") == 0 || strcmp(v, "off") == 0)) {
                enabled = false;
                changed = true;
            }
        }

        if (changed) {
            s->cfg.farfield_agc = auto_mode
                                      ? WHISPR_FARFIELD_AUTO
                                      : (enabled ? WHISPR_FARFIELD_ON
                                                 : WHISPR_FARFIELD_OFF);
            enabled = session_effective_farfield(&s->cfg);
            s->farfield_active = enabled;
            if (s->mic != NULL) {
                whispr_mic_set_farfield(s->mic, enabled);
            }
            if (s->stream != NULL) {
                whispr_stream_set_farfield_agc(s->stream, enabled);
            }
        }

        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "status");
            yyjson_mut_obj_add_str(doc, root, "state", "options_updated");
            yyjson_mut_obj_add_bool(doc, root, "farfield_agc", s->farfield_active);
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "stop") == 0) {
        if (!s->running) {
            emit_status(s, "stopped");
            return WHISPR_IPC_REPLY_OK;
        }
        session_stop(s);
        emit_status(s, "stopped");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "toggle") == 0) {
        if (s->running) {
            session_stop(s);
            emit_status(s, "stopped");
            return WHISPR_IPC_REPLY_OK;
        }
        const char *detail = NULL;
        whispr_error_t rc = session_start(s, req, &detail);
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_PERM_MIC ? "permission_microphone"
                                                            : whispr_error_str(rc),
                                  detail != NULL ? detail : "无法开始录音");
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "transcribe_file") == 0) {
        return cmd_transcribe_file(srv, client, s, req);
    }

    if (strcmp(req->cmd, "rename_speaker") == 0) {
        const char *from = whispr_ipc_request_str_field(req, "from");
        const char *to   = whispr_ipc_request_str_field(req, "to");
        if (from == NULL || from[0] == '\0' || to == NULL || to[0] == '\0') {
            whispr_ipc_send_error(client, "invalid_argument",
                                  "rename_speaker 需要非空的 \"from\" 与 \"to\" 字段");
            return WHISPR_IPC_REPLY_OK;
        }
        whispr_diarizer_t *d = session_ensure_diarizer(s);
        if (d == NULL) {
            whispr_ipc_send_error(client, "diarizer_unavailable",
                                  "声纹模型不可用（~/.whispr/models/speaker/campplus_zh_en.onnx）");
            return WHISPR_IPC_REPLY_OK;
        }
        whispr_error_t rc = whispr_diarizer_rename(d, from, to);
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_INVALID_ARG
                                      ? "invalid_argument"
                                      : whispr_error_str(rc),
                                  rc == WHISPR_ERR_NOT_FOUND
                                      ? "未找到匹配的说话人"
                                      : "改名失败（名字非法/重名）");
            return WHISPR_IPC_REPLY_OK;
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "speaker_renamed");
            yyjson_mut_obj_add_str(doc, root, "from", from);
            yyjson_mut_obj_add_str(doc, root, "to", to);
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "enroll_speaker") == 0) {
        const char *speaker = whispr_ipc_request_str_field(req, "speaker");
        const char *name    = whispr_ipc_request_str_field(req, "name");
        if (speaker == NULL || speaker[0] == '\0'
            || name == NULL || name[0] == '\0') {
            whispr_ipc_send_error(client, "invalid_argument",
                                  "enroll_speaker 需要非空的 \"speaker\" 与 \"name\" 字段");
            return WHISPR_IPC_REPLY_OK;
        }
        whispr_diarizer_t *d = session_ensure_diarizer(s);
        if (d == NULL) {
            whispr_ipc_send_error(client, "diarizer_unavailable",
                                  "声纹模型不可用（~/.whispr/models/speaker/campplus_zh_en.onnx）");
            return WHISPR_IPC_REPLY_OK;
        }
        char out_path[WHISPR_PATH_MAX];
        out_path[0] = '\0';
        whispr_error_t rc = whispr_diarizer_enroll(d, speaker, name,
                                                   out_path, sizeof(out_path));
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_INVALID_ARG
                                      ? "invalid_argument"
                                      : whispr_error_str(rc),
                                  rc == WHISPR_ERR_NOT_FOUND
                                      ? "未找到匹配的说话人"
                                      : "声纹注册失败（名字非法或写盘失败）");
            return WHISPR_IPC_REPLY_OK;
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "speaker_enrolled");
            yyjson_mut_obj_add_str(doc, root, "speaker", speaker);
            yyjson_mut_obj_add_str(doc, root, "name", name);
            yyjson_mut_obj_add_str(doc, root, "path", out_path);
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_speakers") == 0) {
        whispr_diarizer_t *d = session_ensure_diarizer(s);
        if (d == NULL) {
            whispr_ipc_send_error(client, "diarizer_unavailable",
                                  "声纹模型不可用（~/.whispr/models/speaker/campplus_zh_en.onnx）");
            return WHISPR_IPC_REPLY_OK;
        }
        whispr_diarizer_speaker_t items[WHISPR_DIARIZER_MAX_SPEAKERS];
        size_t n = whispr_diarizer_list(d, items,
                                        WHISPR_DIARIZER_MAX_SPEAKERS);
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "speakers");
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            for (size_t i = 0; i < n; i++) {
                yyjson_mut_val *it = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, it, "id", items[i].id);
                yyjson_mut_obj_add_str(doc, it, "label", items[i].label);
                yyjson_mut_obj_add_uint(doc, it, "count",
                                        (uint64_t)items[i].count);
                yyjson_mut_obj_add_bool(doc, it, "enrolled",
                                        items[i].enrolled);
                yyjson_mut_arr_append(arr, it);
            }
            yyjson_mut_obj_add_val(doc, root, "speakers", arr);
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "unload_models") == 0) {
        if (s->running) {
            whispr_ipc_send_error(client, "busy",
                                  "麦克风采集正在进行中，先 stop 再 unload_models");
            return WHISPR_IPC_REPLY_OK;
        }
        session_release_engines(s);
        emit_status(s, "models_unloaded");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "shutdown") == 0) {
        if (s->running) {
            session_stop(s);
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "bye");
            yyjson_mut_obj_add_str(doc, root, "reason", "shutdown");
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        whispr_ipc_server_stop(srv);
        return WHISPR_IPC_REPLY_OK;
    }

    whispr_ipc_send_error(client, "unknown_command",
                          "未知命令；支持 hello / list_devices / list_audio_processes / ping / "
                          "shutdown / start / pause / resume / mute / stop / toggle / "
                          "set_options / transcribe_file / unload_models / rename_speaker / "
                          "enroll_speaker / list_speakers");
    return WHISPR_IPC_REPLY_OK;
}

/*
 * handler 包装：命令处理器里产生的事件（status / error / final）是投递到
 * 线程安全队列的。这里在回到 kevent 之前立刻排一次，保证“命令 -> 它自己的
 * 事件”之间的顺序对客户端是确定的，也避免客户端在这一轮就断开时丢事件。
 */
static whispr_ipc_reply_t handle_request(whispr_ipc_server_t *srv,
                                         whispr_ipc_client_t *client,
                                         const whispr_ipc_request_t *req,
                                         void *userdata)
{
    whispr_ipc_reply_t reply = dispatch_request(srv, client, req, userdata);
    whispr_ipc_flush_posts(srv);
    return reply;
}

/* ============================== main ============================== */

int main(int argc, char **argv)
{
    whispr_cli_t cli;
    int parsed = parse_args(argc, argv, &cli);
    if (parsed > 0) {
        return 0;
    }
    if (parsed < 0) {
        return 2;
    }

    /* 客户端读完就断时不要被 SIGPIPE 打死，write 会返回 EPIPE/ECONNRESET */
    signal(SIGPIPE, SIG_IGN);

    /* 不设 SA_RESTART：让 kevent 以 EINTR 返回，事件循环才能及时看到 stop */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    memset(&g_session, 0, sizeof(g_session));
    whispr_config_defaults(&g_session.cfg);
    g_session.cfg.run_mode = cli.mode;

    whispr_ipc_server_t *server = whispr_ipc_server_new(cli.mode);
    if (server == NULL) {
        fprintf(stderr, "whisper-core: 无法初始化 IPC 服务器（kqueue 或内存分配失败）\n");
        return 1;
    }
    g_session.srv = server;
    g_session.run_mode = cli.mode;
    g_server = server;

    /* 设备热插拔监听：变更时向所有客户端广播 {"ev":"devices_changed"}，
     * 不打断正在运行的音频流（mic / tap 都用自己的设备句柄，不依赖列表）。
     * 注册失败只告警：没监听照样能录，只是 Emacs 侧不会自动刷新设备栏。 */
    uint64_t device_listener_token = 0;
    atomic_store_explicit(&g_device_target, server, memory_order_release);
    if (whispr_mac_add_device_listener(on_devices_changed, NULL, &device_listener_token)
        != WHISPR_OK) {
        atomic_store_explicit(&g_device_target, NULL, memory_order_release);
        fprintf(stderr,
                "whisper-core: 设备热插拔监听注册失败（不影响录音，但 Emacs 不会自动刷新设备）\n");
    }

    whispr_error_t rc;
    if (cli.mode == WHISPR_RUN_STDIO) {
        rc = whispr_ipc_server_attach_stdio(server);
        if (rc != WHISPR_OK) {
            fprintf(stderr, "whisper-core: 无法接入 stdin/stdout：%s\n", whispr_error_str(rc));
            goto fail_start;
        }
    } else {
        rc = whispr_ipc_server_listen(server, cli.socket_path);
        if (rc != WHISPR_OK) {
            if (rc == WHISPR_ERR_BUSY) {
                fprintf(stderr, "whisper-core: %s 上已有 WhisperCore 实例在运行\n",
                        whispr_ipc_server_path(server));
            } else {
                fprintf(stderr, "whisper-core: 无法监听 %s：%s\n",
                        cli.socket_path, whispr_error_str(rc));
            }
            goto fail_start;
        }
    }

    int exit_code = whispr_ipc_server_run(server, cli.idle_timeout_sec,
                                          handle_request, &g_session);

    /* 退出前先断开热插拔监听（置空目标 + 注销 + 排空在飞回调），
     * 之后才允许释放 server。 */
    release_device_listener(device_listener_token);

    /* 退出前把音频链路收干净：join 消费线程、停设备、释放模型 */
    session_stop(&g_session);
    /* 所有懒加载的引擎都要还回去（whisper 的模型 + Metal 缓冲很大，
     * 空闲超时退出后的进程 RSS 必须真的归零） */
    session_release_engines(&g_session);
    g_session.srv = NULL;
    g_server = NULL;
    whispr_ipc_server_free(server);   /* 内部会删掉自己创建的 socket 文件 */
    return exit_code;

fail_start:
    /* 启动失败（含 WHISPR_ERR_BUSY 第二实例）：与正常退出路径同样成对
     * 撤销监听 —— free(server) 内部可能耗时上百毫秒逐个 drain 客户端，
     * 期间监听若仍指向 server 就是跨线程 UAF。 */
    release_device_listener(device_listener_token);
    g_session.srv = NULL;
    g_server = NULL;
    whispr_ipc_server_free(server);
    return 1;
}
