/*
 * test_v5_pipeline_accuracy.c -- V5 管线精度回归（V5-1a + V5-1b）
 *
 * 覆盖（对应 dev-docs/notes/005-blueprint-v5-pipeline-accuracy-upgrade.md
 * 第 2.1 / 2.2 节的不变量）：
 *
 *   1. 降噪器（denoiser_gtcrn.c → SherpaOnnxOnlineSpeechDenoiser）
 *      a) 任意块长 {0,1,7,128,256,300,320,512,1600,4800} 严格 1:1：
 *         返回 WHISPR_OK、输出恰好 n 个样点（不越界、不留哨兵）、无 NaN/Inf；
 *      b) 低 RMS（< 0.0025）在休眠态逐比特透传（含全零静音）；
 *      c) 进入语音后即使短暂低能量也保持 GRU 记忆；连续静音 1.5 s 后
 *         重新回到休眠态并恢复逐比特透传；
 *      d) 真实带噪语音（220 Hz 语音 + 白噪）显著降噪（out_rms < 0.5 * in_rms）；
 *      e) FIFO 不欠载：长时间连续喂入后预充的 frame_shift 个 0.0f 已全部
 *         排出，后续块不再出现大段精确 0.0f。
 *
 *   2. 混音器（mixer.c 软膝点限幅）
 *      a) |x| <= 0.90 严格线性：逐样点误差 < 1e-6（旧 tanh 会压到 0.716）；
 *      b) 双轨 1.0 + 1.0 叠加输出 < 0.995（且 < 0.999 硬上界）。
 *
 *   3. V5-1b Stage-B 包络保持型整句 / 2 s 宏窗增益（farfield_dsp.c）
 *      a) 2 s 合成句（轻辅音 + 重元音）在 noise_rms=0.006 下两段放大倍数
 *         完全相等（逐样点增益偏差 < 1e-5），彻底无音节泵浦；
 *      b) 30 s 纯底噪（rms = noise_rms = 0.008）逐比特原样返回（增益 1.0）；
 *      c) 8 s 远讲 + 近讲拼接句经 2 s 宏窗均衡：远讲被抬升 >= 4x，
 *         近讲段峰值全程落在 0.90 软膝点以下的线性区（不削波）；
 *      d) whispr_farfield_should_apply_hpf：40 Hz + 250 Hz 原始信号判为
 *         "需要 HPF"，经 whispr_farfield_hpf_process 后判为"已滤过"，
 *         静音 / NULL / 无样点 / 采样率未知一律保守返回 true。
 *
 * 模型缺失时降噪器小节打印 skip，其余断言照常执行。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "denoiser.h"
#include "farfield_dsp.h"
#include "mixer.h"
#include "whispr_types.h"

static int g_failures = 0;
static int g_checks   = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

#define CHECK_EQ_INT(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        long long _a = (long long)(actual);                                    \
        long long _e = (long long)(expected);                                  \
        if (_a != _e) {                                                        \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %lld != %lld (%s)\n",                 \
                    __FILE__, __LINE__, _a, _e, #actual);                      \
        }                                                                      \
    } while (0)

/* ============================== 小工具 ============================== */

static double rms_of(const float *samples, size_t n)
{
    if (n == 0) {
        return 0.0;
    }
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)samples[i];
        sum += v * v;
    }
    return sqrt(sum / (double)n);
}

static bool all_finite(const float *samples, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (!isfinite(samples[i])) {
            return false;
        }
    }
    return true;
}

/* xorshift 白噪，保证每次运行完全可复现 */
static unsigned g_rng = 20261218u;
static float white_noise(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return ((float)(g_rng & 0xFFFFFFu) / 8388608.0f) - 1.0f;
}

/* 语音样信号：220 Hz 基频 + 轻微二次谐波 + 白噪（16 kHz） */
static void fill_noisy_speech(float *buf, size_t n, double amp, double noise_amp,
                              size_t phase_offset)
{
    for (size_t i = 0; i < n; i++) {
        double t = (double)(i + phase_offset) / (double)WHISPR_SAMPLE_RATE;
        double speech = amp * sin(2.0 * M_PI * 220.0 * t)
                        + 0.35 * amp * sin(2.0 * M_PI * 440.0 * t);
        buf[i] = (float)(speech + noise_amp * (double)white_noise());
    }
}

static void resolve_model(char *out, size_t cap, const char *rel)
{
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *dir = (env != NULL && env[0] != '\0') ? env : WHISPR_DEFAULT_MODELS_DIR;
    char base[WHISPR_PATH_MAX];
    out[0] = '\0';
    if (whispr_expand_path(dir, base, sizeof(base)) != WHISPR_OK) {
        return;
    }
    snprintf(out, cap, "%s/%s", base, rel);
}

/* ====================== 1a. 任意块长严格 1:1 ====================== */

#define LEN_MAX 4800
#define GUARD   32

