/*
 * test_mixer.c -- 双流弹性混音 / 双轨 RMS 时间轴 / 说话人推断 / WAV 落盘（M2-B）
 *
 * 全部离线、不碰真实麦克风与 CoreAudio：
 *   1. 构造 +300 ppm 时钟漂移的模拟双轨流，连续跑 600 秒虚拟音频：
 *      弹性 FIFO 水位必须稳定收敛（不溢出、不欠载），时间轴不得被
 *      300 秒截断（600 秒 = 30000 片 20 ms）。
 *   2. 交替发声 + 双人叠声：软限幅输出恒在 [-1, 1]，说话人推断稳定给出
 *      [我] / [对方]，灰区/平局沿用上一句标签。
 *   3. 混音 WAV 由 ma_decoder 完整读回：长度精确、内容与输出逐样本一致。
 *   4. 热静音单路时，另一路照常出声、主时钟继续推进。
 *
 *   cmake --build build && ctest --test-dir build --output-on-failure
 *   cmake -B build-asan -DWHISPR_ENABLE_ASAN=ON && ctest --test-dir build-asan
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "miniaudio.h"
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

#define CHECK_EQ_I(actual, expected)                                           \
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

#define CHECK_NEAR(actual, expected, tol)                                      \
    do {                                                                       \
        g_checks++;                                                            \
        double _a = (double)(actual);                                          \
        double _e = (double)(expected);                                        \
        double _t = (double)(tol);                                             \
        if (fabs(_a - _e) > _t) {                                              \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %.6f !~ %.6f (tol %.6f, %s)\n",       \
                    __FILE__, __LINE__, _a, _e, _t, #actual);                  \
        }                                                                      \
    } while (0)

/* ============================ 模拟系统音频源 ============================ */

#define SAMPLE_RATE 16000
#define BLOCK       320      /* 20 ms */

enum {
    SYS_PROFILE_CONSTANT = 0,   /* 恒幅正弦（漂移测试用） */
    SYS_PROFILE_SPEAKER  = 1,   /* 分段发声（说话人测试用） */
};

typedef struct {
    double   drift;       /* 相对麦克风时钟的比例误差（+300e-6 = +300 ppm） */
    double   acc;         /* 采样率取整的分数累加器 */
    uint64_t produced;    /* 源侧累计“已经产生”的帧数（绝对坐标） */
    uint64_t read_pos;    /* mixer 已经取走的帧数（绝对坐标） */
    size_t   chunk;       /* 单次 read 最多返回多少帧（0 = 不限） */
    int      profile;
    double   amp;
    double   freq;
} fake_sys_t;

static double sys_amp_at(const fake_sys_t *f, double t)
{
    if (f->profile == SYS_PROFILE_CONSTANT) {
        return f->amp;
    }
    /* 分段：
     *   [0,1) 静音（只有麦克风说话）
     *   [1,2) 0.5（只有系统音频说话）
     *   [2,3) 0.9（两人同时大声）
     *   [3,4) 静音
     *   [4,5) 0.0105（与麦克风 0.0100 势均力敌的灰区） */
    if (t < 1.0) {
        return 0.0;
    }
    if (t < 2.0) {
        return 0.5;
    }
    if (t < 3.0) {
        return 0.9;
    }
    if (t < 4.0) {
        return 0.0;
    }
    return 0.0105;
}

static float fake_sample(const fake_sys_t *f, uint64_t index)
{
    double t   = (double)index / (double)SAMPLE_RATE;
    double amp = sys_amp_at(f, t);
    if (amp == 0.0) {
        return 0.0f;
    }
    return (float)(amp * sin(2.0 * 3.14159265358979323846 * f->freq * t));
}

/* 每块开头推进“源侧时间”：产生 (1+drift)*frames 帧（带分数累加，绝不跳变） */
static void fake_advance(fake_sys_t *f, size_t frames)
{
    f->acc += (double)frames * (1.0 + f->drift);
    uint64_t whole = (uint64_t)f->acc;
    f->acc -= (double)whole;
    f->produced += whole;
}

