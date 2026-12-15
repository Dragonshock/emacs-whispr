/*
 * test_v2_denoiser_and_whisper.c -- V2-1 离线单测
 *
 * 1. GTCRN 降噪器：加载 gtcrn_simple.onnx，对带白噪声的 16 kHz 音频显著降低
 *    底噪，任意长度输入输出对齐且每次 Run 结果都被正确释放（ASan 检查泄漏）。
 * 2. defer_partial：whispr_stream_feed_ex(..., true) 跳过中间 partial，但
 *    VAD 句末 final 绝不丢失；恢复 false 后 partial 自动恢复。
 * 3. Whisper 专项修复：在真实会议 15 s 切片（~/.whispr/audio/20261215_102114.wav）
 *    上验证动态 audio_ctx 比默认满 30 s 编码明显提速，且 lang=zh 自动注入
 *    简体引导后不输出繁体字/韩语/俄语。
 *
 * 模型或真实录音缺失时打印 skip，保持离线 CI 友好。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "asr_engine.h"
#include "denoiser.h"
#include "miniaudio.h"
#include "streaming.h"
#include "vad_silero.h"
#include "whispr_types.h"

#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
#include "whisper.h"
#endif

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

static void models_dir(char *out, size_t cap)
{
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *dir = (env != NULL && env[0] != '\0') ? env : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(dir, out, cap) != WHISPR_OK) {
        out[0] = '\0';
    }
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

/* 确定性伪随机白噪声（[-1,1]），保证测试可重复 */
static float white_noise(unsigned *state)
{
    *state = *state * 1664525u + 1013904223u;
    return ((float)(*state >> 8) / 16777216.0f) * 2.0f - 1.0f;
}

/* ==================== 1. GTCRN 降噪器 ==================== */

static void test_gtcrn_denoiser(void)
{
    printf(" [1/3] GTCRN 降噪器：加载 / 降低白噪底 / 严格释放\n");

    char dir[WHISPR_PATH_MAX];
    models_dir(dir, sizeof(dir));
    if (dir[0] == '\0') {
        printf("  skip: 无法解析模型目录\n");
        return;
    }
    char model[WHISPR_PATH_MAX];
    snprintf(model, sizeof(model), "%s/denoiser/gtcrn_simple.onnx", dir);
    if (access(model, R_OK) != 0) {
        printf("  skip: 没有 %s（bash scripts/fetch-models.sh --v2）\n", model);
        return;
    }

    whispr_denoiser_t *d = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
    CHECK(d != NULL);
    if (d == NULL) {
        return;
    }
    CHECK_EQ_INT(whispr_denoiser_sample_rate(d), WHISPR_SAMPLE_RATE);

    /* 混入幅值 0.05 的白噪 + 弱语音，逐 512 样点块处理（与 streaming 同路径）。
     * 输入总 2 秒 = 62.5 个窗口，尾块故意用 300 样点验证非对齐输入。 */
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
    unsigned rng = 20261215u;
    for (int i = 0; i < TOTAL; i++) {
        double t = (double)i / WHISPR_SAMPLE_RATE;
        float speech = (float)(0.05 * sin(2.0 * M_PI * 220.0 * t));
        in[i] = speech + 0.05f * white_noise(&rng);
    }

    size_t done = 0;
    int calls = 0;
    int bad_len = 0;
    while (done < TOTAL) {
        size_t n = (size_t)(TOTAL - done);
        if (n > 512) {
            n = 512;
        }
        if (n > 300 && done + 512 < TOTAL) {
            /* 正常块用 512；最后一块可能不是 512 */
            n = 512;
        }
        whispr_error_t rc = whispr_denoiser_process(d, in + done, n, out + done, n);
        if (rc != WHISPR_OK) {
            bad_len++;
        }
        done += n;
        calls++;
    }
    CHECK_EQ_INT(calls >= 62, 1);
    CHECK_EQ_INT(bad_len, 0);
    CHECK_EQ_INT(done, TOTAL);

    double in_rms  = rms_of(in, TOTAL);
    double out_rms = rms_of(out, TOTAL);
    printf("  GTCRN 512 块: in_rms=%.5f out_rms=%.5f ratio=%.3f calls=%d\n",
           in_rms, out_rms, in_rms > 0 ? out_rms / in_rms : 0.0, calls);
    /* 纯白噪/弱语音场景下 GTCRN 底噪应下降至少 50% */
    CHECK(in_rms > 0.01);
    CHECK(out_rms < in_rms * 0.5);

    /* 任意长度（含 0 / 128 / 300 / 1600）都不能崩，输出长度恒等于输入 */
    float small_in[1600];
    float small_out[1600];
    for (int i = 0; i < 1600; i++) {
        small_in[i] = 0.05f * white_noise(&rng);
    }
    static const size_t kLens[] = { 0, 1, 128, 300, 512, 1000, 1600 };
    for (size_t k = 0; k < sizeof(kLens) / sizeof(kLens[0]); k++) {
        size_t n = kLens[k];
        memset(small_out, 0x7f, sizeof(small_out));
        CHECK_EQ_INT(whispr_denoiser_process(d, small_in, n, small_out, n), WHISPR_OK);
        if (n > 0) {
            CHECK(isfinite(small_out[0]));
            CHECK(isfinite(small_out[n - 1]));
        }
    }
    /* 参数检查 */
    CHECK_EQ_INT(whispr_denoiser_process(d, small_in, 64, small_out, 32),
                 WHISPR_ERR_INVALID_ARG);
    CHECK_EQ_INT(whispr_denoiser_process(NULL, small_in, 64, small_out, 64),
                 WHISPR_ERR_INVALID_ARG);

    free(in);
    free(out);
    /* 重复 create/destroy 验证加载与释放路径无泄漏（ASan 会检查） */
    for (int i = 0; i < 2; i++) {
        whispr_denoiser_t *tmp = whispr_denoiser_create(model, WHISPR_SAMPLE_RATE);
        CHECK(tmp != NULL);
        whispr_denoiser_destroy(tmp);
    }
    whispr_denoiser_destroy(d);
}

