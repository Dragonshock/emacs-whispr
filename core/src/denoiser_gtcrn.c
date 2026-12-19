/*
 * denoiser_gtcrn.c -- GTCRN 有状态流式神经降噪（sherpa-onnx OnlineSpeechDenoiser）
 *
 * V5-1a：底层从离线整句接口 SherpaOnnxOfflineSpeechDenoiser 切换为 sherpa-onnx
 * 原生有状态流式接口 SherpaOnnxOnlineSpeechDenoiser（同一个 gtcrn_simple.onnx）。
 * 实时采集每 20 ms（320 样点）喂一块，旧实现每块都要"[256 历史 + n + 尾零]
 * 整段离线推理 + 裁剪"，GTCRN 内部的 GRU/TCN 循环记忆每秒被从零清空 50 次，
 * STFT 右侧还被补零污染。切到 OnlineSpeechDenoiser 后 GRU 记忆跨块连续，
 * 只在真正的长静音（1.5 s）或显式 reset 时才清零。
 *
 * ===================== 严格 1:1 样点对齐 FIFO 不变量 =====================
 *
 * sherpa-onnx 的 OnlineSpeechDenoiser 内部按 frame_shift（gtcrn_simple 为
 * 256 样点 = 16 ms，运行时经 SherpaOnnxOnlineSpeechDenoiserGetFrameShiftInSamples
 * 读取）攒帧，并且**恒定滞后一整帧**才吐出样点：
 *
 *     累计输出 = 累计输入 - (frame_shift + 累计输入 % frame_shift)
 *
 * 也就是说模型内部残余样点数 R ∈ [S, 2S-1]（S = frame_shift）。为了让
 * whispr_denoiser_process() 对**任意**块长 n >= 0（实时 320、既有单测的
 * 0/1/7/128/256/300/512/1600/4800）都严格写出 n 个样点、且热路径零 malloc：
 *
 *   - 内部固定环形 FIFO（float fifo[4096]，编译期容量，无 realloc）；
 *   - create()/reset() 时先 SherpaOnnxOnlineSpeechDenoiserReset()，往 FIFO
 *     预充 S 个 0.0f，再用 S 个 0.0f 预热一帧模型（让模型内部残差恰好
 *     等于 S）。于是任意时刻 FIFO 存量 F = S - (累计输入 % S) ∈ [1, S]：
 *     每次 Run 返回 m = R_prev + chunk - R_new 个样点，先推入 FIFO 再弹出
 *     chunk 个写回 out，收支恒为 F_k = F_{k-1} + m - n，**永不下溢、永不
 *     溢出**；净群延迟固定约 16 ms（远小于 800 ms 句首 pre_roll）。
 *   - 一次性送入 Run 的样点最多 512（>= 2 * S）个，大块按 512 分片；
 *   - 每次 Run 的非 NULL 返回值严格 SherpaOnnxDestroyDenoisedAudio() 释放一次。
 *
 * =========================== 静音门控 / 记忆保持 ===========================
 *
 *   - !active_state 且当前块 RMS < 0.0025（同时挡住 NaN）时直接 memcpy 透传，
 *     完全不调 ONNX（保住 test_v3_perf_and_fixes.c:107-125 的逐比特契约）；
 *   - 一旦 RMS >= 0.0025 进入 active_state，即使后续某块短暂低于门限（字间
 *     清辅音 / 呼吸停顿）也继续喂模型，保持 GRU 记忆与尾音连续；
 *   - active_state 下累计连续低能量 >= 1.5 s 才 Reset 模型、清空 FIFO、
 *     重新预充 S 个 0.0f，回到休眠透传态。
 *
 * 线程约定：非线程安全，只由 streaming 的单一消费线程调用。
 */
#include "denoiser.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

/* 单次送入 OnlineSpeechDenoiser 的最大样点数（>= 2 * frame_shift 256） */
#define DENOISER_RUN_CHUNK             512

/* 模型帧移兜底（gtcrn_simple 运行时返回 256 = 16 ms） */
#define DENOISER_DEFAULT_FRAME_SHIFT   256

/* 帧移上限：异常模型/异常返回值一律截到上限，防栈与环形 FIFO 溢出 */
#define DENOISER_FRAME_SHIFT_MAX       1024