/* mixer 的 sys_read 回调：只交付“已产生但未读走”的帧 */
static size_t fake_read(void *ctx, float *dst, size_t max_frames)
{
    fake_sys_t *f = (fake_sys_t *)ctx;
    uint64_t avail = f->produced - f->read_pos;
    size_t n = avail < (uint64_t)max_frames ? (size_t)avail : max_frames;
    if (f->chunk != 0 && n > f->chunk) {
        n = f->chunk;
    }
    for (size_t i = 0; i < n; i++) {
        dst[i] = fake_sample(f, f->read_pos + i);
    }
    f->read_pos += n;
    return n;
}

/* ============================ 1. 600 秒时钟漂移 ============================ */

static void test_drift_600s(void)
{
    fake_sys_t fake;
    memset(&fake, 0, sizeof(fake));
    fake.drift   = 300e-6;          /* 源侧快 300 ppm */
    fake.chunk   = 160;             /* 每次最多给 10 ms，模拟硬件分块投递 */
    fake.profile = SYS_PROFILE_CONSTANT;
    fake.amp     = 0.05;
    fake.freq    = 440.0;

    whispr_mixer_config_t cfg;
    whispr_mixer_config_defaults(&cfg);
    cfg.sys_read     = fake_read;
    cfg.sys_read_ctx = &fake;

    whispr_error_t err = WHISPR_OK;
    whispr_mixer_t *m = whispr_mixer_create(&cfg, &err);
    CHECK(m != NULL);
    CHECK_EQ_I(err, WHISPR_OK);
    if (m == NULL) {
        return;
    }

    float mic[BLOCK];
    float out[BLOCK];
    for (size_t i = 0; i < BLOCK; i++) {
        mic[i] = 0.1f;
    }

    const int total_blocks = 600 * SAMPLE_RATE / BLOCK;   /* 30000 */
    double level_min = 1e9;
    double level_max = -1e9;
    double peak      = 0.0;

    for (int b = 0; b < total_blocks; b++) {
        fake_advance(&fake, BLOCK);
        size_t got = whispr_mixer_process(m, mic, BLOCK, out, BLOCK);
        if (got != BLOCK) {
            CHECK_EQ_I(got, BLOCK);
            break;
        }
        for (size_t i = 0; i < BLOCK; i++) {
            double v = fabs((double)out[i]);
            if (v > peak) {
                peak = v;
            }
        }
        /* 只统计预热 10 秒之后的水位，避免把“FIFO 从空开始灌满”算进去 */
        if (b >= 500 && (b % 10) == 0) {
            double ms = whispr_mixer_sys_level_ms(m);
            if (ms < level_min) {
                level_min = ms;
            }
            if (ms > level_max) {
                level_max = ms;
            }
        }
    }

    double ratio = whispr_mixer_rate_ratio(m);

    /* 1) 绝不溢出/欠载：水位控制器把 300 ppm 完全吃在 ±0.5% 的步长里 */
    CHECK_EQ_I(whispr_mixer_sys_overflows(m), 0);
    CHECK_EQ_I(whispr_mixer_sys_underruns(m), 0);

    /* 2) 水位稳定在设计目标附近（40 ms 中位；允许受分块投递影响的波动） */
    CHECK(level_min > 10.0);
    CHECK(level_max < 150.0);
    CHECK(level_max - level_min < 80.0);

    /* 3) 收敛后的步长 ≈ 1 + 300 ppm，且始终在 ±0.5% 以内 */
    CHECK(ratio > 1.0 - cfg.max_rate_adjust && ratio < 1.0 + cfg.max_rate_adjust);
    CHECK_NEAR(ratio, 1.0 + 300e-6, 2e-4);

    /* 4) 硬限幅输出恒在 [-1, 1] */
    CHECK(peak <= 1.0);

    /* 5) 时间轴绝不 300 秒截断：600 秒 = 30000 片 */
    CHECK_EQ_I(whispr_mixer_slice_count(m), total_blocks);
    CHECK_EQ_I(whispr_mixer_output_frames(m), (uint64_t)600 * SAMPLE_RATE);

    whispr_mixer_slice_t first;
    whispr_mixer_slice_t last;
    CHECK(whispr_mixer_slice_at(m, 0, &first));
    CHECK(whispr_mixer_slice_at(m, (size_t)total_blocks - 1, &last));
    CHECK_NEAR(first.start_sec, 0.0, 1e-9);
    CHECK_NEAR(last.end_sec, 600.0, 1e-6);
    CHECK(last.end_sec > 300.0);   /* 300 秒之后依然有历史标签 */

    /* 6) 600 秒处仍然能正确推断说话人（麦克风 0.1，系统音频 0.05） */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 590.0, 599.0, NULL), "me") == 0);

    fprintf(stderr,
            "note drift600: level %.2f..%.2f ms, ratio %.6f, under %llu, over %llu\n",
            level_min, level_max, ratio,
            (unsigned long long)whispr_mixer_sys_underruns(m),
            (unsigned long long)whispr_mixer_sys_overflows(m));

    whispr_mixer_destroy(m);
}

