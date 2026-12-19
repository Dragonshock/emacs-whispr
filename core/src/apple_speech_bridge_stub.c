/*
 * apple_speech_bridge_stub.c -- 未启用 Apple SpeechAnalyzer 时的同签名降级实现
 *
 * 只在 `WHISPR_HAS_APPLE_SPEECH=0`（老 SDK / `-DWHISPR_ENABLE_APPLE_SPEECH=OFF`）
 * 时参与编译。目的：让 engine_apple.c、main.c 与单测完全不需要 `#ifdef`
 * 分支就能链接 —— 所有入口返回“不可用”，`query_assets_json` 仍然产出合法
 * JSON（hello 可以直接内嵌，Emacs 侧无需特殊处理）。
 *
 * 注意：本文件与 apple_speech_bridge.swift 是互斥符号来源，同一构建里只会
 * 有一个生效（CMake 保证 whispr_apple_speech 静态库只在可用时才链接）。
 */
#include <stdio.h>
#include <string.h>

#include "apple_speech_bridge.h"

#if !defined(WHISPR_HAS_APPLE_SPEECH) || !WHISPR_HAS_APPLE_SPEECH

int32_t whispr_apple_is_available(void)
{
    return 0;
}

int32_t whispr_apple_query_assets_json(char *out_json, size_t out_cap)
{
    static const char kJSON[] =
        "{\"available\":false,\"installed_locales\":[],"
        "\"supported_locales\":[],"
        "\"zh_cn_status\":\"unavailable\","
        "\"en_us_status\":\"unavailable\","
        "\"yue_cn_status\":\"unavailable\","
        "\"requested_locale\":\"zh_CN\","
        "\"reason\":\"本构建未启用 Apple SpeechAnalyzer（需要 macOS 26+ SDK 且 "
        "WHISPR_ENABLE_APPLE_SPEECH=ON）\"}";
    if (out_json == NULL || out_cap < sizeof(kJSON)) {
        if (out_json != NULL && out_cap > 0) {
            out_json[0] = '\0';
        }
        return 0;
    }
    memcpy(out_json, kJSON, sizeof(kJSON));
    return (int32_t)(sizeof(kJSON) - 1);
}

void *whispr_apple_create(const char *lang_code, char *err_buf, size_t err_cap)
{
    (void)lang_code;
    if (err_buf != NULL && err_cap > 0) {
        snprintf(err_buf, err_cap,
                 "本构建未启用 Apple SpeechAnalyzer 引擎"
                 "（需要 macOS 26+ SDK 且 WHISPR_ENABLE_APPLE_SPEECH=ON）");
    }
    return NULL;
}

int32_t whispr_apple_reconfigure(void *handle, const char *lang_code,
                                 char *err_buf, size_t err_cap)
{
    (void)handle;
    (void)lang_code;
    if (err_buf != NULL && err_cap > 0) {
        snprintf(err_buf, err_cap, "本构建未启用 Apple SpeechAnalyzer 引擎");
    }
    return WHISPR_APPLE_ERR_UNAVAILABLE;
}

int32_t whispr_apple_transcribe(void *handle, const float *samples,
                                size_t n_samples, int32_t sample_rate,
                                char *out_text, size_t out_cap,
                                char *err_buf, size_t err_cap)
{
    (void)handle;
    (void)samples;
    (void)n_samples;
    (void)sample_rate;
    if (out_text != NULL && out_cap > 0) {
        out_text[0] = '\0';
    }
    if (err_buf != NULL && err_cap > 0) {
        snprintf(err_buf, err_cap, "本构建未启用 Apple SpeechAnalyzer 引擎");
    }
    return WHISPR_APPLE_ERR_UNAVAILABLE;
}

/*
 * V5-3b：热词下发。stub 里同样先判 handle，保证 engine_apple.c 与单测在
 * `-DWHISPR_ENABLE_APPLE_SPEECH=OFF` 构建下拿到与 Swift 实现完全一致的语义：
 *   handle == NULL                -> WHISPR_APPLE_ERR_ARG
 *   其它（本构建没有 AnalysisContext） -> WHISPR_APPLE_ERR_UNAVAILABLE
 * 两种返回码都不是致命错误：引擎只是“没有热词偏置”，照常转写。
 */
int32_t whispr_apple_set_hotwords(void *handle, const char *hotwords_csv,
                                  char *err_buf, size_t err_cap)
{
    (void)hotwords_csv;
    if (handle == NULL) {
        if (err_buf != NULL && err_cap > 0) {
            snprintf(err_buf, err_cap, "Apple 引擎句柄为空");
        }
        return WHISPR_APPLE_ERR_ARG;
    }
    if (err_buf != NULL && err_cap > 0) {
        snprintf(err_buf, err_cap,
                 "本构建未启用 Apple SpeechAnalyzer 热词（AnalysisContext）");
    }
    return WHISPR_APPLE_ERR_UNAVAILABLE;
}

int32_t whispr_apple_locale_ready(void *handle)
{
    /* 与 Swift 实现保持同一契约：-1 = 句柄无效，0 = 资产未就绪（本构建恒为 0）。
     * 调用方（engine_apple.c）依赖这个区分，stub 不能一律返回 0。 */
    if (handle == NULL) {
        return -1;
    }
    return 0;
}

void whispr_apple_destroy(void *handle)
{
    (void)handle;
}

#endif /* !WHISPR_HAS_APPLE_SPEECH */
