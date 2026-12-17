/*
 * test_v3_perf_and_fixes.c -- V3-1 性能与边界修复专用单测
 *
 * 覆盖：
 *   1. GTCRN 降噪器：RMS < 0.0025 静音门控直接透传、256 样点左上下文
 *      跨块拼接/裁剪、reset 支持、成对释放（ASan 验证）与批处理性能。
 *   2. streaming：默认 max_speech 12 s 硬断句；句子满 8 s 后静音阈值
 *      收紧为 200 ms 的软断句；降噪整批复用缓冲（含大块扩容）无泄漏。
 *
 * 模型缺失时相关小节打印 skip，离线 CI 仍可执行状态机断言。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "asr_engine.h"
#include "denoiser.h"
#include "streaming.h"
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

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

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

static unsigned g_noise = 123456789u;
static float white_noise(void)
{
    g_noise = g_noise * 1664525u + 1013904223u;
    return ((float)(g_noise >> 8) / 16777216.0f) * 2.0f - 1.0f;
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

/* ==================== 1. GTCRN 降噪器 ==================== */

static void test_denoiser_v3(void)
{
    printf(" [1/2] GTCRN：静音门控 / 左上下文 / reset / 批量复用性能\n");

    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "denoiser/gtcrn_simple.onnx");
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("  skip: 没有 GTCRN 模型\n");
        return;
    }

    whispr_denoiser_t *d = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    CHECK(d != NULL);
    if (d == NULL) {
        return;
    }

    /* 1) 低 RMS（~0.0007 < 0.0025）必须跳过模型，原样透传 */
    {
        enum { N = 512 };
        float in[N], out[N];
        for (int i = 0; i < N; i++) {
            in[i] = 0.001f * (float)sin(2.0 * M_PI * 440.0 * (double)i / WHISPR_SAMPLE_RATE);
            out[i] = 123.0f;
        }
        CHECK(rms_of(in, N) < 0.0025);
        CHECK_EQ_INT(whispr_denoiser_process(d, in, N, out, N), WHISPR_OK);
        CHECK(memcmp(in, out, sizeof(in)) == 0);

        /* 全零静音也必须走同一透传路径 */
        memset(in, 0, sizeof(in));
        memset(out, 0x7f, sizeof(out));
        CHECK_EQ_INT(whispr_denoiser_process(d, in, N, out, N), WHISPR_OK);
        for (int i = 0; i < N; i++) {
            CHECK(out[i] == 0.0f);
        }
    }

    /* 2) reset 安全且清空历史；之后连续分块输入仍能稳定降噪 */
    whispr_denoiser_reset(d);
    whispr_denoiser_reset(NULL);

    enum { TOTAL = WHISPR_SAMPLE_RATE * 2 };
    float *in  = (float *)malloc(TOTAL * sizeof(float));
    float *out = (float *)malloc(TOTAL * sizeof(float));
    CHECK(in != NULL && out != NULL);
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        whispr_denoiser_destroy(d);
        return;
    }
    for (int i = 0; i < TOTAL; i++) {
        double t = (double)i / WHISPR_SAMPLE_RATE;
        in[i] = (float)(0.05 * sin(2.0 * M_PI * 220.0 * t)) + 0.05f * white_noise();
    }

    double t0 = now_seconds();
    size_t done = 0;
    int calls = 0;
    while (done < TOTAL) {
        size_t n = TOTAL - done > 512 ? 512 : TOTAL - done;
        CHECK_EQ_INT(whispr_denoiser_process(d, in + done, n, out + done, n),
                     WHISPR_OK);
        done += n;
        calls++;
    }
    double elapsed = now_seconds() - t0;
    double in_rms = rms_of(in, TOTAL);
    double out_rms = rms_of(out, TOTAL);
    printf("  GTCRN 2s: %.3fs calls=%d in_rms=%.5f out_rms=%.5f ratio=%.3f\n",
           elapsed, calls, in_rms, out_rms, in_rms > 0 ? out_rms / in_rms : 0.0);
    CHECK(out_rms < in_rms * 0.5);
    CHECK(elapsed < 10.0);

    /* 3) 大块整批（1600 样点）+ 尾块非对齐，仍输出有限值且长度对齐 */
    {
        enum { N = 1600 };
        float big_in[N], big_out[N];
        for (int i = 0; i < N; i++) {
            big_in[i] = 0.04f * (float)sin(2.0 * M_PI * 300.0 * (double)i
                                         / WHISPR_SAMPLE_RATE)
                        + 0.03f * white_noise();
        }
        whispr_denoiser_reset(d);
        CHECK_EQ_INT(whispr_denoiser_process(d, big_in, N, big_out, N), WHISPR_OK);
        CHECK(isfinite(big_out[0]));
        CHECK(isfinite(big_out[N - 1]));
        CHECK_EQ_INT(whispr_denoiser_process(d, big_in, 300, big_out, 299),
                     WHISPR_ERR_INVALID_ARG);
    }

    free(in);
    free(out);
    whispr_denoiser_destroy(d);
}

