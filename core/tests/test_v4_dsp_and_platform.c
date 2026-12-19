/*
 * test_v4_dsp_and_platform.c -- V4-1：两级远场 DSP 与 macOS 27.3 平台底座
 *
 * 覆盖：
 *   1. Stage-A 100 Hz 二阶 Butterworth 高通
 *        - 50 Hz 低频衰减 >= 12 dB（空调 / 桌面震动）
 *        - 1000 Hz 通带保持在 -1 dB ~ +0.5 dB
 *        - 60 秒（960,000 样点）流式滤波 CPU 耗时 < 30 ms
 *   2. Stage-A VAD 侧链慢速唤醒预增益
 *        - 30 秒纯零 + 30 秒低底噪（RMS = 0.001）下底噪不坍缩、增益 <= 1.05x
 *        - -36 dBFS 弱语音在平滑攻击后获得接近 +12 dB 的抬升
 *        - in 只读（绝不原地改写调用方缓冲）
 *   3. Stage-B 句末对称高斯窗动态音量均衡
 *        - 纯静音 / 极低底噪（RMS = 0.0008）增益保持 1.0x（无放大）
 *        - 远场轻声被均衡提升到接近 0.70 峰值（> 0.35）
 *        - 轻声后紧跟 -1 dBFS 近讲突发大脉冲：全程 |y| < 1.0、零 NaN/Inf
 *        - in == out 原地调用与独立 out 结果逐样点一致
 *   4. macOS 27.3 平台底座
 *        - 麦克风模式 / 合盖状态 / 实时安全 SinkNode 能力
 *        - power_guard 连续 50/100 次 acquire/release 零泄漏（ASan 验证）且幂等
 *        - vp_mic 的 NULL 安全与 create/destroy（不真的开麦，避免 TCC 弹窗）
 *   5. whispr_types 新增枚举字符串与 whispr_config_defaults 默认值
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>

#include "audio_capture.h"
#include "farfield_dsp.h"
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

#define CHECK_STR_EQ(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        const char *_a = (actual);                                             \
        if (_a == NULL || strcmp(_a, (expected)) != 0) {                       \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n",                  \
                    __FILE__, __LINE__, _a != NULL ? _a : "(null)", (expected));\
        }                                                                      \
    } while (0)

/* ============================== 小工具 ============================== */

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double rms_of(const float *s, size_t n)
{
    if (n == 0) {
        return 0.0;
    }
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += (double)s[i] * (double)s[i];
    }
    return sqrt(sum / (double)n);
}

static float peak_of(const float *s, size_t n)
{
    float p = 0.0f;
    for (size_t i = 0; i < n; i++) {
        const float a = fabsf(s[i]);
        if (a > p) {
            p = a;
        }
    }
    return p;
}

static bool all_finite(const float *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (!isfinite(s[i])) {
            return false;
        }
    }
    return true;
}

/* 确定性白噪（避免 rand() 影响可复现性） */
static unsigned g_noise = 987654321u;
static float white_noise(void)
{
    g_noise = g_noise * 1664525u + 1013904223u;
    return ((float)(g_noise >> 8) / 16777216.0f) * 2.0f - 1.0f;
}

static void fill_sine(float *buf, size_t n, double freq, double amp, double fs)
{
    for (size_t i = 0; i < n; i++) {
        buf[i] = (float)(amp * sin(2.0 * 3.14159265358979323846 * freq * (double)i / fs));
    }
}

/* dBFS（峰值基准），仅用于打印 */
static double dbfs(double peak)
{
    return peak > 0.0 ? 20.0 * log10(peak) : -200.0;
}

static int os_major_version(void)
{
    char buf[64] = {0};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.osproductversion", buf, &len, NULL, 0) != 0) {
        return 0;
    }
    buf[sizeof(buf) - 1] = '\0';
    return atoi(buf);
}

/* ========================= 1. Stage-A 100 Hz HPF ========================= */

