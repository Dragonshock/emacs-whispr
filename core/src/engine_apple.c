/*
 * engine_apple.c -- 第 4 引擎 "apple"：Apple SpeechAnalyzer（ANE）适配器
 *
 * 纯 C11，与 Swift 桥接（apple_speech_bridge.swift）之间只通过
 * apple_speech_bridge.h 的扁平 C 函数通信，不 include 任何 Swift 生成头。
 *
 * 特点：
 *   - **0 MB ONNX 模型**：不加载任何本地 ASR 模型文件，只复用进程级
 *     Silero VAD / GTCRN 降噪 / CAM++ 声纹（与引擎无关的上层设施）；
 *   - `WHISPR_HAS_APPLE_SPEECH=0`（老 SDK / 显式关闭）时编译同一份代码，
 *     只是 whispr_apple_create() 是 stub，init 直接返回 WHISPR_ERR_MODEL_LOAD；
 *   - 文本后处理：清掉 SpeechTranscriber 偶发的中文全角标点前多余空格；
 *     长句缺失句末标点且本地 CT-Transformer 可用时懒加载补标点
 *     （懒加载 = 常规中文语音永远不会把标点模型驻留进内存）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "apple_speech_bridge.h"
#include "asr_engine.h"
#include "punct.h"

/* 直接用 cc 单独编译本文件（不经过 CMake）时的兜底：默认关闭 Apple 引擎。 */
#ifndef WHISPR_HAS_APPLE_SPEECH
#define WHISPR_HAS_APPLE_SPEECH 0
#endif

typedef struct {
    void          *handle;      /* Swift 侧 SwAppleSpeechHandle（不透明指针） */
    whispr_punct_t *punct;      /* 可选：CT-Transformer 标点恢复（懒加载） */
    bool           punct_tried; /* 只尝试加载一次，失败就永久降级 */
    bool           inited;
    char           models_dir[WHISPR_PATH_MAX];
    char           lang_code[16];
    char           last_error[WHISPR_ERRMSG_MAX];
} apple_impl_t;

#define AP_DEBUG(...)                                                           \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-asr(apple): " __VA_ARGS__);                 \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/* ============================== 标点空格清洗 ============================== */

/*
 * p 处是否为一个中文标点，avail 是从 p 到字符串结尾（不含 '\0'）的字节数。
 * 必须传 avail：逐个 memcmp 3 字节时若不管剩余长度，会在字符串末尾
 * （尤其是恰好以 0xE3/0xEF/0xE2 开头、后面只剩 1~2 字节）读到 '\0' 之后。
 */
static size_t ap_cjk_punct_len(const unsigned char *p, size_t avail)
{
    if (p == NULL || avail < 3) {
        return 0;
    }
    static const char *const kPunct[] = {
        "\xEF\xBC\x8C", /* ，U+FF0C */
        "\xE3\x80\x82", /* 。U+3002 */
        "\xEF\xBC\x81", /* ！U+FF01 */
        "\xEF\xBC\x9F", /* ？U+FF1F */
        "\xEF\xBC\x9B", /* ；U+FF1B */
        "\xEF\xBC\x9A", /* ：U+FF1A */
        "\xE3\x80\x81", /* 、U+3001 */
        "\xEF\xBC\x89", /* ）U+FF09 */
        "\xE3\x80\x8D", /* 」U+300D */
        "\xE3\x80\x8F", /* 』U+300F */
        "\xE3\x80\x91", /* 】U+3011 */
        "\xE3\x80\x8B", /* 》U+300B */
        "\xE2\x80\xA6", /* … U+2026 */
        "\xEF\xBD\x9E", /* ～U+FF5E */
        NULL,
    };
    for (size_t i = 0; kPunct[i] != NULL; i++) {
        if (memcmp(p, kPunct[i], 3) == 0) {
            return 3;
        }
    }
    return 0;
}

size_t whispr_apple_clean_punct_spaces(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }

    size_t n = strlen(in);
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)in[i];
        /* 空格（ASCII 或全角 U+3000）后面紧跟中文标点时，把空格吃掉。 */
        bool space = (c == ' ');
        size_t space_len = 1;
        if (n - i >= 3 && (unsigned char)in[i] == 0xE3
            && (unsigned char)in[i + 1] == 0x80
            && (unsigned char)in[i + 2] == 0x80) {
            space = true;
            space_len = 3;
        }
        if (space) {
            size_t plen = ap_cjk_punct_len((const unsigned char *)in + i + space_len,
                                           n - i - space_len);
            if (plen > 0) {
                if (o + plen >= cap) {
                    break;
                }
                memcpy(out + o, in + i + space_len, plen);
                o += plen;
                i += space_len + plen;
                continue;
            }
        }
        if (o + 1 >= cap) {
            break;
        }
        out[o++] = in[i++];
    }
    out[o] = '\0';
    return o;
}

