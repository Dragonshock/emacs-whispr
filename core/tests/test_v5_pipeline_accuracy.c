/*
 * test_v5_pipeline_accuracy.c -- V5-1a：有状态流式 GTCRN 与无失真软膝点混音
 *
 * 覆盖（对应 dev-docs/notes/005-blueprint-v5-pipeline-accuracy-upgrade.md
 * 第 2.1 与 2.2.1 节的不变量）：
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
 * 模型缺失时降噪器小节打印 skip，其余断言照常执行。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "denoiser.h"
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
            whispr_denoiser_destroy(d);
        }
    }

    test_mixer_soft_knee_linear();
    test_mixer_overload_ceiling();

    if (g_failures == 0) {
        printf("PASSED: %d checks\n", g_checks);
        return 0;
    }
    printf("FAILED: %d/%d checks\n", g_failures, g_checks);
    return 1;
}