static void test_stage_a_hpf(void)
{
    printf("[1] Stage-A 100 Hz Butterworth HPF\n");
    const int fs = WHISPR_SAMPLE_RATE;

    /* 2 秒 50 Hz 正弦：跳过前 0.25 秒的启动瞬态后比较稳态 RMS */
    const size_t n = (size_t)fs * 2;
    float *in  = (float *)calloc(n, sizeof(float));
    float *out = (float *)calloc(n, sizeof(float));
    CHECK(in != NULL && out != NULL);
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return;
    }

    const size_t skip = (size_t)fs / 4;

    /* --- 50 Hz 阻带 --- */
    fill_sine(in, n, 50.0, 0.5, (double)fs);
    memcpy(out, in, n * sizeof(float));
    whispr_farfield_dsp_t dsp;
    whispr_farfield_dsp_init(&dsp, fs);
    whispr_farfield_hpf_process(&dsp, out, n);

    const double rms_in_50  = rms_of(in + skip, n - skip);
    const double rms_out_50 = rms_of(out + skip, n - skip);
    const double atten_db   = 20.0 * log10(rms_out_50 / rms_in_50);
    printf("    50 Hz  衰减 %.2f dB（要求 <= -12 dB）\n", atten_db);
    CHECK(atten_db <= -12.0);
    CHECK(all_finite(out, n));

    /* --- 1 kHz 通带 --- */
    fill_sine(in, n, 1000.0, 0.5, (double)fs);
    memcpy(out, in, n * sizeof(float));
    whispr_farfield_dsp_reset(&dsp);
    whispr_farfield_hpf_process(&dsp, out, n);

    const double rms_in_1k  = rms_of(in + skip, n - skip);
    const double rms_out_1k = rms_of(out + skip, n - skip);
    const double pass_db    = 20.0 * log10(rms_out_1k / rms_in_1k);
    printf("    1 kHz  通带 %.3f dB（要求 -1 dB ~ +0.5 dB）\n", pass_db);
    CHECK(pass_db >= -1.0 && pass_db <= 0.5);

    /* --- 分块与整块处理必须等价（流式状态连续）--- */
    {
        float *chunked = (float *)calloc(n, sizeof(float));
        CHECK(chunked != NULL);
        if (chunked != NULL) {
            fill_sine(chunked, n, 300.0, 0.4, (double)fs);
            float *whole = (float *)calloc(n, sizeof(float));
            CHECK(whole != NULL);
            if (whole != NULL) {
                memcpy(whole, chunked, n * sizeof(float));
                whispr_farfield_dsp_reset(&dsp);
                whispr_farfield_hpf_process(&dsp, whole, n);

                whispr_farfield_dsp_reset(&dsp);
                const size_t blk = WHISPR_FRAME_SAMPLES;   /* 20 ms */
                for (size_t off = 0; off < n; off += blk) {
                    size_t len = n - off;
                    if (len > blk) {
                        len = blk;
                    }
                    whispr_farfield_hpf_process(&dsp, chunked + off, len);
                }
                double max_diff = 0.0;
                for (size_t i = 0; i < n; i++) {
                    double d = fabs((double)chunked[i] - (double)whole[i]);
                    if (d > max_diff) {
                        max_diff = d;
                    }
                }
                printf("    分块 vs 整块最大偏差 %.3e\n", max_diff);
                CHECK(max_diff < 1e-12);
                free(whole);
            }
            free(chunked);
        }
    }

    /* --- 60 秒流式性能 --- */
    {
        const size_t n60 = (size_t)fs * 60;   /* 960,000 样点 */
        float *big = (float *)calloc(n60, sizeof(float));
        CHECK(big != NULL);
        if (big != NULL) {
            /* 混合内容：语音带正弦 + 低频轰鸣 */
            for (size_t i = 0; i < n60; i++) {
                const double t = (double)i / (double)fs;
                big[i] = (float)(0.05 * sin(2.0 * 3.14159265358979323846 * 220.0 * t)
                                 + 0.02 * sin(2.0 * 3.14159265358979323846 * 50.0 * t));
            }
            whispr_farfield_dsp_reset(&dsp);
            const double t0 = now_seconds();
            const size_t blk = WHISPR_FRAME_SAMPLES;
            for (size_t off = 0; off < n60; off += blk) {
                size_t len = n60 - off;
                if (len > blk) {
                    len = blk;
                }
                whispr_farfield_hpf_process(&dsp, big + off, len);
            }
            const double elapsed_ms = (now_seconds() - t0) * 1000.0;
            printf("    60 s（960,000 样点）分块滤波耗时 %.2f ms（要求 < 30 ms）\n", elapsed_ms);
            CHECK(elapsed_ms < 30.0);
            CHECK(all_finite(big, n60));
            free(big);
        }
    }

    /* --- 非 16 kHz 采样率也必须设计出合法的 100 Hz 高通 --- */
    {
        whispr_farfield_dsp_t d48;
        whispr_farfield_dsp_init(&d48, 48000);
        float buf[4800];
        fill_sine(buf, sizeof(buf) / sizeof(buf[0]), 50.0, 0.5, 48000.0);
        const double before = rms_of(buf, sizeof(buf) / sizeof(buf[0]));
        whispr_farfield_hpf_process(&d48, buf, sizeof(buf) / sizeof(buf[0]));
        const double after = rms_of(buf, sizeof(buf) / sizeof(buf[0]));
        const double a48 = 20.0 * log10(after / before);
        printf("    48 kHz 下 50 Hz 衰减 %.2f dB\n", a48);
        CHECK(a48 <= -6.0);
    }

    /* NULL / 零长安全 */
    whispr_farfield_hpf_process(NULL, NULL, 0);
    whispr_farfield_hpf_process(&dsp, NULL, 16);
    whispr_farfield_hpf_process(&dsp, in, 0);
    whispr_farfield_dsp_init(NULL, fs);
    whispr_farfield_dsp_reset(NULL);

    free(in);
    free(out);
}

