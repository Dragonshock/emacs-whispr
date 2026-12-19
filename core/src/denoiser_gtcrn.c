/*
 * denoiser_gtcrn.c -- GTCRN 流式神经降噪（sherpa-onnx OnlineSpeechDenoiser）
 *
 * V5-1a：底层从离线整句接口 SherpaOnnxOfflineSpeechDenoiser 切换为 sherpa-onnx
 * 原生有状态流式接口 SherpaOnnxOnlineSpeechDenoiser（同一个 gtcrn_simple.onnx），
 * GTCRN 内部的 GRU/TCN 记忆跨块连续，不再每 20 ms 被从零清空一次。
 *
 * V5-1b：升级为**双实例交错有界记忆流式 GTCRN（Ping-Pong Bounded-Memory）**。
 * 单实例无限记忆在真实高底噪会议室（20261217_084431.wav）连续运行几分钟后，
 * GRU 隐藏态会随长时间非平稳噪声漂移，在停顿处（Silero 本应看到静音的位置）
 * 泄漏 2~4 倍残留噪声，VAD 于是看不见停顿、整场被撞成 12 s 硬切块，远场召回
 * 从 9~10 段掉到 4~5 段。双实例交错的解法是：
 *
 *   - 主实例跑 12 帧（192 ms）后**被重置**，记忆长度被硬性封顶；
 *   - 另一个实例在最后 6 帧（96 ms）作为"影子"同步吃完全相同的真实音频，
 *     切换瞬间它已经 96 ms 预热、且帧相位与主实例完全对齐（见下方不变量）；
 *   - 于是既保住 20 ms 实时零冷启动，又让记忆永不漂移，且输出流没有断点。
 *
 * ===================== 严格 1:1 样点对齐 FIFO 不变量 =====================
 *
 * sherpa-onnx 的 OnlineSpeechDenoiser 按 frame_shift（gtcrn_simple 为
 * 256 样点 = 16 ms，运行时经 SherpaOnnxOnlineSpeechDenoiserGetFrameShiftInSamples
 * 读取）攒帧，且**恒定滞后一整帧**才吐出样点：
 *
 *     喂入第 k 帧 -> 返回第 k-1 帧的降噪结果（Reset 后的第一帧返回 0 样点）
 *
 * 为了让 whispr_denoiser_process() 对**任意**块长 n >= 0（实时 320、既有单测的
 * 0/1/7/128/256/300/512/1600/4800）都严格写出 n 个样点、热路径零 malloc，
 * 并且让输出与调用方块长**逐比特无关**：
 *
 *   - 所有样点先进定长凑帧缓冲 in_rem[S]，凑满一帧才做 VAD 判定与模型推理，
 *     因此模型永远只看到"整帧"序列，320 喂入与 4800 喂入的帧序列完全一致；
 *   - 重启（create/reset/长静音/唤醒）时，对两个实例都 Reset()，环形 FIFO
 *     预充精确 2 * S 个 0.0f（S 供凑帧、S 对应模型首帧滞后 = 恒定 32 ms
 *     群延迟），不再需要向模型喂预热零帧；
 *   - 任意时刻 fifo_count + in_rem_len == S（首帧之后；见下方收支证明），
 *     因此永不欠载、永不溢出；
 *   - 每次 Run 的非 NULL 返回值严格 SherpaOnnxDestroyDenoisedAudio() 释放一次。
 *
 *   收支证明：设已消耗 k = m*S + r（0 <= r < S）个样点，完成 m 帧。Reset 后
 *   第一帧返回 0 样点，之后每帧返回 S 个，故累计推入 = S*(m-1)（m >= 1）。
 *   fifo = 2S + S*(m-1) - k = S - (k - m*S) = S - r，恒在 [1, S]，故弹出的
 *   n 个样点永远够用；与此同时 in_rem 恰好存 r 个，两者之和恒为 S。
 *
 * =========================== 静音门控 / 记忆保持 ===========================
 *
 *   - 休眠态（!active_state）逐帧看 RMS：帧 RMS < 0.0025 时该帧所有样点逐比特
 *     原样透传（memcpy），完全不调 ONNX（保住 test_v3_perf_and_fixes.c:107-125
 *     的逐比特契约，也不给 30 s 静音任何放大/失真机会）；
 *   - 首个 RMS >= 0.0025 的帧触发唤醒：重置两个实例 + 预充 2S 零，从下一帧
 *     开始推流；
 *   - active_state 下即使某帧 RMS 短暂低于门限（字间清辅音 / 呼吸停顿）也继续
 *     喂模型，保持记忆与尾音连续；只有累计连续低能量 >= 1.5 s 才 restart()
 *     回到休眠透传态（按帧计时，与调用方块长无关）。
 *
 * 线程约定与内存契约（V5-1b R2 澄清）：
 *
 *   - whispr_denoiser_process() 运行在**非实时音频消费线程**上（streaming 的
 *     单一消费线程 / transcribe_file 的解码循环），绝不是 CoreAudio 实时
 *     回调：那里只做 deinterleave 与 ringbuf 拷贝，任何 ONNX 推理都不会在
 *     实时线程上发生。
 *   - **本封装自身**的热路径零 malloc / 零 realloc / 零 free：所有缓冲
 *     （in_rem 凑帧缓冲、环形 FIFO）都是 whispr_denoiser_t 内嵌的定长数组，
 *     编译期容量，生命周期内不再分配。
 *   - 唯一的堆对象来自预编译动态库 libsherpa-onnx-c-api.dylib 的
 *     SherpaOnnxOnlineSpeechDenoiserRun()：按其 C API 契约，每次调用返回的
 *     SherpaOnnxDenoisedAudio 都是它内部 malloc 的对象，本函数在**同一次
 *     调用内**立即用 SherpaOnnxDestroyDenoisedAudio() 精确释放一次（影子
 *     实例那次连内容都不读、直接释放），不存在跨调用累积或泄漏。
 *   - 非线程安全：同一个 whispr_denoiser_t 只允许一个线程调用。
 */