/*
 * 固定环形 FIFO 容量（编译期常数，热路径零 malloc/realloc）。
 * 峰值占用 <= 3 * DENOISER_FRAME_SHIFT_MAX + DENOISER_RUN_CHUNK = 3584。
 */
#define WHISPR_DENOISER_FIFO_CAP       4096

/* 静音能量门限（与 V3-1 完全一致） */
#define DENOISER_SILENCE_RMS           0.0025

/* 连续静音累计多久后 Reset 模型并回到休眠透传态（1.5 s） */
#define DENOISER_SILENCE_RESET_MS      1500

struct whispr_denoiser {
    const SherpaOnnxOnlineSpeechDenoiser *sd;
    int    sample_rate;
    int    frame_shift;                          /* 已校验的帧移 S */
    float  fifo[WHISPR_DENOISER_FIFO_CAP];
    size_t fifo_head;                            /* 读位置 */
    size_t fifo_tail;                            /* 写位置 */
    size_t fifo_count;                           /* 当前存量 */
    bool   active_state;                         /* 是否处于语音段（模型记忆有效） */
    size_t silence_run;                          /* active_state 下连续低能量样点数 */
};

/* ============================== 环形 FIFO ============================== */

static void denoiser_fifo_clear(whispr_denoiser_t *d)
{
    d->fifo_head  = 0;
    d->fifo_tail  = 0;
    d->fifo_count = 0;
}

/* 推入 n 个样点；容量由不变量保证够用，这里仍做防御性截断 */
static void denoiser_fifo_push(whispr_denoiser_t *d, const float *samples, size_t n)
{
    if (samples == NULL || n == 0) {
        return;
    }
    size_t space = WHISPR_DENOISER_FIFO_CAP - d->fifo_count;
    if (n > space) {
        n = space;
    }
    for (size_t i = 0; i < n; i++) {
        d->fifo[d->fifo_tail] = samples[i];
        d->fifo_tail = (d->fifo_tail + 1) % WHISPR_DENOISER_FIFO_CAP;
    }
    d->fifo_count += n;
}

/* 预充 n 个 0.0f（不变量：n == frame_shift） */
static void denoiser_fifo_push_zeros(whispr_denoiser_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        d->fifo[d->fifo_tail] = 0.0f;
        d->fifo_tail = (d->fifo_tail + 1) % WHISPR_DENOISER_FIFO_CAP;
    }
    d->fifo_count += n;
}

/*
 * 弹出 n 个样点写进 out。不变量保证存量恒 >= n（见文件头证明）；
 * 万一模型版本行为变化导致存量不足，用 0 补齐尾部 —— 输出长度依旧严格为 n，
 * 时间轴不漂移，也绝不越界。
 */
static void denoiser_fifo_pop(whispr_denoiser_t *d, float *out, size_t n)
{
    size_t avail = d->fifo_count < n ? d->fifo_count : n;
    for (size_t i = 0; i < avail; i++) {
        out[i] = d->fifo[d->fifo_head];
        d->fifo_head = (d->fifo_head + 1) % WHISPR_DENOISER_FIFO_CAP;
    }
    d->fifo_count -= avail;
    if (avail < n) {
        memset(out + avail, 0, (n - avail) * sizeof(float));
    }
}

/* ============================ 模型状态重置 ============================ */

/*
 * 回到"刚创建"的状态：
 *   1) 清空模型内部 GRU/STFT 记忆；
 *   2) 清空并预充 frame_shift 个 0.0f；
 *   3) 用 frame_shift 个 0.0f 预热模型一帧，使内部残差恰好为一个帧移，
 *      保证之后任意块长都能从 FIFO 里取到等长样点（见文件头不变量）；
 *   4) active_state = false、silence_run = 0（回到静音透传态）。
 */
static void denoiser_restart(whispr_denoiser_t *d)
{
    SherpaOnnxOnlineSpeechDenoiserReset(d->sd);
    denoiser_fifo_clear(d);
    denoiser_fifo_push_zeros(d, (size_t)d->frame_shift);

    float zeros[DENOISER_FRAME_SHIFT_MAX];
    memset(zeros, 0, (size_t)d->frame_shift * sizeof(float));
    const SherpaOnnxDenoisedAudio *warm =
        SherpaOnnxOnlineSpeechDenoiserRun(d->sd, zeros, d->frame_shift,
                                          d->sample_rate);
    if (warm != NULL) {
        if (warm->samples != NULL && warm->n > 0) {
            denoiser_fifo_push(d, warm->samples, (size_t)warm->n);
        }
        /* 严格释放：每个非 NULL 返回值只释放一次 */
        SherpaOnnxDestroyDenoisedAudio(warm);
    }

    d->active_state = false;
    d->silence_run  = 0;
}