/* ==================== 2. Stage-A VAD 侧链预增益 ==================== */

static void test_stage_a_vad_pregain(void)
{
    printf("[2] Stage-A VAD 侧链慢速唤醒预增益\n");
    const int fs = WHISPR_SAMPLE_RATE;
    const size_t blk = WHISPR_FRAME_SAMPLES;      /* 20 ms */
    const size_t blocks = (size_t)fs * 30 / blk;  /* 30 秒 */

    float in[WHISPR_FRAME_SAMPLES];
    float out[WHISPR_FRAME_SAMPLES];

    /* --- (a) 30 秒纯零（合盖 / 硬件静音）--- */
    {
        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);
        memset(in, 0, sizeof(in));
        double out_peak = 0.0;
        for (size_t i = 0; i < blocks; i++) {
            memset(out, 0x7f, sizeof(out));   /* 脏填充：确认实现真的写了输出 */
            whispr_farfield_vad_pregain(&dsp, in, out, blk);
            const float p = peak_of(out, blk);
            if (p > out_peak) {
                out_peak = (double)p;
            }
        }
        printf("    30 s 纯零：底噪 %.5f，增益 %.3fx，输出峰值 %.3e\n",
               whispr_farfield_noise_floor(&dsp), whispr_farfield_pregain(&dsp), out_peak);
        CHECK(whispr_farfield_pregain(&dsp) <= 1.05f);
        CHECK(whispr_farfield_noise_floor(&dsp) >= WHISPR_FARFIELD_NOISE_FLOOR_MIN - 1e-6f);
        CHECK(out_peak < 1e-6);
    }

    /* --- (b) 30 秒低底噪（RMS = 0.001）--- */
    {
        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);
        double in_peak = 0.0, out_peak = 0.0;
        for (size_t i = 0; i < blocks; i++) {
            for (size_t k = 0; k < blk; k++) {
                in[k] = white_noise() * 0.001f * 1.732f;   /* uniform -> RMS ≈ 0.001 */
            }
            const float ip = peak_of(in, blk);
            if (ip > in_peak) {
                in_peak = (double)ip;
            }
            whispr_farfield_vad_pregain(&dsp, in, out, blk);
            const float op = peak_of(out, blk);
            if (op > out_peak) {
                out_peak = (double)op;
            }
        }
        const double ratio = in_peak > 0.0 ? out_peak / in_peak : 1.0;
        printf("    30 s 低底噪：底噪 %.5f，增益 %.3fx，峰值比 %.3fx\n",
               whispr_farfield_noise_floor(&dsp), whispr_farfield_pregain(&dsp), ratio);
        CHECK(whispr_farfield_noise_floor(&dsp) >= WHISPR_FARFIELD_NOISE_FLOOR_MIN - 1e-6f);
        CHECK(whispr_farfield_pregain(&dsp) <= 1.05f);
        CHECK(ratio <= 1.05);
    }

    /* --- (c) -36 dBFS 弱语音必须被平滑抬升，且 in 绝不被改写 --- */
    {
        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);

        const double amp = pow(10.0, -36.0 / 20.0) * 1.4142135623730951;  /* -36 dBFS RMS */
        double in_peak = 0.0, out_peak = 0.0;
        double max_in_diff = 0.0;
        float in_copy[WHISPR_FRAME_SAMPLES];
        const size_t nblocks = (size_t)fs * 3 / blk;   /* 3 秒，足够攻击收敛 */

        for (size_t i = 0; i < nblocks; i++) {
            for (size_t k = 0; k < blk; k++) {
                const size_t idx = i * blk + k;
                in[k] = (float)(amp * sin(2.0 * 3.14159265358979323846 * 300.0
                                          * (double)idx / (double)fs));
            }
            memcpy(in_copy, in, sizeof(in));
            const float ip = peak_of(in, blk);
            if (ip > in_peak) {
                in_peak = (double)ip;
            }
            whispr_farfield_vad_pregain(&dsp, in, out, blk);
            const float op = peak_of(out, blk);
            if (op > out_peak) {
                out_peak = (double)op;
            }
            for (size_t k = 0; k < blk; k++) {
                const double d = fabs((double)in[k] - (double)in_copy[k]);
                if (d > max_in_diff) {
                    max_in_diff = d;
                }
            }
        }
        const double boost_db = 20.0 * log10(out_peak / in_peak);
        printf("    -36 dBFS 弱语音：增益 %.3fx（%.2f dB），峰值比 %.3fx\n",
               whispr_farfield_pregain(&dsp), boost_db, out_peak / in_peak);
        CHECK(whispr_farfield_pregain(&dsp) >= 3.0f);
        CHECK(whispr_farfield_pregain(&dsp) <= WHISPR_FARFIELD_VAD_MAX_GAIN + 1e-4f);
        CHECK(boost_db >= 9.0);
        CHECK(max_in_diff == 0.0);            /* in 只读 */
        CHECK(all_finite(out, blk));
    }

    /* --- (d) 弱语音结束后增益平滑回归 1.0x（释放 ~1200 ms）--- */
    {
        whispr_farfield_dsp_t dsp;
        whispr_farfield_dsp_init(&dsp, fs);
        const double amp = pow(10.0, -36.0 / 20.0) * 1.4142135623730951;
        for (size_t i = 0; i < (size_t)fs * 2 / blk; i++) {
            for (size_t k = 0; k < blk; k++) {
                const size_t idx = i * blk + k;
                in[k] = (float)(amp * sin(2.0 * 3.14159265358979323846 * 300.0
                                          * (double)idx / (double)fs));
            }
            whispr_farfield_vad_pregain(&dsp, in, out, blk);
        }
        CHECK(whispr_farfield_pregain(&dsp) > 2.0f);

        memset(in, 0, sizeof(in));
        for (size_t i = 0; i < (size_t)fs * 10 / blk; i++) {   /* 10 秒静音 */
            whispr_farfield_vad_pregain(&dsp, in, out, blk);
        }
        printf("    静音 10 s 后增益回归 %.4fx\n", whispr_farfield_pregain(&dsp));
        CHECK(whispr_farfield_pregain(&dsp) <= 1.02f);
        CHECK(peak_of(out, blk) == 0.0f);
    }

    /* NULL / 未初始化安全：绝不能崩溃或写坏调用方缓冲 */
    whispr_farfield_vad_pregain(NULL, in, out, blk);
    whispr_farfield_vad_pregain(NULL, NULL, NULL, blk);
    whispr_farfield_vad_pregain(NULL, in, out, 0);
    CHECK(whispr_farfield_pregain(NULL) == 1.0f);
    CHECK(whispr_farfield_noise_floor(NULL) == 0.0f);
}

