/*
 * denoiser.h -- GTCRN 神经降噪（sherpa-onnx OfflineSpeechDenoiser 封装）
 *
 * 只服务 VAD 侧链：把 16 kHz PCM 降噪后再送进 Silero VAD，原始未降噪音频
 * 仍然原样送给 ASR / 声纹。这样可以消除高底噪会议室里 VAD 不断句的问题，
 * 又不会改变语音音色与齿音。
 *
 * 资源释放契约：每次 SherpaOnnxOfflineSpeechDenoiserRun 返回的
 * SherpaOnnxDenoisedAudio 都在本模块内部立即用
 * SherpaOnnxDestroyDenoisedAudio 释放，调用方看不到 sherpa 对象。
 */
#ifndef WHISPR_DENOISER_H
#define WHISPR_DENOISER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_denoiser whispr_denoiser_t;

/*
 * 创建降噪器（加载 gtcrn_simple.onnx）。
 *   model_path  模型路径，支持前导 "~"；文件不存在/加载失败返回 NULL
 *   sample_rate 期望采样率（必须是 16000；0 表示默认 16000）
 */
whispr_denoiser_t *whispr_denoiser_create(const char *model_path, int sample_rate);

void whispr_denoiser_destroy(whispr_denoiser_t *d);

/* 模型采样率（16 kHz）；无效句柄返回 0 */
int whispr_denoiser_sample_rate(const whispr_denoiser_t *d);

/*
 * 对 n 个 16 kHz 单声道 float32 样点做降噪，结果写入 out（容量 >= n）。
 * 无论 sherpa 返回的长度与输入是否一致，out 中都恰好写回 n 个样点：
 *  - 返回更短：尾部补 0；
 *  - 返回更长：只取前 n 个；
 *  - sherpa 内部要求 256 样点对齐：内部按 256 向上零填充后运行，再截回 n。
 *  - 每次调用自动拼接最近 256 样点左上下文并从输出中裁剪掉，消除块边界。
 *  - 输入 RMS < 0.0025 时跳过模型，直接将原始样点透传到 out。
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_OOM / WHISPR_ERR_ENGINE。
 * 注意：非线程安全（与 streaming 的单一消费线程约束一致）。
 */
whispr_error_t whispr_denoiser_process(whispr_denoiser_t *d,
                                       const float *samples, size_t n,
                                       float *out, size_t out_cap);

/*
 * 清空内部 256 样点左上下文历史（新一轮会话/重置时调用）。
 * 不重新加载模型；传入 NULL 安全无操作。
 */
void whispr_denoiser_reset(whispr_denoiser_t *d);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_DENOISER_H */