/* ==================== 2. streaming 软/硬断句与整批降噪 ==================== */

typedef struct {
    bool   speech;
    double threshold;
    size_t accepted;
} fake_vad_t;

static void fake_vad_accept(void *ctx, const float *samples, size_t n)
{
    fake_vad_t *v = (fake_vad_t *)ctx;
    if (n == 0) {
        return;
    }
    double r = rms_of(samples, n);
    v->speech = (r > v->threshold);
    v->accepted += n;
}
static bool fake_vad_detected(void *ctx) { return ((fake_vad_t *)ctx)->speech; }
static void fake_vad_noop(void *ctx) { (void)ctx; }

typedef struct {
    int calls;
    int frees;
} fake_asr_t;

static whispr_error_t fake_asr_init(whispr_asr_engine_t *self, const whispr_config_t *cfg)
{
    (void)self;
    (void)cfg;
    return WHISPR_OK;
}

static whispr_error_t fake_asr_transcribe(whispr_asr_engine_t *self,
                                          const float *samples, size_t n,
                                          int sample_rate, whispr_asr_result_t *out)
{
    (void)samples;
    (void)sample_rate;
    fake_asr_t *f = (fake_asr_t *)self->impl;
    whispr_asr_result_init(out);
    if (n == 0) {
        return WHISPR_OK;
    }
    f->calls++;
    const char *text = "v3-final";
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

static void fake_asr_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *r)
{
    fake_asr_t *f = (fake_asr_t *)self->impl;
    f->frees++;
    free(r->text);
    whispr_asr_result_init(r);
}

static void fake_asr_destroy(whispr_asr_engine_t *self)
{
    free(self->impl);
    free(self);
}

static whispr_asr_engine_t *fake_asr_create(fake_asr_t **out)
{
    whispr_asr_engine_t *e = (whispr_asr_engine_t *)calloc(1, sizeof(*e));
    fake_asr_t *impl = (fake_asr_t *)calloc(1, sizeof(*impl));
    if (e == NULL || impl == NULL) {
        free(e);
        free(impl);
        return NULL;
    }
    e->name = "fake-v3";
    e->init = fake_asr_init;
    e->transcribe = fake_asr_transcribe;
    e->free_result = fake_asr_free_result;
    e->destroy = fake_asr_destroy;
    e->impl = impl;
    if (out != NULL) {
        *out = impl;
    }
    return e;
}

typedef struct {
    int finals;
    int partials;
    int64_t last_end_ms;
} capture_t;

static void capture_cb(void *ctx, const whispr_stream_event_t *ev)
{
    capture_t *c = (capture_t *)ctx;
    if (ev->kind == WHISPR_STREAM_FINAL) {
        c->finals++;
        c->last_end_ms = ev->end_ms;
    } else {
        c->partials++;
    }
}

static void feed_audio(whispr_stream_t *s, double seconds, float amplitude,
                       bool tone)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE + 0.5);
    size_t base = 0;
    /* 用累计相位避免每块起音不连续；这里只用 RMS 判定，简单正弦即可 */
    size_t done = 0;
    while (done < total) {
        size_t n = total - done < CHUNK ? total - done : CHUNK;
        for (size_t i = 0; i < n; i++) {
            if (tone) {
                double t = (double)(base + done + i) / WHISPR_SAMPLE_RATE;
                buf[i] = amplitude * (float)sin(2.0 * M_PI * 440.0 * t);
            } else {
                buf[i] = amplitude;
            }
        }
        (void)whispr_stream_feed_ex(s, buf, n, false);
        done += n;
    }
}