/* ============================== 小工具 ============================== */

static bool ap_has_sentence_end(const char *text)
{
    if (text == NULL) {
        return false;
    }
    size_t n = strlen(text);
    if (n == 0) {
        return false;
    }
    const unsigned char *p = (const unsigned char *)text;
    /* 末尾可能是句末标点（。！？.!? … 〜）或收尾引号/括号；向前最多看 6 字节 */
    size_t begin = n > 6 ? n - 6 : 0;
    for (size_t i = begin; i < n; i++) {
        if (p[i] == '.' || p[i] == '!' || p[i] == '?') {
            return true;
        }
        if (p[i] == 0xE3 || p[i] == 0xEF || p[i] == 0xE2) {
            size_t len = ap_cjk_punct_len(p + i, n - i);
            if (len == 3) {
                return true;
            }
        }
    }
    return false;
}

/* 进程级“最后一条可读错误”：main.c 用它把资产下载提示 / 不支持原因透传
 * 给客户端。写入点全部在会话线程（引擎 init / transcribe），单写多读。 */
static char g_apple_last_error[WHISPR_ERRMSG_MAX];

static void ap_publish_error(const char *msg)
{
    snprintf(g_apple_last_error, sizeof(g_apple_last_error), "%s",
             msg != NULL ? msg : "");
}

static void ap_set_error(apple_impl_t *impl, const char *msg)
{
    if (impl == NULL) {
        return;
    }
    snprintf(impl->last_error, sizeof(impl->last_error), "%s",
             msg != NULL ? msg : "");
    ap_publish_error(impl->last_error);
    AP_DEBUG("%s", impl->last_error);
}

/* 懒加载 CT-Transformer：只在“确实需要补标点”的那一句才加载一次。 */
static whispr_punct_t *ap_ensure_punct(apple_impl_t *impl)
{
    if (impl == NULL) {
        return NULL;
    }
    if (impl->punct != NULL || impl->punct_tried) {
        return impl->punct;
    }
    impl->punct_tried = true;
    const char *dir = impl->models_dir[0] != '\0' ? impl->models_dir
                                                  : WHISPR_DEFAULT_MODELS_DIR;
    impl->punct = whispr_punct_create(dir);
    AP_DEBUG("CT-Transformer 标点模型：%s", impl->punct != NULL ? "已加载" : "不可用（降级）");
    return impl->punct;
}

static void ap_lang_code(whispr_lang_t lang, char *out, size_t cap)
{
    const char *code = "auto";
    switch (lang) {
    case WHISPR_LANG_ZH: code = "zh"; break;
    case WHISPR_LANG_EN: code = "en"; break;
    case WHISPR_LANG_AUTO:
    default:             code = "auto"; break;
    }
    snprintf(out, cap, "%s", code);
}

/*
 * V5-3b：把热词表下发给 Swift 桥接（AnalysisContext.contextualStrings[.general]）。
 *
 * 失败一律**只记 debug 日志**，绝不冒泡成错误码：热词只是偏置，没有它
 * SpeechAnalyzer 照常转写；而 stub 构建（-DWHISPR_ENABLE_APPLE_SPEECH=OFF）
 * 恒定返回 WHISPR_APPLE_ERR_UNAVAILABLE，更不能让引擎 init 失败。
 */
static void ap_apply_hotwords(apple_impl_t *impl, const whispr_config_t *cfg)
{
    if (impl == NULL || impl->handle == NULL) {
        return;
    }
    const char *words = (cfg != NULL) ? cfg->hotwords_text : NULL;
    char err[WHISPR_ERRMSG_MAX];
    err[0] = '\0';
    int32_t rc = whispr_apple_set_hotwords(impl->handle, words, err, sizeof(err));
    if (rc != WHISPR_APPLE_OK) {
        AP_DEBUG("热词下发跳过 rc=%d：%s", (int)rc,
                 err[0] != '\0' ? err : "（本构建/本机无 AnalysisContext 热词）");
        return;
    }
    AP_DEBUG("热词已下发：%s",
             (words != NULL && words[0] != '\0') ? words : "（已清空）");
}

/* ============================== 虚表实现 ============================== */

