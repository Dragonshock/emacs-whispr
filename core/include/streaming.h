/*
 * streaming.h -- 流式转写调度器（VAD 切句 + SenseVoice 推送 partial/final）
 *
 * 职责：
 *   1. 接收 16 kHz float32 单声道音频块（来自 audio_mic 的消费线程，
 *      或 transcribe_file 的解码循环）。
 *   2. 以 512 样点为窗口驱动 VAD，并自己用**累计样点数**维护句子边界，
 *      从而保证 start/end 精确到样点、不会因块边界漂移。
 *   3. 语音进行中每约 0.9 s 对"当前句到目前为止"跑一次 ASR，推 partial；
 *      VAD 判定句末 / 超时 / 收到 flush 时，把整句跑一遍 ASR 推 final。
 *   4. 清洗文本（剥 SenseVoice 特殊标签、压空白），空串不推送。
 *
 * 不变量：
 *   - 峰值内存有界：当前句最多 max_speech_ms（默认 15 s）+ pre-roll，
 *     超过就强制断句，绝不无限增长。
 *   - 结构体创建后热路径零分配（句子缓冲按需扩容到上限一次）。
 *   - 所有时间戳都由 cum（累计喂入样点数）推导，不使用 wall clock，
 *     因此离线 WAV 转写与实时采集得到的时间轴行为完全一致。
 */
#ifndef WHISPR_STREAMING_H
#define WHISPR_STREAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "asr_engine.h"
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

typedef struct whispr_stream whispr_stream_t;

/* 调度参数（一般不用改；单测用它把节奏调快） */
typedef struct {
    int partial_interval_ms;    /* 两次 partial 的最小间隔，0 = 900 */
    int min_partial_ms;         /* 短于此长度的句子不做 partial，0 = 400 */
    int pre_roll_ms;            /* 句子起点前保留的音频，0 = 300 */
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

void whispr_stream_set_event_fn(whispr_stream_t *s, whispr_stream_event_fn fn, void *ctx);

/* 只在开始喂音频之前调用 */
void whispr_stream_set_tuning(whispr_stream_t *s, const whispr_stream_tuning_t *tuning);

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
 * 排空当前句：把已有语音作为 final 推出去（pause / stop / EOF 用）。
 * 没有进行中的语音时是空操作。
 */
whispr_error_t whispr_stream_flush(whispr_stream_t *s);

/* 丢弃当前句（不推事件），VAD 队列与累计时间轴保持连续 */
void whispr_stream_reset(whispr_stream_t *s);

/* 当前句已缓存的样点数（调试/断言用） */
size_t whispr_stream_pending_samples(const whispr_stream_t *s);

/* 最近一次 final 的结束时间（毫秒）；没有则 0 */
int64_t whispr_stream_last_end_ms(const whispr_stream_t *s);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_STREAMING_H */
