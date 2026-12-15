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

whispr_error_t whispr_punct_add(const whispr_punct_t *p, const char *in,
                                char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (p == NULL || p->impl == NULL || in == NULL || in[0] == '\0') {
        copy_text(out, cap, in);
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