/*
 * [2b] 底噪快上爬的“连续计数复位”。
 *
 * 场景（R4 修的那个窄条件）：3 块高过零率噪样（run 累到 3）→ 1 块大声语音
 * → 1 块耳语。修复前大声块既不加也不清 run，耳语块仍看到 run>=3，直接走
 * 1.5 s 快 tau，单块就把底噪顶到 +15% 封顶，多来几次唤醒增益就被自己关掉。
 * 修复后大声块把 run 清零，耳语块只能从 1 重新数、走 12 s 慢 tau。
 */
static void test_stage_a_zcr_run_reset(void)
{
    printf("[2b] 底噪上爬的连续 ZCR 计数复位（大声块打断序列）\n");
    const int fs = WHISPR_SAMPLE_RATE;
    const size_t blk = WHISPR_FRAME_SAMPLES;
    float in[WHISPR_FRAME_SAMPLES];
    float out[WHISPR_FRAME_SAMPLES];

    whispr_farfield_dsp_t dsp;
    whispr_farfield_dsp_init(&dsp, fs);

    /* 1) 三块噪样：rms ≈0.010（< nf*4 = 0.024），过零率 ≈0.5 → 计数累到 3 */
    for (int i = 0; i < WHISPR_FARFIELD_NOISE_ZCR_RUN; i++) {
        for (size_t k = 0; k < blk; k++) {
            in[k] = white_noise() * 0.010f * 1.732f;
        }
        whispr_farfield_vad_pregain(&dsp, in, out, blk);
    }
    printf("    3 块噪样后 zcr_high_run=%d（期望 %d）\n",
           dsp.zcr_high_run, WHISPR_FARFIELD_NOISE_ZCR_RUN);
    CHECK_EQ_INT(dsp.zcr_high_run, WHISPR_FARFIELD_NOISE_ZCR_RUN);

    /* 2) 一块大声语音：rms ≈0.060 >= nf*4 → 计数必须清零 */
    for (size_t k = 0; k < blk; k++) {
        in[k] = (float)(0.085 * sin(2.0 * 3.14159265358979323846 * 300.0
                                    * (double)k / (double)fs));
    }
    whispr_farfield_vad_pregain(&dsp, in, out, blk);
    printf("    大声语音块后 zcr_high_run=%d（期望 0）\n", dsp.zcr_high_run);
    CHECK_EQ_INT(dsp.zcr_high_run, 0);

    /* 3) 紧接一块耳语（高 ZCR）：只能回到 1，仍走慢 tau */
    const float nf_before = whispr_farfield_noise_floor(&dsp);
    for (size_t k = 0; k < blk; k++) {
        in[k] = white_noise() * 0.010f * 1.732f;
    }
    whispr_farfield_vad_pregain(&dsp, in, out, blk);
    const float nf_after = whispr_farfield_noise_floor(&dsp);
    printf("    耳语块后 zcr_high_run=%d，底噪 %.5f -> %.5f\n",
           dsp.zcr_high_run, nf_before, nf_after);
    CHECK_EQ_INT(dsp.zcr_high_run, 1);
    /* 慢 tau（12 s）下一块的涨幅远小于快 tau；再叠加 15% 单块封顶 */
    CHECK(nf_after <= nf_before * (1.0f + WHISPR_FARFIELD_NOISE_RISE_MAX_FRAC) + 1e-6f);
    CHECK(nf_after > nf_before);
}