static void test_denoiser_block_lengths(whispr_denoiser_t *d)
{
    printf(" [1/4] 降噪器：任意块长严格 1:1 + 无 NaN/Inf\n");

    static const size_t kLens[] = { 0, 1, 7, 128, 256, 300, 320, 512, 1600, 4800 };
    const size_t n_lens = sizeof(kLens) / sizeof(kLens[0]);

    static float in[LEN_MAX];
    static float out[LEN_MAX + GUARD];

    for (size_t k = 0; k < n_lens; k++) {
        size_t n = kLens[k];
        /* 每轮从干净状态开始，避免上一轮 active_state 影响本轮的静音分支 */
        whispr_denoiser_reset(d);
        fill_noisy_speech(in, n, 0.30, 0.02, k * 977u);

        for (size_t i = 0; i < n + GUARD; i++) {
            out[i] = 12345.0f;              /* 哨兵：越界与漏写都能被发现 */
        }

        CHECK_EQ_INT(whispr_denoiser_process(d, in, n, out, n), WHISPR_OK);

        if (n > 0) {
            CHECK(all_finite(out, n));
            /* 恰好写出 n 个样点：首尾都被覆盖，n 之后的哨兵完好 */
            CHECK(out[0] != 12345.0f);
            CHECK(out[n - 1] != 12345.0f);
        }
        for (size_t i = n; i < n + GUARD; i++) {
            if (out[i] != 12345.0f) {
                g_failures++;
                fprintf(stderr, "FAIL %s:%d: 块长 %zu 越界写到 out[%zu]\n",
                        __FILE__, __LINE__, n, i);
                break;
            }
        }
        g_checks++;
    }

    /* 参数契约：输出容量不足 / NULL 句柄一律 INVALID_ARG */
    {
        float small_in[64];
        float small_out[64];
        fill_noisy_speech(small_in, 64, 0.3, 0.02, 0);
        CHECK_EQ_INT(whispr_denoiser_process(d, small_in, 64, small_out, 32),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_denoiser_process(NULL, small_in, 64, small_out, 64),
                     WHISPR_ERR_INVALID_ARG);
    }
}

/* ================= 1b/1c. 静音透传与长静音恢复休眠 ================= */

static void test_denoiser_silence_and_recovery(whispr_denoiser_t *d)
{
    printf(" [2/4] 降噪器：静音逐比特透传 / 1.5 s 长静音恢复休眠\n");

    enum { N = 512 };
    static float in[N];
    static float out[N];

    /* 上一节结束后可能正处于 active_state：先回到休眠态再验静音透传 */
    whispr_denoiser_reset(d);

    /* ---- 1) 休眠态低 RMS：必须逐比特透传，绝不调 ONNX ---- */
    for (int i = 0; i < N; i++) {
        in[i] = 0.001f * (float)sin(2.0 * M_PI * 440.0 * (double)i
                                    / (double)WHISPR_SAMPLE_RATE);
    }
    CHECK(rms_of(in, N) < 0.0025);
    memset(out, 0x7f, sizeof(out));
    CHECK_EQ_INT(whispr_denoiser_process(d, in, N, out, N), WHISPR_OK);
    CHECK(memcmp(in, out, sizeof(in)) == 0);

    /* 全零静音同样透传 */
    memset(in, 0, sizeof(in));
    memset(out, 0x7f, sizeof(out));
    CHECK_EQ_INT(whispr_denoiser_process(d, in, N, out, N), WHISPR_OK);
    for (int i = 0; i < N; i++) {
        CHECK(out[i] == 0.0f);
    }

    /* ---- 2) 喂 1 秒语音级信号进入 active_state ---- */
    const int sr   = WHISPR_SAMPLE_RATE;
    const int step = 320;
    size_t total   = 0;
    for (int off = 0; off + step <= sr; off += step) {
        fill_noisy_speech(in, (size_t)step, 0.30, 0.02, (size_t)off);
        CHECK(rms_of(in, (size_t)step) >= 0.0025);
        CHECK_EQ_INT(whispr_denoiser_process(d, in, (size_t)step, out,
                                             (size_t)step), WHISPR_OK);
        CHECK(all_finite(out, (size_t)step));
        total += (size_t)step;
    }
    CHECK_EQ_INT(total, (size_t)sr);

    /* ---- 3) 语音段内的瞬时低能量块（字间清辅音）：仍走模型，且输出有效 ---- */
    for (int i = 0; i < step; i++) {
        in[i] = 0.0008f * white_noise();
    }
    for (int i = 0; i < step; i++) {
        out[i] = 12345.0f;
    }
    CHECK_EQ_INT(whispr_denoiser_process(d, in, (size_t)step, out, (size_t)step),
                 WHISPR_OK);
    /* active_state 下不抄原信号：模型输出不会等于哨兵值 */
    CHECK(out[0] != 12345.0f);
    CHECK(all_finite(out, (size_t)step));

    /* ---- 4) 连续 1.6 s 低能量（< 1.5 s 阈值之后）：累计静音触发 Reset ---- */
    for (int off = 0; off + step <= (int)(1.6 * sr); off += step) {
        for (int i = 0; i < step; i++) {
            in[i] = 0.0008f * white_noise();
        }
        CHECK_EQ_INT(whispr_denoiser_process(d, in, (size_t)step, out,
                                             (size_t)step), WHISPR_OK);
        CHECK(all_finite(out, (size_t)step));
    }

    /* ---- 5) 已回到休眠态：再来一块低 RMS 必须重新逐比特透传 ---- */
    for (int i = 0; i < N; i++) {
        in[i] = 0.0009f * (float)sin(2.0 * M_PI * 300.0 * (double)i
                                     / (double)WHISPR_SAMPLE_RATE);
    }
    CHECK(rms_of(in, N) < 0.0025);
    memset(out, 0x7f, sizeof(out));
    CHECK_EQ_INT(whispr_denoiser_process(d, in, N, out, N), WHISPR_OK);
    CHECK(memcmp(in, out, sizeof(in)) == 0);
}

