/*
 * vad_silero.h -- Silero VAD 封装（sherpa-onnx C API）
 *
 * 只做三件事：加载 ~/.whispr/models/silero_vad.onnx、把 16 kHz float32
 * 音频喂给 sherpa 的 SherpaOnnxVoiceActivityDetector、把“当前是否在说话”
 * 暴露给滑窗调度器（streaming.c）。
 *
 * 为什么要在上面再套一层接口（whispr_vad_iface_t）：streaming.c 的状态机
 * 需要能在没有模型、没有 ONNX runtime 的环境里做离线单测。因此 streaming
 * 只依赖这张极小的函数表，真实实现和测试里的假 VAD 可以互换。
 */
#ifndef WHISPR_VAD_SILERO_H
#define WHISPR_VAD_SILERO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Silero 模型的输入窗口（16 kHz 下 512 样点 = 32 ms），sherpa 要求整除 */
#define WHISPR_VAD_WINDOW_SAMPLES 512

typedef struct whispr_vad whispr_vad_t;

/*
 * 创建 VAD。
 *   cfg         阈值 / 静音时长 / 最短语音 等参数（NULL 用默认值）
 *   model_path  silero_vad.onnx 路径，支持前导 "~"
 *   sample_rate 音频采样率，必须是 16000
 * 失败返回 NULL（模型缺失 / ONNX 初始化失败）。
 */
whispr_vad_t *whispr_vad_create(const whispr_vad_config_t *cfg,
                                const char *model_path, int sample_rate);

void whispr_vad_destroy(whispr_vad_t *vad);

/* 喂入任意长度音频（内部按 WHISPR_VAD_WINDOW_SAMPLES 切片） */
whispr_error_t whispr_vad_accept(whispr_vad_t *vad, const float *samples, size_t n);

/* 当前窗口是否被判为语音 */
bool whispr_vad_detected(const whispr_vad_t *vad);

/* 是否已经积累了完整的一句话（供不需要自己切句的调用方使用） */
bool whispr_vad_has_segment(const whispr_vad_t *vad);

/*
 * 取队首 completed segment 的样点（所有权仍属 VAD，下一次
 * hard_pop/clear/destroy 前有效）。*start 是相对 VAD 创建以来的样点索引。
 */
const float *whispr_vad_front(whispr_vad_t *vad, size_t *n, int64_t *start);

/* 丢弃队首 segment（必须先 front 或用完） */
void whispr_vad_pop(whispr_vad_t *vad);

/* 丢弃全部已排队 segment（句子被外部强制切分/暂停时用） */
void whispr_vad_clear(whispr_vad_t *vad);

/*
 * 只清空“已完成句子”队列，不动内部窗口状态。
 * streaming.c 自己用累计样点切句，不需要 sherpa 的段，但必须及时 Pop，
 * 否则 sherpa 的队列会把每段音频都留一份副本，长会话会无限涨内存。
 */
void whispr_vad_drain(whispr_vad_t *vad);

/* 真实 VAD 的接口视图（生命周期仍由 whispr_vad_create/destroy 管理） */
typedef struct whispr_vad_iface {
    void *ctx;
    void (*accept)(void *ctx, const float *samples, size_t n);
    bool (*detected)(void *ctx);
    void (*clear)(void *ctx);
    void (*drain)(void *ctx);
} whispr_vad_iface_t;

whispr_vad_iface_t whispr_vad_iface(whispr_vad_t *vad);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_VAD_SILERO_H */