/* ============================ 2/3. 混音、说话人、WAV ============================ */

static double mic_amp_at(double t)
{
    if (t < 1.0) {
        return 0.5;    /* [0,1) 只有我 */
    }
    if (t < 2.0) {
        return 0.0;    /* [1,2) 只有对方 */
    }
    if (t < 3.0) {
        return 0.9;    /* [2,3) 两人同时大声 */
    }
    if (t < 4.0) {
        return 0.0;    /* [3,4) 静音 */
    }
    return 0.0100;     /* [4,5) 灰区：与对方 0.0105 分不出高下 */
}

static void test_mix_speaker_and_wav(void)
{
    const double seconds = 5.0;
    const size_t total = (size_t)(seconds * SAMPLE_RATE);
    const int total_blocks = (int)(total / BLOCK);

    fake_sys_t fake;
    memset(&fake, 0, sizeof(fake));
    fake.drift   = 0.0;
    fake.chunk   = 160;
    fake.profile = SYS_PROFILE_SPEAKER;
    fake.freq    = 523.25;

    char path[512];
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/whispr-test-mixer-%d.wav",
             (tmp != NULL && tmp[0] != '\0') ? tmp : "/tmp", (int)getpid());
    (void)unlink(path);

    whispr_mixer_config_t cfg;
    whispr_mixer_config_defaults(&cfg);
    cfg.sys_read        = fake_read;
    cfg.sys_read_ctx    = &fake;
    cfg.save_audio_path = path;

    whispr_error_t err = WHISPR_OK;
    whispr_mixer_t *m = whispr_mixer_create(&cfg, &err);
    CHECK(m != NULL);
    CHECK_EQ_I(err, WHISPR_OK);
    if (m == NULL) {
        return;
    }
    CHECK(strcmp(whispr_mixer_audio_path(m), path) == 0);

    float mic[BLOCK];
    float out[BLOCK];
    float *captured = (float *)calloc(total, sizeof(float));
    CHECK(captured != NULL);
    if (captured == NULL) {
        whispr_mixer_destroy(m);
        return;
    }

    double peak        = 0.0;
    double peak_loud   = 0.0;
    double rms_loud    = 0.0;
    size_t loud_frames = 0;

    for (int b = 0; b < total_blocks; b++) {
        fake_advance(&fake, BLOCK);
        double t0 = (double)((size_t)b * BLOCK) / SAMPLE_RATE;
        for (size_t i = 0; i < BLOCK; i++) {
            double t = t0 + (double)i / SAMPLE_RATE;
            mic[i] = (float)(mic_amp_at(t)
                             * sin(2.0 * 3.14159265358979323846 * 440.0 * t));
        }
        size_t got = whispr_mixer_process(m, mic, BLOCK, out, BLOCK);
        CHECK_EQ_I(got, BLOCK);
        memcpy(captured + (size_t)b * BLOCK, out, BLOCK * sizeof(float));

        for (size_t i = 0; i < BLOCK; i++) {
            double v = fabs((double)out[i]);
            if (v > peak) {
                peak = v;
            }
            double t = t0 + (double)i / SAMPLE_RATE;
            if (t >= 2.0 && t < 3.0) {
                if (v > peak_loud) {
                    peak_loud = v;
                }
                rms_loud += (double)out[i] * (double)out[i];
                loud_frames++;
            }
        }
    }

    /* ---- 软限幅：双人 0.9+0.9 叠声也绝不越过 ±1，且明显压住但不削平 ---- */
    CHECK(peak <= 1.0);
    CHECK(peak_loud <= 1.0);
    CHECK(peak_loud < 0.999);       /* tanhf 的软拐点，不是硬截断的 1.0 */
    CHECK(peak_loud > 0.9);         /* 但也没有被过度压小 */
    if (loud_frames > 0) {
        CHECK(sqrt(rms_loud / (double)loud_frames) > 0.5);
    }

    /* ---- 说话人推断：清楚的我方 / 对方 / 叠声平局 / 静音 / 灰区 ---- */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 0.2, 0.8, NULL), "me") == 0);
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 1.2, 1.8, "me"), "system") == 0);
    /* 叠声：两路能量相当，保留上一句标签，绝不来回跳 */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 2.2, 2.8, "me"), "me") == 0);
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 2.2, 2.8, "system"), "system") == 0);
    /* 静音（低于 0.003 门限）：保留上一句 */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 3.2, 3.8, "system"), "system") == 0);
    /* 灰区（1.05 倍，不到 1.15）：保留上一句 */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 4.2, 4.8, "me"), "me") == 0);
    /* 区间完全落在时间轴之外：保留上一句；无上一句则空串 */
    CHECK(strcmp(whispr_mixer_infer_speaker(m, 100.0, 101.0, "me"), "me") == 0);
    CHECK(whispr_mixer_infer_speaker(m, 100.0, 101.0, NULL)[0] == '\0');

    whispr_mixer_slice_t slice;
    CHECK(whispr_mixer_slice_at(m, 3, &slice));
    CHECK_NEAR(slice.start_sec, 0.06, 1e-9);
    CHECK(whispr_mixer_slice_at(m, whispr_mixer_slice_count(m), &slice) == false);

    /* ---- 收尾：WAV 头必须被回填成精确长度 ---- */
    CHECK_EQ_I(whispr_mixer_output_frames(m), total);
    whispr_mixer_destroy(m);
    m = NULL;

    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32,
                                                    WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    ma_decoder decoder;
    ma_result mr = ma_decoder_init_file(path, &dcfg, &decoder);
    CHECK_EQ_I(mr, MA_SUCCESS);
    if (mr == MA_SUCCESS) {
        CHECK_EQ_I(decoder.outputSampleRate, WHISPR_SAMPLE_RATE);
        CHECK_EQ_I(decoder.outputChannels, WHISPR_CHANNELS);

        ma_uint64 decoded = 0;
        float *readback = (float *)calloc(total + 1024, sizeof(float));
        CHECK(readback != NULL);
        if (readback != NULL) {
            ma_uint64 got = 0;
            mr = ma_decoder_read_pcm_frames(&decoder, readback, total + 1024, &got);
            CHECK(mr == MA_SUCCESS || mr == MA_AT_END);
            decoded = got;
            CHECK_EQ_I(decoded, total);   /* 5 秒 * 16 kHz，一帧不多一帧不少 */

            double max_diff = 0.0;
            size_t cmp = decoded < total ? (size_t)decoded : total;
            for (size_t i = 0; i < cmp; i++) {
                double d = fabs((double)readback[i] - (double)captured[i]);
                if (d > max_diff) {
                    max_diff = d;
                }
            }
            CHECK(max_diff < 1e-5);
            free(readback);

            ma_uint64 extra = 0;
            float tail[64];
            (void)ma_decoder_read_pcm_frames(&decoder, tail, 64, &extra);
            CHECK_EQ_I(extra, 0);   /* 文件末尾没有多余样本 */
        }
        ma_decoder_uninit(&decoder);
    } else {
        fprintf(stderr, "note 无法解码 WAV（%d），跳过读回断言\n", (int)mr);
    }
    free(captured);
    (void)unlink(path);
}

