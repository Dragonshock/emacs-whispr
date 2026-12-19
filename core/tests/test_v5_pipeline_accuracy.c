/*
 * test_v5_pipeline_accuracy.c -- V5 管线精度回归（V5-1a + V5-1b + V5-2a）
 *
 * 覆盖（对应 dev-docs/notes/005-blueprint-v5-pipeline-accuracy-upgrade.md
 * 第 2.1 / 2.2 / 2.3 节的不变量）：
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
 *   4. V5-2a 会议对话级切句与句内停顿谷 CAM++ 换轮切分
 *      a) [2.0 s 语音 A + 350 ms 谷 + 2.0 s 语音 B + 800 ms 尾静音]，
 *         min_silence=750：turn_splitter 返回 true 时拆成 2 条独立 final
 *         （时间戳在谷底中点对齐、各自带 audio_samples、段 id 递增）；
 *         返回 false（同一人换气）时合并为 1 条完整 final；
 *      b) tuning.soft_break_ms=12000 / soft_silence_ms=320 / tail_keep_ms=240
 *         确实生效，而默认 whispr_stream_create 仍是 500 ms 静音 /
 *         8 s+200 ms 软切 / 12 s 硬上限 / 100 ms tail（零偏移）；
 *      c) whispr_diarizer_compare_segments：同一段真实人声余弦 > 0.85，
 *         调用前后 whispr_diarizer_list() 簇数恒为 0（绝不污染会话状态），
 *         NULL / 非 16 kHz / 任一段 < 0.4 s 一律返回 WHISPR_ERR_INVALID_ARG。
 *      d) 净语音门槛（R1）：墙钟 >= 1.6 s 但净语音 < 1.6 s（800 ms pre-roll
 *         或句内多段静音）时绝不调 turn_splitter，只出 1 条 final；
 *      e) Whisper 中文 LA 退回（R1）：会议零初始化 tuning 调 set_tuning 后
 *         中文退回单元仍为默认 2（稳定前缀 15 字节而不是 21）。
 *
 *   5. V5-2b 可选 TEN-VAD（ten-vad.onnx）零破坏接入
 *      a) 路径识别与防御：不存在的 "/nonexistent/ten-vad.onnx" 返回 NULL
 *         不崩溃；空路径 / NULL 同样拒绝；
 *      b) 有 TEN-VAD 模型（~/.whispr/models/ten-vad.onnx）时：
 *         whispr_vad_create(NULL, ten_vad_path, 16000) 非 NULL；
 *         2 s 全零静音全程 detected == false；
 *         5 s 真实语音（20261215_102114.wav，缺失时退回合成语音）按
 *         320 样点（20 ms，非 256 整数倍）逐块喂入能检出语音，且
 *         drain / clear / destroy 零泄漏；Silero（512 窗口）照常可用；
 *      c) `whisper-core --stdio` 的 hello 含 "ten_vad_ready":true。
 *
 *   6. V5-3a 第 5 引擎 Qwen3-ASR-0.6B-INT8（"qwen3"）与核心 0.5.0
 *      a) 工厂契约：非 NULL、name == "qwen3"、sliding_window == false、
 *         word_timestamps == false；缺失模型目录时 init() 返回
 *         WHISPR_ERR_MODEL_LOAD（可重试、不崩溃），未初始化 transcribe 拒绝；
 *      b) 热词归一化：换行 / 中文逗号 / 顿号 / ASCII 逗号 -> "A,B,C"，
 *         去重去空白；超 256 字节长中文词表在 UTF-8 字符边界安全截断；
 *      c) `--stdio` hello：version == "0.5.0"、engines 含 "qwen3"、
 *         "qwen3_ready" 是布尔且与本地探测一致；
 *      d) 有真实模型（~/.whispr/models/qwen3-asr-0.6b-int8/）时加载并
 *         转写一次（空音频 / 非 16 kHz / 合成语音全覆盖），否则打印 skip。
 *
 * 模型（GTCRN / CAM++）或真实录音缺失时对应小节打印 skip，其余断言照常执行。
 */
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "apple_speech_bridge.h"
#include "asr_engine.h"
#include "call_app_match.h"
#include "denoiser.h"
#include "diarizer.h"
#include "farfield_dsp.h"
#include "miniaudio.h"
#include "mixer.h"
#include "streaming.h"
#include "vad_silero.h"
#include "whispr_types.h"
#include "yyjson.h"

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

/* UTF-8 尾部完整性：从头按序列长度切，必须恰好走到 len（末尾不得留半个字符） */
static bool v5_utf8_complete(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        size_t n = 1;
        if (c >= 0xF0 && c <= 0xF7) {
            n = 4;
        } else if (c >= 0xE0) {
            n = 3;
        } else if (c >= 0xC2) {
            n = 2;
        } else if (c >= 0x80) {
            return false;                    /* 无前导的续字节 */
        }
        if (i + n > len) {
            return false;                    /* 尾部半个字符 */
        }
        for (size_t k = 1; k < n; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += n;
    }
    return true;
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

/* ==================== 4. V5-2a 会议对话切句 / 停顿谷拆轮 ==================== */

/* ---- 可控假 VAD：rms(block) > threshold 即判定为语音 ---- */
typedef struct {
    bool   speech;
    double threshold;
    size_t accepted;
} v5_vad_t;

static void v5_vad_accept(void *ctx, const float *samples, size_t n)
{
    v5_vad_t *v = (v5_vad_t *)ctx;
    if (n == 0) {
        return;
    }
    v->speech = (rms_of(samples, n) > v->threshold);
    v->accepted += n;
}
static bool v5_vad_detected(void *ctx) { return ((v5_vad_t *)ctx)->speech; }
static void v5_vad_noop(void *ctx) { (void)ctx; }

/* ---- 假 ASR：固定文本，统计调用次数 ---- */
typedef struct {
    int calls;
    int frees;
} v5_asr_t;

static whispr_error_t v5_asr_init(whispr_asr_engine_t *self, const whispr_config_t *cfg)
{
    (void)self;
    (void)cfg;
    return WHISPR_OK;
}

static whispr_error_t v5_asr_transcribe(whispr_asr_engine_t *self,
                                        const float *samples, size_t n,
                                        int sample_rate, whispr_asr_result_t *out)
{
    (void)samples;
    (void)sample_rate;
    v5_asr_t *f = (v5_asr_t *)self->impl;
    whispr_asr_result_init(out);
    if (n == 0) {
        return WHISPR_OK;
    }
    f->calls++;
    const char *text = "v5-seg";
    size_t len = strlen(text);
    out->text = (char *)malloc(len + 1);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, text, len + 1);
    out->len = len;
    out->ok  = true;
    return WHISPR_OK;
}

static void v5_asr_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *r)
{
    v5_asr_t *f = (v5_asr_t *)self->impl;
    f->frees++;
    free(r->text);
    whispr_asr_result_init(r);
}

static void v5_asr_destroy(whispr_asr_engine_t *self)
{
    free(self->impl);
    free(self);
}

static whispr_asr_engine_t *v5_asr_create(v5_asr_t **out)
{
    whispr_asr_engine_t *e = (whispr_asr_engine_t *)calloc(1, sizeof(*e));
    v5_asr_t *impl = (v5_asr_t *)calloc(1, sizeof(*impl));
    if (e == NULL || impl == NULL) {
        free(e);
        free(impl);
        return NULL;
    }
    e->name        = "fake-v5";
    e->init        = v5_asr_init;
    e->transcribe  = v5_asr_transcribe;
    e->free_result = v5_asr_free_result;
    e->destroy     = v5_asr_destroy;
    e->impl        = impl;
    if (out != NULL) {
        *out = impl;
    }
    return e;
}

/* ---- final 事件采集（带时间戳与 audio_samples 长度） ---- */
#define V5_CAP_MAX 8

typedef struct {
    int      finals;
    int      partials;
    int64_t  start_ms[V5_CAP_MAX];
    int64_t  end_ms[V5_CAP_MAX];
    uint64_t id[V5_CAP_MAX];
    size_t   audio_len[V5_CAP_MAX];
} v5_capture_t;

static void v5_capture_cb(void *ctx, const whispr_stream_event_t *ev)
{
    v5_capture_t *c = (v5_capture_t *)ctx;
    if (ev->kind != WHISPR_STREAM_FINAL) {
        c->partials++;
        return;
    }
    if (c->finals < V5_CAP_MAX) {
        c->start_ms[c->finals]  = ev->start_ms;
        c->end_ms[c->finals]    = ev->end_ms;
        c->id[c->finals]        = ev->id;
        c->audio_len[c->finals] = ev->audio_len;
    }
    c->finals++;
}

/* ---- 假换轮判定回调 ---- */
typedef struct {
    int    calls;
    bool   answer;
    size_t left_len;
    size_t right_len;
    size_t first_left_len;
} v5_splitter_t;

static bool v5_split_cb(void *ctx, const float *left_pcm, size_t left_len,
                        const float *right_pcm, size_t right_len, int sample_rate)
{
    v5_splitter_t *sp = (v5_splitter_t *)ctx;
    if (sp->calls == 0) {
        sp->first_left_len = left_len;
    }
    sp->calls++;
    sp->left_len  = left_len;
    sp->right_len = right_len;
    (void)left_pcm;
    (void)right_pcm;
    (void)sample_rate;
    return sp->answer;
}

/* 20 ms（320 样点）块喂入，与实时采集的块长一致 */
static void v5_feed(whispr_stream_t *s, double seconds, float amplitude, bool tone)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE + 0.5);
    size_t done  = 0;
    while (done < total) {
        size_t n = total - done < CHUNK ? total - done : CHUNK;
        for (size_t i = 0; i < n; i++) {
            if (tone) {
                double t = (double)(done + i) / (double)WHISPR_SAMPLE_RATE;
                buf[i] = amplitude * (float)sin(2.0 * M_PI * 440.0 * t);
            } else {
                buf[i] = amplitude;
            }
        }
        (void)whispr_stream_feed_ex(s, buf, n, false);
        done += n;
    }
}

static whispr_vad_iface_t v5_vad_iface_of(v5_vad_t *fv)
{
    whispr_vad_iface_t iface;
    memset(&iface, 0, sizeof(iface));
    iface.ctx      = fv;
    iface.accept   = v5_vad_accept;
    iface.detected = v5_vad_detected;
    iface.clear    = v5_vad_noop;
    iface.drain    = v5_vad_noop;
    return iface;
}

/*
 * [4a] 停顿谷换轮拆分。
 *
 * 构造 [2.0 s 语音 A + 350 ms 静音谷 + 2.0 s 语音 B + 800 ms 尾静音]，
 * vad_min_silence_ms = 750（尾静音才会定稿，350 ms 谷留在句内）：
 *   - turn_splitter 返回 true（不同说话人）：必须拆成 2 条独立 final，
 *     时间戳在谷底中点对齐，且各自带完整 audio_samples；
 *   - turn_splitter 返回 false（同一人换气）：必须合并为 1 条完整 final。
 */
static void test_valley_turn_split(void)
{
    printf(" [4a] 停顿谷换轮拆分：不同说话人 -> 2 finals / 同一人 -> 1 final\n");

    v5_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;
    whispr_vad_iface_t iface = v5_vad_iface_of(&fv);

    v5_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = v5_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 750;   /* 会议画像 */
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 20000;

    /* ---- 情形 1：不同说话人（回调返回 true） ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            v5_splitter_t sp;
            memset(&sp, 0, sizeof(sp));
            sp.answer = true;
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            whispr_stream_set_turn_splitter(st, v5_split_cb, &sp);

            v5_feed(st, 2.0, 0.5f, true);    /* 语音 A */
            v5_feed(st, 0.35, 0.0f, false);  /* 句内停顿谷 350 ms */
            v5_feed(st, 2.0, 0.5f, true);    /* 语音 B */
            v5_feed(st, 0.80, 0.0f, false);  /* 尾静音 -> 定稿 */

            printf("      换人：finals=%d splitter_calls=%d "
                   "[%lld,%lld] [%lld,%lld] audio=%zu/%zu\n",
                   cap.finals, sp.calls,
                   (long long)cap.start_ms[0], (long long)cap.end_ms[0],
                   (long long)cap.start_ms[1], (long long)cap.end_ms[1],
                   cap.audio_len[0], cap.audio_len[1]);
            CHECK_EQ_INT(cap.finals, 2);
            CHECK(sp.calls >= 1);
            if (cap.finals == 2) {
                /* 第一半段：从 0 到谷底中点（2.0 s + 350/2 ms 附近） */
                CHECK_EQ_INT(cap.start_ms[0], 0);
                CHECK(cap.end_ms[0] >= 2100 && cap.end_ms[0] <= 2250);
                /* 第二半段：紧接第一半段起点，结束在语音 B 末尾 */
                CHECK_EQ_INT(cap.start_ms[1], cap.end_ms[0]);
                CHECK(cap.end_ms[1] >= 4300 && cap.end_ms[1] <= 4400);
                /* 两段各自带完整 audio_samples（句首静音垫 + 本段 + 尾余量） */
                CHECK(cap.audio_len[0] > 0);
                CHECK(cap.audio_len[1] > 0);
                /* 段 id 顺序递增 */
                CHECK(cap.id[1] == cap.id[0] + 1);
                /* 回调拿到的是两半段的纯语音长度 */
                CHECK(sp.first_left_len > 0);
                CHECK(sp.left_len + sp.right_len
                      == (size_t)((cap.end_ms[1] - cap.start_ms[0])
                                  * WHISPR_SAMPLE_RATE / 1000));
            }
            whispr_stream_destroy(st);
        }
    }

    /* ---- 情形 2：同一人句中换气（回调返回 false） ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            v5_splitter_t sp;
            memset(&sp, 0, sizeof(sp));
            sp.answer = false;
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            whispr_stream_set_turn_splitter(st, v5_split_cb, &sp);

            v5_feed(st, 2.0, 0.5f, true);
            v5_feed(st, 0.35, 0.0f, false);
            v5_feed(st, 2.0, 0.5f, true);
            v5_feed(st, 0.80, 0.0f, false);

            printf("      同一人：finals=%d splitter_calls=%d [%lld,%lld] audio=%zu\n",
                   cap.finals, sp.calls,
                   (long long)cap.start_ms[0], (long long)cap.end_ms[0],
                   cap.audio_len[0]);
            CHECK_EQ_INT(cap.finals, 1);
            CHECK(sp.calls >= 1);          /* 确实尝试过判定 */
            CHECK_EQ_INT(cap.start_ms[0], 0);
            CHECK(cap.end_ms[0] >= 4300 && cap.end_ms[0] <= 4400);
            CHECK(cap.audio_len[0] > 0);
            whispr_stream_destroy(st);
        }
    }

    asr->destroy(asr);
}

