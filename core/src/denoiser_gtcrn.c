/*
 * denoiser_gtcrn.c -- GTCRN 神经降噪（sherpa-onnx C API 封装）
 *
 * 实测离线 GTCRN 的输出长度是 256 样点的整数倍（n=512 -> 512、n=300 -> 256、
 * n=128 -> 0）。为了让 VAD 侧链的 512 样点窗口时间轴完全不漂移，我们在
 * 内部把输入零填充到 256 的整数倍再运行，最后截回原长度。
 *
 * V3-1 性能与边界修复：
 *   - 每次推理前拼接最近 256 样点左上下文（首次/重置后为 0），推理后从
 *     输出偏移 256 处裁剪出当前批次的 n 个样点，消除块边界接缝；
 *   - 输入 RMS < 0.0025 时判定为静音，直接复用输入、跳过 ONNX 推理；
 *   - in_buf 跨调用复用且只增长不重分配，热路径零 malloc；
 *   - 每次 Run 的返回值在所有路径上都严格用 SherpaOnnxDestroyDenoisedAudio
 *     释放一次（ASan 会抓漏）。
 */
#include "denoiser.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

#define DENOISER_BLOCK_ALIGN   256
#define DENOISER_CONTEXT       256
#define DENOISER_SILENCE_RMS   0.0025

struct whispr_denoiser {
    const SherpaOnnxOfflineSpeechDenoiser *sd;
    int    sample_rate;
    float *in_buf;          /* 左上下文 + 当前输入 + 对齐填充（跨调用复用） */
    size_t buf_cap;
    float  history[DENOISER_CONTEXT]; /* 上一批末尾 256 个原始输入样点 */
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

void whispr_denoiser_reset(whispr_denoiser_t *d)
{
    if (d == NULL) {
        return;
    }
    memset(d->history, 0, sizeof(d->history));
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
    size_t cap = d->buf_cap != 0 ? d->buf_cap : 1024;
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

static void denoiser_push_history(whispr_denoiser_t *d,
                                  const float *samples, size_t n)
{
    if (n >= DENOISER_CONTEXT) {
        memcpy(d->history, samples + (n - DENOISER_CONTEXT),
               DENOISER_CONTEXT * sizeof(float));
        return;
    }
    size_t keep = DENOISER_CONTEXT - n;
    memmove(d->history, d->history + n, keep * sizeof(float));
    memcpy(d->history + keep, samples, n * sizeof(float));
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

    /* 静音能量门控：近静音片段直接透传，避免无意义的 ONNX 推理。 */
    double energy = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)samples[i];
        energy += v * v;
    }
    double rms = sqrt(energy / (double)n);
    if (!(rms >= DENOISER_SILENCE_RMS)) {   /* 同时挡住 NaN */
        memcpy(out, samples, n * sizeof(float));
        denoiser_push_history(d, samples, n);
        return WHISPR_OK;
    }

    size_t total = DENOISER_CONTEXT + n;
    size_t padded = ((total + DENOISER_BLOCK_ALIGN - 1) / DENOISER_BLOCK_ALIGN)
                    * DENOISER_BLOCK_ALIGN;
    if (padded < DENOISER_BLOCK_ALIGN) {
        padded = DENOISER_BLOCK_ALIGN;
    }
    if (!denoiser_reserve(d, padded)) {
        return WHISPR_ERR_OOM;
    }

    memcpy(d->in_buf, d->history, DENOISER_CONTEXT * sizeof(float));
    memcpy(d->in_buf + DENOISER_CONTEXT, samples, n * sizeof(float));
    if (padded > total) {
        memset(d->in_buf + total, 0, (padded - total) * sizeof(float));
    }

    const SherpaOnnxDenoisedAudio *denoised =
        SherpaOnnxOfflineSpeechDenoiserRun(d->sd, d->in_buf, (int32_t)padded,
                                           d->sample_rate);
    if (denoised == NULL) {
        return WHISPR_ERR_ENGINE;
    }

    size_t got = denoised->n > 0 ? (size_t)denoised->n : 0;
    if (denoised->samples != NULL && got > DENOISER_CONTEXT) {
        /* 裁剪掉 256 样点左上下文，只保留当前输入对应的输出区间 */
        size_t avail = got - DENOISER_CONTEXT;
        size_t copy = avail < n ? avail : n;
        memcpy(out, denoised->samples + DENOISER_CONTEXT, copy * sizeof(float));
        if (copy < n) {
            memset(out + copy, 0, (n - copy) * sizeof(float));
        }
    } else {
        /* 极短输入或模型未产出有效帧：退回原信号，保证 VAD 看到连续时间轴 */
        memcpy(out, samples, n * sizeof(float));
    }

    denoiser_push_history(d, samples, n);

    /* 严格释放：每次 Run 的返回值只释放一次 */
    SherpaOnnxDestroyDenoisedAudio(denoised);
    return WHISPR_OK;
}