/* ==================== 2. defer_partial ==================== */

typedef struct {
    bool   current;
    double threshold;
    double rms_sum;
    size_t rms_n;
} fake_vad_t;

static void fake_vad_accept(void *ctx, const float *samples, size_t n)
{
    fake_vad_t *v = (fake_vad_t *)ctx;
    if (n == 0) {
        return;
    }
    double r = rms_of(samples, n);
    v->current = r > v->threshold;
    v->rms_sum += r * n;
    v->rms_n += n;
}
static bool fake_vad_detected(void *ctx) { return ((fake_vad_t *)ctx)->current; }
static void fake_vad_noop(void *ctx) { (void)ctx; }

typedef struct {
    int calls;
    int frees;
    double last_rms;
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
    f->last_rms = rms_of(samples, n);
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "samples=%zu", n);
    out->text = (char *)malloc((size_t)len + 1);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, buf, (size_t)len + 1);
    out->len = (size_t)len;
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
    e->name = "fake";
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
    int partials;
    int finals;
    char last_text[64];
} capture_t;

static void capture_cb(void *ctx, const whispr_stream_event_t *ev)
{
    capture_t *c = (capture_t *)ctx;
    if (ev->kind == WHISPR_STREAM_PARTIAL) {
        c->partials++;
    } else {
        c->finals++;
    }
    snprintf(c->last_text, sizeof(c->last_text), "%s",
             ev->text != NULL ? ev->text : "");
}

static void feed_tone_or_silence(whispr_stream_t *s, double seconds,
                                 float amplitude, bool defer_partial)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE);
    size_t done = 0;
    while (done < total) {
        size_t n = total - done < CHUNK ? total - done : CHUNK;
        for (size_t i = 0; i < n; i++) {
            double t = (double)(done + i) / WHISPR_SAMPLE_RATE;
            buf[i] = amplitude * (float)sin(2.0 * M_PI * 440.0 * t);
        }
        (void)whispr_stream_feed_ex(s, buf, n, defer_partial);
        done += n;
    }
}