/*
 * [4b] 切句画像：
 *   - 默认 whispr_stream_create 仍是 500 ms 静音 / 8 s+200 ms 软切 / 12 s 硬上限；
 *   - tuning 的 12000 ms 软断点 + 320 ms 软静音确实生效；
 *   - tuning 的 240 ms tail_keep 确实生效（与默认 100 ms 差 140 ms）。
 */
static void test_cut_profile_tuning(void)
{
    printf(" [4b] 默认 500ms/8s/12s/100ms 不变，会议 12s/320ms/240ms 生效\n");

    v5_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;
    whispr_vad_iface_t iface = v5_vad_iface_of(&fv);

    v5_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = v5_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 500;
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 0;      /* 0 -> 默认 12000 ms */

    /* ---- 1) 默认硬上限 12 s（12.2 s 连续语音必须且只切一刀） ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            v5_feed(st, 12.2, 0.5f, true);
            CHECK_EQ_INT(cap.finals, 1);
            CHECK(cap.end_ms[0] >= 11900 && cap.end_ms[0] <= 12300);
            whispr_stream_destroy(st);
        }
    }

    /* ---- 2) 默认 500 ms 静音（250 ms 不断句，再加 300 ms 才断） ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            v5_feed(st, 3.0, 0.5f, true);
            v5_feed(st, 0.25, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 0);
            v5_feed(st, 0.30, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 1);
            whispr_stream_destroy(st);
        }
    }

    /*
     * 3) 会议画像：soft_break=12000 / soft_silence=320 生效。
     *    没有 tuning 时 8.1 s + 250 ms 静音就会软断（见 4 号用例）；
     *    带了 tuning 后同样输入必须保持沉默，直到满 12 s 后 320 ms 静音。
     */
    {
        whispr_vad_config_t mcfg = vcfg;
        mcfg.vad_max_speech_ms = 20000;
        whispr_stream_tuning_t tune;
        memset(&tune, 0, sizeof(tune));
        tune.soft_break_ms   = 12000;
        tune.soft_silence_ms = 320;
        tune.tail_keep_ms    = 240;

        whispr_stream_t *st = whispr_stream_create(asr, &iface, &mcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            whispr_stream_set_tuning(st, &tune);

            v5_feed(st, 8.1, 0.5f, true);
            v5_feed(st, 0.25, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 0);      /* 12 s 软断点之前不切 */
            v5_feed(st, 1.0, 0.5f, true);
            v5_feed(st, 0.25, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 0);      /* 320 ms 软静音未满也不切 */
            v5_feed(st, 3.0, 0.5f, true);     /* 累计 > 12 s */
            v5_feed(st, 0.35, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 1);      /* 320 ms 软静音一到就切 */
            whispr_stream_destroy(st);
        }

        /* 4) 对照：同一输入 + 默认 tuning 在 8 s 后就软断（8 s/200 ms 未被改动） */
        whispr_stream_t *df = whispr_stream_create(asr, &iface, &mcfg);
        CHECK(df != NULL);
        if (df != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            whispr_stream_set_event_fn(df, v5_capture_cb, &cap);
            v5_feed(df, 8.1, 0.5f, true);
            v5_feed(df, 0.25, 0.0f, false);
            CHECK_EQ_INT(cap.finals, 1);
            whispr_stream_destroy(df);
        }
    }

    /* ---- 5) tail_keep：240 ms 与默认 100 ms 的 audio_samples 差 140 ms ---- */
    {
        whispr_vad_config_t tcfg = vcfg;
        tcfg.vad_max_speech_ms = 20000;
        whispr_stream_tuning_t tune;
        memset(&tune, 0, sizeof(tune));
        tune.tail_keep_ms = 240;

        v5_capture_t cap_default, cap_tail;
        memset(&cap_default, 0, sizeof(cap_default));
        memset(&cap_tail, 0, sizeof(cap_tail));

        whispr_stream_t *a = whispr_stream_create(asr, &iface, &tcfg);
        whispr_stream_t *b = whispr_stream_create(asr, &iface, &tcfg);
        CHECK(a != NULL && b != NULL);
        if (a != NULL && b != NULL) {
            whispr_stream_set_event_fn(a, v5_capture_cb, &cap_default);
            whispr_stream_set_event_fn(b, v5_capture_cb, &cap_tail);
            whispr_stream_set_tuning(b, &tune);

            v5_feed(a, 6.0, 0.5f, true);
            v5_feed(a, 0.60, 0.0f, false);
            v5_feed(b, 6.0, 0.5f, true);
            v5_feed(b, 0.60, 0.0f, false);

            CHECK_EQ_INT(cap_default.finals, 1);
            CHECK_EQ_INT(cap_tail.finals, 1);
            if (cap_default.finals == 1 && cap_tail.finals == 1) {
                size_t diff = cap_tail.audio_len[0] > cap_default.audio_len[0]
                                  ? cap_tail.audio_len[0] - cap_default.audio_len[0]
                                  : 0;
                printf("      tail_keep: 默认 audio=%zu -> 240ms audio=%zu (差 %zu)\n",
                       cap_default.audio_len[0], cap_tail.audio_len[0], diff);
                CHECK_EQ_INT(diff, 140 * WHISPR_SAMPLE_RATE / 1000);
            }
        }
        if (a != NULL) {
            whispr_stream_destroy(a);
        }
        if (b != NULL) {
            whispr_stream_destroy(b);
        }
    }

    asr->destroy(asr);
}

/* 解码真实 WAV 的 [offset_sec, +len_sec) 为 16 kHz mono f32（缺失返回 NULL） */
static float *v5_decode_wav_slice(const char *wav, double offset_sec,
                                  double len_sec, size_t *out_n)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm       = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder dec;
    if (ma_decoder_init_file(wav, &dcfg, &dec) != MA_SUCCESS) {
        return NULL;
    }
    if (ma_decoder_seek_to_pcm_frame(&dec,
                                    (ma_uint64)(offset_sec * WHISPR_SAMPLE_RATE))
        != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    size_t total = (size_t)(len_sec * WHISPR_SAMPLE_RATE);
    float *buf = (float *)malloc(total * sizeof(float));
    if (buf == NULL) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    ma_uint64 got = 0;
    (void)ma_decoder_read_pcm_frames(&dec, buf, total, &got);
    ma_decoder_uninit(&dec);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    *out_n = (size_t)got;
    return buf;
}

/*
 * [4c] whispr_diarizer_compare_segments（有 CAM++ 模型时）：
 *   - 同一段真实人声的相邻两半：余弦 > 0.85；
 *   - 调用前后 whispr_diarizer_list() 簇数保持 0（绝不污染会话状态）；
 *   - 非法参数（NULL / 采样率不符 / 任一段 < 0.4 s）返回 INVALID_ARG。
 */
static void test_diarizer_compare_segments(void)
{
    printf(" [4c] CAM++ 纯声纹比较：同人 cos>0.85、零污染、参数非法拒绝\n");

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "speaker/campplus_zh_en.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("      skip: 没有 CAM++ 模型（bash scripts/fetch-models.sh）\n");
        return;
    }

    /* 临时 voiceprints 目录：绝不碰宿主的 ~/.whispr/voiceprints */
    const char *tmp_base = getenv("TMPDIR");
    if (tmp_base == NULL || tmp_base[0] == '\0') {
        tmp_base = "/tmp";
    }
    char vp_dir[WHISPR_PATH_MAX];
    snprintf(vp_dir, sizeof(vp_dir), "%s/whispr-v5-compare-%ld-XXXXXX",
             tmp_base, (long)getpid());
    char *made = mkdtemp(vp_dir);
    CHECK(made != NULL);          /* 失败必须计入 g_failures，不得静默 skip */
    if (made == NULL) {
        return;
    }

    whispr_diarizer_t *d = whispr_diarizer_create(model, vp_dir);
    CHECK(d != NULL);
    if (d == NULL) {
        (void)rmdir(vp_dir);
        return;
    }

    /*
     * 同一人真实人声：取 3.0 s 录音，比较 [0, 2.0 s) 与 [0.5, 2.5 s)（50% 重叠、
     * 均为同一说话人的连续语音）。多份候选录音依次尝试，都没有时退回合成语音
     * （平稳谐波声，同一说话人等价）。
     */
    float *base = NULL;
    size_t base_n = 0;
    size_t off_a = 0, len_a = 0, off_b = 0, len_b = 0;
    bool synthetic = false;
    {
        static const struct { const char *path; double off; } kCands[] = {
            { "~/.whispr/audio/20261215_102114.wav", 30.0 },
            { "~/.whispr/audio/20261218_203407.wav", 150.0 },
            { "~/.whispr/audio/20261216_003320.wav", 60.0 },
        };
        for (size_t i = 0; i < sizeof(kCands) / sizeof(kCands[0]); i++) {
            char wav[WHISPR_PATH_MAX];
            if (whispr_expand_path(kCands[i].path, wav, sizeof(wav)) != WHISPR_OK
                || access(wav, R_OK) != 0) {
                continue;
            }
            size_t n = 0;
            float *seg = v5_decode_wav_slice(wav, kCands[i].off, 3.0, &n);
            if (seg == NULL || n < (size_t)(2.5 * WHISPR_SAMPLE_RATE)) {
                free(seg);
                continue;
            }
            base   = seg;
            base_n = n;
            off_a  = 0;
            len_a  = (size_t)(2.0 * WHISPR_SAMPLE_RATE);
            off_b  = (size_t)(0.5 * WHISPR_SAMPLE_RATE);
            len_b  = (size_t)(2.0 * WHISPR_SAMPLE_RATE);
            break;
        }
        if (base == NULL) {
            synthetic = true;
            base_n = (size_t)(3.0 * WHISPR_SAMPLE_RATE);
            base = (float *)malloc(base_n * sizeof(float));
            if (base != NULL) {
                fill_noisy_speech(base, base_n, 0.25, 0.0005, 0);
            }
            off_a = 0;
            len_a = (size_t)(1.5 * WHISPR_SAMPLE_RATE);
            off_b = len_a;
            len_b = (size_t)(1.5 * WHISPR_SAMPLE_RATE);
        }
    }
    CHECK(base != NULL);
    if (base != NULL) {
        const float *seg_a = base + off_a;
        const float *seg_b = base + off_b;

        whispr_diarizer_speaker_t items[WHISPR_DIARIZER_MAX_SPEAKERS];
        CHECK_EQ_INT(whispr_diarizer_list(d, items, 8), 0);

        float cos = 0.0f;
        whispr_error_t rc = whispr_diarizer_compare_segments(
            d, seg_a, len_a, seg_b, len_b, WHISPR_SAMPLE_RATE, &cos);
        printf("      来源=%s 左右各 %.2f s -> cos=%.3f (rc=%d)\n",
               synthetic ? "合成语音" : "真实会议录音",
               (double)len_a / (double)WHISPR_SAMPLE_RATE, (double)cos, (int)rc);
        CHECK_EQ_INT(rc, WHISPR_OK);
        CHECK(cos >= -1.0f && cos <= 1.0f);
        CHECK(cos > 0.85f);

        /* 纯比较绝不建簇 / 不改 last_speaker / 不改计数 */
        CHECK_EQ_INT(whispr_diarizer_list(d, items, 8), 0);

        /* 再来一次必须得到同样的结果（无可变状态） */
        float cos2 = 0.0f;
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, seg_b, len_b,
                                                     WHISPR_SAMPLE_RATE, &cos2),
                     WHISPR_OK);
        CHECK(fabs((double)cos2 - (double)cos) < 1e-4);
        CHECK_EQ_INT(whispr_diarizer_list(d, items, 8), 0);

        /* ---- 非法参数 ---- */
        CHECK_EQ_INT(whispr_diarizer_compare_segments(NULL, seg_a, len_a, seg_b,
                                                     len_b, WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, NULL, len_a, seg_b,
                                                     len_b, WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, NULL,
                                                     len_b, WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, seg_b,
                                                     len_b, WHISPR_SAMPLE_RATE, NULL),
                     WHISPR_ERR_INVALID_ARG);
        /* 采样率必须是 16 kHz */
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, seg_b, len_b,
                                                     8000, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, seg_b, len_b,
                                                     48000, &cos),
                     WHISPR_ERR_INVALID_ARG);
        /* 任一段 < 0.4 s（< 6400 样点）同样拒绝 */
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, 6399, seg_b, len_b,
                                                     WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, len_a, seg_b, 6399,
                                                     WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        CHECK_EQ_INT(whispr_diarizer_compare_segments(d, seg_a, 0, seg_b, len_b,
                                                     WHISPR_SAMPLE_RATE, &cos),
                     WHISPR_ERR_INVALID_ARG);
        /* 非法调用同样不污染会话状态 */
        CHECK_EQ_INT(whispr_diarizer_list(d, items, 8), 0);

        free(base);
    }

    whispr_diarizer_destroy(d);
    (void)rmdir(vp_dir);
}

/*
 * [4d] 净语音判定回归（R1）：pre-roll 与句内静音绝不能冒充“1.6 s 净语音”。
 *
 * 墙钟时长 >= 1.6 s、但单侧真实净语音 < 1.6 s 时，绝不能调 turn_splitter：
 *   A) 800 ms pre-roll 吞掉“左半段”：[2.0 s 静音][1.2 s 语音][350 ms 谷]
 *      [2.5 s 语音][800 ms 尾静音]：左半墙钟 ~2.18 s，但净语音只有 1.2 s；
 *   B) 多段静音累加：1.0 s + 250 ms 谷 + 0.4 s + 400 ms 谷 + 2.0 s，
 *      最宽谷左侧墙钟 ~1.85 s，净语音只有 1.4 s。
 * 两个用例都必须只产出 1 条 final，且 splitter 调用次数为 0。
 */