static void test_streaming_v3(void)
{
    printf(" [2/2] streaming：12s 默认硬上限 / 8s+200ms 软断句 / 整批降噪\n");

    fake_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;

    whispr_vad_iface_t iface;
    memset(&iface, 0, sizeof(iface));
    iface.ctx      = &fv;
    iface.accept   = fake_vad_accept;
    iface.detected = fake_vad_detected;
    iface.clear    = fake_vad_noop;
    iface.drain    = fake_vad_noop;

    fake_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = fake_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold      = 0.5f;
    vcfg.vad_min_silence_ms = 500;
    vcfg.vad_min_speech_ms  = 250;
    vcfg.vad_max_speech_ms  = 0;   /* 0 -> 必须回退到新的 12000 ms 默认值 */

    whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
    CHECK(st != NULL);
    if (st == NULL) {
        asr->destroy(asr);
        return;
    }
    capture_t cap;
    memset(&cap, 0, sizeof(cap));
    whispr_stream_set_event_fn(st, capture_cb, &cap);

    /* 1) 连续语音 12.2 s：必须在 12 s 附近硬断句（旧值 15 s 会 0 final） */
    feed_audio(st, 12.2, 0.5f, true);
    CHECK_EQ_INT(cap.finals, 1);
    printf("  默认硬上限: finals=%d end_ms=%lld\n", cap.finals,
           (long long)cap.last_end_ms);
    CHECK(cap.last_end_ms >= 11900 && cap.last_end_ms <= 12300);

    /* 2) 8 s 后软断句：8.1 s 语音 + 0.25 s 静音（< 默认 500 ms）必须已经 final */
    whispr_stream_reset(st);
    memset(&cap, 0, sizeof(cap));
    feed_audio(st, 8.1, 0.5f, true);
    CHECK_EQ_INT(cap.finals, 0);
    feed_audio(st, 0.25, 0.0f, false);
    printf("  软断句: finals=%d end_ms=%lld\n", cap.finals,
           (long long)cap.last_end_ms);
    CHECK_EQ_INT(cap.finals, 1);
    /* 该 final 的 end 是有效语音终点（上一轮累计 12.2 s + 本轮 8.1 s） */
    CHECK(cap.last_end_ms >= 20200 && cap.last_end_ms <= 20400);

    /* 3) 不足 8 s 时 250 ms 静音不能提前断句（保持原 500 ms 规则） */
    feed_audio(st, 1.0, 0.0f, false);     /* 收尾干净 */
    whispr_stream_reset(st);
    memset(&cap, 0, sizeof(cap));
    /* 6.9 s 语音 + 0.8 s pre-roll = 7.7 s，到 0.25 s 静音仍不足 8 s */
    feed_audio(st, 6.9, 0.5f, true);
    feed_audio(st, 0.25, 0.0f, false);
    CHECK_EQ_INT(cap.finals, 0);
    feed_audio(st, 0.30, 0.0f, false);    /* 超过原 500 ms 静音阈值后才 final */
    CHECK_EQ_INT(cap.finals, 1);

    /* 4) 整批降噪缓冲：模型存在时用 1600 样点大块 + 扩容路径，无泄漏/无崩溃 */
    char model[WHISPR_PATH_MAX];
    resolve_model(model, sizeof(model), "denoiser/gtcrn_simple.onnx");
    if (model[0] != '\0' && access(model, R_OK) == 0) {
        whispr_stream_t *dst = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(dst != NULL);
        if (dst != NULL) {
            CHECK_EQ_INT(whispr_stream_enable_denoiser(dst, model), WHISPR_OK);
            CHECK(whispr_stream_has_denoiser(dst));
            enum { BIG = 3000 };   /* > 预分配的 2048，触发一次受控扩容 */
            float buf[BIG];
            for (int i = 0; i < BIG; i++) {
                buf[i] = 0.05f * (float)sin(2.0 * M_PI * 300.0 * (double)i
                                            / WHISPR_SAMPLE_RATE)
                         + 0.03f * white_noise();
            }
            CHECK_EQ_INT(whispr_stream_feed(dst, buf, BIG), WHISPR_OK);
            CHECK_EQ_INT(whispr_stream_flush(dst), WHISPR_OK);
            whispr_stream_reset(dst);
            whispr_stream_destroy(dst);
        }

        /* 5) 借用模式 set_denoiser：stream 不拥有/不销毁，ASan 验证无 double-free 与泄漏 */
        whispr_denoiser_t *borrowed = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
        CHECK(borrowed != NULL);
        whispr_stream_t *bst = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(bst != NULL);
        if (borrowed != NULL && bst != NULL) {
            whispr_stream_set_denoiser(bst, borrowed);
            CHECK(whispr_stream_has_denoiser(bst));
            enum { N = 1024 };
            float buf[N];
            for (int i = 0; i < N; i++) {
                buf[i] = 0.05f * (float)sin(2.0 * M_PI * 300.0 * (double)i
                                            / WHISPR_SAMPLE_RATE);
            }
            CHECK_EQ_INT(whispr_stream_feed(bst, buf, N), WHISPR_OK);
            CHECK_EQ_INT(whispr_stream_flush(bst), WHISPR_OK);
            whispr_stream_set_denoiser(bst, NULL);
            CHECK(!whispr_stream_has_denoiser(bst));
            whispr_stream_destroy(bst);
            /* 外置对象仍存活：reset 后由调用方销毁 */
            whispr_denoiser_reset(borrowed);
            whispr_denoiser_destroy(borrowed);
        } else {
            whispr_stream_destroy(bst);
            whispr_denoiser_destroy(borrowed);
        }
    } else {
        printf("  skip 整批降噪：模型缺失\n");
    }

    CHECK_EQ_INT(fa->frees, fa->calls);
    whispr_stream_destroy(st);
    asr->destroy(asr);
}

int main(void)
{
    printf("test_v3_perf_and_fixes\n");
    whispr_config_t defaults;
    whispr_config_defaults(&defaults);
    CHECK(defaults.streaming_preview == true);
    CHECK(strcmp(WHISPR_VERSION, "0.4.0") == 0);
    test_denoiser_v3();
    test_streaming_v3();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
