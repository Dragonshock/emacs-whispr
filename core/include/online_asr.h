/*
 * online_asr.h -- 真流式（chunk-by-chunk）中英双语预览引擎
 *
 * 与 asr_engine.h 的离线/滑窗引擎不同，这里的识别器维护一条持续解码的
 * sherpa-onnx OnlineStream：音频按 20 ms 块喂入，每块可能推进若干帧并
 * 立即产出当前最新假设。上层把 out_text 直接当 partial 预览显示，
 * 在句末 final 后调用 reset() 即可零分配进入下一句。
 *
 * 模型目录自动扫描：
 *   ~/.whispr/models/streaming-zh-en/  (或 cfg->models_dir/streaming-zh-en/)
 *   - *encoder*.onnx
 *   - *decoder*.onnx
 *   - *joiner*.onnx
 *   - tokens.txt
 *
 * cfg->hotwords_file 非空且为可读普通文件时启用 modified_beam_search +
 * hotwords_file + hotwords_score=1.5f；文件缺失/不可读或热词路径创建失败时
 * 安全回退 greedy_search（绝不因此初始化失败）。
 */
#ifndef WHISPR_ONLINE_ASR_H
#define WHISPR_ONLINE_ASR_H

#include <stdbool.h>
#include <stddef.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_online_asr whispr_online_asr_t;

/* 创建并加载流式识别器（含一条可复用的 OnlineStream）。失败返回 NULL。 */
whispr_online_asr_t *whispr_online_asr_create(const whispr_config_t *cfg);

/*
 * 喂入一段 16 kHz float32 单声道采样（调用方通常每 20 ms = 320 样点喂一次），
 * 推进真流式解码，并把当前最新文本清洗后写入 out_text（总是 NUL 结尾）。
 * 若清洗后的文本相对本句上一次 accept 的文本有变化返回 true。
 * 句末 final 之后请调用 whispr_online_asr_reset()。
 */
bool whispr_online_asr_accept(whispr_online_asr_t *online,
                              const float *samples, size_t n_samples,
                              char *out_text, size_t out_cap);

/* 重置流解码状态并清空本句“上次文本”，零分配，可立即复用。 */
void whispr_online_asr_reset(whispr_online_asr_t *online);

/* 严格销毁底层 Stream 与 Recognizer，并释放句柄。 */
void whispr_online_asr_destroy(whispr_online_asr_t *online);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_ONLINE_ASR_H */