static void test_turn_split_net_voiced_gate(void)
{
    printf(" [4d] 净语音判定：pre-roll / 句内静音不算 1.6 s 净语音\n");

    v5_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;
    whispr_vad_iface_t iface = v5_vad_iface_of(&fv);

    v5_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = v5_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 750;
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 20000;

    /* ---- A) pre-roll 冒充左半段 ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            v5_splitter_t sp;
            memset(&sp, 0, sizeof(sp));
            sp.answer = true;            /* 一旦被调用就一定会拆，便于抓回归 */
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            whispr_stream_set_turn_splitter(st, v5_split_cb, &sp);

            v5_feed(st, 2.00, 0.0f, false);  /* 静音 -> 只保留 800 ms pre-roll */
            v5_feed(st, 1.20, 0.5f, true);   /* 左侧真实语音只有 1.2 s */
            v5_feed(st, 0.35, 0.0f, false);  /* 句内停顿谷 350 ms */
            v5_feed(st, 2.50, 0.5f, true);
            v5_feed(st, 0.80, 0.0f, false);  /* 尾静音 -> 定稿 */

            printf("      pre-roll：finals=%d splitter_calls=%d end=%lld\n",
                   cap.finals, sp.calls, (long long)cap.end_ms[0]);
            CHECK_EQ_INT(cap.finals, 1);
            CHECK_EQ_INT(sp.calls, 0);       /* 净语音 < 1.6 s：绝不拆轮 */
            CHECK(cap.audio_len[0] > 0);
            whispr_stream_destroy(st);
        }
    }

    /* ---- B) 句内多段静音累加成“假”1.6 s ---- */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            v5_capture_t cap;
            memset(&cap, 0, sizeof(cap));
            v5_splitter_t sp;
            memset(&sp, 0, sizeof(sp));
            sp.answer = true;
            whispr_stream_set_event_fn(st, v5_capture_cb, &cap);
            whispr_stream_set_turn_splitter(st, v5_split_cb, &sp);

            v5_feed(st, 1.00, 0.5f, true);   /* 语音 1.0 s */
            v5_feed(st, 0.25, 0.0f, false);  /* 谷 250 ms */
            v5_feed(st, 0.40, 0.5f, true);   /* 语音 0.4 s（累计净语音 1.4 s） */
            v5_feed(st, 0.40, 0.0f, false);  /* 谷 400 ms（最宽候选） */
            v5_feed(st, 2.00, 0.5f, true);
            v5_feed(st, 0.80, 0.0f, false);  /* 尾静音 -> 定稿 */

            printf("      多段静音：finals=%d splitter_calls=%d end=%lld\n",
                   cap.finals, sp.calls, (long long)cap.end_ms[0]);
            CHECK_EQ_INT(cap.finals, 1);
            CHECK_EQ_INT(sp.calls, 0);       /* 左侧净语音 1.4 s：绝不拆轮 */
            whispr_stream_destroy(st);
        }
    }

    asr->destroy(asr);
}

/* ---- 滑窗（Whisper 型）假 ASR：固定中文文本 + 固定段级时间戳 ---- */
typedef struct {
    int           calls;
    const char   *text;
    int64_t       seg_start_ms;
    int64_t       seg_end_ms;
} v5_la_asr_t;

static whispr_error_t v5_la_transcribe(whispr_asr_engine_t *self,
                                       const float *samples, size_t n,
                                       int sample_rate, whispr_asr_result_t *out)
{
    (void)samples;
    (void)sample_rate;
    v5_la_asr_t *f = (v5_la_asr_t *)self->impl;
    whispr_asr_result_init(out);
    if (n == 0 || f->text == NULL) {
        return WHISPR_OK;
    }
    f->calls++;
    size_t len = strlen(f->text);
    out->text = (char *)malloc(len + 1);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, f->text, len + 1);
    out->len          = len;
    out->ok           = true;
    out->seg_start_ms = f->seg_start_ms;
    out->seg_end_ms   = f->seg_end_ms;
    return WHISPR_OK;
}

/*
 * 滑窗假 ASR 的结果释放器：impl 是 v5_la_asr_t，**绝不能**用 v5_asr_free_result
 * （它会按 v5_asr_t 强转 self->impl 并递增 frees，造成严格别名 UB /
 * 写穿到 text 指针）。这里只释放文本并重置结果。
 */
static void v5_la_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *r)
{
    (void)self;
    if (r == NULL) {
        return;
    }
    free(r->text);
    whispr_asr_result_init(r);
}

static whispr_asr_engine_t *v5_la_asr_create(v5_la_asr_t **out)
{
    whispr_asr_engine_t *e = (whispr_asr_engine_t *)calloc(1, sizeof(*e));
    v5_la_asr_t *impl = (v5_la_asr_t *)calloc(1, sizeof(*impl));
    if (e == NULL || impl == NULL) {
        free(e);
        free(impl);
        return NULL;
    }
    impl->text         = "一二三四五六七八九十";
    impl->seg_start_ms = 0;
    impl->seg_end_ms   = 1600;
    e->name           = "fake-v5-la";
    e->sliding_window = true;    /* 走 1.25 s 整窗解码 + Local Agreement */
    e->init           = v5_asr_init;
    e->transcribe     = v5_la_transcribe;
    e->free_result    = v5_la_free_result;
    e->destroy        = v5_asr_destroy;
    e->impl           = impl;
    if (out != NULL) {
        *out = impl;
    }
    return e;
}

typedef struct {
    int    partials;
    int    finals;
    char   last_partial[WHISPR_ASR_TEXT_MAX];
    size_t last_partial_len;
} v5_la_capture_t;

static void v5_la_capture_cb(void *ctx, const whispr_stream_event_t *ev)
{
    v5_la_capture_t *c = (v5_la_capture_t *)ctx;
    if (ev->kind == WHISPR_STREAM_FINAL) {
        c->finals++;
        return;
    }
    c->partials++;
    size_t n = ev->text_len < sizeof(c->last_partial) - 1
                   ? ev->text_len : sizeof(c->last_partial) - 1;
    memcpy(c->last_partial, ev->text, n);
    c->last_partial[n] = '\0';
    c->last_partial_len = n;
}

/*
 * [4e] Whisper 中文 Local Agreement 退回契约（R1）：
 * 会议画像的 tuning 是**零初始化**的（la_* 全 0），调 set_tuning 后中文
 * 退回单元数必须仍是默认 2，绝不能被当成“明确要求 0”（那样稳定前缀会
 * 多提交 2 个汉字，把“关键”只提交一半这类腰斩风险交回去）。
 *
 * 期望值推导（固定假 ASR：10 个汉字，seg=[0,1600] ms，head_pad 300 ms）：
 *   window_end = 1900 ms，holdback 400 ms -> 时间阀保留 7 个单元；
 *   再退回 2 个汉字 -> 稳定前缀 = 5 字 = 15 字节（不退回则为 7 字 = 21）。
 */
static void test_la_cjk_holdback_default(void)
{
    printf(" [4e] Whisper 中文 LA：会议零初始化 tuning 不得把退回单元清零\n");

    v5_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;
    whispr_vad_iface_t iface = v5_vad_iface_of(&fv);

    v5_la_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = v5_la_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 500;
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 12000;

    /* 会议画像 tuning：la_* 全 0（与 main.c 的 session_resolve_cut_profile 一致） */
    whispr_stream_tuning_t meeting_tuning;
    memset(&meeting_tuning, 0, sizeof(meeting_tuning));
    meeting_tuning.soft_break_ms   = 12000;
    meeting_tuning.soft_silence_ms = 320;
    meeting_tuning.tail_keep_ms    = 240;

    size_t stable_len[2] = { 0, 0 };
    for (int variant = 0; variant < 2; variant++) {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st == NULL) {
            continue;
        }
        v5_la_capture_t cap;
        memset(&cap, 0, sizeof(cap));
        whispr_stream_set_event_fn(st, v5_la_capture_cb, &cap);
        CHECK(whispr_stream_uses_sliding_window(st));
        /* variant 1 = 会议画像（零初始化 la_*）+ 切句 tuning */
        if (variant == 1) {
            whispr_stream_set_tuning(st, &meeting_tuning);
        }

        /* 2.6 s 纯语音：触发两轮 1.25 s 整窗解码（LA 需要两轮一致才提交） */
        v5_feed(st, 2.60, 0.5f, true);
        stable_len[variant] = whispr_stream_stable_len(st);
        printf("      %s：partials=%d 稳定前缀 %zu 字节 = \"%s\"\n",
               variant == 1 ? "会议 tuning" : "默认     ",
               cap.partials, stable_len[variant], cap.last_partial);
        /* 15 字节 = 5 个汉字：时间阀 7 个 - 中文退回 2 个 */
        CHECK_EQ_INT(stable_len[variant], 15);
        CHECK(cap.partials >= 1);
        whispr_stream_destroy(st);
    }
    /* 两种形态必须完全一致（会议 tuning 不改变 LA 中文退回契约） */
    CHECK_EQ_INT(stable_len[1], stable_len[0]);
    CHECK(fa->calls >= 2);

    /* 显式传正数仍生效（2 与默认等价，验证“>0 才覆盖”的分支） */
    {
        whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(st != NULL);
        if (st != NULL) {
            whispr_stream_tuning_t explicit_tune;
            memset(&explicit_tune, 0, sizeof(explicit_tune));
            explicit_tune.la_cjk_holdback_units = 2;
            whispr_stream_set_tuning(st, &explicit_tune);
            v5_feed(st, 2.60, 0.5f, true);
            CHECK_EQ_INT(whispr_stream_stable_len(st), 15);
            whispr_stream_destroy(st);
        }
    }

    asr->destroy(asr);
}

/* ================= 5. V5-2b 可选 TEN-VAD（ten-vad.onnx）零破坏接入 ================= */

/*
 * [5a] 路径识别与防御：
 *   - 文件名命中 ten-vad / ten_vad 但路径不存在：必须返回 NULL（不崩溃，
 *     也绝不误退化成 Silero —— model_path 与模型族是一一对应的）；
 *   - 空路径 / NULL：同样返回 NULL。
 */
static void test_ten_vad_path_guard(void)
{
    printf(" [5a] TEN-VAD：不存在路径 / 空路径一律返回 NULL（不崩溃）\n");

    CHECK(whispr_vad_create(NULL, "/nonexistent/ten-vad.onnx",
                            WHISPR_SAMPLE_RATE) == NULL);
    CHECK(whispr_vad_create(NULL, "/nonexistent/ten_vad.onnx",
                            WHISPR_SAMPLE_RATE) == NULL);
    /* 大小写不敏感 + 深路径的 basename 判定 */
    CHECK(whispr_vad_create(NULL, "/nonexistent/a/b/TEN_VAD.ONNX",
                            WHISPR_SAMPLE_RATE) == NULL);
    /* 对照：silero 家族同样按路径失败返回 NULL */
    CHECK(whispr_vad_create(NULL, "/nonexistent/silero_vad.onnx",
                            WHISPR_SAMPLE_RATE) == NULL);
    CHECK(whispr_vad_create(NULL, "", WHISPR_SAMPLE_RATE) == NULL);
    CHECK(whispr_vad_create(NULL, NULL, WHISPR_SAMPLE_RATE) == NULL);
}

/*
 * [5b] TEN-VAD 实机行为（模型存在时）：
 *   1) 2 s 全零静音按 320 样点喂入：detected() 全程 false，队列始终为空；
 *   2) 5 s 真实语音按 320 样点（20 ms，非 256 的整数倍）喂入：至少一帧
 *      detected == true（动态窗口 256 切片真正生效）；
 *   3) drain / clear / destroy 全链路零泄漏（队列排空、front 返回 NULL）；
 *   4) 对照：Silero（512 窗口）仍可正常创建（零破坏）。
 */
static void test_ten_vad_real_model(void)
{
    printf(" [5b] TEN-VAD：2 s 静音不误报 / 真实语音 320 样点块能检出\n");

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "ten-vad.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("      skip: 没有 TEN-VAD 模型（bash scripts/fetch-models.sh --ten-vad）\n");
        return;
    }

    enum { CHUNK = 320 };          /* 20 ms，与实时采集块长一致 */

    /* ---- 1) 2 s 全零静音：不得误报 ---- */
    whispr_vad_t *v = whispr_vad_create(NULL, model, WHISPR_SAMPLE_RATE);
    CHECK(v != NULL);
    if (v == NULL) {
        return;
    }

    float zero[CHUNK];
    memset(zero, 0, sizeof(zero));
    int neg_hits = 0;
    bool accept_ok = true;
    for (size_t done = 0; done < (size_t)2 * WHISPR_SAMPLE_RATE; done += CHUNK) {
        if (whispr_vad_accept(v, zero, CHUNK) != WHISPR_OK) {
            accept_ok = false;
        }
        if (whispr_vad_detected(v)) {
            neg_hits++;
        }
        whispr_vad_drain(v);       /* 队列随时排空，避免长静音涨内存 */
    }
    printf("      静音：%d/%d 帧判为语音（要求 0）\n", neg_hits,
           (int)((size_t)2 * WHISPR_SAMPLE_RATE / CHUNK));
    CHECK(accept_ok);
    CHECK_EQ_INT(neg_hits, 0);
    CHECK(!whispr_vad_detected(v));
    CHECK(!whispr_vad_has_segment(v));

    /* ---- 2) 5 s 真实语音（缺失时退回合成语音） ---- */
    size_t  pcm_n = 0;
    float  *pcm   = NULL;
    bool    real  = false;
    {
        char wav[WHISPR_PATH_MAX];
        if (whispr_expand_path("~/.whispr/audio/20261215_102114.wav", wav,
                               sizeof(wav)) == WHISPR_OK
            && access(wav, R_OK) == 0) {
            pcm = v5_decode_wav_slice(wav, 0.0, 5.0, &pcm_n);
            real = (pcm != NULL);
        }
        if (pcm == NULL) {
            pcm_n = (size_t)5 * WHISPR_SAMPLE_RATE;
            pcm = (float *)malloc(pcm_n * sizeof(float));
            if (pcm != NULL) {
                fill_noisy_speech(pcm, pcm_n, 0.30, 0.005, 0);
            }
        }
    }
    CHECK(pcm != NULL);
    if (pcm != NULL) {
        int    pos_hits = 0;
        int    blocks   = 0;
        size_t done     = 0;
        while (done < pcm_n) {
            size_t m = pcm_n - done < CHUNK ? pcm_n - done : CHUNK;
            if (whispr_vad_accept(v, pcm + done, m) != WHISPR_OK) {
                accept_ok = false;
            }
            if (whispr_vad_detected(v)) {
                pos_hits++;
            }
            blocks++;
            done += m;
        }
        printf("      语音（%s）：%d/%d 帧判为语音\n",
               real ? "真实录音" : "合成语音", pos_hits, blocks);
        CHECK(accept_ok);
        CHECK(pos_hits > 0);          /* 256 窗口切片 + TEN-VAD 真的在工作 */

        /* ---- 3) 零泄漏：drain 清空队列，front 不再给出段 ---- */
        whispr_vad_drain(v);
        size_t seg_n = 0;
        int64_t seg_start = 0;
        CHECK(whispr_vad_front(v, &seg_n, &seg_start) == NULL);
        CHECK(!whispr_vad_has_segment(v));
        CHECK_EQ_INT(seg_n, 0);

        whispr_vad_clear(v);
        CHECK(!whispr_vad_has_segment(v));
        CHECK(whispr_vad_front(v, NULL, NULL) == NULL);
        /* clear 之后再喂 0.5 s 静音：队列不会冒出残留段（零泄漏） */
        for (int i = 0; i < 25; i++) {
            CHECK_EQ_INT(whispr_vad_accept(v, zero, CHUNK), WHISPR_OK);
        }
        whispr_vad_drain(v);
        CHECK(!whispr_vad_has_segment(v));

        free(pcm);
    }

    whispr_vad_destroy(v);

    /* ---- 4) 对照：Silero（512 窗口）仍可创建，零破坏 ---- */
    char silero[WHISPR_PATH_MAX];
    resolve_model(silero, sizeof(silero), "silero_vad.onnx");
    if (silero[0] != '\0' && access(silero, R_OK) == 0) {
        whispr_vad_t *sv = whispr_vad_create(NULL, silero, WHISPR_SAMPLE_RATE);
        CHECK(sv != NULL);
        if (sv != NULL) {
            /* 全零静音不该被 Silero 判为语音（512 窗口路径照常工作） */
            for (int i = 0; i < 25; i++) {
                CHECK_EQ_INT(whispr_vad_accept(sv, zero, CHUNK), WHISPR_OK);
            }
            CHECK(!whispr_vad_detected(sv));
            whispr_vad_drain(sv);
            whispr_vad_destroy(sv);
        }
    }
}

