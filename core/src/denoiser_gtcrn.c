/*
 * denoiser_gtcrn.c -- GTCRN 神经降噪（sherpa-onnx C API 封装）
 *
 * 实测离线 GTCRN 的输出长度是 256 样点的整数倍（n=512 -> 512、n=300 -> 256、
 * n=128 -> 0）。为了让 VAD 侧链的 512 样点窗口时间轴完全不漂移，我们在
 * 内部把不足 256 整数倍的输入零填充到 256 的倍数再运行，最后截回原长度。
 * 每次 Run 的返回值都必须用 SherpaOnnxDestroyDenoisedAudio 释放（ASan 会抓漏）。
 */
#include "denoiser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

#define DENOISER_BLOCK_ALIGN 256

struct whispr_denoiser {
    const SherpaOnnxOfflineSpeechDenoiser *sd;
    int    sample_rate;
    float *in_buf;          /* 零填充后的输入（复用以避免热路径反复 malloc） */
    size_t buf_cap;
};

whispr_denoiser_t *whispr_denoiser_create(const char *model_path, int sample_rate)
{
    if (model_path == NULL || model_path[0] == '\0') {
        return NULL;
    }
    if (sample_rate <= 0) {
        sample_rate = WHISPR_SAMPLE_RATE;
    }

    char path[WHISPR_PATH_MAX];
    if (whispr_expand_path(model_path, path, sizeof(path)) != WHISPR_OK) {
        return NULL;
    }

    SherpaOnnxOfflineSpeechDenoiserConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.model.gtcrn.model = path;
    cfg.model.num_threads = 1;
    cfg.model.debug       = 0;
    cfg.model.provider    = "cpu";

    const SherpaOnnxOfflineSpeechDenoiser *sd =
        SherpaOnnxCreateOfflineSpeechDenoiser(&cfg);
    if (sd == NULL) {
        return NULL;
    }

    int model_sr = SherpaOnnxOfflineSpeechDenoiserGetSampleRate(sd);
    if (model_sr != sample_rate) {
        SherpaOnnxDestroyOfflineSpeechDenoiser(sd);
        return NULL;
    }

    whispr_denoiser_t *d = (whispr_denoiser_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        SherpaOnnxDestroyOfflineSpeechDenoiser(sd);
        return NULL;
    }
    d->sd          = sd;
    d->sample_rate = model_sr;
    return d;
}

void whispr_denoiser_destroy(whispr_denoiser_t *d)
{
    if (d == NULL) {
        return;
    }
    if (d->sd != NULL) {
        SherpaOnnxDestroyOfflineSpeechDenoiser(d->sd);
        d->sd = NULL;
    }
    free(d->in_buf);
    free(d);
}

int whispr_denoiser_sample_rate(const whispr_denoiser_t *d)
{
    return d != NULL ? d->sample_rate : 0;
}

static bool denoiser_reserve(whispr_denoiser_t *d, size_t need)
{
    if (need <= d->buf_cap) {
        return true;
    }
    size_t cap = d->buf_cap != 0 ? d->buf_cap : 512;
    while (cap < need) {
        cap *= 2;
    }
    float *in_new = (float *)realloc(d->in_buf, cap * sizeof(float));
    if (in_new == NULL) {
        return false;
    }
    d->in_buf = in_new;
    d->buf_cap = cap;
    return true;
}

whispr_error_t whispr_denoiser_process(whispr_denoiser_t *d,
                                       const float *samples, size_t n,
                                       float *out, size_t out_cap)
{
    if (d == NULL || d->sd == NULL || out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (samples == NULL && n > 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n == 0) {
        return WHISPR_OK;
    }
    if (out_cap < n) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }

    size_t padded = ((n + DENOISER_BLOCK_ALIGN - 1) / DENOISER_BLOCK_ALIGN)
                    * DENOISER_BLOCK_ALIGN;
    if (padded < DENOISER_BLOCK_ALIGN) {
        padded = DENOISER_BLOCK_ALIGN;
    }
    if (!denoiser_reserve(d, padded)) {
        return WHISPR_ERR_OOM;
    }

    memcpy(d->in_buf, samples, n * sizeof(float));
    if (padded > n) {
        memset(d->in_buf + n, 0, (padded - n) * sizeof(float));
    }

    const SherpaOnnxDenoisedAudio *denoised =
        SherpaOnnxOfflineSpeechDenoiserRun(d->sd, d->in_buf, (int32_t)padded,
                                           d->sample_rate);
    if (denoised == NULL) {
        return WHISPR_ERR_ENGINE;
    }

    size_t got = denoised->n > 0 ? (size_t)denoised->n : 0;
    if (denoised->samples != NULL && got > 0) {
        size_t copy = got < n ? got : n;
        memcpy(out, denoised->samples, copy * sizeof(float));
        if (copy < n) {
            memset(out + copy, 0, (n - copy) * sizeof(float));
        }
    } else {
        /* 极短输入或模型未产出有效帧：退回原信号，保证 VAD 看到连续时间轴 */
        memcpy(out, samples, n * sizeof(float));
    }

    /* 严格释放：每次 Run 的返回值只释放一次 */
    SherpaOnnxDestroyDenoisedAudio(denoised);
    return WHISPR_OK;
}