/* ============ 1d/1e. 真实带噪语音显著降噪 + FIFO 不欠载 ============ */

static void test_denoiser_denoise_effect(whispr_denoiser_t *d)
{
    printf(" [3/4] 降噪器：带噪语音显著降噪 + FIFO 不欠载\n");

    enum { TOTAL = WHISPR_SAMPLE_RATE * 2 };
    static float in[TOTAL];
    static float out[TOTAL];
    static float blk_in[320];
    static float blk_out[320];

    whispr_denoiser_reset(d);
    fill_noisy_speech(in, TOTAL, 0.05, 0.05, 0);

    size_t zeros_in_tail = 0;
    size_t done = 0;
    while (done < TOTAL) {
        size_t n = TOTAL - done > 320 ? 320 : TOTAL - done;
        memcpy(blk_in, in + done, n * sizeof(float));
        CHECK_EQ_INT(whispr_denoiser_process(d, blk_in, n, blk_out, n), WHISPR_OK);
        CHECK(all_finite(blk_out, n));
        memcpy(out + done, blk_out, n * sizeof(float));
        /* 最后 20 块统计精确 0.0f 的分布：预充的 frame_shift 个 0 必须早已排空 */
        if (done + n + 320 * 20 >= TOTAL) {
            for (size_t i = 0; i < n; i++) {
                if (blk_out[i] == 0.0f) {
                    zeros_in_tail++;
                }
            }
        }
        done += n;
    }

    double in_rms  = rms_of(in, TOTAL);
    double out_rms = rms_of(out, TOTAL);
    printf("      2s 带噪语音: in_rms=%.5f out_rms=%.5f ratio=%.4f, 尾部精确零点=%zu\n",
           in_rms, out_rms, in_rms > 0.0 ? out_rms / in_rms : 0.0, zeros_in_tail);

    CHECK(in_rms > 0.04);
    /* 旧离线实现同一输入 ratio 约 0.07；V5 有状态流式必须同样压得住 */
    CHECK(out_rms < in_rms * 0.5);
    CHECK(out_rms > 0.0);

    /* 预充的 256 个 0.0f 只可能出现在最前面；尾部 400 ms 内不应再有成段 0 */
    CHECK(zeros_in_tail < 320u * 20u / 4u);

    /* 连续分块后 reset 依然可用（清理记忆但不重新加载模型） */
    whispr_denoiser_reset(d);
    whispr_denoiser_reset(NULL);
    memset(blk_in, 0, sizeof(blk_in));
    memset(blk_out, 0x7f, sizeof(blk_out));
    CHECK_EQ_INT(whispr_denoiser_process(d, blk_in, 320, blk_out, 320), WHISPR_OK);
    for (int i = 0; i < 320; i++) {
        CHECK(blk_out[i] == 0.0f);
    }
}

/* ========= 1g/1h. 唤醒首帧连续性 / 自动休眠后再唤醒连续性 ========= */

/*
 * 在 [start, start+span) 内找最长的连续精确 0.0f 样点段（单位：样点）。
 * 用来断言唤醒后不会出现 >= 32 ms（512 样点）的"零洞"。
 */
static size_t longest_zero_run(const float *samples, size_t n)
{
    size_t best = 0;
    size_t cur = 0;
    for (size_t i = 0; i < n; i++) {
        if (samples[i] == 0.0f) {
            cur++;
            if (cur > best) {
                best = cur;
            }
        } else {
            cur = 0;
        }
    }
    return best;
}

/* 连续喂入一段信号（按 320 样点块，模拟 20 ms 实时路径），返回写入 out 的样点数 */
static size_t feed_and_collect(whispr_denoiser_t *d, const float *in, size_t n,
                               float *out)
{
    size_t done = 0;
    while (done < n) {
        size_t blk = n - done > 320 ? 320 : n - done;
        if (whispr_denoiser_process(d, in + done, blk, out + done, blk)
            != WHISPR_OK) {
            return done;
        }
        done += blk;
    }
    return done;
}

/*
 * 3a) 唤醒首帧连续性（V5-1b R3）：
 *   休眠底噪 -> 突然来一段带噪语音。降噪器必须把**触发唤醒的那一帧**立刻
 *   喂进 sd[0] 当第 0 帧，唤醒后 64 ms 内不允许出现 >= 32 ms 的全零洞
 *   （旧实现丢弃唤醒帧 + 预充 2S，会额外塞出 32 ms 零洞）。
 */