/* ---- --stdio 子进程辅助：找同目录的 whisper-core ---- */
static bool v5_sibling_binary(const char *name, char *out, size_t cap)
{
    char self[4096];
    uint32_t size = (uint32_t)sizeof(self);
    if (_NSGetExecutablePath(self, &size) != 0) {
        return false;
    }
    char *slash = strrchr(self, '/');
    if (slash == NULL) {
        return false;
    }
    *slash = '\0';
    int n = snprintf(out, cap, "%s/%s", self, name);
    return n > 0 && (size_t)n < cap && access(out, X_OK) == 0;
}

/* 从 pipe 读一行（带超时）；返回是否读到 */
static bool v5_read_line(int fd, char *line, size_t cap, double timeout_sec)
{
    size_t len = 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + timeout_sec;

    while (1) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double t = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        if (t >= deadline) {
            return false;
        }
        struct pollfd pfd;
        pfd.fd     = fd;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, 50) <= 0) {
            continue;
        }
        char ch;
        if (read(fd, &ch, 1) <= 0) {
            return false;
        }
        if (ch == '\n') {
            line[len] = '\0';
            return true;
        }
        if (len + 1 < cap) {
            line[len++] = ch;
        }
    }
}

/*
 * [5c] `whisper-core --stdio` 的 hello 必须带只读诊断字段
 * "ten_vad_ready": true（模型刚拉取到 ~/.whispr/models/ten-vad.onnx）。
 */
static void test_ten_vad_hello_field(void)
{
    printf(" [5c] --stdio hello：ten_vad_ready=true\n");

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "ten-vad.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("      skip: 没有 TEN-VAD 模型（bash scripts/fetch-models.sh --ten-vad）\n");
        return;
    }

    char binary[WHISPR_PATH_MAX];
    if (!v5_sibling_binary("whisper-core", binary, sizeof(binary))) {
        printf("      skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        return;
    }

    int in_pipe[2]  = { -1, -1 };
    int out_pipe[2] = { -1, -1 };

    const int rc_in = pipe(in_pipe);
    CHECK_EQ_INT(rc_in, 0);
    if (rc_in != 0) {
        return;                     /* fd 未初始化：绝不继续 */
    }
    const int rc_out = pipe(out_pipe);
    CHECK_EQ_INT(rc_out, 0);
    if (rc_out != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return;
    }

    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0) {
        /* fork 失败：关掉已开的 4 个 fd 后直接返回，
         * 绝不在 pid == -1 时去 kill(-1, ...) */
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execl(binary, "whisper-core", "--stdio", (char *)NULL);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    static char line[65536];
    const char *hello = "{\"cmd\":\"hello\",\"proto\":1}\n";
    CHECK_EQ_INT(write(in_pipe[1], hello, strlen(hello)), (ssize_t)strlen(hello));

    bool got_hello = false;
    for (int i = 0; i < 20 && !got_hello; i++) {
        if (!v5_read_line(out_pipe[0], line, sizeof(line), 20.0)) {
            break;
        }
        if (strstr(line, "\"hello\"") != NULL) {
            got_hello = true;
        }
    }
    CHECK(got_hello);
    if (got_hello) {
        yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
        CHECK(doc != NULL);
        if (doc != NULL) {
            const yyjson_val *root = yyjson_doc_get_root(doc);
            const yyjson_val *flag = yyjson_obj_get(root, "ten_vad_ready");
            CHECK(yyjson_is_bool(flag));
            CHECK(yyjson_is_bool(flag) && yyjson_get_bool(flag));
            /* 既有字段不得被影响 */
            CHECK_EQ_INT(yyjson_get_int(yyjson_obj_get(root, "proto")),
                         WHISPR_PROTO_VERSION);
            CHECK(yyjson_is_str(yyjson_obj_get(root, "version")));
            CHECK(yyjson_is_bool(yyjson_obj_get(root, "diarizer")));
            yyjson_doc_free(doc);
        }
    }

    /* 到这里 pid > 0（fork 失败已在上面提前 return）：才允许 kill/waitpid */
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        /* EINTR 安全：被信号打断就重试，否则退出 */
    }
    close(in_pipe[1]);
    close(out_pipe[0]);
}

/* ================== 6. V5-3a 第 5 引擎 Qwen3-ASR-0.6B-INT8 ================== */

/*
 * [6a] 工厂契约与缺失模型目录：
 *   whispr_asr_engine_create(WHISPR_ENGINE_QWEN3) 非 NULL；
 *   name == "qwen3"、sliding_window == false、word_timestamps == false；
 *   模型目录不存在时 init() 返回 WHISPR_ERR_MODEL_LOAD（不崩溃、可重试、
 *   destroy 零泄漏）。
 */
static void test_qwen3_engine_factory_and_missing_model(void)
{
    printf(" [6a] Qwen3 引擎：工厂契约 + 缺失模型目录 init 返回 MODEL_LOAD\n");

    /* 显式目录不能存在：绝不让环境变量把测试变成“真的能加载” */
    unsetenv("WHISPR_QWEN3_DIR");
    CHECK(!whispr_engine_qwen3_available("/nonexistent/v5-3a-models"));

    whispr_asr_engine_t *engine = whispr_asr_engine_create(WHISPR_ENGINE_QWEN3);
    CHECK(engine != NULL);
    if (engine == NULL) {
        return;
    }
    CHECK(engine->name != NULL && strcmp(engine->name, "qwen3") == 0);
    CHECK(engine->sliding_window == false);
    CHECK(engine->word_timestamps == false);
    CHECK(engine->init != NULL);
    CHECK(engine->transcribe != NULL);
    CHECK(engine->configure != NULL);
    CHECK(engine->free_result != NULL);
    CHECK(engine->destroy != NULL);

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.models_dir, sizeof(cfg.models_dir),
             "%s", "/nonexistent/v5-3a-models");
    /* 热词里的换行 / 中文逗号也不该让缺失模型的 init 出岔子 */
    snprintf(cfg.hotwords_text, sizeof(cfg.hotwords_text),
             "HTML5\xEF\xBC\x8C" "CSS\xE3\x80\x81" "Claude");

    CHECK_EQ_INT(engine->init(engine, &cfg), WHISPR_ERR_MODEL_LOAD);
    /* 失败不污染状态：再试一次仍然只是 MODEL_LOAD */
    CHECK_EQ_INT(engine->init(engine, &cfg), WHISPR_ERR_MODEL_LOAD);

    /* 未初始化时 transcribe 必须拒绝（不能空指针喂 sherpa） */
    whispr_asr_result_t res;
    float pcm[160];
    memset(pcm, 0, sizeof(pcm));
    CHECK_EQ_INT(engine->transcribe(engine, pcm, 160, WHISPR_SAMPLE_RATE, &res),
                 WHISPR_ERR_ENGINE);
    CHECK(res.text == NULL);

    whispr_asr_engine_destroy(&engine);
    CHECK(engine == NULL);
}

/* [6b] 热词归一化 / 去重 / 256 字节 UTF-8 安全截断 */
static void test_qwen3_hotwords_normalization(void)
{
    printf(" [6b] Qwen3 热词归一化：中英分隔符统一 + 去重 + UTF-8 安全截断\n");

    char out[1024];
    size_t n;

    /* 顿号 / 中文逗号 / 换行 -> ASCII 逗号 */
    n = whispr_qwen3_format_hotwords("HTML5\xE3\x80\x81" "CSS\xEF\xBC\x8C" "Claude\nnpm",
                                     out, sizeof(out));
    CHECK(strcmp(out, "HTML5,CSS,Claude,npm") == 0);
    CHECK_EQ_INT(n, strlen(out));

    /* 首尾空白被去掉，词条内部空格保留，大小写不同的词条不合并 */
    n = whispr_qwen3_format_hotwords("  GPT  \xEF\xBC\x8C Claude Code \r\n\r\nCLAUDE",
                                     out, sizeof(out));
    CHECK(strcmp(out, "GPT,Claude Code,CLAUDE") == 0);
    CHECK_EQ_INT(n, strlen(out));

    /* 完全重复的词条只保留一个 */
    n = whispr_qwen3_format_hotwords("CSS,CSS,CSS\xE3\x80\x81" "CSS", out, sizeof(out));
    CHECK(strcmp(out, "CSS") == 0);
    CHECK_EQ_INT(n, 3);

    /* 空输入 / 只有分隔符 / NULL：空串且 0 字节 */
    n = whispr_qwen3_format_hotwords(NULL, out, sizeof(out));
    CHECK_EQ_INT(n, 0);
    CHECK(out[0] == '\0');
    n = whispr_qwen3_format_hotwords("\xEF\xBC\x8C\xE3\x80\x81\n\r", out, sizeof(out));
    CHECK_EQ_INT(n, 0);
    CHECK(out[0] == '\0');

    /* 超长多词条中文词表：必须 <= 256 字节、ASCII 逗号分隔、UTF-8 完整 */
    char big[4096];
    size_t bo = 0;
    for (int i = 0; i < 60 && bo + 48 < sizeof(big); i++) {
        int wrote = snprintf(big + bo, sizeof(big) - bo, "%s\xE4\xB8\xAD\xE6\x96\x87\xE7\x83\xAD\xE8\xAF\x8D\xE6\xB5\x8B\xE8\xAF\x95%d",
                             i == 0 ? "" : "\xE3\x80\x81", i);
        if (wrote <= 0) {
            break;
        }
        bo += (size_t)wrote;
    }
    n = whispr_qwen3_format_hotwords(big, out, sizeof(out));
    printf("      60 个中文词条 -> %zu 字节（上限 %d）\n", n,
           WHISPR_QWEN3_HOTWORDS_MAX);
    CHECK(n > 0);
    CHECK(n <= (size_t)WHISPR_QWEN3_HOTWORDS_MAX);
    CHECK_EQ_INT(n, strlen(out));
    CHECK(v5_utf8_complete(out, n));
    /* 截断落在词条边界：最后一个词条完整（以数字结尾） */
    CHECK(n > 0 && out[n - 1] >= '0' && out[n - 1] <= '9');

    /* 单个超长词条（一个词 > 256 字节）：在 UTF-8 字符边界截断，
     * 绝不能留半个汉字 */
    char huge[1024];
    size_t ho = 0;
    for (int i = 0; i < 100 && ho + 6 < sizeof(huge); i++) {
        memcpy(huge + ho, "\xE4\xB8\xAD\xE6\x96\x87", 6); /* 中文 */
        ho += 6;
    }
    huge[ho] = '\0';
    n = whispr_qwen3_format_hotwords(huge, out, sizeof(out));
    CHECK(n > 0);
    CHECK(n <= (size_t)WHISPR_QWEN3_HOTWORDS_MAX);
    CHECK_EQ_INT(n % 3, 0);            /* 3 字节/汉字，绝不切半个 */
    CHECK(v5_utf8_complete(out, n));

    /* 调用方给的缓冲小于上限时同样安全 */
    n = whispr_qwen3_format_hotwords("HTML5,CSS,Claude", out, 8);
    CHECK(n <= 7);
    CHECK_EQ_INT(n, strlen(out));
    CHECK(v5_utf8_complete(out, n));
    n = whispr_qwen3_format_hotwords("HTML5", out, 0);
    CHECK_EQ_INT(n, 0);
}

/* [6b-2] 热词输入含残缺 / 非法 UTF-8 时：输出必须 100% 是合法完整 UTF-8 */
static void test_qwen3_hotwords_utf8_hardening(void)
{
    printf(" [6b-2] Qwen3 热词非法 UTF-8：残缺尾字节 / 非法续字节一律安全丢弃\n");

    char out[2048];
    size_t n;

    /* 末尾孤立的多字节首字节（0xE4 = 3 字节序列首字节，缺 2 个续字节） */
    n = whispr_qwen3_format_hotwords("Claude,\xE4", out, sizeof(out));
    CHECK(strcmp(out, "Claude") == 0);
    CHECK_EQ_INT(n, strlen(out));
    CHECK(v5_utf8_complete(out, n));

    n = whispr_qwen3_format_hotwords("\xE4", out, sizeof(out));
    CHECK_EQ_INT(n, 0);
    CHECK(out[0] == '\0');

    /* 尾部残缺一半的 3 字节序列（0xE4 0xB8 缺最后一字节） */
    n = whispr_qwen3_format_hotwords("CSS,\xE4\xB8", out, sizeof(out));
    CHECK(strcmp(out, "CSS") == 0);
    CHECK(v5_utf8_complete(out, n));

    /* 完整汉字 + 残缺尾字节：保留“中”，丢掉孤立的 0xE6 */
    n = whispr_qwen3_format_hotwords("HTML5,\xE4\xB8\xAD\xE6", out, sizeof(out));
    CHECK(strcmp(out, "HTML5,\xE4\xB8\xAD") == 0);
    CHECK(v5_utf8_complete(out, n));

    /* 非法续字节："中" 后面跟 ASCII X，整条词条丢弃但不影响其它词条 */
    n = whispr_qwen3_format_hotwords("CSS,\xE4\xB8X,GPT", out, sizeof(out));
    CHECK(strcmp(out, "CSS,GPT") == 0);
    CHECK(v5_utf8_complete(out, n));

    /* 形似合法的非法序列：overlong (E0 80 80) / 孤立续字节 (0x80) /
     * 超范围 (F5 80 80 80) 全部不得进入输出 */
    n = whispr_qwen3_format_hotwords("A,\xE0\x80\x80,B,\x80,C,\xF5\x80\x80\x80,D",
                                     out, sizeof(out));
    CHECK(strcmp(out, "A,B,C,D") == 0);
    CHECK(v5_utf8_complete(out, n));

    /* 1022 个逗号 + 中文字符：分隔符不占输出，结果只有合法汉字 */
    char commas[1200];
    size_t co = 0;
    for (int i = 0; i < 1022; i++) {
        commas[co++] = ',';
    }
    memcpy(commas + co, "\xE4\xB8\xAD", 3);      /* 中 */
    co += 3;
    commas[co] = '\0';
    n = whispr_qwen3_format_hotwords(commas, out, sizeof(out));
    CHECK_EQ_INT(n, 3);
    CHECK(strcmp(out, "\xE4\xB8\xAD") == 0);
    CHECK(v5_utf8_complete(out, n));

    /* 1022 组“逗号 + 中英混合词”：输出仍 <= 256 字节且 100% 合法 UTF-8 */
    char mixed[8192];
    size_t mo = 0;
    for (int i = 0; i < 1022 && mo + 16 < sizeof(mixed); i++) {
        int wrote = snprintf(mixed + mo, sizeof(mixed) - mo, ",A%d\xE4\xB8\xAD", i);
        if (wrote <= 0) {
            break;
        }
        mo += (size_t)wrote;
    }
    n = whispr_qwen3_format_hotwords(mixed, out, sizeof(out));
    CHECK(n > 0);
    CHECK(n <= (size_t)WHISPR_QWEN3_HOTWORDS_MAX);
    CHECK_EQ_INT(n, strlen(out));
    CHECK(v5_utf8_complete(out, n));
}