static void test_defer_partial(void)
{
    printf(" [2/3] defer_partial：跳过 partial 但不丢 final\n");

    fake_vad_t fv;
    memset(&fv, 0, sizeof(fv));
    fv.threshold = 0.02;

    fake_asr_t *fa = NULL;
    whispr_asr_engine_t *asr = fake_asr_create(&fa);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_iface_t iface;
    iface.ctx = &fv;
    iface.accept = fake_vad_accept;
    iface.detected = fake_vad_detected;
    iface.clear = fake_vad_noop;
    iface.drain = fake_vad_noop;

    whispr_vad_config_t vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.vad_threshold = 0.5f;
    vcfg.vad_min_silence_ms = 500;
    vcfg.vad_min_speech_ms = 250;
    vcfg.vad_max_speech_ms = 15000;

    whispr_stream_t *st = whispr_stream_create(asr, &iface, &vcfg);
    CHECK(st != NULL);
    if (st == NULL) {
        asr->destroy(asr);
        return;
    }
    capture_t cap;
    memset(&cap, 0, sizeof(cap));
    whispr_stream_set_event_fn(st, capture_cb, &cap);

    /* 2 秒语音 + defer=true：不能产生任何 partial，也不能提前 final */
    feed_tone_or_silence(st, 2.0, 0.5f, true);
    CHECK_EQ_INT(cap.partials, 0);
    CHECK_EQ_INT(cap.finals, 0);
    CHECK_EQ_INT(fa->calls, 0);

    /* 0.6 秒静音（同样 defer）：VAD 正常切句，final 必须产出且 ASR 只跑一次 */
    feed_tone_or_silence(st, 0.6, 0.0f, true);
    CHECK_EQ_INT(cap.finals, 1);
    CHECK_EQ_INT(cap.partials, 0);
    CHECK_EQ_INT(fa->calls, 1);
    CHECK(strncmp(cap.last_text, "samples=", 8) == 0);
    CHECK_EQ_INT(fa->frees, fa->calls);

    /* 恢复 defer=false：新一句应重新产生 partial（确认不是永久关闭） */
    feed_tone_or_silence(st, 1.5, 0.5f, false);
    CHECK(cap.partials >= 1);
    feed_tone_or_silence(st, 0.6, 0.0f, false);
    CHECK_EQ_INT(cap.finals, 2);
    CHECK_EQ_INT(fa->frees, fa->calls);

    /* 原 whispr_stream_feed 包装保持兼容（defer=false） */
    CHECK_EQ_INT(whispr_stream_feed(st, NULL, 0), WHISPR_OK);

    /* ---- 降噪侧链：VAD 收到降噪信号，但 ASR 拿到的仍是原始未降噪音频 ---- */
    {
        char dir[WHISPR_PATH_MAX];
        models_dir(dir, sizeof(dir));
        char model[WHISPR_PATH_MAX];
        snprintf(model, sizeof(model), "%s/denoiser/gtcrn_simple.onnx", dir);
        if (access(model, R_OK) == 0) {
            CHECK_EQ_INT(whispr_stream_enable_denoiser(st, model), WHISPR_OK);
            CHECK(whispr_stream_has_denoiser(st));
            fv.threshold = 0.00001;
            fv.rms_sum = 0.0;
            fv.rms_n = 0;
            unsigned rng = 77u;
            enum { SET_CHUNK = 320 };
            float buf[SET_CHUNK];
            size_t total = (size_t)(1.5 * WHISPR_SAMPLE_RATE);
            for (size_t done = 0; done < total; done += SET_CHUNK) {
                size_t n = total - done < SET_CHUNK ? total - done : SET_CHUNK;
                for (size_t i = 0; i < n; i++) {
                    double t = (double)(done + i) / WHISPR_SAMPLE_RATE;
                    buf[i] = (float)(0.08 * sin(2.0 * M_PI * 300.0 * t))
                             + 0.05f * white_noise(&rng);
                }
                (void)whispr_stream_feed_ex(st, buf, n, true);
            }
            CHECK_EQ_INT(whispr_stream_flush(st), WHISPR_OK);
            double vad_rms = fv.rms_n > 0 ? fv.rms_sum / (double)fv.rms_n : 0.0;
            double asr_rms = fa->last_rms;
            printf("  侧链分离: vad_rms=%.5f asr_rms=%.5f\n", vad_rms, asr_rms);
            CHECK(vad_rms > 0.0);
            CHECK(asr_rms > 0.02);
            CHECK(vad_rms < asr_rms * 0.6);
        } else {
            printf("  skip 降噪侧链集成：模型缺失\n");
        }
    }

    whispr_stream_destroy(st);
    asr->destroy(asr);
}