static void test_denoiser_wakeup_continuity(void)
{
    printf(" [1g] 降噪器：唤醒首帧不丢（64 ms 内无 >=32 ms 全零洞）\n");

    enum { PRE = WHISPR_SAMPLE_RATE / 2,   /* 0.5 s 休眠底噪（3 帧以上） */
           SP  = WHISPR_SAMPLE_RATE / 2 };  /* 0.5 s 带噪语音 */
    enum { TOTAL = PRE + SP };
    static float in[TOTAL];
    static float out[TOTAL];

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "denoiser/gtcrn_simple.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("      skip: 没有 GTCRN 模型\n");
        return;
    }
    whispr_denoiser_t *d = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    CHECK(d != NULL);
    if (d == NULL) {
        return;
    }

    /* 前 0.5 s：-62 dBFS 微弱底噪（帧 RMS < 0.0025，保持休眠） */
    for (size_t i = 0; i < PRE; i++) {
        in[i] = 0.0008f * white_noise();
    }
    /* 后 0.5 s：带噪语音（帧 RMS 远高于门限，第一帧即唤醒） */
    fill_noisy_speech(in + PRE, SP, 0.10, 0.02, PRE);

    const size_t got = feed_and_collect(d, in, TOTAL, out);
    CHECK_EQ_INT(got, TOTAL);
    CHECK(all_finite(out, TOTAL));

    /* 第一帧（S = 256 样点）的绝对边界：唤醒一定落在"第一个包含语音的帧"
     * 结束处，也就是 PRE 之后第一个帧边界（PRE = 8000 -> 8192 样点）。
     * 从该边界起看 64 ms：只允许预充的 1*S = 16 ms 零洞。 */
    const size_t S = 256;
    const size_t wake_frame = ((PRE + S - 1) / S) * S;   /* 8192（唤醒帧结束处） */
    const size_t win_start = wake_frame;
    const size_t win_len   = 1024;                       /* 看 64 ms */
    CHECK(win_start + win_len <= TOTAL);
    const size_t run = longest_zero_run(out + win_start, win_len);
    size_t zeros = 0;
    for (size_t i = 0; i < win_len; i++) {
        if (out[win_start + i] == 0.0f) {
            zeros++;
        }
    }
    printf("      唤醒帧 @%zu，之后 64 ms：最长零段 %zu 样点（%.1f ms），零样点 %zu\n",
           wake_frame, run, (double)run * 1000.0 / WHISPR_SAMPLE_RATE, zeros);

    /* 只允许预充的那 1*S = 256 样点（16 ms）零洞，绝不允许 32 ms（512） */
    CHECK(run < 512);
    CHECK(run <= S);
    CHECK(zeros <= S);

    /* 唤醒前的休眠段必须逐比特透传（不受本次改动影响） */
    CHECK(memcmp(in, out, wake_frame * sizeof(float)) == 0);

    whispr_denoiser_destroy(d);
}

/*
 * 3b) 连续 1.5 s 静音自动休眠（Flush 排空）后再唤醒：
 *   第二句话的唤醒同样必须零洞、有限、且仍在降噪。
 */
static void test_denoiser_sleep_wake_continuity(void)
{
    printf(" [1h] 降噪器：1.5 s 静音休眠（Flush）后再唤醒仍零洞\n");

    enum { SP   = WHISPR_SAMPLE_RATE / 2,          /* 0.5 s 语音 */
           SIL  = (WHISPR_SAMPLE_RATE * 16) / 10,  /* 1.6 s 静音 -> 触发休眠 */
           SP2  = WHISPR_SAMPLE_RATE / 2 };
    enum { TOTAL2 = SP + SIL + SP2 };
    static float in[TOTAL2];
    static float out[TOTAL2];

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "denoiser/gtcrn_simple.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("      skip: 没有 GTCRN 模型\n");
        return;
    }
    whispr_denoiser_t *d = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    CHECK(d != NULL);
    if (d == NULL) {
        return;
    }

    fill_noisy_speech(in, SP, 0.10, 0.02, 0);
    for (size_t i = 0; i < SIL; i++) {
        in[SP + i] = 0.0008f * white_noise();
    }
    fill_noisy_speech(in + SP + SIL, SP2, 0.10, 0.02, SP + SIL);

    const size_t got = feed_and_collect(d, in, TOTAL2, out);
    CHECK_EQ_INT(got, TOTAL2);
    CHECK(all_finite(out, TOTAL2));

    /* 第二段唤醒帧：SP + SIL 之后第一个帧边界 */
    const size_t S = 256;
    const size_t sp2 = SP + SIL;
    const size_t wake2 = ((sp2 + S - 1) / S) * S;   /* 第二次唤醒帧结束处 */
    const size_t win_start = wake2;
    const size_t win_len   = 1024;
    CHECK(win_start + win_len <= TOTAL2);
    const size_t run = longest_zero_run(out + win_start, win_len);
    printf("      第二次唤醒帧 @%zu，之后 64 ms 最长零段 %zu 样点\n", wake2, run);
    CHECK(run < 512);

    /* 第二段语音在稳定段确实被降噪（输出 RMS 显著低于输入） */
    const size_t settled = wake2 + (size_t)WHISPR_SAMPLE_RATE / 8;
    const size_t len = 2048;
    CHECK(settled + len <= TOTAL2);
    const double in_r = rms_of(in + settled, len);
    const double out_r = rms_of(out + settled, len);
    printf("      第二段稳定段: in_rms=%.5f out_rms=%.5f\n", in_r, out_r);
    CHECK(out_r < in_r);

    whispr_denoiser_destroy(d);
}

/* ============ 1f. 块长无关性（20 ms vs 300 ms 逐比特一致） ============ */

/*
 * 双实例交错降噪器对**任意**块长逐比特一致的关键：所有样点先进入定长凑帧缓冲
 * in_rem[S]，模型永远只看到"整帧"序列。这里用同一段 2 s 带噪人声分别按
 * 320 样点（20 ms 实时块）与 4800 样点（300 ms 离线块）喂入两个独立降噪器，
 * 断言两路输出最大逐样点误差 < 1e-6 —— 实时与离线管线完全一致。
 */