/* 起 `whisper-core --stdio` 发一条 hello，把首行 hello 写进 line */
static bool v5_stdio_hello_line(char *line, size_t cap)
{
    char binary[WHISPR_PATH_MAX];
    if (!v5_sibling_binary("whisper-core", binary, sizeof(binary))) {
        return false;
    }

    int in_pipe[2]  = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    if (pipe(in_pipe) != 0) {
        return false;
    }
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execl(binary, "whisper-core", "--stdio", (char *)NULL);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    bool got = false;
    const char *hello = "{\"cmd\":\"hello\",\"proto\":1}\n";
    if (write(in_pipe[1], hello, strlen(hello)) == (ssize_t)strlen(hello)) {
        for (int i = 0; i < 20 && !got; i++) {
            if (!v5_read_line(out_pipe[0], line, cap, 20.0)) {
                break;
            }
            if (strstr(line, "\"hello\"") != NULL) {
                got = true;
            }
        }
    }

    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        /* EINTR 安全 */
    }
    close(in_pipe[1]);
    close(out_pipe[0]);
    return got;
}

/* [6c] hello：version == "0.5.0" / engines 含 "qwen3" / "qwen3_ready" 是布尔 */
static void test_qwen3_hello_fields(void)
{
    printf(" [6c] --stdio hello：version=0.5.0 / engines 含 qwen3 / qwen3_ready 布尔\n");

    static char line[65536];
    if (!v5_stdio_hello_line(line, sizeof(line))) {
        printf("      skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        return;
    }

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    CHECK(doc != NULL);
    if (doc == NULL) {
        return;
    }
    const yyjson_val *root = yyjson_doc_get_root(doc);

    const yyjson_val *ver = yyjson_obj_get(root, "version");
    CHECK(yyjson_is_str(ver));
    CHECK(yyjson_is_str(ver) && strcmp(yyjson_get_str(ver), "0.5.0") == 0);
    CHECK(strcmp(WHISPR_VERSION, "0.5.0") == 0);

    const yyjson_val *engines = yyjson_obj_get(root, "engines");
    CHECK(yyjson_is_arr(engines));
    bool has_qwen3 = false;
    if (yyjson_is_arr(engines)) {
        size_t idx = 0, max = 0;
        yyjson_val *v = NULL;
        yyjson_arr_foreach(engines, idx, max, v) {
            if (yyjson_is_str(v) && strcmp(yyjson_get_str(v), "qwen3") == 0) {
                has_qwen3 = true;
            }
        }
    }
    CHECK(has_qwen3);

    const yyjson_val *ready = yyjson_obj_get(root, "qwen3_ready");
    CHECK(yyjson_is_bool(ready));
    if (yyjson_is_bool(ready)) {
        /* 与进程内探测一致（默认模型根目录 ~/.whispr/models） */
        const bool expect = whispr_engine_qwen3_available(NULL);
        printf("      qwen3_ready=%s（本机探测 %s）\n",
               yyjson_get_bool(ready) ? "true" : "false",
               expect ? "true" : "false");
        CHECK_EQ_INT(yyjson_get_bool(ready) ? 1 : 0, expect ? 1 : 0);
    }

    /* 既有字段不得被影响 */
    CHECK_EQ_INT(yyjson_get_int(yyjson_obj_get(root, "proto")),
                 WHISPR_PROTO_VERSION);
    CHECK(yyjson_is_bool(yyjson_obj_get(root, "diarizer")));
    yyjson_doc_free(doc);
}

/* [6d] 真实 Qwen3-ASR 模型（存在时）：加载 + 一次转写；不存在打印 skip */
static void test_qwen3_real_model(void)
{
    printf(" [6d] Qwen3 真实模型：加载 + 一次转写（无模型时 skip）\n");

    char dir[WHISPR_PATH_MAX];
    resolve_model(dir, sizeof(dir), "qwen3-asr-0.6b-int8");
    char marker[WHISPR_PATH_MAX];
    marker[0] = '\0';
    if (dir[0] != '\0') {
        snprintf(marker, sizeof(marker), "%s/conv_frontend.onnx", dir);
    }
    if (marker[0] == '\0' || access(marker, R_OK) != 0) {
        printf("      skip: 没有 Qwen3-ASR 模型（bash scripts/fetch-models.sh --qwen3）\n");
        return;
    }

    /* 引擎自己的目录发现（WHISPR_QWEN3_DIR -> <models_dir>/qwen3-asr-0.6b-int8/）。
     * cfg.models_dir 必须与 resolve_model() 使用**同一个展开后的模型根目录**：
     * 遵循 WHISPR_MODELS_DIR（隔离 / CI 目录），否则引擎会去 ~/.whispr/models
     * 找模型，在隔离环境下误判不可用。 */
    unsetenv("WHISPR_QWEN3_DIR");
    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    {
        const char *env_models = getenv("WHISPR_MODELS_DIR");
        const char *root_src = (env_models != NULL && env_models[0] != '\0')
                                   ? env_models
                                   : WHISPR_DEFAULT_MODELS_DIR;
        char root[WHISPR_PATH_MAX];
        root[0] = '\0';
        CHECK_EQ_INT(whispr_expand_path(root_src, root, sizeof(root)), WHISPR_OK);
        if (root[0] == '\0') {
            return;             /* 家目录不可用：当作无模型处理 */
        }
        snprintf(cfg.models_dir, sizeof(cfg.models_dir), "%s", root);
        printf("      模型根目录：%s\n", cfg.models_dir);
    }
    CHECK(whispr_engine_qwen3_available(cfg.models_dir));

    whispr_asr_engine_t *engine = whispr_asr_engine_create(WHISPR_ENGINE_QWEN3);
    CHECK(engine != NULL);
    if (engine == NULL) {
        return;
    }
    /* 热词：中文顿号 + 换行混排，init 内部归一化为 ASCII 逗号词表 */
    snprintf(cfg.hotwords_text, sizeof(cfg.hotwords_text),
             "HTML5\xE3\x80\x81" "CSS\xEF\xBC\x8C" "Claude\nnpm");
    const whispr_error_t rc_init = engine->init(engine, &cfg);
    CHECK_EQ_INT(rc_init, WHISPR_OK);
    if (rc_init != WHISPR_OK) {
        whispr_asr_engine_destroy(&engine);
        return;
    }

    whispr_asr_result_t res;

    /* 空音频 = 空结果（WHISPR_OK + text == NULL），不是错误 */
    CHECK_EQ_INT(engine->transcribe(engine, NULL, 0, WHISPR_SAMPLE_RATE, &res),
                 WHISPR_OK);
    CHECK(res.text == NULL);

    /* 采样率必须是 16 kHz（conv_frontend 只吃这一档） */
    float tiny[160];
    memset(tiny, 0, sizeof(tiny));
    CHECK_EQ_INT(engine->transcribe(engine, tiny, 160, 8000, &res),
                 WHISPR_ERR_INVALID_ARG);
    CHECK(res.text == NULL);

    /* 3 s 合成语音：能跑通一次真实的 encoder+decoder 解码 */
    const size_t n = (size_t)3 * WHISPR_SAMPLE_RATE;
    float *pcm = (float *)malloc(n * sizeof(float));
    CHECK(pcm != NULL);
    if (pcm != NULL) {
        fill_noisy_speech(pcm, n, 0.25, 0.002, 0);
        const whispr_error_t rc =
            engine->transcribe(engine, pcm, n, WHISPR_SAMPLE_RATE, &res);
        printf("      转写 rc=%d len=%zu text=%s\n", (int)rc, res.len,
               res.text != NULL ? res.text : "(empty)");
        CHECK_EQ_INT(rc, WHISPR_OK);
        CHECK(res.ok == true);
        CHECK(res.len == (res.text != NULL ? strlen(res.text) : 0));
        engine->free_result(engine, &res);
        CHECK(res.text == NULL && res.len == 0);
        /* 再来一次：证明 stream / result 成对释放、无状态残留 */
        CHECK_EQ_INT(engine->transcribe(engine, pcm, n, WHISPR_SAMPLE_RATE, &res),
                     WHISPR_OK);
        engine->free_result(engine, &res);
        free(pcm);
    }

    engine->destroy(engine);
}

/* ============ 7. V5-3b：Apple 热词 / Whisper 滚动上文 / active_call_audio ============ */

/*
 * core/src/engine_whisper.cpp 导出的两枚纯 C 探针（见该文件“测试辅助”小节）：
 *   - whispr_whisper_utf8_tail：末尾 <= max_bytes 字节的 UTF-8 安全后缀；
 *   - whispr_whisper_prev_tail_len：当前滚动上文字节数（断言 configure 清空）。
 * 没有 whisper.cpp 的构建里这两个符号不存在，调用点全部包在
 * WHISPR_HAS_WHISPER_CPP 里。
 */
extern size_t whispr_whisper_utf8_tail(const char *text, char *out,
                                       size_t cap, size_t max_bytes);
/* 显式长度形态：非 NUL 结尾切片 / 内嵌 NUL 拒绝（R3 契约） */
extern size_t whispr_whisper_utf8_tail_n(const char *text, size_t in_len,
                                         char *out, size_t cap,
                                         size_t max_bytes);
extern size_t whispr_whisper_prev_tail_len(const whispr_asr_engine_t *engine);

/*
 * 在 dir 里挑出**真正的** whisper 模型文件（R3 修复）：
 *   * 文件名必须以 "ggml-" 开头、且**精确**以 ".bin" 结尾 —— 绝不用 strstr，
 *     否则 `ggml-base.bin.part`（下载残留）/ `ggml-tiny.bin.crdownload`
 *     会被误选成模型文件；
 *   * 必须是 stat 成功且 S_ISREG 的**常规文件**（排除同名目录 / 设备文件）；
 *   * 必须 access(R_OK) 可读；
 *   * 多条候选按文件名字典序取第一个（确定性，不随 readdir 顺序抖动）。
 * 找到返回 true 并把完整路径写入 out（恒 NUL 结尾）；否则 out 为空串。
 */
static bool v5_find_whisper_model(const char *dir, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (dir == NULL || dir[0] == '\0') {
        return false;
    }
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }
    char best[WHISPR_PATH_MAX];
    best[0] = '\0';
    struct dirent *ent = NULL;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        const size_t nl = strlen(name);
        if (strncmp(name, "ggml-", 5) != 0 || nl <= 5 + 4) {
            continue;
        }
        if (strcmp(name + nl - 4, ".bin") != 0) {
            continue;               /* 精确后缀：.bin.part 一律不认 */
        }
        char full[WHISPR_PATH_MAX];
        const int w = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (w <= 0 || (size_t)w >= sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;               /* 只认常规文件 */
        }
        if (access(full, R_OK) != 0) {
            continue;               /* 必须可读 */
        }
        if (best[0] == '\0'
            || strcmp(name, strrchr(best, '/') + 1) < 0) {
            snprintf(best, sizeof(best), "%s", full);
        }
    }
    closedir(d);
    if (best[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s", best);
    return true;
}

/* 用系统 `say` 合成一小段中文语音（或 WHISPR_TEST_APPLE_WAV 指定的现成 WAV） */
static bool v5_synth_speech_wav(char *path, size_t cap)
{
    const char *env = getenv("WHISPR_TEST_APPLE_WAV");
    if (env != NULL && env[0] != '\0') {
        snprintf(path, cap, "%s", env);
        return access(path, R_OK) == 0;
    }
    const char *tmpdir = getenv("TMPDIR");
    snprintf(path, cap, "%s/whispr_v53b_tts_%d.wav",
             tmpdir != NULL && tmpdir[0] != '\0' ? tmpdir : "/tmp", (int)getpid());
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "say -o \"%s\" --data-format=LEF32@16000 "
             "\"今天下午我们讨论一下下个季度的营销计划，请大家准时参加\" >/dev/null 2>&1",
             path);
    if (system(cmd) != 0) {
        return false;
    }
    return access(path, R_OK) == 0;
}

/*
 * [7a] Apple AnalysisContext 热词桥接：
 *   - whispr_apple_set_hotwords(NULL, ...) == WHISPR_APPLE_ERR_ARG（不崩、不写野指针）；
 *   - 本机 Apple 可用时：建句柄 + 中英混排热词返回 OK + 中文逗号/顿号/换行
 *     归一化同样 OK + 空串 / NULL 清空返回 OK；
 *   - 一次真实短音频转写走完 `.lingering` + AnalysisContext 路径：rc == OK、
 *     文本非空、句柄销毁零泄漏（ASan 构建下同时验证）。
 */