/* ============================== 生命周期 ============================== */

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

    SherpaOnnxOnlineSpeechDenoiserConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.model.gtcrn.model = path;
    cfg.model.num_threads = 1;
    cfg.model.debug       = 0;
    cfg.model.provider    = "cpu";

    const SherpaOnnxOnlineSpeechDenoiser *sd =
        SherpaOnnxCreateOnlineSpeechDenoiser(&cfg);
    if (sd == NULL) {
        return NULL;
    }

    int model_sr = SherpaOnnxOnlineSpeechDenoiserGetSampleRate(sd);
    if (model_sr != sample_rate) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd);
        return NULL;
    }

    int frame_shift = SherpaOnnxOnlineSpeechDenoiserGetFrameShiftInSamples(sd);
    if (frame_shift <= 0) {
        frame_shift = DENOISER_DEFAULT_FRAME_SHIFT;
    }
    if (frame_shift > DENOISER_FRAME_SHIFT_MAX) {
        frame_shift = DENOISER_FRAME_SHIFT_MAX;
    }

    whispr_denoiser_t *d = (whispr_denoiser_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd);
        return NULL;
    }
    d->sd          = sd;
    d->sample_rate = model_sr;
    d->frame_shift = frame_shift;
    denoiser_restart(d);            /* Reset + 预充 frame_shift 个 0.0f */
    return d;
}

void whispr_denoiser_destroy(whispr_denoiser_t *d)
{
    if (d == NULL) {
        return;
    }
    if (d->sd != NULL) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(d->sd);
        d->sd = NULL;
    }
    free(d);
}

void whispr_denoiser_reset(whispr_denoiser_t *d)
{
    if (d == NULL) {
        return;
    }
    denoiser_restart(d);
}

int whispr_denoiser_sample_rate(const whispr_denoiser_t *d)
{
    return d != NULL ? d->sample_rate : 0;
}

/* ============================== 主流程 ============================== */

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

    double energy = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)samples[i];
        energy += v * v;
    }
    double rms = sqrt(energy / (double)n);
    bool voiced = rms >= DENOISER_SILENCE_RMS;     /* NaN 比较为 false */

    if (!d->active_state && !voiced) {
        /* 休眠态静音透传：不调 ONNX，逐比特原样返回（V3-1 单测契约） */
        memcpy(out, samples, n * sizeof(float));
        return WHISPR_OK;
    }

    if (voiced) {
        d->active_state = true;
        d->silence_run  = 0;
    } else {
        /* 语音段里的短暂低能量（清辅音/呼吸停顿）：继续喂模型保住 GRU 记忆 */
        d->silence_run += n;
    }

    /* 按最多 DENOISER_RUN_CHUNK 分片送入，边推边弹，严格 1:1 写出 n 个样点 */
    size_t off = 0;
    while (off < n) {
        size_t chunk = n - off > DENOISER_RUN_CHUNK ? DENOISER_RUN_CHUNK : n - off;
        const SherpaOnnxDenoisedAudio *denoised =
            SherpaOnnxOnlineSpeechDenoiserRun(d->sd, samples + off,
                                              (int32_t)chunk, d->sample_rate);
        if (denoised != NULL) {
            if (denoised->samples != NULL && denoised->n > 0) {
                denoiser_fifo_push(d, denoised->samples, (size_t)denoised->n);
            }
            /* 严格释放：每个非 NULL 返回值只释放一次 */
            SherpaOnnxDestroyDenoisedAudio(denoised);
        }
        denoiser_fifo_pop(d, out + off, chunk);
        off += chunk;
    }

    /* 长静音（>= 1.5 s）：回到休眠透传态，避免把底噪反复送进模型 */
    size_t silence_limit =
        (size_t)d->sample_rate * DENOISER_SILENCE_RESET_MS / 1000;
    if (d->silence_run >= silence_limit) {
        denoiser_restart(d);
    }

    return WHISPR_OK;
}
