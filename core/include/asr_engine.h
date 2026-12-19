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

    /*
     * 词/字级时间戳（M3）。
     *
     * 时间轴是“相对传入音频的第一个样点”的毫秒偏移（不是会话绝对时间）。
     * SenseVoice 不支持词级时间戳，word_count 保持 0；whisper.cpp 在
     * token_timestamps=true 时会填满这里的 words[]（中文按字、英文按词）。
     * words[] 用固定数组而不是堆：结果结构体经常在栈上，热路径不该再多一次
     * malloc/free（free_result 只需释放 text）。
     */
    whispr_word_t words[WHISPR_WORD_MAX];
    size_t        word_count;
    int64_t       seg_start_ms;   /* 首段起点；< 0 表示引擎未提供 */
    int64_t       seg_end_ms;     /* 末段终点；< 0 表示引擎未提供 */
} whispr_asr_result_t;

typedef struct whispr_asr_engine whispr_asr_engine_t;

struct whispr_asr_engine {
    const char *name;       /* "sensevoice" / "whisper" / "firered" / "apple" */

    /*
     * 流式策略（由引擎自己声明，上层不按名字判断）：
     *
     *   sliding_window = true   「整窗解码 + 滑窗 / Local Agreement」型
     *                            （whisper.cpp：非自回归、没有增量 logits，
     *                            只能反复解码一整个窗口再对齐；延迟靠 1.25 s
     *                            步长 + 稳定前缀确认压下来）
     *   sliding_window = false  低延迟逐句解码型（SenseVoice CTC，VAD 切句后
     *                            每 ~0.9 s 对当前句跑一次 partial）
     *
     * streaming.c 据此选择两套完全不同的调度策略（见 streaming.c 顶部注释）。
     */
    bool sliding_window;
    /* 引擎是否给出词级时间戳（transcribe 的 out->words[] / seg_*_ms）。 */
    bool word_timestamps;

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

    /*
     * 可选：模型已加载时更新“便宜”的配置（语种 / 热词 prompt）。
     * 这样换引擎/换热词不需要重新加载几百 MB 的模型。NULL = 不支持。
     */
    whispr_error_t (*configure)(whispr_asr_engine_t *self, const whispr_config_t *cfg);

    /*
     * 可选（V5-3b R1）：**已定稿**（FINAL）句子的回调，供需要“跨句滚动
     * 上文”的引擎（目前只有 whisper.cpp）维护自己的 previous-tail prompt。
     *
     * 契约：
     *   * 上层（streaming.c）只在 `WHISPR_STREAM_FINAL` 且文本通过
     *     whispr_suppress_hallucinations() **非空（真的定稿）** 后调用；
     *   * partial / 滑窗预览 / 被反幻觉过滤掉的空结果 **绝不**调用；
     *   * whispr_stream_reset()（会话重置 / 暂停恢复）会传 ("", 0) 清空；
     *   * text 指针仅在回调期间有效（引擎必须拷贝需要保留的部分）。
     *
     * NULL = 该引擎不需要这个钩子（sensevoice / firered / apple / qwen3
     * 全部用 calloc 创建引擎对象，默认就是 NULL，零侵入）。
     * 把“滚动上文”严格隔离到定稿之后，是因为滑窗 partial 解码的文本既不
     * 完整也不稳定，用它做下一句的 prompt 会把错字/半句传染给后续所有句子。
     */
    void (*on_final_text)(whispr_asr_engine_t *self, const char *text, size_t len);

    /* 释放 transcribe 的结果（可重复调用） */
    void (*free_result)(whispr_asr_engine_t *self, whispr_asr_result_t *result);

    /* 释放引擎自身（含模型）。实现里必须把自己 free 掉。 */
    void (*destroy)(whispr_asr_engine_t *self);

    void *impl;             /* 后端私有数据（sensevoice_impl_t 等） */
};

/* 按种类创建引擎（尚未加载模型）。不支持的引擎返回 NULL。 */
whispr_asr_engine_t *whispr_asr_engine_create(whispr_engine_t kind);

/*
 * 具体后端的工厂（各引擎源文件自己实现）。
 * 上层请用 whispr_asr_engine_create()；单测/诊断可以直接拿某个后端。
 * whispr_engine_whisper_create 只在 WHISPR_HAS_WHISPER_CPP=1 时链接进来。
 */
whispr_asr_engine_t *whispr_engine_sensevoice_create(void);
whispr_asr_engine_t *whispr_engine_whisper_create(void);
whispr_asr_engine_t *whispr_engine_firered_create(void);
whispr_asr_engine_t *whispr_engine_apple_create(void);
whispr_asr_engine_t *whispr_engine_qwen3_create(void);

/*
 * 第 5 引擎 "qwen3"（Qwen3-ASR-0.6B-INT8）的两个旁路工具：
 *
 *   whispr_engine_qwen3_available()  纯路径探测（不加载模型）：按
 *     $WHISPR_QWEN3_DIR -> <models_dir>/qwen3-asr-0.6b-int8/ ->
 *     <models_dir>/sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25/ 的顺序找
 *     四件套（conv_frontend / encoder / decoder / tokenizer）是否齐全可读。
 *     main.c 的 hello 用它填只读诊断字段 "qwen3_ready"。
 *
 *   whispr_qwen3_format_hotwords()   把配置里的热词原文（换行 / 中文逗号
 *     「，」/ 顿号「、」/ ASCII 逗号分隔）归一化成 Qwen3-ASR 要的 ASCII 逗号
 *     词表（去重、去首尾空白），并**在 UTF-8 字符边界安全截断到最多
 *     WHISPR_QWEN3_HOTWORDS_MAX 字节**，防止热词 Token 占满 max_total_len。
 *     返回写入字节数（不含 '\0'），out 始终以 '\0' 结尾。
 */

/* 热词归一化结果的硬上限（字节，不含 '\0'） */
#define WHISPR_QWEN3_HOTWORDS_MAX 256

bool whispr_engine_qwen3_available(const char *models_dir);
size_t whispr_qwen3_format_hotwords(const char *in, char *out, size_t cap);

/*
 * 第 4 引擎 "apple"（Apple SpeechAnalyzer / ANE）的最后一条可读错误：
 * 语种离线资产正在下载、系统不支持、转写超时等。返回的字符串永不为 NULL
 * 且以 '\0' 结尾（无错误时是空串），可直接放进 IPC error 的 message。
 */
const char *whispr_engine_apple_last_error(void);

/* 便捷封装：destroy 并置空指针 */
void whispr_asr_engine_destroy(whispr_asr_engine_t **engine);

/*
 * 文本清洗：剥掉 SenseVoice 的特殊标签（<|zh|> <|NEUTRAL|> <|Speech|> 等）、
 * BPE 前缀符 ▁、以及多余空白。in/out 不可重叠。out 至少 cap 字节。
 * 返回写入的字节数（不含 '\0'）。
 */
size_t whispr_asr_clean_text(const char *in, char *out, size_t cap);

/* 空结果（text = NULL / len = 0 / ok = true / 时间戳未知 = -1） */
void whispr_asr_result_init(whispr_asr_result_t *r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_ASR_ENGINE_H */