/* ============ 3. Stage-B 句末对称高斯窗动态音量均衡 ============ */

/*
 * 远场轻声的载波幅度：包络峰值 -30 dBFS（3~4 米外的典型人声电平）。
 * 配上 2 Hz 升余弦包络后，整句 RMS 约 -37 dBFS —— 正是 §1.1 里
 * "-35 ~ -45 dBFS" 的远场区间。
 */
static double farfield_quiet_amp(void)
{
    return pow(10.0, -30.0 / 20.0);
}

/* 生成“语音包络”：440 Hz 载波 × 2 Hz 升余弦包络（音节起伏，峰值 1.0） */
static void fill_speech_envelope(float *buf, size_t n, double amp, double fs)
{
    for (size_t i = 0; i < n; i++) {
        const double t = (double)i / fs;
        const double env = 0.5 - 0.5 * cos(2.0 * 3.14159265358979323846 * 2.0 * t);
        buf[i] = (float)(amp * env
                         * sin(2.0 * 3.14159265358979323846 * 440.0 * t));
    }
}

static void test_stage_b_normalize(void)
{
    printf("[3] Stage-B 句末对称高斯窗动态音量均衡\n");
    const int fs = WHISPR_SAMPLE_RATE;

    /* --- (a) 纯静音 / 极低底噪：增益必须保持 1.0x --- */
    {
        const size_t n = (size_t)fs * 3;
        float *in  = (float *)calloc(n, sizeof(float));
        float *out = (float *)calloc(n, sizeof(float));
        CHECK(in != NULL && out != NULL);
        if (in != NULL && out != NULL) {
            /* 纯零 */
            whispr_farfield_normalize_utterance(in, out, n, fs);
            CHECK(peak_of(out, n) == 0.0f);

            /* RMS = 0.0008 的极低底噪（远低于 0.0018 静音门限） */
            for (size_t i = 0; i < n; i++) {
                in[i] = white_noise() * 0.0008f * 1.732f;
            }
            memcpy(out, in, n * sizeof(float));
            const float in_peak = peak_of(in, n);
            whispr_farfield_normalize_utterance(in, out, n, fs);
            const float out_peak = peak_of(out, n);
            double max_diff = 0.0;
            for (size_t i = 0; i < n; i++) {
                const double d = fabs((double)out[i] - (double)in[i]);
                if (d > max_diff) {
                    max_diff = d;
                }
            }
            printf("    RMS=0.0008 底噪：入峰 %.6f，出峰 %.6f，最大偏差 %.3e\n",
                   in_peak, out_peak, max_diff);
            CHECK(out_peak == in_peak);       /* 绝不放大 */
            CHECK(max_diff == 0.0);
        }
        free(in);
        free(out);
    }

    /* --- (b) 远场轻声被均衡到接近 0.70 峰值 --- */
    {
        const size_t n = (size_t)fs * 3;
        float *in  = (float *)calloc(n, sizeof(float));
        float *out = (float *)calloc(n, sizeof(float));
        CHECK(in != NULL && out != NULL);
        if (in != NULL && out != NULL) {
            const double amp = farfield_quiet_amp();
            fill_speech_envelope(in, n, amp, (double)fs);
            const double in_rms   = rms_of(in, n);
            const float  in_peak  = peak_of(in, n);
            printf("    远场轻声输入：RMS %.4f（%.1f dBFS），峰值 %.4f（%.1f dBFS）\n",
                   in_rms, dbfs(in_rms), in_peak, dbfs(in_peak));

            whispr_farfield_normalize_utterance(in, out, n, fs);
            const float out_peak = peak_of(out, n);
            printf("    远场轻声音频输出峰值 %.4f（目标 0.70，要求 > 0.35）\n", out_peak);
            CHECK(out_peak > 0.35f);
            CHECK(out_peak <= WHISPR_FARFIELD_SOFT_TOP_B);
            CHECK(all_finite(out, n));
        }
        free(in);
        free(out);
    }

    /* --- (c) 轻声后紧跟 -1 dBFS 近讲突发：绝不削波、零 NaN --- */
    {
        const size_t n_quiet = (size_t)fs * 2;
        const size_t n_burst = (size_t)fs / 20;      /* 50 ms */
        const size_t n_tail  = (size_t)fs;
        const size_t n = n_quiet + n_burst + n_tail;
        float *in  = (float *)calloc(n, sizeof(float));
        float *out = (float *)calloc(n, sizeof(float));
        CHECK(in != NULL && out != NULL);
        if (in != NULL && out != NULL) {
            const double amp = farfield_quiet_amp();
            fill_speech_envelope(in, n_quiet, amp, (double)fs);
            /* -1 dBFS 近讲爆音（1 kHz，幅度 0.891） */
            const double burst_amp = pow(10.0, -1.0 / 20.0);
            for (size_t i = 0; i < n_burst; i++) {
                in[n_quiet + i] = (float)(burst_amp * sin(2.0 * 3.14159265358979323846
                                                          * 1000.0 * (double)i / (double)fs));
            }
            fill_speech_envelope(in + n_quiet + n_burst, n_tail, amp, (double)fs);

            whispr_farfield_normalize_utterance(in, out, n, fs);
            float out_peak = 0.0f;
            size_t clipped = 0;
            for (size_t i = 0; i < n; i++) {
                const float a = fabsf(out[i]);
                if (a > out_peak) {
                    out_peak = a;
                }
                if (a >= 1.0f) {
                    clipped++;
                }
            }
            const float quiet_out_peak = peak_of(out, n_quiet);
            const float burst_out_peak = peak_of(out + n_quiet, n_burst);
            printf("    轻声+爆音：全段峰值 %.4f，静音段 %.4f，爆音段 %.4f，削波样点 %zu\n",
                   out_peak, quiet_out_peak, burst_out_peak, clipped);
            CHECK(all_finite(out, n));
            CHECK(out_peak < 1.0f);
            CHECK(clipped == 0);
            CHECK(out_peak <= WHISPR_FARFIELD_SOFT_TOP_B + 1e-6f);
            CHECK(quiet_out_peak > 0.35f);    /* 轻声仍被抬起来（算法确实在工作） */
        }
        free(in);
        free(out);
    }

    /* --- (d) in == out 原地调用与独立 out 逐样点一致 --- */
    {
        const size_t n = (size_t)fs * 2;
        float *src  = (float *)calloc(n, sizeof(float));
        float *sep  = (float *)calloc(n, sizeof(float));
        float *inpl = (float *)calloc(n, sizeof(float));
        CHECK(src != NULL && sep != NULL && inpl != NULL);
        if (src != NULL && sep != NULL && inpl != NULL) {
            const double amp = pow(10.0, -34.0 / 20.0) * 1.4142135623730951;
            fill_speech_envelope(src, n, amp, (double)fs);
            memcpy(inpl, src, n * sizeof(float));

            whispr_farfield_normalize_utterance(src, sep, n, fs);
            whispr_farfield_normalize_utterance(inpl, inpl, n, fs);

            double max_diff = 0.0;
            for (size_t i = 0; i < n; i++) {
                const double d = fabs((double)inpl[i] - (double)sep[i]);
                if (d > max_diff) {
                    max_diff = d;
                }
            }
            printf("    原地 vs 独立输出最大偏差 %.3e\n", max_diff);
            CHECK(max_diff == 0.0);
            CHECK(all_finite(sep, n));
        }
        free(src);
        free(sep);
        free(inpl);
    }

    /* --- (e) 超长数组（M > 256，走 malloc 分支）与空输入 --- */
    {
        const size_t n = (size_t)fs * 45;   /* 45 s > 38.4 s -> 375 帧 */
        float *in  = (float *)calloc(n, sizeof(float));
        float *out = (float *)calloc(n, sizeof(float));
        CHECK(in != NULL && out != NULL);
        if (in != NULL && out != NULL) {
            const double amp = farfield_quiet_amp();
            fill_speech_envelope(in, n, amp, (double)fs);
            whispr_farfield_normalize_utterance(in, out, n, fs);
            const float p = peak_of(out, n);
            printf("    45 s 超长句（malloc 分支）输出峰值 %.4f\n", p);
            CHECK(all_finite(out, n));
            CHECK(p > 0.35f && p <= WHISPR_FARFIELD_SOFT_TOP_B);
        }
        free(in);
        free(out);

        /* n == 0 / NULL 安全 */
        float dummy = 0.25f;
        whispr_farfield_normalize_utterance(&dummy, &dummy, 0, fs);
        whispr_farfield_normalize_utterance(NULL, &dummy, 1, fs);
        whispr_farfield_normalize_utterance(&dummy, NULL, 1, fs);
        CHECK(dummy == 0.25f);
    }
}