#include "denoiser.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

/* 模型帧移兜底（gtcrn_simple 运行时返回 256 = 16 ms） */
#define DENOISER_DEFAULT_FRAME_SHIFT   256

/* 帧移上限：异常模型/异常返回值一律截到上限，防栈与凑帧缓冲溢出 */
#define DENOISER_FRAME_SHIFT_MAX       1024

/* ---- 双实例交错参数（帧数，乘以 frame_shift 即样点数）----
 *
 * 单实例允许的最长记忆 = CYCLE_FRAMES 帧；影子实例提前 HALF_FRAMES 帧预热，
 * 因此平均上下文记忆龄约 1.5 * HALF_FRAMES 帧。
 */
#define DENOISER_HALF_FRAMES           6      /* 影子预热 6 帧 = 96 ms */
#define DENOISER_CYCLE_FRAMES          (2 * DENOISER_HALF_FRAMES)  /* 192 ms */
/*
 * 为什么是 6（V5-1b R3 单轮实测，scripts/gate-v4-farfield.py 同一口径）：
 *   HALF=6 (192 ms 记忆 / 96 ms 预热)：65 s 7valid/0art、60 s 7valid/0art、
 *          102114 58 finals/56 valid、223505 26/26、30 s 静音&底噪 0 finals —— 全绿
 *   HALF=7 (224 / 112 ms)：102114 55/53 达标，但 65 s、60 s 各出现 2 个
 *          "嗯，好的"抽吸伪影（art=2）—— 不达标
 *   HALF=8 (256 / 128 ms)：65 s art=1、60 s 6valid/art=1 —— 不达标
 * 把记忆龄对齐到 V4-5 离线 300 ms 块的平均上下文年龄（≈150 ms）后，Silero
 * 在真实会议室底噪上的停顿判定最接近 V4 基线：既不吞停顿（保召回），
 * 也不因残留噪声二次放大（保 0 伪影）。
 */

/*
 * 固定环形 FIFO 容量（编译期常数，热路径零 malloc/realloc）。
 * 峰值占用 = 2 * frame_shift <= 2048（预充 1S，且 fifo+in_rem 之后恒为 S）。
 */