static void test_apple_hotwords_bridge(void)
{
    printf(" [7a] Apple 热词桥接：NULL 防御 + 设置/清空 + AnalysisContext 真转写\n");

    char err[WHISPR_ERRMSG_MAX];
    err[0] = '\0';
    /* 空句柄一律 ERR_ARG（stub 与 Swift 实现同语义），缓冲区可以为 NULL */
    CHECK_EQ_INT(whispr_apple_set_hotwords(NULL, "HTML5,Claude", err, sizeof(err)),
                 WHISPR_APPLE_ERR_ARG);
    CHECK_EQ_INT(whispr_apple_set_hotwords(NULL, NULL, NULL, 0),
                 WHISPR_APPLE_ERR_ARG);

    if (whispr_apple_is_available() != 1) {
        printf("      skip: 本机/本构建没有 Apple SpeechAnalyzer\n");
        return;
    }

    err[0] = '\0';
    void *handle = whispr_apple_create("zh", err, sizeof(err));
    if (handle == NULL) {
        printf("      skip: 句柄创建失败（%s）\n", err[0] != '\0' ? err : "未知原因");
        return;
    }

    /* 中英混排热词：ASCII 逗号 */
    CHECK_EQ_INT(whispr_apple_set_hotwords(handle, "HTML5,Claude,Fastmail,\xE8\x80\x81\xE5\xA4\xA7",
                                          err, sizeof(err)),
                 WHISPR_APPLE_OK);
    /* 中文逗号 / 顿号 / 换行 + 重复词条：必须吃得下（去重后仍 OK） */
    CHECK_EQ_INT(whispr_apple_set_hotwords(handle,
                                          "HTML5\xEF\xBC\x8C" "Claude\xE3\x80\x81"
                                          "Fastmail\n\xE8\x80\x81\xE5\xA4\xA7,HTML5",
                                          err, sizeof(err)),
                 WHISPR_APPLE_OK);
    /* 空串 / NULL = 清空，**不是**错误 */
    CHECK_EQ_INT(whispr_apple_set_hotwords(handle, "", err, sizeof(err)),
                 WHISPR_APPLE_OK);
    CHECK_EQ_INT(whispr_apple_set_hotwords(handle, NULL, err, sizeof(err)),
                 WHISPR_APPLE_OK);
    /* 再设回非空：让下面的真实转写真的走 AnalysisContext 分支 */
    CHECK_EQ_INT(whispr_apple_set_hotwords(handle, "HTML5,Claude,Fastmail,\xE8\x80\x81\xE5\xA4\xA7",
                                          err, sizeof(err)),
                 WHISPR_APPLE_OK);

    if (whispr_apple_locale_ready(handle) != 1) {
        printf("      skip: 语种 zh 的系统离线模型未安装\n");
        whispr_apple_destroy(handle);
        return;
    }

    char wav[WHISPR_PATH_MAX];
    size_t frames = 0;
    float *speech = NULL;
    wav[0] = '\0';
    if (v5_synth_speech_wav(wav, sizeof(wav))) {
        speech = v5_decode_wav_slice(wav, 0.0, 6.0, &frames);
    }
    if (speech == NULL || frames == 0) {
        printf("      skip: 无法合成/读取测试语音（`say` 不可用？）\n");
        free(speech);
        whispr_apple_destroy(handle);
        return;
    }

    char text[WHISPR_ASR_TEXT_MAX];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int32_t rc = whispr_apple_transcribe(handle, speech, frames, WHISPR_SAMPLE_RATE,
                                         text, sizeof(text), err, sizeof(err));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0
                      + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("      热词 + .lingering 转写: rc=%d %.2fs 音频 -> %zu 字节 (%.0f ms) \"%s\"\n",
           (int)rc, (double)frames / (double)WHISPR_SAMPLE_RATE,
           rc == WHISPR_APPLE_OK ? strlen(text) : (size_t)0, ms,
           rc == WHISPR_APPLE_OK ? text : err);
    CHECK_EQ_INT(rc, WHISPR_APPLE_OK);
    CHECK(rc != WHISPR_APPLE_OK || strlen(text) > 0);
    CHECK(v5_utf8_complete(text, strlen(text)));
    /* 再来一次：句柄内 hotwords / analyzer 复用不串台、也不泄漏 */
    CHECK_EQ_INT(whispr_apple_transcribe(handle, speech, frames, WHISPR_SAMPLE_RATE,
                                         text, sizeof(text), err, sizeof(err)),
                 WHISPR_APPLE_OK);

    whispr_apple_destroy(handle);
    free(speech);
    if (wav[0] != '\0' && getenv("WHISPR_TEST_APPLE_WAV") == NULL) {
        (void)unlink(wav);
    }
}

/*
 * [7b] Whisper 滚动上文：
 *   - whispr_whisper_utf8_tail 的 UTF-8 边界契约（ASCII / 3 字节汉字 /
 *     4 字节 emoji / cap 比 max_bytes 小 / 空输入 / NULL）；
 *   - whisper_configure() 必须把 prev_tail 清零（会话切语种/换热词不串台）；
 *   - 本机有 whisper 模型时：连续两段真实音频不崩溃，第一段后 prev_tail > 0、
 *     configure 后归零（无模型时只验收上面的纯逻辑）。
 */
static void test_whisper_rolling_prompt(void)
{
    printf(" [7b] Whisper 滚动上文：UTF-8 安全尾部 + configure 清空 prev_tail\n");

#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
    char out[256];

    /* (1) 纯 ASCII：简单尾部切片 */
    CHECK_EQ_INT(whispr_whisper_utf8_tail("abcdefghij", out, sizeof(out), 4), 4);
    CHECK(strcmp(out, "ghij") == 0);

    /* (2) 3 字节汉字：“中文” x 100 = 600 字节。120 / 117 字节预算都必须
     *     落在码点起始字节上（绝不以 10xxxxxx 续字节开头）。 */
    char zh[1024];
    size_t zo = 0;
    for (int i = 0; i < 100 && zo + 6 < sizeof(zh); i++) {
        memcpy(zh + zo, "\xE4\xB8\xAD\xE6\x96\x87", 6);   /* 中文 */
        zo += 6;
    }
    zh[zo] = '\0';

    size_t n = whispr_whisper_utf8_tail(zh, out, sizeof(out), 120);
    CHECK_EQ_INT(n, 120);
    CHECK(v5_utf8_complete(out, n));
    CHECK(((unsigned char)out[0] & 0xC0) != 0x80);
    CHECK(strcmp(zh + zo - n, out) == 0);        /* 确实是原文的后缀 */

    n = whispr_whisper_utf8_tail(zh, out, sizeof(out), 118);
    CHECK_EQ_INT(n, 117);                        /* 退到 39 个汉字 */
    CHECK_EQ_INT(n % 3, 0);
    CHECK(v5_utf8_complete(out, n));

    /* (3) 4 字节 emoji：121 字节预算 -> 只能退到 120（30 个 emoji） */
    char emo[1024];
    size_t eo = 0;
    for (int i = 0; i < 60 && eo + 4 < sizeof(emo); i++) {
        memcpy(emo + eo, "\xF0\x9F\x98\x80", 4);          /* 😀 */
        eo += 4;
    }
    emo[eo] = '\0';

    n = whispr_whisper_utf8_tail(emo, out, sizeof(out), 121);
    CHECK_EQ_INT(n, 120);
    CHECK_EQ_INT(n % 4, 0);
    CHECK(((unsigned char)out[0] & 0xC0) != 0x80);
    CHECK(v5_utf8_complete(out, n));

    /* (4) cap 比 max_bytes 小：绝不越界写，仍对齐码点 */
    n = whispr_whisper_utf8_tail(zh, out, 10, 120);
    CHECK(n <= 9);
    CHECK_EQ_INT(n % 3, 0);
    CHECK(v5_utf8_complete(out, n));

    /* (5) 短文本 / 空串 / NULL / 预算为 0 / cap 为 0：全部安全返回 0 或全长 */
    CHECK_EQ_INT(whispr_whisper_utf8_tail("ab", out, sizeof(out), 120), 2);
    CHECK(strcmp(out, "ab") == 0);
    CHECK_EQ_INT(whispr_whisper_utf8_tail("", out, sizeof(out), 120), 0);
    CHECK(out[0] == '\0');
    CHECK_EQ_INT(whispr_whisper_utf8_tail(NULL, out, sizeof(out), 120), 0);
    CHECK_EQ_INT(whispr_whisper_utf8_tail("abc", out, sizeof(out), 0), 0);
    CHECK_EQ_INT(whispr_whisper_utf8_tail("abc", out, 0, 8), 0);
    CHECK_EQ_INT(whispr_whisper_utf8_tail("abc", NULL, 8, 8), 0);

    /* (5b) 输入本身以残缺的多字节序列结尾：宁可丢掉整个尾巴（空串 = 不带
     *      上文），也绝不把半个汉字 / 非法续字节写进 prompt。 */
    CHECK_EQ_INT(whispr_whisper_utf8_tail("ab\xE4\xB8", out, sizeof(out), 120), 0);
    CHECK(out[0] == '\0');
    CHECK_EQ_INT(whispr_whisper_utf8_tail("ab\x80", out, sizeof(out), 120), 0);
    CHECK(out[0] == '\0');
    /* 合法前缀 + 残缺尾部：整段丢弃（保守，绝不返回非法 UTF-8） */
    CHECK_EQ_INT(whispr_whisper_utf8_tail("\xE4\xB8\xAD\xE6", out, sizeof(out), 120), 0);
    CHECK(out[0] == '\0');

    /* (5c) RFC 3629 严格校验：overlong / UTF-16 代理项 / > U+10FFFF 必须拒绝 */
    {
        /* 3 字节 overlong 编码的 U+0000（E0 80 80） */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xE0\x80\x80", out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* 4 字节 overlong 编码的 U+0000（F0 80 80 80） */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xF0\x80\x80\x80", out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* UTF-16 代理项 U+D800（ED A0 80）—— 合法 UTF-8 与非法代理项的分界 */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xED\xA0\x80", out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* U+DFFF（ED BF BF）同样非法 */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xED\xBF\xBF", out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* > U+10FFFF（F4 90 80 80） */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xF4\x90\x80\x80", out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* 边界内的合法对照：U+D7FF（ED 9F BF）/ U+10FFFF（F4 8F BF BF）必须保留 */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xED\x9F\xBF", out, sizeof(out), 120), 3);
        CHECK(strcmp(out, "\xED\x9F\xBF") == 0);
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xF4\x8F\xBF\xBF", out, sizeof(out), 120), 4);
        CHECK(strcmp(out, "\xF4\x8F\xBF\xBF") == 0);
        /* 合法汉字前缀 + 非法 overlong 尾巴：整段丢弃（不放半截进 prompt） */
        CHECK_EQ_INT(whispr_whisper_utf8_tail("\xE4\xB8\xAD\xE0\x80\x80", out,
                                             sizeof(out), 120),
                     0);
        CHECK(out[0] == '\0');
    }

    /* (5d) 显式长度契约（R3）：绝不用 strlen 猜长度，内嵌 NUL 一律拒绝 */
    {
        /* 非 NUL 结尾的精确长度切片：后面全是垃圾字节，只能吃 in_len 个 */
        char raw[16];
        memcpy(raw, "abcdefghij", 10);
        memset(raw + 10, 'Z', sizeof(raw) - 10);   /* 没有 '\0' 终止符 */

        size_t n2 = whispr_whisper_utf8_tail_n(raw, 6, out, sizeof(out), 120);
        CHECK_EQ_INT(n2, 6);
        CHECK(strcmp(out, "abcdef") == 0);
        /* 尾部预算 4 字节 + 精确长度 10：得到 "ghij" */
        n2 = whispr_whisper_utf8_tail_n(raw, 10, out, sizeof(out), 4);
        CHECK_EQ_INT(n2, 4);
        CHECK(strcmp(out, "ghij") == 0);
        /* 3 字节汉字 + 精确长度 6（两个汉字），后面不留 NUL */
        char zh_raw[8];
        memcpy(zh_raw, "\xE4\xB8\xAD\xE6\x96\x87", 6);   /* 中文 */
        memset(zh_raw + 6, 'Q', 2);
        n2 = whispr_whisper_utf8_tail_n(zh_raw, 6, out, sizeof(out), 120);
        CHECK_EQ_INT(n2, 6);
        CHECK(memcmp(out, zh_raw, 6) == 0);
        /* 只给第一个汉字的长度：不能把第二个汉字吃进来 */
        n2 = whispr_whisper_utf8_tail_n(zh_raw, 3, out, sizeof(out), 120);
        CHECK_EQ_INT(n2, 3);
        CHECK(memcmp(out, zh_raw, 3) == 0);

        /* 内嵌 NUL：精确长度里含 '\0' 一律返回 0（存成 C 串会被提前截断） */
        static const char kWithNul[8] = { 'a', 'b', '\0', 'c', 'd', 'e', 'f', '\0' };
        CHECK_EQ_INT(whispr_whisper_utf8_tail_n(kWithNul, 7, out, sizeof(out), 120), 0);
        CHECK(out[0] == '\0');
        /* C 字符串包装只看 strlen，所以这里看到的是 "ab"（合法子串） */
        CHECK_EQ_INT(whispr_whisper_utf8_tail(kWithNul, out, sizeof(out), 120), 2);
        CHECK(strcmp(out, "ab") == 0);

        /* NULL / 0 长度防御 */
        CHECK_EQ_INT(whispr_whisper_utf8_tail_n(NULL, 3, out, sizeof(out), 8), 0);
        CHECK_EQ_INT(whispr_whisper_utf8_tail_n("abc", 0, out, sizeof(out), 8), 0);
    }

    /* (6) 引擎侧：configure() 清空 prev_tail（未初始化也必须是 0，且不崩溃） */
    CHECK_EQ_INT(whispr_whisper_prev_tail_len(NULL), 0);

    whispr_asr_engine_t *engine = whispr_asr_engine_create(WHISPR_ENGINE_WHISPER);
    CHECK(engine != NULL);
    if (engine == NULL) {
        return;
    }
    CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);

    /* V5-3b R1：滚动上文只由 on_final_text 写（transcribe 绝不写） */
    CHECK(engine->on_final_text != NULL);

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    cfg.lang = WHISPR_LANG_ZH;
    snprintf(cfg.hotwords_text, sizeof(cfg.hotwords_text), "HTML5,Claude,Fastmail");
    CHECK_EQ_INT(engine->configure(engine, &cfg), WHISPR_OK);
    CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);

    /* 有效定稿（>= 4 字节）：滚动上文被写入，且是 UTF-8 安全的后缀 */
    if (engine->on_final_text != NULL) {
        /* "这是上一句的定稿" = 8 个汉字 = 24 字节；必须传**精确**字节数，
         * 少传会让 prev_tail 变成半句（R3 review 抓到的错误数值）。 */
        static const char kFinal[] = "\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x8A\xE4\xB8\x80"
                                     "\xE5\x8F\xA5\xE7\x9A\x84\xE5\xAE\x9A\xE7\xA8\xBF";
        CHECK_EQ_INT(sizeof(kFinal) - 1, 24);
        engine->on_final_text(engine, kFinal, sizeof(kFinal) - 1);
        size_t tail = whispr_whisper_prev_tail_len(engine);
        CHECK_EQ_INT(tail, 24);
        CHECK(tail <= 120);
        /* 非 NUL 结尾的精确长度切片：只看前 6 字节（两个汉字），不读越界 */
        char slice[32];
        memcpy(slice, "\xE5\xAE\x9A\xE7\xA8\xBF\xE3\x80\x82XYZ", 13);
        engine->on_final_text(engine, slice, 6);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 6);
        /* 内嵌 NUL 的切片：整条拒绝，prev_tail 被清空而不是塞半句 */
        static const char kNulSlice[8] = { 'a', 'b', '\0', 'c', 'd', 'e', 'f', '\0' };
        engine->on_final_text(engine, kNulSlice, 7);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);
        /* 回到有效定稿，供后面的 1..3 字节 / 清空断言继续用 */
        engine->on_final_text(engine, kFinal, sizeof(kFinal) - 1);
        tail = whispr_whisper_prev_tail_len(engine);
        CHECK_EQ_INT(tail, 24);
        /* 1..3 字节的噪声定稿：不许顶掉已有上文 */
        engine->on_final_text(engine, "\xE5\x97\xAF", 3);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), tail);
        /* 空串 / 0 长度 = 清空（whispr_stream_reset 的约定） */
        engine->on_final_text(engine, "", 0);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);
        engine->on_final_text(engine, NULL, 0);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);
        /* configure（切语种/换热词）同样必须清空 */
        engine->on_final_text(engine, "abcdefghij", 10);
        CHECK(whispr_whisper_prev_tail_len(engine) > 0);
        CHECK_EQ_INT(engine->configure(engine, &cfg), WHISPR_OK);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);
    }

    /* (7) 有本机 whisper 模型时：连续两段真实音频，滚动上文真的被更新/清空。
     *
     * R3：把探测到的 ggml-*.bin **完整路径**写进 cfg.whisper_model_path（而不是
     * 只设 models_dir 让引擎自己去猜），init 用 CHECK_EQ_INT 显式断言成功；
     * 只有"模型文件或测试音频确实不存在"才允许 skip。 */
    char model_file[WHISPR_PATH_MAX];
    char model_dir[WHISPR_PATH_MAX];
    model_file[0] = '\0';
    model_dir[0] = '\0';
    {
        char probe[WHISPR_PATH_MAX];
        resolve_model(probe, sizeof(probe), "whisper/ggml-tiny.bin");
        snprintf(model_dir, sizeof(model_dir), "%s", probe);
        char *slash = strrchr(model_dir, '/');
        if (slash != NULL) {
            *slash = '\0';
        }
        /* 只认「精确 .bin 后缀 + 常规文件 + 可读」的候选（见 v5_find_whisper_model）；
         * 下载残留 ggml-base.bin.part 会被严格跳过。 */
        (void)v5_find_whisper_model(model_dir, model_file, sizeof(model_file));
    }

    if (model_file[0] == '\0') {
        printf("      skip: 没有 whisper 模型（bash scripts/fetch-models.sh --whisper）\n");
        engine->destroy(engine);
        return;
    }

    char wav[WHISPR_PATH_MAX];
    size_t frames = 0;
    float *speech = NULL;
    wav[0] = '\0';
    if (v5_synth_speech_wav(wav, sizeof(wav))) {
        speech = v5_decode_wav_slice(wav, 0.0, 6.0, &frames);
    }
    if (speech == NULL || frames == 0) {
        printf("      skip: 无法合成/读取测试语音（`say` 不可用？）\n");
        free(speech);
        engine->destroy(engine);
        return;
    }

    /* 模型根目录（model_dir 的父目录）+ 完整模型文件路径都给齐 */
    {
        char models_root[WHISPR_PATH_MAX];
        snprintf(models_root, sizeof(models_root), "%s", model_dir);
        char *slash = strrchr(models_root, '/');
        if (slash != NULL && slash != models_root) {
            *slash = '\0';
        }
        snprintf(cfg.models_dir, sizeof(cfg.models_dir), "%s", models_root);
        snprintf(cfg.whisper_model_path, sizeof(cfg.whisper_model_path), "%s",
                 model_file);
        printf("      whisper 模型：%s\n", model_file);
    }

    /* 显式断言：模型与音频都齐备时 init **必须**成功（不允许静默 skip） */
    const whispr_error_t rc_init = engine->init(engine, &cfg);
    CHECK_EQ_INT(rc_init, WHISPR_OK);
    if (rc_init == WHISPR_OK) {
        whispr_asr_result_t res;
        const whispr_error_t rc1 = engine->transcribe(engine, speech, frames,
                                                      WHISPR_SAMPLE_RATE, &res);
        CHECK_EQ_INT(rc1, WHISPR_OK);
        /* R1 核心断言：transcribe() 本身绝不写滚动上文（哪怕是整段定稿） */
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);

        /* 定稿回调才是唯一写入口：模拟 streaming.c 的 FINAL 回调 */
        if (res.len >= 4 && engine->on_final_text != NULL) {
            engine->on_final_text(engine, res.text, res.len);
            const size_t tail = whispr_whisper_prev_tail_len(engine);
            printf("      第 1 段: len=%zu -> on_final_text 后 prev_tail=%zu\n",
                   res.len, tail);
            CHECK(tail > 0);
            CHECK(tail <= 120);
        }
        engine->free_result(engine, &res);

        /* 第二段：带上一段尾巴的 prompt，必须照常跑完（不崩溃/不复读死循环） */
        const whispr_error_t rc2 = engine->transcribe(engine, speech, frames,
                                                      WHISPR_SAMPLE_RATE, &res);
        CHECK_EQ_INT(rc2, WHISPR_OK);
        engine->free_result(engine, &res);

        /* configure（切语种/换热词）必须立刻清空滚动上文 */
        CHECK_EQ_INT(engine->configure(engine, &cfg), WHISPR_OK);
        CHECK_EQ_INT(whispr_whisper_prev_tail_len(engine), 0);
    }
    free(speech);
    if (wav[0] != '\0' && getenv("WHISPR_TEST_APPLE_WAV") == NULL) {
        (void)unlink(wav);
    }
    engine->destroy(engine);