/* ========================= 4. macOS 27.3 平台底座 ========================= */

static void test_platform(void)
{
    printf("[4] macOS 27.3 平台底座\n");

    /* --- 麦克风模式 --- */
    const whispr_mic_mode_t active = whispr_mac_active_mic_mode();
    const whispr_mic_mode_t prefer = whispr_mac_preferred_mic_mode();
    printf("    麦克风模式：active=%s preferred=%s\n",
           whispr_mic_mode_str(active), whispr_mic_mode_str(prefer));
    CHECK(active >= WHISPR_MIC_MODE_UNKNOWN && active <= WHISPR_MIC_MODE_VOICE_ISOLATION);
    CHECK(prefer >= WHISPR_MIC_MODE_UNKNOWN && prefer <= WHISPR_MIC_MODE_VOICE_ISOLATION);

    /* --- 合盖状态（无盖台式机返回 false，笔记本返回 true）--- */
    bool closed = false;
    const double t0 = now_seconds();
    const bool has_clamshell = whispr_mac_clamshell_state(&closed);
    const double elapsed_ms = (now_seconds() - t0) * 1000.0;
    printf("    合盖查询：%s（closed=%d）耗时 %.3f ms（要求 < 5 ms）\n",
           has_clamshell ? "有该属性" : "无该属性（台式机）", (int)closed, elapsed_ms);
    CHECK(elapsed_ms < 5.0);
    CHECK(whispr_mac_clamshell_state(NULL) == has_clamshell);   /* NULL 安全 */

    /* --- 输入设备传输类型 --- */
    const whispr_transport_t def_transport = whispr_mac_input_device_transport(NULL);
    const whispr_transport_t empty_transport = whispr_mac_input_device_transport("");
    const whispr_transport_t bogus = whispr_mac_input_device_transport("no-such-device-uid-xyz");
    printf("    默认输入传输=%s，空串=%s，伪造 UID=%s\n",
           whispr_transport_str(def_transport), whispr_transport_str(empty_transport),
           whispr_transport_str(bogus));
    CHECK(def_transport >= WHISPR_TRANSPORT_UNKNOWN && def_transport <= WHISPR_TRANSPORT_VIRTUAL);
    CHECK(empty_transport == def_transport);
    CHECK(bogus == WHISPR_TRANSPORT_UNKNOWN);

    /* 用真实设备 UID 查一次：必须与该设备枚举出来的 transport 逐字段一致 */
    {
        whispr_device_t devs[8];
        memset(devs, 0, sizeof(devs));
        const int n = whispr_mac_list_input_devices(devs, 8);
        if (n > 0) {
            const whispr_transport_t by_uid = whispr_mac_input_device_transport(devs[0].uid);
            printf("    按 UID 查传输类型：%s（设备 %s）\n",
                   whispr_transport_str(by_uid), devs[0].name);
            CHECK(by_uid == devs[0].transport);
        } else {
            printf("    skip 按 UID 查传输类型：当前无可用输入设备\n");
        }
    }

    /* --- 实时安全 SinkNode 能力（macOS 27.0+ 必须为真）--- */
    const bool rt_safe = whispr_mac_has_realtime_safe_sink_node();
    const int major = os_major_version();
    printf("    实时安全 SinkNode：%s（系统 %d.x）\n", rt_safe ? "支持" : "不支持", major);
    if (major >= 27) {
        CHECK(rt_safe);
    }

    /* --- 防休眠 / 防 App Nap 守护句柄：连续 100 次循环零泄漏（ASan 验证）---
     * （蓝图 V4-1 门禁要求 100 次，任务书要求 50 次：取较大者一并覆盖） */
    {
        enum { ITER = 100 };
        whispr_power_guard_t *guards[ITER];
        int held = 0;
        for (int i = 0; i < ITER; i++) {
            guards[i] = whispr_mac_power_guard_acquire("emacs-whispr V4-1 单测");
            CHECK(guards[i] != NULL);
            if (whispr_mac_power_guard_holds_assertion(guards[i])) {
                held++;
            }
        }
        for (int i = 0; i < ITER; i++) {
            whispr_mac_power_guard_release(guards[i]);
        }
        /* 幂等：重复释放同一句柄必须安全地无效化 */
        whispr_mac_power_guard_release(guards[0]);
        whispr_mac_power_guard_release(guards[ITER - 1]);
        whispr_mac_power_guard_release(NULL);

        printf("    %d 次 acquire/release：IOPMAssertion 持有 %d/%d\n", (int)ITER, held, (int)ITER);
        if (held == 0) {
            printf("    skip IOPMAssertion 断言检查（当前环境不允许创建电源断言）\n");
        } else {
            CHECK_EQ_INT(held, ITER);
        }
        CHECK(!whispr_mac_power_guard_holds_assertion(NULL));
    }

    /* --- vp_mic 封装：不做真的开麦（会弹 TCC），只验证 NULL 安全与生命周期 --- */
    {
        whispr_vp_mic_t *vp = whispr_vp_mic_create();
        CHECK(vp != NULL);
        if (vp != NULL) {
            CHECK_EQ_INT(whispr_vp_mic_native_rate(vp), 0);
            CHECK_EQ_INT(whispr_vp_mic_native_channels(vp), 0);
            CHECK(!whispr_vp_mic_running(vp));
            CHECK_EQ_INT(whispr_vp_mic_overflow_samples(vp), 0);
            CHECK(whispr_vp_mic_detail(vp) != NULL);
            float buf[WHISPR_FRAME_SAMPLES];
            memset(buf, 0, sizeof(buf));
            CHECK_EQ_INT(whispr_vp_mic_read_16k(vp, buf, WHISPR_FRAME_SAMPLES), 0);
            whispr_vp_mic_stop(vp);        /* 幂等 stop */
            whispr_vp_mic_stop(vp);
            whispr_vp_mic_destroy(vp);
        }
        whispr_vp_mic_destroy(NULL);
        whispr_vp_mic_stop(NULL);
        CHECK_EQ_INT(whispr_vp_mic_start(NULL), WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_vp_mic_read_16k(NULL, NULL, 16), 0);
        CHECK_EQ_INT(whispr_vp_mic_overflow_samples(NULL), 0);
        CHECK_EQ_INT(whispr_vp_mic_native_rate(NULL), 0);
        whispr_vp_mic_destroy(NULL);
    }
}