/* ==================== 3. Whisper 修复验证 ==================== */

static bool find_whisper_model(char *out, size_t cap)
{
    static const char *const kNames[] = {
        "ggml-large-v3-turbo-q8_0.bin",
        "ggml-large-v3-turbo.bin",
        "ggml-small.bin",
        "ggml-base.bin",
        "ggml-tiny.bin",
    };
    char dir[WHISPR_PATH_MAX];
    models_dir(dir, sizeof(dir));
    if (dir[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        snprintf(out, cap, "%s/whisper/%s", dir, kNames[i]);
        if (access(out, R_OK) == 0) {
            return true;
        }
    }
    return false;
}

/* 解码真实会议录音的 [offset_sec, offset_sec + len_sec) 为 16k mono f32 */
static float *decode_real_slice(const char *wav, double offset_sec, double len_sec,
                                size_t *out_n)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder dec;
    if (ma_decoder_init_file(wav, &dcfg, &dec) != MA_SUCCESS) {
        return NULL;
    }
    ma_uint64 skip = (ma_uint64)(offset_sec * WHISPR_SAMPLE_RATE);
    ma_uint64 total = (ma_uint64)(len_sec * WHISPR_SAMPLE_RATE);
    ma_uint64 seeked = 0;
    if (ma_decoder_seek_to_pcm_frame(&dec, skip) != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    (void)seeked;
    float *buf = (float *)malloc((size_t)total * sizeof(float));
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

/* UTF-8 解码（只处理合法编码；非法字节跳过） */
static unsigned utf8_next(const char *s, size_t *i, size_t n)
{
    unsigned char c = (unsigned char)s[*i];
    if (c < 0x80) {
        (*i)++;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && *i + 1 < n) {
        unsigned cp = ((unsigned)(c & 0x1F) << 6) | ((unsigned char)s[*i + 1] & 0x3F);
        *i += 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && *i + 2 < n) {
        unsigned cp = ((unsigned)(c & 0x0F) << 12)
                      | (((unsigned char)s[*i + 1] & 0x3F) << 6)
                      | ((unsigned char)s[*i + 2] & 0x3F);
        *i += 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && *i + 3 < n) {
        unsigned cp = ((unsigned)(c & 0x07) << 18)
                      | (((unsigned char)s[*i + 1] & 0x3F) << 12)
                      | (((unsigned char)s[*i + 2] & 0x3F) << 6)
                      | ((unsigned char)s[*i + 3] & 0x3F);
        *i += 4;
        return cp;
    }
    (*i)++;
    return '?';
}

static bool is_hangul_or_cyrillic(unsigned cp)
{
    return (cp >= 0xAC00 && cp <= 0xD7A3)     /* Hangul 音节 */
        || (cp >= 0x1100 && cp <= 0x11FF)     /* Hangul Jamo */
        || (cp >= 0x3130 && cp <= 0x318F)     /* Hangul 兼容 Jamo */
        || (cp >= 0x0400 && cp <= 0x04FF);    /* Cyrillic */
}

/* 常见繁体专用字（简体文本中不应出现） */
static bool is_traditional_only(unsigned cp)
{
    static const unsigned kTrad[] = {
        0x9019, /* 這 */ 0x500B, /* 個 */ 0x5011, /* 們 */ 0x4F86, /* 來 */
        0x6642, /* 時 */ 0x8AAA, /* 說 */ 0x6703, /* 會 */ 0x70BA, /* 為 */
        0x5C0D, /* 對 */ 0x958B, /* 開 */ 0x95DC, /* 關 */ 0x5F8C, /* 後 */
        0x88E1, /* 裡 */ 0x8207, /* 與 */ 0x5B78, /* 學 */ 0x570B, /* 國 */
        0x8A9E, /* 語 */ 0x8A71, /* 話 */ 0x9EDE, /* 點 */ 0x9AD4, /* 體 */
        0x767C, /* 發 */ 0x73FE, /* 現 */ 0x5BE6, /* 實 */ 0x61C9, /* 應 */
        0x8A72, /* 該 */ 0x7D93, /* 經 */ 0x6FDF, /* 濟 */ 0x9304, /* 錄 */
        0x8072, /* 聲 */ 0x8F49, /* 轉 */ 0x5BEB, /* 寫 */ 0x7C21, /* 簡 */
        0x96FB, /* 電 */ 0x8166, /* 腦 */ 0x7DB2, /* 網 */ 0x7D61, /* 絡 */
        0x554F, /* 問 */ 0x984C, /* 題 */ 0x9593, /* 間 */ 0x8A2D, /* 設 */
        0x5099, /* 備 */ 0x898F, /* 規 */ 0x99C6, /* 驅 */ 0x52D5, /* 動 */
    };
    for (size_t i = 0; i < sizeof(kTrad) / sizeof(kTrad[0]); i++) {
        if (cp == kTrad[i]) {
            return true;
        }
    }
    return false;
}

static bool text_is_clean_zh(const char *text, bool *has_hangul_cyrillic,
                             bool *has_traditional)
{
    *has_hangul_cyrillic = false;
    *has_traditional = false;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        unsigned cp = utf8_next(text, &i, n);
        if (is_hangul_or_cyrillic(cp)) {
            *has_hangul_cyrillic = true;
        }
        if (is_traditional_only(cp)) {
            *has_traditional = true;
        }
    }
    return !*has_hangul_cyrillic && !*has_traditional;
}

#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
/* 基线：直接调 whisper.cpp，audio_ctx=0 走满 30 s 编码器 */
static double baseline_whisper_time(const char *model, const float *audio, int n,
                                    const char *prompt, char *out, size_t out_cap)
{
    struct whisper_context_params cp = whisper_context_default_params();
    cp.use_gpu = true;
    cp.flash_attn = true;
    struct whisper_context *ctx = whisper_init_from_file_with_params(model, cp);
    if (ctx == NULL) {
        return -1.0;
    }
    struct whisper_full_params p = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    p.n_threads = 4;
    p.print_progress = false;
    p.print_realtime = false;
    p.print_timestamps = false;
    p.print_special = false;
    p.translate = false;
    p.no_context = true;
    p.no_timestamps = false;
    p.single_segment = false;
    p.suppress_blank = true;
    p.suppress_nst = true;
    p.temperature = 0.0f;
    p.temperature_inc = 0.0f;
    p.entropy_thold = 2.4f;
    p.logprob_thold = -1.0f;
    p.no_speech_thold = 0.6f;
    p.max_initial_ts = 1.0f;
    p.token_timestamps = true;
    p.carry_initial_prompt = true;
    p.language = "zh";
    p.initial_prompt = prompt;
    p.detect_language = false;
    p.audio_ctx = 0;    /* 0 = 默认满 1500（30 s） */

    double t0 = now_seconds();
    int rc = whisper_full(ctx, p, audio, n);
    double dt = now_seconds() - t0;
    if (rc != 0) {
        whisper_free(ctx);
        return -1.0;
    }
    if (out != NULL && out_cap > 0) {
        out[0] = '\0';
        int nseg = whisper_full_n_segments(ctx);
        size_t used = 0;
        for (int i = 0; i < nseg; i++) {
            const char *seg = whisper_full_get_segment_text(ctx, i);
            if (seg == NULL) {
                continue;
            }
            size_t l = strlen(seg);
            if (used + l + 1 >= out_cap) {
                l = out_cap - used - 1;
            }
            memcpy(out + used, seg, l);
            used += l;
            out[used] = '\0';
        }
    }
    whisper_free(ctx);
    return dt;
}
#endif

static void test_whisper_v2_fixes(void)
{
    printf(" [3/3] Whisper：动态 audio_ctx 提速 + 简体中文引导 + 零韩俄\n");

#if !defined(WHISPR_HAS_WHISPER_CPP) || !WHISPR_HAS_WHISPER_CPP
    printf("  skip: 本构建没有编入 whisper.cpp\n");
    return;
#else
    char model[WHISPR_PATH_MAX];
    if (!find_whisper_model(model, sizeof(model))) {
        printf("  skip: 没有 whisper 模型（bash scripts/fetch-models.sh --whisper）\n");
        return;
    }
    char wav[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/audio/20261215_102114.wav", wav, sizeof(wav)) != WHISPR_OK
        || access(wav, R_OK) != 0) {
        printf("  skip: 找不到真实会议录音 ~/.whispr/audio/20261215_102114.wav\n");
        return;
    }

    size_t n = 0;
    float *audio = decode_real_slice(wav, 10.0, 15.0, &n);
    CHECK(audio != NULL);
    if (audio == NULL) {
        return;
    }

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.whisper_model_path, sizeof(cfg.whisper_model_path), "%s", model);
    cfg.lang = WHISPR_LANG_ZH;
    cfg.hotwords_text[0] = '\0';   /* 空 -> 自动注入简体引导 */

    whispr_asr_engine_t *asr = whispr_asr_engine_create(WHISPR_ENGINE_WHISPER);
    CHECK(asr != NULL);
    if (asr == NULL) {
        free(audio);
        return;
    }
    CHECK_EQ_INT(asr->init(asr, &cfg), WHISPR_OK);

    /* 预热一次 Metal / 模型缓存路径（短 1 s 静音，不影响下面正式计时） */
    {
        float warm[WHISPR_SAMPLE_RATE];
        memset(warm, 0, sizeof(warm));
        whispr_asr_result_t r;
        (void)asr->transcribe(asr, warm, WHISPR_SAMPLE_RATE, WHISPR_SAMPLE_RATE, &r);
        asr->free_result(asr, &r);
    }

    whispr_asr_result_t res;
    double t0 = now_seconds();
    whispr_error_t rc = asr->transcribe(asr, audio, n, WHISPR_SAMPLE_RATE, &res);
    double fixed_dt = now_seconds() - t0;
    CHECK_EQ_INT(rc, WHISPR_OK);
    const char *fixed_text = res.text != NULL ? res.text : "";
    printf("  whisper fixed(15s): %.2f s text=\"%s\"\n", fixed_dt, fixed_text);
    CHECK(res.text != NULL && res.len > 0);
    CHECK(fixed_dt < 12.0);   /* 动态 audio_ctx 下必须远快于旧版 30 s 全编码 */

    bool has_kr = false, has_trad = false;
    bool clean = text_is_clean_zh(fixed_text, &has_kr, &has_trad);
    CHECK_EQ_INT(has_kr, 0);
    CHECK_EQ_INT(has_trad, 0);
    CHECK(clean);
    asr->free_result(asr, &res);
    asr->destroy(asr);

    /* 与 audio_ctx=0（默认满 30 s 编码器）同段音频对比 */
    char base_text[WHISPR_ASR_TEXT_MAX];
    const char *zh_prompt =
        "以下是普通话与英文混合会议记录，请使用简体中文输出。";
    double base_dt = baseline_whisper_time(model, audio, (int)n, zh_prompt,
                                           base_text, sizeof(base_text));
    CHECK(base_dt > 0.0);
    printf("  whisper baseline(15s, audio_ctx=1500): %.2f s speedup=%.2fx\n",
           base_dt, base_dt > 0 ? base_dt / fixed_dt : 0.0);
    CHECK(base_dt > 0.0);
    /* 15 s 音频理论 encoder 缩减约 42%，端到端（含 decoder）必须仍有明显收益 */
    CHECK(fixed_dt < base_dt * 0.85);

    /* 基线文本也检查一下简体/无韩俄（同一 prompt/语种下） */
    bool base_kr = false, base_trad = false;
    (void)text_is_clean_zh(base_text, &base_kr, &base_trad);
    CHECK_EQ_INT(base_kr, 0);

    free(audio);
#endif
}

int main(void)
{
    printf("test_v2_denoiser_and_whisper\n");
    test_gtcrn_denoiser();
    test_defer_partial();
    test_whisper_v2_fixes();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
