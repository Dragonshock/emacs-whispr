/*
 * asr_engine.h -- 统一 ASR 引擎虚表（asr_engine_t）
 *
 * 目标：让 upper layer（streaming.c / main.c）完全不认识具体后端。
 * M1 只有一个实现（sherpa-onnx SenseVoice），M3 会加 whisper.cpp，
 * 两者都通过同一张虚表接入：
 *
 *   init       加载模型（慢，几秒级，只在会话首次需要时做一次）
 *   transcribe 一段 16 kHz 单声道 float32 PCM -> 文本
 *   free_result 释放 transcribe 填出来的堆内存
 *   destroy    释放引擎自身（含模型）
 *
 * 所有权约定：引擎对象由 whispr_asr_engine_create() 创建、由
 * whispr_asr_engine_destroy() 销毁；transcribe 的结果必须交回
 * free_result，调用方不得 free(result->text)。
 *
 * 线程安全：transcribe 不保证可重入 —— 同一时刻只允许一个线程调用。
 * 当前设计里只有音频消费线程（或 --stdio 的转写路径）调用它。
 */
#ifndef WHISPR_ASR_ENGINE_H
#define WHISPR_ASR_ENGINE_H

#include <stdbool.h>
#include <stddef.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 单次转写文本的硬上限（SenseVoice 一句话远小于此值） */
#define WHISPR_ASR_TEXT_MAX 4096

typedef struct {
    char *text;             /* malloc'ed UTF-8；NULL 表示空结果（静音/无输出） */
    size_t len;             /* strlen(text)，0 表示空 */
    char lang[16];          /* 引擎报告的语种（"zh" / "en" / "" 未知） */
    bool ok;                /* transcribe 是否成功（false 时 text 为 NULL） */
} whispr_asr_result_t;

typedef struct whispr_asr_engine whispr_asr_engine_t;

struct whispr_asr_engine {
    const char *name;       /* "sensevoice" / "whisper" */

    /* 加载模型。可重复调用（已初始化时直接返回 OK）。 */
    whispr_error_t (*init)(whispr_asr_engine_t *self, const whispr_config_t *cfg);

    /*
     * 转写一段音频。samples 是 [-1, 1] 的 float32 单声道 PCM。
     * 成功返回 WHISPR_OK 并填充 out->text（可为 NULL = 无输出）；
     * 失败返回 WHISPR_ERR_ENGINE / WHISPR_ERR_OOM，out 被清零。
     */
    whispr_error_t (*transcribe)(whispr_asr_engine_t *self,
                                 const float *samples, size_t n_samples,
                                 int sample_rate, whispr_asr_result_t *out);

    /* 释放 transcribe 的结果（可重复调用） */
    void (*free_result)(whispr_asr_engine_t *self, whispr_asr_result_t *result);

    /* 释放引擎自身（含模型）。实现里必须把自己 free 掉。 */
    void (*destroy)(whispr_asr_engine_t *self);

    void *impl;             /* 后端私有数据（sensevoice_impl_t 等） */
};

/* 按种类创建引擎（尚未加载模型）。不支持的引擎返回 NULL。 */
whispr_asr_engine_t *whispr_asr_engine_create(whispr_engine_t kind);

/* 便捷封装：destroy 并置空指针 */
void whispr_asr_engine_destroy(whispr_asr_engine_t **engine);

/*
 * 文本清洗：剥掉 SenseVoice 的特殊标签（<|zh|> <|NEUTRAL|> <|Speech|> 等）、
 * BPE 前缀符 ▁、以及多余空白。in/out 不可重叠。out 至少 cap 字节。
 * 返回写入的字节数（不含 '\0'）。
 */
size_t whispr_asr_clean_text(const char *in, char *out, size_t cap);

/* 空结果（text = NULL / len = 0 / ok = true） */
void whispr_asr_result_init(whispr_asr_result_t *r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_ASR_ENGINE_H */