/* ==================== 5. whispr_types 新增枚举与默认值 ==================== */

static void test_types_v4(void)
{
    printf("[5] whispr_types V4 枚举与默认配置\n");

    CHECK_STR_EQ(whispr_meeting_mode_str(WHISPR_MEETING_DICTATION), "dictation");
    CHECK_STR_EQ(whispr_meeting_mode_str(WHISPR_MEETING_OFFLINE),   "offline");
    CHECK_STR_EQ(whispr_meeting_mode_str(WHISPR_MEETING_ONLINE),    "online");
    CHECK_STR_EQ(whispr_meeting_mode_str((whispr_meeting_mode_t)99), "dictation");

    CHECK_STR_EQ(whispr_farfield_setting_str(WHISPR_FARFIELD_AUTO), "auto");
    CHECK_STR_EQ(whispr_farfield_setting_str(WHISPR_FARFIELD_ON),   "on");
    CHECK_STR_EQ(whispr_farfield_setting_str(WHISPR_FARFIELD_OFF),  "off");
    CHECK_STR_EQ(whispr_farfield_setting_str((whispr_farfield_setting_t)99), "auto");

    CHECK_STR_EQ(whispr_mic_mode_str(WHISPR_MIC_MODE_UNKNOWN),         "unknown");
    CHECK_STR_EQ(whispr_mic_mode_str(WHISPR_MIC_MODE_STANDARD),        "standard");
    CHECK_STR_EQ(whispr_mic_mode_str(WHISPR_MIC_MODE_WIDE_SPECTRUM),   "wide_spectrum");
    CHECK_STR_EQ(whispr_mic_mode_str(WHISPR_MIC_MODE_VOICE_ISOLATION), "voice_isolation");
    CHECK_STR_EQ(whispr_mic_mode_str((whispr_mic_mode_t)99), "unknown");

    /* 枚举取值必须与协议 / AVCaptureMicrophoneMode 对齐 */
    CHECK_EQ_INT(WHISPR_MEETING_DICTATION, 0);
    CHECK_EQ_INT(WHISPR_MEETING_OFFLINE, 1);
    CHECK_EQ_INT(WHISPR_MEETING_ONLINE, 2);
    CHECK_EQ_INT(WHISPR_FARFIELD_AUTO, 0);
    CHECK_EQ_INT(WHISPR_FARFIELD_ON, 1);
    CHECK_EQ_INT(WHISPR_FARFIELD_OFF, 2);
    CHECK_EQ_INT(WHISPR_MIC_MODE_UNKNOWN, 0);
    CHECK_EQ_INT(WHISPR_MIC_MODE_STANDARD, 1);
    CHECK_EQ_INT(WHISPR_MIC_MODE_WIDE_SPECTRUM, 2);
    CHECK_EQ_INT(WHISPR_MIC_MODE_VOICE_ISOLATION, 3);

    /* 默认配置：V3 行为零偏移 + V4 新字段的保守默认值 */
    whispr_config_t cfg;
    memset(&cfg, 0xff, sizeof(cfg));
    whispr_config_defaults(&cfg);
    CHECK_EQ_INT(cfg.meeting_mode, WHISPR_MEETING_DICTATION);
    CHECK_EQ_INT(cfg.farfield_agc, WHISPR_FARFIELD_AUTO);
    CHECK(cfg.voice_processing == false);
    CHECK(cfg.system_audio == false);
    CHECK(cfg.streaming_preview == true);
    CHECK_EQ_INT(cfg.level_hz, 10);
    CHECK_EQ_INT(cfg.idle_exit_seconds, 60);
    CHECK_EQ_INT(cfg.engine, WHISPR_ENGINE_SENSEVOICE);
    CHECK_EQ_INT(cfg.run_mode, WHISPR_RUN_SOCKET);

    /* 版本号哨兵：V4-3 升到 0.4.0，V5-3a 升到 0.5.0
     * （CMake project(VERSION) 与 whispr_types.h 同源） */
    CHECK_STR_EQ(WHISPR_VERSION, "0.5.0");

    whispr_config_defaults(NULL);   /* NULL 安全 */
}

int main(void)
{
    printf("test_v4_dsp_and_platform\n");
    test_types_v4();
    test_stage_a_hpf();
    test_stage_a_vad_pregain();
    test_stage_a_zcr_run_reset();
    test_stage_b_normalize();
    test_platform();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