static void test_denoiser_block_length_invariance(const char *model)
{
    printf(" [1f] 降噪器：块长无关性（320 vs 4800 逐样点一致）\n");

    enum { TOTAL = WHISPR_SAMPLE_RATE * 2, BLK_MAX = 4800 };
    static float in[TOTAL];
    static float out_a[TOTAL];
    static float out_b[TOTAL];
    static float blk_in[BLK_MAX];
    static float blk_out[BLK_MAX];

    fill_noisy_speech(in, TOTAL, 0.05, 0.05, 0);

    whispr_denoiser_t *da = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    whispr_denoiser_t *db = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    CHECK(da != NULL && db != NULL);
    if (da == NULL || db == NULL) {
        if (da != NULL) {
            whispr_denoiser_destroy(da);
        }
        if (db != NULL) {
            whispr_denoiser_destroy(db);
        }
        return;
    }

    /* 路 A：20 ms（320 样点）实时块 */
    size_t done = 0;
    while (done < TOTAL) {
        size_t n = TOTAL - done > 320 ? 320 : TOTAL - done;
        memcpy(blk_in, in + done, n * sizeof(float));
        CHECK_EQ_INT(whispr_denoiser_process(da, blk_in, n, blk_out, n),
                     WHISPR_OK);
        memcpy(out_a + done, blk_out, n * sizeof(float));
        done += n;
    }

    /* 路 B：300 ms（4800 样点）离线块 */
    done = 0;
    while (done < TOTAL) {
        size_t n = TOTAL - done > BLK_MAX ? BLK_MAX : TOTAL - done;
        memset(blk_out, 0x7f, n * sizeof(float));
        CHECK_EQ_INT(whispr_denoiser_process(db, in + done, n, blk_out, n),
                     WHISPR_OK);
        memcpy(out_b + done, blk_out, n * sizeof(float));
        done += n;
    }

    double max_dev = 0.0;
    size_t worst = 0;
    for (size_t i = 0; i < TOTAL; i++) {
        const double d = fabs((double)out_a[i] - (double)out_b[i]);
        if (d > max_dev) {
            max_dev = d;
            worst = i;
        }
    }
    printf("      320 vs 4800 最大逐样点误差 = %.3e（@%zu）\n", max_dev, worst);
    CHECK(max_dev < 1e-6);

    whispr_denoiser_destroy(da);
    whispr_denoiser_destroy(db);
}

/* ================== 2a/2b. 软膝点混音线性精度 ================== */

static void test_mixer_soft_knee_linear(void)
{
    printf(" [4/4] 混音器：|x|<=0.90 线性误差 < 1e-6 / 双轨 1.0+1.0 < 0.995\n");

    enum { BLOCK = 320, BLOCKS = 40 };

    whispr_mixer_config_t cfg;
    whispr_mixer_config_defaults(&cfg);

    whispr_error_t err = WHISPR_OK;
    whispr_mixer_t *m = whispr_mixer_create(&cfg, &err);
    CHECK(m != NULL);
    CHECK_EQ_INT(err, WHISPR_OK);
    if (m == NULL) {
        return;
    }

    float mic[BLOCK];
    float out[BLOCK];

    /* ---- 1) |x| <= 0.90：严格线性，逐样点误差 < 1e-6 ---- */
    double max_err = 0.0;
    double peak_linear = 0.0;
    for (int b = 0; b < BLOCKS; b++) {
        for (int i = 0; i < BLOCK; i++) {
            double t = (double)((size_t)b * BLOCK + (size_t)i)
                       / (double)WHISPR_SAMPLE_RATE;
            mic[i] = (float)(0.90 * sin(2.0 * M_PI * 440.0 * t));
        }
        CHECK_EQ_INT(whispr_mixer_process(m, mic, BLOCK, out, BLOCK), BLOCK);
        for (int i = 0; i < BLOCK; i++) {
            double err_i = fabs((double)out[i] - (double)mic[i]);
            if (err_i > max_err) {
                max_err = err_i;
            }
            double a = fabs((double)out[i]);
            if (a > peak_linear) {
                peak_linear = a;
            }
        }
    }
    printf("      线性区最大误差=%.3e 峰值=%.6f\n", max_err, peak_linear);
    CHECK(max_err < 1e-6);
    /* 旧 tanh 会把 0.90 峰值压到 0.716，这里必须保住幅度 */
    CHECK(peak_linear > 0.895);
    CHECK(peak_linear <= 0.90 + 1e-6);

    /* ---- 2) 略微过载（0.95）：被压但绝不削平 ---- */
    for (size_t b = 0; b < 4; b++) {
        for (int i = 0; i < BLOCK; i++) {
            mic[i] = (float)(0.95 * sin(2.0 * M_PI * 440.0
                                        * (double)(b * BLOCK + (size_t)i)
                                        / (double)WHISPR_SAMPLE_RATE));
        }
        CHECK_EQ_INT(whispr_mixer_process(m, mic, BLOCK, out, BLOCK), BLOCK);
        for (int i = 0; i < BLOCK; i++) {
            CHECK(fabs((double)out[i]) < 0.95);
            CHECK(isfinite(out[i]));
        }
    }

    whispr_mixer_destroy(m);
}