#define WHISPR_DENOISER_FIFO_CAP       4096

/* 静音能量门限（与 V3-1 完全一致） */
#define DENOISER_SILENCE_RMS           0.0025

/* 连续静音累计多久后 Reset 模型并回到休眠透传态（1.5 s） */
#define DENOISER_SILENCE_RESET_MS      1500

struct whispr_denoiser {
    /* 双实例：sd[cur] 是主实例，sd[1 - cur] 是影子实例 */
    const SherpaOnnxOnlineSpeechDenoiser *sd[2];
    int    cur;                                  /* 当前主实例下标（0/1） */
    int    phase_frames;                         /* 当前主实例已跑的帧数 */
    int    sample_rate;
    int    frame_shift;                          /* 已校验的帧移 S */

    /* 凑帧缓冲：凑满 S 个样点才做 VAD 判定与模型推理（块长无关的关键） */
    float  in_rem[DENOISER_FRAME_SHIFT_MAX];
    size_t in_rem_len;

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

/* 预充 n 个 0.0f（不变量：重启时 n == 2 * frame_shift） */
static void denoiser_fifo_push_zeros(whispr_denoiser_t *d, size_t n)
{
    if (n > WHISPR_DENOISER_FIFO_CAP - d->fifo_count) {
        n = WHISPR_DENOISER_FIFO_CAP - d->fifo_count;
    }
    for (size_t i = 0; i < n; i++) {
        d->fifo[d->fifo_tail] = 0.0f;
        d->fifo_tail = (d->fifo_tail + 1) % WHISPR_DENOISER_FIFO_CAP;
    }
    d->fifo_count += n;
}

/*
 * 弹出 n 个样点写进 out。不变量保证存量恒 >= n（见文件头收支证明）；
 * 万一 sherpa 版本行为变化导致存量不足，用 0 补齐尾部 —— 输出长度依旧严格
 * 为 n，时间轴不漂移，也绝不越界。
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
 * 回到"刚创建"的状态（两个实例一起）：
 *   1) 对 sd[0]、sd[1] 都 SherpaOnnxOnlineSpeechDenoiserReset()；
 *   2) 清空 FIFO 并预充精确 1 * S 个 0.0f（只留模型首帧滞后那 16 ms，
 *      不再额外塞一帧零洞）；
 *   3) in_rem_len = 0、cur = 0、phase_frames = 0、回到休眠透传态。
 *
 * ============ 唤醒首帧不丢 + 收支不变量（V5-1b R3 证明） ============
 * 唤醒时 restarts 之后立刻把**触发唤醒的当前帧**当作 sd[0] 的第 0 帧喂进去
 * （见 whispr_denoiser_process 的 voiced 分支）：
 *   - 第 0 帧 Run 返回 0 样点（sherpa 的 Reset 后首帧只吸收上下文），FIFO 仍
 *     是 1*S 个 0，此时 fifo + in_rem = S + 0 == S ✓；
 *   - 第 1 帧的 S 个样点在采样循环里正好把 FIFO 弹空（fifo 1*S -> 0），随后
 *     feed 第 1 帧 -> 返回第 0 帧的降噪结果 S 个样点 -> fifo == S ✓；
 *   - 之后每帧同理：fifo = S - r，in_rem = r，和恒为 S，**永不下溢/溢出**，
 *     且唤醒帧的语音上下文被 sd[0] 完整吸收，输出里不会出现整帧丢失。
 */
static void denoiser_restart(whispr_denoiser_t *d)
{
    if (d->sd[0] != NULL) {
        SherpaOnnxOnlineSpeechDenoiserReset(d->sd[0]);
    }
    if (d->sd[1] != NULL) {
        SherpaOnnxOnlineSpeechDenoiserReset(d->sd[1]);
    }

    denoiser_fifo_clear(d);
    denoiser_fifo_push_zeros(d, (size_t)d->frame_shift);   /* 1 * S = 16 ms */

    d->in_rem_len   = 0;
    d->cur          = 0;
    d->phase_frames = 0;
    d->active_state = false;
    d->silence_run  = 0;
}

/*
 * 把凑满的一帧（in_rem，长度 S）喂给模型：
 *
 *   - 主实例 sd[cur]：返回样点推入 FIFO（这是真正输出的一路）；
 *   - 若 phase_frames >= HALF_FRAMES：同一帧也喂给影子实例 sd[1 - cur]，
 *     其输出直接丢弃（只为预热，不参与输出）；
 *   - phase_frames >= CYCLE_FRAMES 时：主实例记忆已达 192 ms 上限，
 *     Reset 它并切换主实例；影子实例此时已预热 160 ms 且帧相位完全对齐。
 *
 * 两个实例在"喂第 k 帧返回第 k-1 帧"的滞后下保持同相位，因此切换瞬间
 * 新主实例的下一帧输出恰好是旧主实例本应输出的下一帧，输出流零断点。
 */
static void denoiser_feed_frame(whispr_denoiser_t *d)
{
    const int S = d->frame_shift;

    /* 1) 主实例：输出推入 FIFO */
    const SherpaOnnxDenoisedAudio *primary =
        SherpaOnnxOnlineSpeechDenoiserRun(d->sd[d->cur], d->in_rem, S,
                                         d->sample_rate);
    if (primary != NULL) {
        if (primary->samples != NULL && primary->n > 0) {
            denoiser_fifo_push(d, primary->samples, (size_t)primary->n);
        }
        /* 严格释放：每个非 NULL 返回值只释放一次 */
        SherpaOnnxDestroyDenoisedAudio(primary);
    }

    /* 2) 影子实例：同一帧预热，输出直接丢弃 */
    if (d->phase_frames >= DENOISER_HALF_FRAMES) {
        const SherpaOnnxDenoisedAudio *shadow =
            SherpaOnnxOnlineSpeechDenoiserRun(d->sd[1 - d->cur], d->in_rem, S,
                                             d->sample_rate);
        if (shadow != NULL) {
            SherpaOnnxDestroyDenoisedAudio(shadow);
        }
    }

    /* 3) 周期到点：清空旧主实例的记忆，主/影子互换 */
    d->phase_frames++;
    if (d->phase_frames >= DENOISER_CYCLE_FRAMES) {
        SherpaOnnxOnlineSpeechDenoiserReset(d->sd[d->cur]);
        d->cur          = 1 - d->cur;
        d->phase_frames = DENOISER_HALF_FRAMES;
    }

    d->in_rem_len = 0;
}

/* 一帧样点的 RMS */
static double denoiser_frame_rms(const float *samples, size_t n)
{
    if (samples == NULL || n == 0) {
        return 0.0;
    }
    double energy = 0.0;
    for (size_t i = 0; i < n; i++) {
        const double v = (double)samples[i];
        energy += v * v;
    }
    return sqrt(energy / (double)n);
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

    /* 双实例：任一创建失败都要把已创建的销毁掉，绝不泄漏 */
    const SherpaOnnxOnlineSpeechDenoiser *sd0 =
        SherpaOnnxCreateOnlineSpeechDenoiser(&cfg);
    if (sd0 == NULL) {
        return NULL;
    }
    const SherpaOnnxOnlineSpeechDenoiser *sd1 =
        SherpaOnnxCreateOnlineSpeechDenoiser(&cfg);
    if (sd1 == NULL) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd0);
        return NULL;
    }

    int model_sr = SherpaOnnxOnlineSpeechDenoiserGetSampleRate(sd0);
    if (model_sr != sample_rate) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd1);
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd0);
        return NULL;
    }

    int frame_shift = SherpaOnnxOnlineSpeechDenoiserGetFrameShiftInSamples(sd0);
    if (frame_shift <= 0) {
        frame_shift = DENOISER_DEFAULT_FRAME_SHIFT;
    }
    if (frame_shift > DENOISER_FRAME_SHIFT_MAX) {
        frame_shift = DENOISER_FRAME_SHIFT_MAX;
    }

    whispr_denoiser_t *d = (whispr_denoiser_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd1);
        SherpaOnnxDestroyOnlineSpeechDenoiser(sd0);
        return NULL;
    }
    d->sd[0]       = sd0;
    d->sd[1]       = sd1;
    d->sample_rate = model_sr;
    d->frame_shift = frame_shift;
    denoiser_restart(d);            /* 双实例 Reset + 预充 2S 个 0.0f */
    return d;
}