/* ============================ 4. 热静音 ============================ */

static double out_rms(const float *samples, size_t n)
{
    double acc = 0.0;
    for (size_t i = 0; i < n; i++) {
        acc += (double)samples[i] * (double)samples[i];
    }
    return sqrt(acc / (double)(n == 0 ? 1 : n));
}

static void test_hot_mute(void)
{
    fake_sys_t fake;
    memset(&fake, 0, sizeof(fake));
    fake.drift   = 0.0;
    fake.chunk   = 0;
    fake.profile = SYS_PROFILE_CONSTANT;
    fake.amp     = 0.3;
    fake.freq    = 200.0;

    whispr_mixer_config_t cfg;
    whispr_mixer_config_defaults(&cfg);
    cfg.sys_read     = fake_read;
    cfg.sys_read_ctx = &fake;

    whispr_mixer_t *m = whispr_mixer_create(&cfg, NULL);
    CHECK(m != NULL);
    if (m == NULL) {
        return;
    }

    const double expected_rms = 0.21;   /* 0.3 正弦经 tanh 后的 RMS（近似线性） */

    float mic[BLOCK];
    float out[BLOCK];
    for (size_t i = 0; i < BLOCK; i++) {
        mic[i] = 0.3f;
    }

    /* 麦克风静音：输出应只剩系统音频，且主时钟照常推进 */
    whispr_mixer_set_mic_muted(m, true);
    CHECK(whispr_mixer_mic_muted(m));
    for (int b = 0; b < 50; b++) {
        fake_advance(&fake, BLOCK);
        CHECK_EQ_I(whispr_mixer_process(m, mic, BLOCK, out, BLOCK), BLOCK);
    }
    CHECK_NEAR(out_rms(out, BLOCK), expected_rms, 0.06);
    CHECK(whispr_mixer_mic_level(m) < 0.05f);
    CHECK(whispr_mixer_sys_level(m) > 0.1f);
    CHECK_EQ_I(whispr_mixer_output_frames(m), (uint64_t)50 * BLOCK);

    /* 系统音频静音：输出应等于麦克风；FIFO 仍被消费，不积压旧音频 */
    whispr_mixer_set_mic_muted(m, false);
    whispr_mixer_set_sys_muted(m, true);
    CHECK(whispr_mixer_sys_muted(m));
    double fill_before = whispr_mixer_sys_level_ms(m);
    for (int b = 0; b < 50; b++) {
        fake_advance(&fake, BLOCK);
        CHECK_EQ_I(whispr_mixer_process(m, mic, BLOCK, out, BLOCK), BLOCK);
    }
    CHECK_NEAR(out_rms(out, BLOCK), 0.3, 0.02);   /* 麦克风 0.3 DC */
    CHECK(whispr_mixer_sys_level(m) < 0.05f);
    CHECK(whispr_mixer_mic_level(m) > 0.1f);
    CHECK(fabs(whispr_mixer_sys_level_ms(m) - fill_before) < 60.0);

    whispr_mixer_destroy(m);
}

/* ============================ main ============================ */

int main(void)
{
    test_drift_600s();
    test_mix_speaker_and_wav();
    test_hot_mute();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks\n", g_failures, g_checks);
        return 1;
    }
    fprintf(stderr, "OK: %d checks passed\n", g_checks);
    return 0;
}