#else
    printf("      skip: 本构建没有 whisper.cpp（WHISPR_HAS_WHISPER_CPP=0）\n");
#endif
}

/*
 * 起一个 `whisper-core --stdio`，先发 hello 再发 list_devices，分别把两条
 * 回复写进 hello_line / devices_line。
 */
static bool v5_stdio_hello_and_devices(char *hello_line, size_t hello_cap,
                                       char *devices_line, size_t devices_cap)
{
    char binary[WHISPR_PATH_MAX];
    if (!v5_sibling_binary("whisper-core", binary, sizeof(binary))) {
        return false;
    }

    int in_pipe[2]  = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    if (pipe(in_pipe) != 0) {
        return false;
    }
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execl(binary, "whisper-core", "--stdio", (char *)NULL);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    bool got_hello = false;
    bool got_devices = false;

    const char *hello = "{\"cmd\":\"hello\",\"proto\":1}\n";
    if (write(in_pipe[1], hello, strlen(hello)) == (ssize_t)strlen(hello)) {
        for (int i = 0; i < 30 && !got_hello; i++) {
            if (!v5_read_line(out_pipe[0], hello_line, hello_cap, 20.0)) {
                break;
            }
            if (strstr(hello_line, "\"hello\"") != NULL) {
                got_hello = true;
            }
        }
    }
    const char *devices = "{\"cmd\":\"list_devices\",\"proto\":1}\n";
    if (got_hello
        && write(in_pipe[1], devices, strlen(devices)) == (ssize_t)strlen(devices)) {
        for (int i = 0; i < 30 && !got_devices; i++) {
            if (!v5_read_line(out_pipe[0], devices_line, devices_cap, 20.0)) {
                break;
            }
            if (strstr(devices_line, "\"devices\"") != NULL) {
                got_devices = true;
            }
        }
    }

    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        /* EINTR 安全 */
    }
    close(in_pipe[1]);
    close(out_pipe[0]);
    return got_hello && got_devices;
}

/*
 * [7c] hello 与 list_devices 都必须带布尔字段 "active_call_audio"，
 *      且既有字段（proto / version / devices 数组）一字不动。
 */
static void test_active_call_audio_field(void)
{
    printf(" [7c] --stdio hello + list_devices：均有布尔 active_call_audio\n");

    static char hello_line[131072];
    static char devices_line[131072];
    hello_line[0] = '\0';
    devices_line[0] = '\0';
    if (!v5_stdio_hello_and_devices(hello_line, sizeof(hello_line),
                                    devices_line, sizeof(devices_line))) {
        printf("      skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        return;
    }

    yyjson_doc *hdoc = yyjson_read(hello_line, strlen(hello_line), 0);
    CHECK(hdoc != NULL);
    if (hdoc != NULL) {
        const yyjson_val *root = yyjson_doc_get_root(hdoc);
        const yyjson_val *flag = yyjson_obj_get(root, "active_call_audio");
        CHECK(yyjson_is_bool(flag));
        if (yyjson_is_bool(flag)) {
            printf("      hello.active_call_audio=%s\n",
                   yyjson_get_bool(flag) ? "true" : "false");
        }
        /* 既有字段零破坏 */
        CHECK_EQ_INT(yyjson_get_int(yyjson_obj_get(root, "proto")),
                     WHISPR_PROTO_VERSION);
        CHECK(yyjson_is_str(yyjson_obj_get(root, "version")));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "diarizer")));
        yyjson_doc_free(hdoc);
    }

    yyjson_doc *ddoc = yyjson_read(devices_line, strlen(devices_line), 0);
    CHECK(ddoc != NULL);
    if (ddoc != NULL) {
        const yyjson_val *root = yyjson_doc_get_root(ddoc);
        const yyjson_val *flag = yyjson_obj_get(root, "active_call_audio");
        CHECK(yyjson_is_bool(flag));
        if (yyjson_is_bool(flag)) {
            printf("      devices.active_call_audio=%s\n",
                   yyjson_get_bool(flag) ? "true" : "false");
        }
        /* 既有字段零破坏：设备数组与发声进程列表照旧 */
        CHECK(yyjson_is_arr(yyjson_obj_get(root, "devices")));
        CHECK(yyjson_is_arr(yyjson_obj_get(root, "audio_processes")));
        yyjson_doc_free(ddoc);
    }
}

/* ---- V5-3b R1 假滑窗（Whisper 型）ASR：可变原文 + on_final_text 计数 ---- */
typedef struct {
    int  calls;
    char text[WHISPR_ASR_TEXT_MAX];       /* 当前阶段每次 transcribe 返回的原文 */
    int      on_final_calls;              /* 有效定稿（非空）回调次数 */
    int      on_final_clear_calls;        /* 空串清空回调次数 */
    char     on_final_text[WHISPR_ASR_TEXT_MAX];
    size_t   on_final_len;
} v5_ft_asr_t;

static whispr_error_t v5_ft_transcribe(whispr_asr_engine_t *self,
                                       const float *samples, size_t n,
                                       int sample_rate, whispr_asr_result_t *out)
{
    (void)samples;
    v5_ft_asr_t *f = (v5_ft_asr_t *)self->impl;
    whispr_asr_result_init(out);
    if (n == 0 || f->text[0] == '\0') {
        return WHISPR_OK;
    }
    f->calls++;
    const size_t len = strlen(f->text);
    out->text = (char *)malloc(len + 1);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, f->text, len + 1);
    out->len          = len;
    out->ok           = true;
    out->seg_start_ms = 0;
    out->seg_end_ms   = (int64_t)((n * 1000ull)
                                  / (uint64_t)(sample_rate > 0 ? sample_rate
                                                               : WHISPR_SAMPLE_RATE));
    return WHISPR_OK;
}

static void v5_ft_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *r)
{
    (void)self;
    if (r == NULL) {
        return;
    }
    free(r->text);
    whispr_asr_result_init(r);
}

static void v5_ft_destroy(whispr_asr_engine_t *self)
{
    free(self->impl);
    free(self);
}

/* 引擎侧的回调实现：非空 = 有效定稿；空/0 长度 = 清空（whispr_stream_reset） */
static void v5_ft_on_final_text(whispr_asr_engine_t *self, const char *text, size_t len)
{
    v5_ft_asr_t *f = (v5_ft_asr_t *)self->impl;
    if (text == NULL || len == 0) {
        f->on_final_clear_calls++;
        f->on_final_text[0] = '\0';
        f->on_final_len     = 0;
        return;
    }
    f->on_final_calls++;
    size_t n = len < sizeof(f->on_final_text) - 1 ? len
                                                  : sizeof(f->on_final_text) - 1;
    memcpy(f->on_final_text, text, n);
    f->on_final_text[n] = '\0';
    f->on_final_len     = n;
}

static whispr_asr_engine_t *v5_ft_create(v5_ft_asr_t **out)
{
    whispr_asr_engine_t *e = (whispr_asr_engine_t *)calloc(1, sizeof(*e));
    v5_ft_asr_t *impl = (v5_ft_asr_t *)calloc(1, sizeof(*impl));
    if (e == NULL || impl == NULL) {
        free(e);
        free(impl);
        return NULL;
    }
    e->name           = "fake-v5-ft";
    e->sliding_window = true;       /* 走 whisper 那条 1.25 s 整窗解码 + LA 路径 */
    e->init           = v5_asr_init;
    e->transcribe     = v5_ft_transcribe;
    e->free_result    = v5_ft_free_result;
    e->destroy        = v5_ft_destroy;
    e->on_final_text  = v5_ft_on_final_text;
    e->impl           = impl;
    if (out != NULL) {
        *out = impl;
    }
    return e;
}

typedef struct {
    int  finals;
    int  partials;
    char final_text[WHISPR_ASR_TEXT_MAX];
} v5_ft_cap_t;

static void v5_ft_capture_cb(void *ctx, const whispr_stream_event_t *ev)
{
    v5_ft_cap_t *c = (v5_ft_cap_t *)ctx;
    if (ev->kind != WHISPR_STREAM_FINAL) {
        c->partials++;
        return;
    }
    c->finals++;
    size_t n = ev->text_len < sizeof(c->final_text) - 1
                   ? ev->text_len : sizeof(c->final_text) - 1;
    memcpy(c->final_text, ev->text, n);
    c->final_text[n] = '\0';
}

/*
 * [7d] on_final_text 门禁（V5-3b R1 的核心不变量）：
 *   a) sensevoice / firered / apple / qwen3 的虚表位默认是 NULL（calloc 零侵入）；
 *   b) 滑窗 partial 解码绝不触发 on_final_text；
 *   c) 被反幻觉过滤掉的 FINAL（"谢谢观看"）也绝不触发，且不产生 FINAL 事件；
 *   d) 真实有效 FINAL 才触发一次，且交给回调的是**去幻觉之后**的文本
 *      （与 FINAL 事件文本逐字节一致，"请不吝点赞" 已被剥掉）；
 *   e) whispr_stream_reset() 传 ("", 0) 清空跨会话滚动上文。
 */
