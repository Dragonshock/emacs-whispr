/*
 * punct.h -- CT-Transformer 中英标点恢复封装（sherpa-onnx OfflinePunctuation）
 *
 * 模型目录自动发现：
 *   ~/.whispr/models/punct-zh-en/model.int8.onnx
 *   ~/.whispr/models/punct-zh-en/model.onnx
 *
 * 模型不存在或加载失败时 create 返回 NULL；whispr_punct_add(NULL, ...) 会
 * 原样拷贝输入文本，调用方无需分支即可优雅降级。
 */
#ifndef WHISPR_PUNCT_H
#define WHISPR_PUNCT_H

#include <stdbool.h>
#include <stddef.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_punct whispr_punct_t;

/*
 * 从 models_dir/punct-zh-en/（或 models_dir 自身）加载标点模型。
 * models_dir 为 NULL/空时使用 WHISPR_DEFAULT_MODELS_DIR。失败返回 NULL。
 */
whispr_punct_t *whispr_punct_create(const char *models_dir);

/* 是否真正加载了标点模型（NULL 返回 false）。 */
bool whispr_punct_loaded(const whispr_punct_t *p);

/*
 * 给完整文本恢复标点并写入 out（总是 NUL 结尾）。
 * p 为 NULL/未加载/模型调用失败时原样拷贝 in。返回 WHISPR_OK 或
 * WHISPR_ERR_INVALID_ARG（out 无效）。
 */
whispr_error_t whispr_punct_add(const whispr_punct_t *p, const char *in,
                                char *out, size_t cap);

/* 释放标点模型句柄（NULL 安全）。 */
void whispr_punct_destroy(whispr_punct_t *p);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_PUNCT_H */