/* 系统音频源：恒定 1.0（便于构造精确的 1.0 + 1.0 过载） */
static size_t const_one_read(void *ctx, float *dst, size_t max_frames)
{
    (void)ctx;
    for (size_t i = 0; i < max_frames; i++) {
        dst[i] = 1.0f;
    }
    return max_frames;
}

static void test_mixer_overload_ceiling(void)
{
    enum { BLOCK = 320, BLOCKS = 60 };

    whispr_mixer_config_t cfg;
    whispr_mixer_config_defaults(&cfg);
    cfg.sys_read     = const_one_read;
    cfg.sys_read_ctx = NULL;

    whispr_error_t err = WHISPR_OK;
    whispr_mixer_t *m = whispr_mixer_create(&cfg, &err);
    CHECK(m != NULL);
    CHECK_EQ_INT(err, WHISPR_OK);
    if (m == NULL) {
        return;
    }

    float mic[BLOCK];
    float out[BLOCK];
    for (int i = 0; i < BLOCK; i++) {
        mic[i] = 1.0f;              /* 我方满幅 */
    }

    double peak = 0.0;
    for (int b = 0; b < BLOCKS; b++) {
        CHECK_EQ_INT(whispr_mixer_process(m, mic, BLOCK, out, BLOCK), BLOCK);
        for (int i = 0; i < BLOCK; i++) {
            double v = fabs((double)out[i]);
            if (v > peak) {
                peak = v;
            }
            CHECK(isfinite(out[i]));
        }
    }

    /* 软膝点上界：0.90 + 0.095 * tanh(...) 的数学值严格小于 0.995。
     * 注意单精度舍入：0.995 的最近 float 是 0.9950000048（高半个 ULP），
     * 因此对 float 输出用 1e-6 的单精度 ULP 级容差断言，同时用双精度
     * 参考值校验公式本身严格 < 0.995。 */
    double ref = 0.90 + 0.095 * tanh((2.0 - 0.90) / 0.095);
    printf("      1.0+1.0 叠加峰值=%.9f（公式上界 %.9f）\n", peak, ref);
    CHECK(ref < 0.995);
    CHECK(peak < 0.995 + 1e-6);
    CHECK(peak < 0.999);
    CHECK(peak > 0.99);             /* 也没有被过度压小 */

    whispr_mixer_destroy(m);
}

/* ============== 2. Stage-B V5：包络保持型整句 / 2 s 宏窗增益 ============== */

/*
 * [2a] 2 s 合成句：前半"轻辅音"（3 kHz 低幅）、后半"重元音"（200 Hz 高幅），
 * 在 noise_rms = 0.006 下整句必须被**同一个常数**放大 —— 两段的放大倍数
 * 完全相等（包络比误差 < 1e-4），彻底消除 V4 逐帧均衡的音节泵浦。
 */
static void test_stage_b_constant_gain(void)
{
    printf(" [2a] Stage-B V5：2 s 整句恒定增益（包络比 100%% 保持）\n");

    const int    fs = WHISPR_SAMPLE_RATE;
    const size_t n  = (size_t)fs * 2;      /* 2.0 s */
    const size_t half = n / 2;
    float *in  = (float *)malloc(n * sizeof(float));
    float *out = (float *)malloc(n * sizeof(float));
    CHECK(in != NULL && out != NULL);
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return;
    }

    /* 前半：轻辅音 /s/（3 kHz，RMS ≈ 0.014 > 有效门限 0.012） */
    for (size_t i = 0; i < half; i++) {
        in[i] = (float)(0.0198 * sin(2.0 * M_PI * 3000.0 * (double)i / (double)fs));
    }
    /* 后半：重元音（200 Hz，RMS ≈ 0.050） */
    for (size_t i = half; i < n; i++) {
        in[i] = (float)(0.0707 * sin(2.0 * M_PI * 200.0 * (double)i / (double)fs));
    }

    CHECK_EQ_INT(whispr_farfield_normalize_utterance_ex(in, out, n, fs, 0.006f),
                 WHISPR_OK);
    CHECK(all_finite(out, n));

    const double g_quiet = rms_of(out, half) / rms_of(in, half);
    const double g_loud  = rms_of(out + half, n - half) / rms_of(in + half, n - half);
    printf("      轻辅音段 %.4fx / 重元音段 %.4fx（差值 %.2e）\n",
           g_quiet, g_loud, fabs(g_quiet - g_loud));

    /* 两段放大倍数必须完全相等（允许单精度舍入） */
    CHECK(g_quiet > 1.0);                 /* 确实被抬升了 */
    CHECK(g_loud > 1.0);
    CHECK(fabs(g_quiet - g_loud) < 1e-4);
    /* 逐样点验证：整句真的是同一个常数（soft knee 未触发时严格线性） */
    double max_dev = 0.0;
    for (size_t i = 0; i < n; i++) {
        if (fabsf(in[i]) < 1e-6f) {
            continue;
        }
        const double r = (double)out[i] / (double)in[i];
        const double d = fabs(r - g_loud);
        if (d > max_dev) {
            max_dev = d;
        }
    }
    printf("      逐样点增益最大偏差 %.2e\n", max_dev);
    CHECK(max_dev < 1e-5);

    free(in);
    free(out);
}