void whispr_denoiser_destroy(whispr_denoiser_t *d)
{
    if (d == NULL) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (d->sd[i] != NULL) {
            SherpaOnnxDestroyOnlineSpeechDenoiser(d->sd[i]);
            d->sd[i] = NULL;
        }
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
    if (d == NULL || d->sd[0] == NULL || d->sd[1] == NULL || out == NULL) {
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

    const size_t S = (size_t)d->frame_shift;
    size_t silence_limit =
        (size_t)d->sample_rate * DENOISER_SILENCE_RESET_MS / 1000;

    size_t off = 0;
    while (off < n) {
        size_t room = S - d->in_rem_len;
        size_t take = n - off < room ? n - off : room;
        const bool frame_done = (d->in_rem_len + take == S);

        /* 1) 先读入凑帧缓冲（in == out 原地调用时也安全：先读后写） */
        memcpy(d->in_rem + d->in_rem_len, samples + off, take * sizeof(float));
        d->in_rem_len += take;

        if (d->active_state) {
            /* 2a) 活跃：输出从 FIFO 弹出（恒定 32 ms 群延迟） */
            denoiser_fifo_pop(d, out + off, take);
        } else {
            /* 2b) 休眠：逐比特原样透传（绝不放大、绝不失真） */
            if (out != samples) {
                memcpy(out + off, samples + off, take * sizeof(float));
            }
        }

        /* 3) 凑满一帧：做与块长无关的 VAD 判定与模型推理 */
        if (frame_done) {
            const double rms = denoiser_frame_rms(d->in_rem, S);
            const bool voiced = rms >= DENOISER_SILENCE_RMS;  /* NaN 比较为 false */

            if (d->active_state) {
                /* 语音段内的短暂低能量（清辅音/呼吸停顿）继续喂模型 */
                if (voiced) {
                    d->silence_run = 0;
                } else {
                    d->silence_run += S;
                }
                denoiser_feed_frame(d);

                /* 连续 1.5 s 低能量：尾部已是纯静音，先把模型内部残留样点
                 * 用 Flush 干净排空（返回值立即释放），再回到休眠透传态，
                 * 避免尾部降噪残留泄漏到下一句话的开头。 */
                if (silence_limit > 0 && d->silence_run >= silence_limit) {
                    const SherpaOnnxDenoisedAudio *tail =
                        SherpaOnnxOnlineSpeechDenoiserFlush(d->sd[d->cur]);
                    if (tail != NULL) {
                        SherpaOnnxDestroyDenoisedAudio(tail);
                    }
                    denoiser_restart(d);
                }
            } else if (voiced) {
                /* 唤醒：两个实例从零态开始、预充 1*S 零，并把**触发唤醒的
                 * 当前帧**（刚才已按休眠态逐比特透传到 out）作为 sd[0] 的
                 * 第 0 帧立刻喂进去 —— 首帧语音的 STFT/GRU 上下文完整吸收，
                 * 输出里不会丢整帧，也不会多出 32 ms 零洞。 */
                denoiser_restart(d);          /* in_rem_len 归零，内容仍在 */
                d->in_rem_len   = S;          /* 恢复当前帧作为第 0 帧 */
                d->active_state = true;
                d->silence_run  = 0;
                denoiser_feed_frame(d);       /* phase_frames -> 1, in_rem_len -> 0 */
            } else {
                /* 仍然静音：丢掉凑帧内容，保持帧边界与绝对样点对齐 */
                d->in_rem_len = 0;
            }
            /* 注意：active 分支里 denoiser_feed_frame()/restart() 已把
             * in_rem_len 归零；休眠分支在上面显式归零。 */
        }

        off += take;
    }

    return WHISPR_OK;
}