static whispr_error_t apple_init(whispr_asr_engine_t *self, const whispr_config_t *cfg)
{
    apple_impl_t *impl = (apple_impl_t *)self->impl;
    if (impl == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (impl->inited) {
        return WHISPR_OK;
    }

    if (!WHISPR_HAS_APPLE_SPEECH) {
        ap_set_error(impl,
                     "本构建未启用 Apple SpeechAnalyzer（需要 macOS 26+ SDK 且 "
                     "WHISPR_ENABLE_APPLE_SPEECH=ON，或本机 macOS 低于 26）");
        return WHISPR_ERR_MODEL_LOAD;
    }
    if (whispr_apple_is_available() != 1) {
        ap_set_error(impl,
                     "本机不支持 Apple SpeechTranscriber（需要 macOS 26+ 且系统语音模型可用）");
        return WHISPR_ERR_MODEL_LOAD;
    }

    if (cfg != NULL) {
        ap_lang_code(cfg->lang, impl->lang_code, sizeof(impl->lang_code));
        if (cfg->models_dir[0] != '\0') {
            snprintf(impl->models_dir, sizeof(impl->models_dir), "%s", cfg->models_dir);
        } else {
            snprintf(impl->models_dir, sizeof(impl->models_dir), "%s",
                     WHISPR_DEFAULT_MODELS_DIR);
        }
    } else {
        snprintf(impl->lang_code, sizeof(impl->lang_code), "auto");
    }

    char err[WHISPR_ERRMSG_MAX];
    err[0] = '\0';
    impl->handle = whispr_apple_create(impl->lang_code, err, sizeof(err));
    if (impl->handle == NULL) {
        ap_set_error(impl, err[0] != '\0' ? err : "Apple 引擎句柄创建失败");
        return WHISPR_ERR_MODEL_LOAD;
    }

    /* 资产未安装：立刻失败并给出可读的下载提示（后台下载已由桥接层拉起），
     * 而不是“录一场却一个字都没有”。 */
    int32_t ready = whispr_apple_locale_ready(impl->handle);
    if (ready == 0) {
        snprintf(impl->last_error, sizeof(impl->last_error),
                 "Apple 引擎语种 %s 的系统离线模型尚未安装：已在后台开始下载，"
                 "完成后重新 start 即可（期间可继续用 firered / sensevoice）",
                 impl->lang_code);
        ap_publish_error(impl->last_error);
        AP_DEBUG("%s", impl->last_error);
        whispr_apple_destroy(impl->handle);
        impl->handle = NULL;
        return WHISPR_ERR_MODEL_LOAD;
    }

    impl->inited = true;
    /* V5-3b：句柄就绪后立刻把 cfg 里的热词下发（早于第一句转写）。 */
    ap_apply_hotwords(impl, cfg);
    ap_publish_error("");
    AP_DEBUG("SpeechAnalyzer 就绪（语种 %s，0 MB ONNX 模型）", impl->lang_code);
    return WHISPR_OK;
}

static whispr_error_t apple_configure(whispr_asr_engine_t *self,
                                      const whispr_config_t *cfg)
{
    apple_impl_t *impl = (apple_impl_t *)self->impl;
    if (impl == NULL || cfg == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }

    /* V5-3b：热词与会话语种解耦 —— 即便语种没变、只换了热词表（
     * `M-x whispr-set-hotwords` 会走 configure），也必须重新下发。 */
    ap_apply_hotwords(impl, cfg);

    char code[16];
    ap_lang_code(cfg->lang, code, sizeof(code));
    if (strcmp(code, impl->lang_code) == 0) {
        return WHISPR_OK;       /* 语种没变：不做任何事（也不需要重载资产） */
    }
    if (impl->handle == NULL) {
        snprintf(impl->lang_code, sizeof(impl->lang_code), "%s", code);
        return WHISPR_OK;       /* 还没 init：记下来，init 时生效 */
    }

    char err[WHISPR_ERRMSG_MAX];
    err[0] = '\0';
    int32_t rc = whispr_apple_reconfigure(impl->handle, code, err, sizeof(err));
    if (rc != WHISPR_APPLE_OK) {
        ap_set_error(impl, err[0] != '\0' ? err : "Apple 引擎语种切换失败");
        return rc == WHISPR_APPLE_ERR_ASSETS ? WHISPR_ERR_MODEL_LOAD
                                             : WHISPR_ERR_INVALID_ARG;
    }
    snprintf(impl->lang_code, sizeof(impl->lang_code), "%s", code);

    if (whispr_apple_locale_ready(impl->handle) == 0) {
        ap_set_error(impl, "Apple 引擎语种的系统离线模型尚未安装：已在后台开始下载");
        return WHISPR_ERR_MODEL_LOAD;
    }
    return WHISPR_OK;
}

static whispr_error_t apple_transcribe(whispr_asr_engine_t *self,
                                       const float *samples, size_t n_samples,
                                       int sample_rate, whispr_asr_result_t *out)
{
    apple_impl_t *impl = (apple_impl_t *)self->impl;
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_asr_result_init(out);
    if (impl == NULL || !impl->inited || impl->handle == NULL) {
        return WHISPR_ERR_ENGINE;
    }
    if (samples == NULL || n_samples == 0) {
        return WHISPR_OK;       /* 空音频 = 空结果 */
    }
    if (sample_rate <= 0) {
        sample_rate = WHISPR_SAMPLE_RATE;
    }

    char raw[WHISPR_ASR_TEXT_MAX];
    char err[WHISPR_ERRMSG_MAX];
    raw[0] = '\0';
    err[0] = '\0';

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int32_t rc = whispr_apple_transcribe(impl->handle, samples, n_samples,
                                         sample_rate, raw, sizeof(raw),
                                         err, sizeof(err));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ane_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0
                    + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    AP_DEBUG("ane transcribe: %.0f ms audio=%.2f s (RTF %.3f) rc=%d",
             ane_ms, (double)n_samples / (double)(sample_rate > 0 ? sample_rate : 1),
             ane_ms / (1000.0 * ((double)n_samples
                                 / (double)(sample_rate > 0 ? sample_rate : 1))),
             (int)rc);
    if (rc == WHISPR_APPLE_ERR_ASSETS) {
        ap_set_error(impl, err[0] != '\0' ? err : "Apple 引擎语种资产尚未安装");
        return WHISPR_ERR_MODEL_LOAD;
    }
    if (rc != WHISPR_APPLE_OK) {
        ap_set_error(impl, err[0] != '\0' ? err : "Apple 引擎转写失败");
        return WHISPR_ERR_ENGINE;
    }
    impl->last_error[0] = '\0';
    ap_publish_error("");

    /* SpeechTranscriber 偶发在中文全角标点前插空格（"行 ，"），清掉 */
    char cleaned[WHISPR_ASR_TEXT_MAX];
    whispr_apple_clean_punct_spaces(raw, cleaned, sizeof(cleaned));
    size_t len = strlen(cleaned);
    if (len == 0) {
        out->ok = true;         /* 无人声：不是错误 */
        return WHISPR_OK;
    }

    /* 长句缺句末标点：懒加载 CT-Transformer 补齐（中文语音通常已带标点，
     * 因此这条路径几乎不会真的把标点模型留在内存里）。 */
    if (!ap_has_sentence_end(cleaned) && strlen(cleaned) >= 12) {
        struct timespec p0, p1;
        clock_gettime(CLOCK_MONOTONIC, &p0);
        whispr_punct_t *punct = ap_ensure_punct(impl);
        if (punct != NULL) {
            char punctuated[WHISPR_ASR_TEXT_MAX];
            if (whispr_punct_add(punct, cleaned, punctuated, sizeof(punctuated))
                    == WHISPR_OK
                && punctuated[0] != '\0') {
                snprintf(cleaned, sizeof(cleaned), "%s", punctuated);
                len = strlen(cleaned);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &p1);
        AP_DEBUG("punct: %.0f ms",
                 (double)(p1.tv_sec - p0.tv_sec) * 1000.0
                 + (double)(p1.tv_nsec - p0.tv_nsec) / 1e6);
    }

    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(copy, cleaned, len + 1);
    out->text = copy;
    out->len  = len;
    snprintf(out->lang, sizeof(out->lang), "%s",
             strcmp(impl->lang_code, "en") == 0 ? "en" : "zh");
    out->ok = true;
    return WHISPR_OK;
}

static void apple_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *result)
{
    (void)self;
    if (result == NULL) {
        return;
    }
    free(result->text);
    whispr_asr_result_init(result);
}

static void apple_destroy(whispr_asr_engine_t *self)
{
    if (self == NULL) {
        return;
    }
    apple_impl_t *impl = (apple_impl_t *)self->impl;
    if (impl != NULL) {
        if (impl->handle != NULL) {
            whispr_apple_destroy(impl->handle);
            impl->handle = NULL;
        }
        if (impl->punct != NULL) {
            whispr_punct_destroy(impl->punct);
            impl->punct = NULL;
        }
        free(impl);
        self->impl = NULL;
    }
    free(self);
}

/* ============================== 工厂 / 诊断 ============================== */

whispr_asr_engine_t *whispr_engine_apple_create(void)
{
    whispr_asr_engine_t *engine = (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    apple_impl_t *impl = (apple_impl_t *)calloc(1, sizeof(*impl));
    if (impl == NULL) {
        free(engine);
        return NULL;
    }
    engine->name            = "apple";
    engine->sliding_window  = false;   /* VAD 切句后逐句整段解码（ANE 极快） */
    engine->word_timestamps = false;   /* SpeechTranscriber 不暴露词级时间戳 */
    engine->init            = apple_init;
    engine->transcribe      = apple_transcribe;
    engine->configure       = apple_configure;
    engine->free_result     = apple_free_result;
    engine->destroy         = apple_destroy;
    engine->impl            = impl;
    return engine;
}

const char *whispr_engine_apple_last_error(void)
{
    /* 由 main.c 在 error 事件 / engine_load_hint 里透传
     * （语种资产下载提示 / 系统不支持原因）。 */
    return g_apple_last_error;
}