/*
 * [2b] 30 s 纯环境底噪（RMS = 0.008，noise_rms = 0.008）：
 * 噪声主导块守卫必须让整段**逐比特原样**返回（增益 = 1.0，0 幻觉的基础）。
 */
static void test_stage_b_room_tone_passthrough(void)
{
    printf(" [2b] Stage-B V5：30 s 纯底噪原样不放大（增益 = 1.0）\n");

    const int    fs = WHISPR_SAMPLE_RATE;
    const size_t n  = (size_t)fs * 30;
    float *in   = (float *)malloc(n * sizeof(float));
    float *out  = (float *)malloc(n * sizeof(float));
    float *copy = (float *)malloc(n * sizeof(float));
    CHECK(in != NULL && out != NULL && copy != NULL);
    if (in == NULL || out == NULL || copy == NULL) {
        free(in);
        free(out);
        free(copy);
        return;
    }

    /* uniform -> RMS ≈ 0.008 */
    for (size_t i = 0; i < n; i++) {
        in[i] = white_noise() * 0.008f * 1.732f;
    }
    memcpy(copy, in, n * sizeof(float));

    CHECK_EQ_INT(whispr_farfield_normalize_utterance_ex(in, out, n, fs, 0.008f),
                 WHISPR_OK);
    /* 逐比特不变：既不放大也不做软膝点 */
    CHECK(memcmp(out, copy, n * sizeof(float)) == 0);
    const double gain = rms_of(out, n) / rms_of(in, n);
    printf("      输出/输入 RMS = %.6f（要求 1.000000）\n", gain);
    CHECK(fabs(gain - 1.0) < 1e-9);

    free(in);
    free(out);
    free(copy);
}

/*
 * [2c] 8 s 超长句：前 4 s 远场弱语 + 后 4 s 近讲大声，经 2 s 宏窗均衡后
 * 远讲段被有效抬升、近讲段完全落在软膝点线性区（不削波）。
 */
static void test_stage_b_macro_windows(void)
{
    printf(" [2c] Stage-B V5：8 s 宏窗均衡（远讲抬升 + 近讲不削波）\n");

    const int    fs   = WHISPR_SAMPLE_RATE;
    const size_t n    = (size_t)fs * 8;      /* 8.0 s = 4 × 2 s 宏窗 */
    const size_t half = n / 2;
    float *in  = (float *)malloc(n * sizeof(float));
    float *out = (float *)malloc(n * sizeof(float));
    CHECK(in != NULL && out != NULL);
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return;
    }

    /* 前 4 s：远场弱语（220 Hz，峰值 0.010，RMS ≈ 0.00707） */
    for (size_t i = 0; i < half; i++) {
        in[i] = (float)(0.010 * sin(2.0 * M_PI * 220.0 * (double)i / (double)fs));
    }
    /* 后 4 s：近讲大声（220 Hz，峰值 0.30，比远讲响 ~30x，远高于目标增益）。
     * 峰值取 0.30 而不是 0.85 是为了让"近讲段不削波"可被严格断言：
     * 2 s 宏窗的 [0.25, 0.5, 0.25] 平滑会把远讲宏窗的增益按 0.25 权重渗进
     * 相邻近讲宏窗（≤2.7x），0.30 × 2.7 = 0.81 仍严格落在 0.90 膝点以下的
     * 线性区，于是整句都没有任何软膝点失真。 */
    for (size_t i = half; i < n; i++) {
        in[i] = (float)(0.30 * sin(2.0 * M_PI * 220.0 * (double)i / (double)fs));
    }

    /* noise_rms = 0.003：有效门限 0.006 < 远场 RMS 0.00707，
     * gain_cap = 0.030 / 0.003 = 10 -> 上限 8.0x */
    CHECK_EQ_INT(whispr_farfield_normalize_utterance_ex(in, out, n, fs, 0.003f),
                 WHISPR_OK);
    CHECK(all_finite(out, n));

    const double far_in  = rms_of(in, half);
    const double far_out = rms_of(out, half);
    const double far_gain = far_in > 0.0 ? far_out / far_in : 0.0;

    double loud_peak = 0.0;
    for (size_t i = half; i < n; i++) {
        const double a = fabs((double)out[i]);
        if (a > loud_peak) {
            loud_peak = a;
        }
    }
    double overall_peak = 0.0;
    for (size_t i = 0; i < n; i++) {
        const double a = fabs((double)out[i]);
        if (a > overall_peak) {
            overall_peak = a;
        }
    }
    printf("      远讲段 %.3fx（RMS %.5f -> %.5f），近讲段峰值 %.4f\n",
           far_gain, far_in, far_out, loud_peak);

    CHECK(far_gain >= 4.0);                              /* 远讲被有效抬升 */
    CHECK(loud_peak > 0.30);                             /* 近讲也被轻微抬起 */
    CHECK(loud_peak < WHISPR_FARFIELD_V5_KNEE);          /* 近讲段全程线性：不削波 */
    CHECK(overall_peak < WHISPR_FARFIELD_V5_TOP);        /* 全句无削波 */
    /* 近讲段没有任何样点被软膝点压过：逐样点能量比单调跟随宏窗增益 */
    {
        double max_ratio = 0.0;
        for (size_t i = half; i < n; i++) {
            if (fabsf(in[i]) < 1e-6f) {
                continue;
            }
            const double r = fabs((double)out[i] / (double)in[i]);
            if (r > max_ratio) {
                max_ratio = r;
            }
        }
        printf("      近讲段最大逐样点增益 %.4fx（软膝点 0.90 未被触发）\n", max_ratio);
        CHECK(max_ratio < WHISPR_FARFIELD_V5_MAX_GAIN);
    }

    free(in);
    free(out);
}