static void test_on_final_text_gating(void)
{
    printf(" [7d] on_final_text 门禁：partial/幻觉 FINAL 不触发，真定稿才写 + reset 清空\n");

    /* ---- (a) 其它引擎默认不挂这个钩子 ---- */
    {
        static const whispr_engine_t kKinds[] = {
            WHISPR_ENGINE_SENSEVOICE, WHISPR_ENGINE_FIRERED,
            WHISPR_ENGINE_APPLE,      WHISPR_ENGINE_QWEN3,
        };
        for (size_t i = 0; i < sizeof(kKinds) / sizeof(kKinds[0]); i++) {
            whispr_asr_engine_t *e = whispr_asr_engine_create(kKinds[i]);
            CHECK(e != NULL);
            if (e != NULL) {
                CHECK(e->on_final_text == NULL);
                whispr_asr_engine_destroy(&e);
            }
        }
    }

    /* ---- (b)~(e) 流式集成：partial -> partial -> 幻觉 FINAL -> 真 FINAL -> reset ---- */
    v5_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;
    whispr_vad_iface_t iface = v5_vad_iface_of(&fv);

    v5_ft_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = v5_ft_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }
    CHECK(asr->on_final_text != NULL);

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 500;
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 12000;

    whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
    CHECK(st != NULL);
    if (st == NULL) {
        asr->destroy(asr);
        return;
    }
    v5_ft_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    whispr_stream_set_event_fn(st, v5_ft_capture_cb, &cap);
    CHECK(whispr_stream_uses_sliding_window(st));

    /* ---- (b) 正常语音：滑窗 partial 多次，但滚动上文绝不能被碰 ---- */
    snprintf(fa->text, sizeof(fa->text), "这是预览文本");
    v5_feed(st, 4.0, 0.5f, true);
    printf("      partials=%d on_final=%d clear=%d\n",
           cap.partials, fa->on_final_calls, fa->on_final_clear_calls);
    CHECK(cap.partials > 0);
    CHECK_EQ_INT(cap.finals, 0);
    CHECK_EQ_INT(fa->on_final_calls, 0);
    CHECK_EQ_INT(fa->on_final_clear_calls, 0);

    /* ---- (c) 幻觉 FINAL：定稿文本是整句静音幻觉，被 suppress 丢弃 ---- */
    snprintf(fa->text, sizeof(fa->text), "谢谢观看");
    v5_feed(st, 0.8, 0.0f, false);
    printf("      幻觉 FINAL：finals=%d on_final=%d\n",
           cap.finals, fa->on_final_calls);
    CHECK_EQ_INT(cap.finals, 0);            /* 没有 FINAL 事件 */
    CHECK_EQ_INT(fa->on_final_calls, 0);    /* 更不能把幻觉当上文 */
    CHECK_EQ_INT(fa->on_final_clear_calls, 0);

    /* ---- (d) 真实 FINAL：原文带推广语，交给回调的必须是去幻觉后的文本 ---- */
    snprintf(fa->text, sizeof(fa->text), "大家好，我们开始吧。请不吝点赞");
    v5_feed(st, 2.0, 0.5f, true);
    v5_feed(st, 0.8, 0.0f, false);
    printf("      真 FINAL：finals=%d on_final=%d text=\"%s\"\n",
           cap.finals, fa->on_final_calls, fa->on_final_text);
    CHECK_EQ_INT(cap.finals, 1);
    CHECK_EQ_INT(fa->on_final_calls, 1);
    CHECK(fa->on_final_len > 0);
    CHECK(strcmp(fa->on_final_text, cap.final_text) == 0);
    CHECK(strstr(fa->on_final_text, "请不吝点赞") == NULL);
    CHECK(strstr(fa->on_final_text, "大家好") != NULL);

    /* ---- (e) 会话重置：("", 0) 清空滚动上文 ---- */
    const int clears_before = fa->on_final_clear_calls;
    whispr_stream_reset(st);
    CHECK_EQ_INT(fa->on_final_clear_calls, clears_before + 1);
    CHECK(fa->on_final_len == 0);
    CHECK(fa->on_final_text[0] == '\0');
    /* 重置后再跑一句：仍然只由 FINAL 触发，计数继续累积 */
    snprintf(fa->text, sizeof(fa->text), "重置之后的新一句");
    v5_feed(st, 2.0, 0.5f, true);
    v5_feed(st, 0.8, 0.0f, false);
    CHECK_EQ_INT(fa->on_final_calls, 2);
    CHECK_EQ_INT(cap.finals, 2);

    whispr_stream_destroy(st);
    asr->destroy(asr);
}

/*
 * [7e] 会议/通话外放匹配表（core/include/call_app_match.h，R2 修复）：
 *   - 正例：已知 bundle_id（含 helper 前缀）与**精确**可执行名都要命中；
 *   - 反例：Research / Knowledge / Arcade / "Edge Cases" / "Teams Meeting Notes"
 *     这类短词裸子串匹配的经典误命中必须全部返回 false；
 *   - NULL / 空串安全。
 */
static void test_call_app_match_table(void)
{
    printf(" [7e] 外放通话匹配：bundle_id 前缀 + 可执行名精确，Research/Knowledge 不误命中\n");

    /* ---- 正例：bundle_id（大小写不敏感前缀） ---- */
    CHECK(whispr_call_app_match("us.zoom.xos", ""));
    CHECK(whispr_call_app_match("com.tencent.meeting", ""));
    CHECK(whispr_call_app_match("com.electron.lark", ""));
    CHECK(whispr_call_app_match("com.larksuite.feishu", ""));
    CHECK(whispr_call_app_match("com.alibaba.DingTalkMac", ""));
    CHECK(whispr_call_app_match("com.microsoft.teams2", ""));
    CHECK(whispr_call_app_match("com.cisco.webex", ""));
    CHECK(whispr_call_app_match("com.apple.FaceTime", ""));
    CHECK(whispr_call_app_match("com.tinyspeck.slackmacgap", ""));
    CHECK(whispr_call_app_match("com.hnc.Discord", ""));
    CHECK(whispr_call_app_match("com.tencent.xinWeChat", ""));
    CHECK(whispr_call_app_match("com.google.Chrome", ""));
    CHECK(whispr_call_app_match("com.google.Chrome.helper", ""));      /* helper 也认 */
    CHECK(whispr_call_app_match("com.apple.Safari", ""));
    CHECK(whispr_call_app_match("org.mozilla.firefox", ""));
    CHECK(whispr_call_app_match("company.thebrowser.Browser", ""));    /* Arc */
    CHECK(whispr_call_app_match("com.microsoft.edgemac", ""));         /* Edge */
    CHECK(whispr_call_app_match("com.brave.Browser", ""));

    /* ---- 正例：无 bundle_id 时的**精确**可执行名 ---- */
    CHECK(whispr_call_app_match("", "zoom.us"));
    CHECK(whispr_call_app_match("", "WeMeet"));
    CHECK(whispr_call_app_match("", "TencentMeeting"));
    CHECK(whispr_call_app_match("", "Lark"));
    CHECK(whispr_call_app_match("", "Feishu"));
    CHECK(whispr_call_app_match("", "DingTalk"));
    CHECK(whispr_call_app_match("", "MSTeams"));
    CHECK(whispr_call_app_match("", "Webex"));
    CHECK(whispr_call_app_match("", "FaceTime"));
    CHECK(whispr_call_app_match("", "Slack"));
    CHECK(whispr_call_app_match("", "Discord"));
    CHECK(whispr_call_app_match("", "WeChat"));
    CHECK(whispr_call_app_match("", "Arc"));
    CHECK(whispr_call_app_match("", "Microsoft Edge"));
    CHECK(whispr_call_app_match("", "Google Chrome"));
    CHECK(whispr_call_app_match("", "Safari"));
    CHECK(whispr_call_app_match("", "firefox"));
    CHECK(whispr_call_app_match("", "Brave Browser"));
    /* 大小写不敏感 */
    CHECK(whispr_call_app_match("", "microsoft edge"));
    CHECK(whispr_call_app_match("US.ZOOM.XOS", ""));

    /* ---- 反例：短词裸子串匹配会误命中，精确/前缀匹配必须全部 false ---- */
    CHECK(!whispr_call_app_match("", "Research"));
    CHECK(!whispr_call_app_match("", "Knowledge"));
    CHECK(!whispr_call_app_match("", "Arcade"));
    CHECK(!whispr_call_app_match("", "Edge Cases"));
    CHECK(!whispr_call_app_match("", "Teams Meeting Notes"));
    CHECK(!whispr_call_app_match("", "ResearchArcHelper"));
    CHECK(!whispr_call_app_match("", "knowledgeedge"));
    CHECK(!whispr_call_app_match("", "Archiver"));
    CHECK(!whispr_call_app_match("", "SafariBooks"));
    CHECK(!whispr_call_app_match("", "chrome_crashpad_handler"));
    CHECK(!whispr_call_app_match("com.apple.Notes", "Notes"));
    CHECK(!whispr_call_app_match("com.foo.Research", "Research"));
    CHECK(!whispr_call_app_match("us.zoomx", ""));          /* 前缀带点是必须的 */
    CHECK(!whispr_call_app_match("com.tencent.qqmusic", "")); /* 同厂商但非会议 App */

    /* ---- 边界：NULL / 空串一律 false，且不崩 ---- */
    CHECK(!whispr_call_app_match(NULL, NULL));
    CHECK(!whispr_call_app_match("", ""));
    CHECK(!whispr_call_app_match(NULL, "Research"));
    CHECK(!whispr_call_app_match("com.apple.Notes", NULL));
    CHECK(!whispr_call_app_bundle_id_match(NULL));
    CHECK(!whispr_call_app_name_match(NULL));
}

/*
 * [7f] whisper 模型文件选择回归（R3）：
 *   临时目录里同时放 `ggml-base.bin.part`（下载残留）、`ggml-tiny.bin`（合法）、
 *   以及同名的**目录** `ggml-fake.bin` 与不可读的 `ggml-secret.bin`：
 *     - 只有 .part 时必须判定"没有模型"；
 *     - 加入合法 .bin 后必须精确选中 ggml-tiny.bin（绝不选 .part / 目录 / 不可读文件）。
 */
static void test_whisper_model_file_selection(void)
{
    printf(" [7f] whisper 模型选择：精确 .bin + 常规文件，严格跳过 .bin.part\n");

    char tmpl[] = "/tmp/whispr_v5_model_XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (dir == NULL) {
        printf("      skip: mkdtemp 失败\n");
        return;
    }

    char part[WHISPR_PATH_MAX];
    char tiny[WHISPR_PATH_MAX];
    char fake_dir[WHISPR_PATH_MAX];
    char secret[WHISPR_PATH_MAX];
    snprintf(part, sizeof(part), "%s/ggml-base.bin.part", dir);
    snprintf(tiny, sizeof(tiny), "%s/ggml-tiny.bin", dir);
    snprintf(fake_dir, sizeof(fake_dir), "%s/ggml-fake.bin", dir);
    snprintf(secret, sizeof(secret), "%s/ggml-secret.bin", dir);

    char found[WHISPR_PATH_MAX];
    found[0] = '\0';

    /* (1) 只有下载残留 .part：必须判定"没有模型" */
    {
        FILE *f = fopen(part, "wb");
        CHECK(f != NULL);
        if (f != NULL) {
            fputs("partial-download", f);
            fclose(f);
        }
        CHECK(!v5_find_whisper_model(dir, found, sizeof(found)));
        CHECK(found[0] == '\0');
    }

    /* (2) 加入合法 ggml-tiny.bin：必须精确选中它，而不是 .part */
    {
        FILE *f = fopen(tiny, "wb");
        CHECK(f != NULL);
        if (f != NULL) {
            fputs("real-model-placeholder", f);
            fclose(f);
        }
        CHECK(v5_find_whisper_model(dir, found, sizeof(found)));
        CHECK(strcmp(found, tiny) == 0);
        CHECK(strstr(found, ".bin.part") == NULL);
    }

    /* (3) 同名目录 / 不可读文件都不得被当成模型 */
    {
        CHECK_EQ_INT(mkdir(fake_dir, 0700), 0);
        FILE *f = fopen(secret, "wb");
        CHECK(f != NULL);
        if (f != NULL) {
            fputs("secret", f);
            fclose(f);
        }
        const bool can_test_unreadable = (geteuid() != 0);   /* root 无视权限位 */
        if (can_test_unreadable) {
            CHECK_EQ_INT(chmod(secret, 0000), 0);
        }

        /* 目录 ggml-fake.bin + 不可读 ggml-secret.bin 都在，仍必须选中 tiny */
        found[0] = '\0';
        CHECK(v5_find_whisper_model(dir, found, sizeof(found)));
        CHECK(strcmp(found, tiny) == 0);

        /* 只剩"目录（+ 不可读文件）"时也必须判定为没有模型 */
        CHECK_EQ_INT(unlink(tiny), 0);
        CHECK_EQ_INT(unlink(secret), 0);   /* unlink 只需目录写权限 */
        found[0] = '\0';
        CHECK(!v5_find_whisper_model(dir, found, sizeof(found)));
        CHECK(found[0] == '\0');

        CHECK_EQ_INT(rmdir(fake_dir), 0);
    }

    /* (4) 收尾：清空临时目录 */
    CHECK_EQ_INT(unlink(part), 0);
    CHECK_EQ_INT(rmdir(dir), 0);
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

    /* ---- V5-2a：会议对话切句 / 停顿谷 CAM++ 拆轮 / 纯声纹比较 ---- */
    test_valley_turn_split();
    test_cut_profile_tuning();
    test_diarizer_compare_segments();
    /* ---- V5-2a R1：净语音门槛 / Whisper 中文 LA 退回契约 ---- */
    test_turn_split_net_voiced_gate();
    test_la_cjk_holdback_default();

    /* ---- V5-2b：可选 TEN-VAD（ten-vad.onnx）零破坏接入 ---- */
    test_ten_vad_path_guard();
    test_ten_vad_real_model();
    test_ten_vad_hello_field();

    /* ---- V5-3a：第 5 引擎 Qwen3-ASR-0.6B-INT8（"qwen3"）+ 核心 0.5.0 ---- */
    test_qwen3_engine_factory_and_missing_model();
    test_qwen3_hotwords_normalization();
    test_qwen3_hotwords_utf8_hardening();
    test_qwen3_hello_fields();
    test_qwen3_real_model();

    /* ---- V5-3b：Apple 热词 / Whisper 滚动上文 / active_call_audio 探测 ---- */
    test_apple_hotwords_bridge();
    test_whisper_rolling_prompt();
    test_call_app_match_table();
    test_active_call_audio_field();
    test_on_final_text_gating();
    test_whisper_model_file_selection();

    if (g_failures == 0) {
        printf("PASSED: %d checks\n", g_checks);
        return 0;
    }
    printf("FAILED: %d/%d checks\n", g_failures, g_checks);
    return 1;
}
