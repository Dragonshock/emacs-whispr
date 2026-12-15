/*
 * punct_ct.c -- CT-Transformer 中英标点恢复（sherpa-onnx C API）
 *
 * 严格配对：
 *   SherpaOnnxCreateOfflinePunctuation -> SherpaOnnxDestroyOfflinePunctuation
 *   SherpaOfflinePunctuationAddPunct   -> SherpaOfflinePunctuationFreeText
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "punct.h"
#include "sherpa-onnx/c-api/c-api.h"

struct whispr_punct {
    const SherpaOnnxOfflinePunctuation *impl;
    char model_path[WHISPR_PATH_MAX];
};

static bool copy_text(char *out, size_t cap, const char *in)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    if (in == NULL) {
        out[0] = '\0';
        return true;
    }
    size_t n = strlen(in);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, in, n);
    out[n] = '\0';
    return true;
}

static bool find_model(const char *models_dir, char *out, size_t cap)
{
    char base[WHISPR_PATH_MAX];
    const char *src = (models_dir != NULL && models_dir[0] != '\0')
                          ? models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(src, base, sizeof(base)) != WHISPR_OK) {
        return false;
    }

    static const char *const kCandidates[] = {
        "/punct-zh-en/model.int8.onnx",
        "/punct-zh-en/model.onnx",
        "/model.int8.onnx",
        "/model.onnx",
        NULL,
    };
    for (size_t i = 0; kCandidates[i] != NULL; i++) {
        int n = snprintf(out, cap, "%s%s", base, kCandidates[i]);
        if (n > 0 && (size_t)n < cap && access(out, R_OK) == 0) {
            return true;
        }
    }
    return false;
}

whispr_punct_t *whispr_punct_create(const char *models_dir)
{
    char model_path[WHISPR_PATH_MAX];
    if (!find_model(models_dir, model_path, sizeof(model_path))) {
        return NULL;
    }

    whispr_punct_t *p = (whispr_punct_t *)calloc(1, sizeof(*p));
    if (p == NULL) {
        return NULL;
    }
    snprintf(p->model_path, sizeof(p->model_path), "%s", model_path);

    SherpaOnnxOfflinePunctuationConfig config;
    memset(&config, 0, sizeof(config));
    config.model.ct_transformer = p->model_path;
    config.model.num_threads    = 2;
    config.model.debug          = 0;
    config.model.provider       = "cpu";

    p->impl = SherpaOnnxCreateOfflinePunctuation(&config);
    if (p->impl == NULL) {
        free(p);
        return NULL;
    }
    return p;
}

bool whispr_punct_loaded(const whispr_punct_t *p)
{
    return p != NULL && p->impl != NULL;
}

/* 判断字符串中是否包含 CJK 汉字（U+4E00..U+9FFF） */
static bool has_cjk_hanzi(const char *s)
{
    if (s == NULL) {
        return false;
    }
    const unsigned char *p = (const unsigned char *)s;
    while (*p != '\0') {
        if (*p >= 0xE4 && *p <= 0xE9 && p[1] != '\0' && p[2] != '\0') {
            unsigned cp = ((unsigned)(p[0] & 0x0F) << 12)
                        | (((unsigned)p[1] & 0x3F) << 6)
                        | ((unsigned)p[2] & 0x3F);
            if (cp >= 0x4E00 && cp <= 0x9FFF) {
                return true;
            }
            p += 3;
        } else if (*p < 0x80) {
            p++;
        } else if ((*p & 0xE0) == 0xC0 && p[1] != '\0') {
            p += 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] != '\0' && p[2] != '\0') {
            p += 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] != '\0' && p[2] != '\0' && p[3] != '\0') {
            p += 4;
        } else {
            p++;
        }
    }
    return false;
}

/* 纯英文文本时，把 CT-Transformer 插入的全角中文标点转为英文半角标点+空格 */
static void normalize_pure_english_punct(char *buf, size_t cap)
{
    if (buf == NULL || buf[0] == '\0' || has_cjk_hanzi(buf)) {
        return;
    }
    char tmp[WHISPR_TEXT_MAX * 4];
    if (cap > sizeof(tmp)) {
        cap = sizeof(tmp);
    }
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)buf;
    while (*p != '\0' && o + 3 < cap) {
        char ascii = 0;
        size_t adv = 0;
        if (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x8C) {        /* ， */
            ascii = ','; adv = 3;
        } else if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x81) { /* 、 */
            ascii = ','; adv = 3;
        } else if (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x82) { /* 。 */
            ascii = '.'; adv = 3;
        } else if (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x9F) { /* ？ */
            ascii = '?'; adv = 3;
        } else if (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x81) { /* ！ */
            ascii = '!'; adv = 3;
        } else if (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x9A) { /* ： */
            ascii = ':'; adv = 3;
        }
        if (ascii != 0) {
            while (o > 0 && tmp[o - 1] == ' ') {
                o--;
            }
            tmp[o++] = ascii;
            p += adv;
            while (*p == ' ') {
                p++;
            }
            if (*p != '\0' && o + 1 < cap) {
                tmp[o++] = ' ';
            }
            continue;
        }
        tmp[o++] = (char)(*p++);
    }
    while (o > 0 && tmp[o - 1] == ' ') {
        o--;
    }
    tmp[o] = '\0';
    memcpy(buf, tmp, o + 1);
}

whispr_error_t whispr_punct_add(const whispr_punct_t *p, const char *in,
                                char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (p == NULL || p->impl == NULL || in == NULL || in[0] == '\0') {
        copy_text(out, cap, in);
        normalize_pure_english_punct(out, cap);
        return WHISPR_OK;
    }

    const char *res = SherpaOfflinePunctuationAddPunct(p->impl, in);
    if (res == NULL || res[0] == '\0') {
        copy_text(out, cap, in);
    } else {
        copy_text(out, cap, res);
    }
    if (res != NULL) {
        SherpaOfflinePunctuationFreeText(res);
    }
    normalize_pure_english_punct(out, cap);
    return WHISPR_OK;
}

void whispr_punct_destroy(whispr_punct_t *p)
{
    if (p == NULL) {
        return;
    }
    if (p->impl != NULL) {
        SherpaOnnxDestroyOfflinePunctuation(p->impl);
        p->impl = NULL;
    }
    free(p);
}