/*
 * [2d] whispr_farfield_should_apply_hpf：40/50/60 Hz 轰鸣 + 250 Hz 人声带
 *   - 原始信号（未滤波）必须判为"需要 HPF"；
 *   - 经 whispr_farfield_hpf_process 后的同一信号必须判为"已经滤过"；
 *   - 静音 / NULL / 无样本一律保守返回 true。
 *
 * 50/60 Hz 两组是 V5-1b R2 的回归点：100 Hz 二阶 Butterworth 对 50 Hz 只把
 * 功率压到 5.88%、对 60 Hz 只压到 11.47%，探针低频带上沿若停在 60 Hz，
 * 这两种"滤过一次"的信号会被误判成未滤（二次 HPF）；收到 45 Hz + 门限
 * 0.045 后必须稳定返回 false。
 */
static void test_should_apply_hpf(void)
{
    printf(" [2d] Stage-A：离线重转写防二次 HPF 探测（40/50/60 Hz）\n");

    const int    fs = WHISPR_SAMPLE_RATE;
    const size_t n  = (size_t)fs * 3;      /* 3.0 s */
    float *sig = (float *)malloc(n * sizeof(float));
    float *sil = (float *)calloc(n, sizeof(float));
    CHECK(sig != NULL && sil != NULL);
    if (sig == NULL || sil == NULL) {
        free(sig);
        free(sil);
        return;
    }

    static const double kLow[] = { 40.0, 50.0, 60.0 };
    for (size_t c = 0; c < sizeof(kLow) / sizeof(kLow[0]); c++) {
        /* 等幅低频轰鸣 + 250 Hz 人声带（真实空调/桌面震动的典型形态） */
        for (size_t i = 0; i < n; i++) {
            const double t = (double)i / (double)fs;
            sig[i] = (float)(0.20 * sin(2.0 * M_PI * kLow[c] * t)
                             + 0.20 * sin(2.0 * M_PI * 250.0 * t));
        }
        CHECK(whispr_farfield_should_apply_hpf(sig, n, fs));  /* 原始：低频轰鸣 */

        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);
        whispr_farfield_hpf_process(&dsp, sig, n);
        const bool again = whispr_farfield_should_apply_hpf(sig, n, fs);
        printf("      %.0f Hz + 250 Hz：未滤 -> true，过一次 HPF -> %s\n",
               kLow[c], again ? "true（错误）" : "false");
        CHECK(!again);                                        /* 已滤：跳过 */
    }

    /* 三次 HPF 后同样必须稳定为"已滤"（无累积误判） */
    for (size_t i = 0; i < n; i++) {
        const double t = (double)i / (double)fs;
        sig[i] = (float)(0.20 * sin(2.0 * M_PI * 60.0 * t)
                         + 0.20 * sin(2.0 * M_PI * 250.0 * t));
    }
    {
        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);
        for (int pass = 0; pass < 3; pass++) {
            whispr_farfield_hpf_process(&dsp, sig, n);
        }
    }
    CHECK(!whispr_farfield_should_apply_hpf(sig, n, fs));

    /* 保守路径：静音 / NULL / 零样点 / 无采样率信息 */
    CHECK(whispr_farfield_should_apply_hpf(sil, n, fs));
    CHECK(whispr_farfield_should_apply_hpf(NULL, n, fs));
    CHECK(whispr_farfield_should_apply_hpf(sig, 0, fs));
    CHECK(whispr_farfield_should_apply_hpf(sig, n, 0));

    free(sig);
    free(sil);
}

/* ============================== 入口 ============================== */

int main(void)
{
    printf("test_v5_pipeline_accuracy\n");

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "denoiser/gtcrn_simple.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf(" [1/4] skip: 没有 GTCRN 模型（bash scripts/fetch-models.sh）\n");
        printf(" [2/4] skip: 没有 GTCRN 模型\n");
        printf(" [3/4] skip: 没有 GTCRN 模型\n");
    } else {
        whispr_denoiser_t *d = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
        CHECK(d != NULL);
        if (d == NULL) {
            printf(" FAIL: GTCRN 模型加载失败：%s\n", model);
        } else {
            CHECK_EQ_INT(whispr_denoiser_sample_rate(d), WHISPR_SAMPLE_RATE);
            test_denoiser_block_lengths(d);
            test_denoiser_silence_and_recovery(d);
            test_denoiser_denoise_effect(d);
            test_denoiser_block_length_invariance(model);
            whispr_denoiser_destroy(d);
            test_denoiser_wakeup_continuity();
            test_denoiser_sleep_wake_continuity();
        }
    }

    test_mixer_soft_knee_linear();
    test_mixer_overload_ceiling();

    test_stage_b_constant_gain();
    test_stage_b_room_tone_passthrough();
    test_stage_b_macro_windows();
    test_should_apply_hpf();

    if (g_failures == 0) {
        printf("PASSED: %d checks\n", g_checks);
        return 0;
    }
    printf("FAILED: %d/%d checks\n", g_failures, g_checks);
    return 1;
}
