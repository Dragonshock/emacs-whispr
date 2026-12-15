/*
 * test_core_pipeline.c -- M1 核心管线离线单测（不依赖真实麦克风）
 *
 * 覆盖：
 *   1. SPSC RingBuffer：容量取整、跨边界回绕、溢出计数、双线程并发读写
 *      的数据完整性（生产者按背压等待，读者必须看到完全一致的序列）。
 *   2. streaming.c 状态机：用假 VAD + 假 ASR 精确控制“说话/静音”，
 *      验证 partial 节流、静音切句、15 秒硬上限、flush 收尾、过短语音丢弃、
 *      以及 start/end 时间戳是否严格由累计样点数推导。
 *   3. 文本清洗：SentenceVoice 特殊标签与 BPE 前缀符。
 *   4. 端到端离线转写：真实 Silero VAD + SenseVoice 跑 model 自带的
 *      zh.wav，断言至少产出一条非空 final（模型缺失时跳过）。
 *
 *   cmake --build build && ctest --test-dir build --output-on-failure
 */
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "asr_engine.h"
#include "miniaudio.h"
#include "ringbuf.h"
#include "streaming.h"
#include "vad_silero.h"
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

#define CHECK_NEAR(actual, expected, tol)                                      \
    do {                                                                       \
        g_checks++;                                                            \
        double _a = (double)(actual);                                          \
        double _e = (double)(expected);                                        \
        double _t = (double)(tol);                                             \
        if (fabs(_a - _e) > _t) {                                              \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %.3f !~ %.3f (tol %.3f, %s)\n",       \
                    __FILE__, __LINE__, _a, _e, _t, #actual);                  \
        }                                                                      \
    } while (0)

/* ============================== 1. RingBuffer ============================== */

static void test_ringbuf_basics(void)
{
    CHECK_EQ_INT(whispr_ringbuf_next_pow2(0), 1);
    CHECK_EQ_INT(whispr_ringbuf_next_pow2(1), 1);
    CHECK_EQ_INT(whispr_ringbuf_next_pow2(3), 4);
    CHECK_EQ_INT(whispr_ringbuf_next_pow2(1000), 1024);
    CHECK_EQ_INT(whispr_ringbuf_next_pow2(1024), 1024);

    /* 请求 1000 -> 实际 1024 */
    whispr_ringbuf_t *rb = whispr_ringbuf_create(1000);
    CHECK(rb != NULL);
    if (rb == NULL) {
        return;
    }
    CHECK_EQ_INT(rb->capacity, 1024);
    CHECK_EQ_INT(whispr_ringbuf_readable(rb), 0);
    CHECK_EQ_INT(whispr_ringbuf_writable(rb), 1024);

    float src[200];
    for (int i = 0; i < 200; i++) {
        src[i] = (float)i;
    }
    CHECK_EQ_INT(whispr_ringbuf_write(rb, src, 200), 200);
    CHECK_EQ_INT(whispr_ringbuf_readable(rb), 200);
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 0);

    float dst[200];
    CHECK_EQ_INT(whispr_ringbuf_read(rb, dst, 200), 200);
    for (int i = 0; i < 200; i++) {
        CHECK(dst[i] == (float)i);
    }
    CHECK_EQ_INT(whispr_ringbuf_readable(rb), 0);

    /* 写满 -> 再写必须返回 0 并累计溢出，绝不能阻塞或越界 */
    static float big[1024];
    CHECK_EQ_INT(whispr_ringbuf_write(rb, big, 1024), 1024);
    CHECK_EQ_INT(whispr_ringbuf_writable(rb), 0);
    CHECK_EQ_INT(whispr_ringbuf_write(rb, big, 10), 0);
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 10);
    CHECK_EQ_INT(whispr_ringbuf_write(rb, big, 5), 0);
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 15);

    /* 回绕：把已缓冲的 1024 帧读空，再从“非零起点”写入，逼出跨尾部边界 */
    static float out[2048];
    CHECK_EQ_INT(whispr_ringbuf_read(rb, out, 2048), 1024);
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 15);

    float seq[600];
    for (int i = 0; i < 600; i++) {
        seq[i] = (float)(1000 + i);
    }
    CHECK_EQ_INT(whispr_ringbuf_write(rb, seq, 600), 600);   /* 已用 600，余 424 */

    float seq2[424];
    for (int i = 0; i < 424; i++) {
        seq2[i] = (float)(5000 + i);
    }
    CHECK_EQ_INT(whispr_ringbuf_write(rb, seq2, 424), 424);  /* 刚好写满，跨边界 */
    CHECK_EQ_INT(whispr_ringbuf_writable(rb), 0);

    CHECK_EQ_INT(whispr_ringbuf_read(rb, out, 2048), 1024);
    CHECK(out[0] == 1000.0f);
    CHECK(out[599] == 1599.0f);
    CHECK(out[600] == 5000.0f);
    CHECK(out[1023] == 5423.0f);
    /* 溢出计数只增不减，且只由“写满”产生 */
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 15);

    /* clear 之后可再次使用 */
    whispr_ringbuf_clear(rb);
    CHECK_EQ_INT(whispr_ringbuf_readable(rb), 0);
    CHECK_EQ_INT(whispr_ringbuf_write(rb, src, 10), 10);

    whispr_ringbuf_destroy(rb);
}

/* ---- 并发：一个生产者 + 一个消费者，校验零丢失与顺序完全一致 ---- */

typedef struct {
    whispr_ringbuf_t *rb;
    uint32_t          total;
    uint32_t          next_prod;
    uint32_t          next_cons;
    int               errors;
    _Atomic bool      failed;
} spsc_ctx_t;

static float spsc_value(uint32_t i)
{
    return (float)(i % 1000u);
}

static void *spsc_producer(void *arg)
{
    spsc_ctx_t *c = (spsc_ctx_t *)arg;
    float burst[256];

    while (c->next_prod < c->total
           && !atomic_load_explicit(&c->failed, memory_order_relaxed)) {
        uint32_t remaining = c->total - c->next_prod;
        uint32_t want = 1u + (c->next_prod % 97u);
        if (want > remaining) {
            want = remaining;
        }
        if (want > (uint32_t)(sizeof(burst) / sizeof(burst[0]))) {
            want = (uint32_t)(sizeof(burst) / sizeof(burst[0]));
        }

        for (uint32_t i = 0; i < want; i++) {
            burst[i] = spsc_value(c->next_prod + i);
        }

        /* 背压：只写“确实放得下的”那部分。真实硬件路径里没有背压，写不下
         * 就直接丢帧并记 overflow —— 这里我们要验证零丢失，所以先问空间。 */
        size_t room = whispr_ringbuf_writable(c->rb);
        if (room == 0) {
            sched_yield();
            continue;
        }
        if ((size_t)want > room) {
            want = (uint32_t)room;
        }
        size_t written = whispr_ringbuf_write(c->rb, burst, want);
        c->next_prod += (uint32_t)written;
    }
    return NULL;
}

static void *spsc_consumer(void *arg)
{
    spsc_ctx_t *c = (spsc_ctx_t *)arg;
    float buf[128];

    while (c->next_cons < c->total
           && !atomic_load_explicit(&c->failed, memory_order_relaxed)) {
        size_t got = whispr_ringbuf_read(c->rb, buf, sizeof(buf) / sizeof(buf[0]));
        if (got == 0) {
            sched_yield();
            continue;
        }
        for (size_t i = 0; i < got; i++) {
            uint32_t seq = c->next_cons + (uint32_t)i;
            if (buf[i] != spsc_value(seq)) {
                fprintf(stderr, "FAIL spsc: 第 %u 帧读到 %.1f，期望 %.1f\n",
                        seq, (double)buf[i], (double)spsc_value(seq));
                c->errors++;
                atomic_store_explicit(&c->failed, true, memory_order_relaxed);
                return NULL;
            }
        }
        c->next_cons += (uint32_t)got;
    }
    return NULL;
}

static void test_ringbuf_concurrency(void)
{
    /* 故意用一个很小的缓冲（1024 帧）逼出大量回绕与满/空边界 */
    whispr_ringbuf_t *rb = whispr_ringbuf_create(1024);
    CHECK(rb != NULL);
    if (rb == NULL) {
        return;
    }

    spsc_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rb    = rb;
    ctx.total = 400000;
    atomic_init(&ctx.failed, false);

    pthread_t prod, cons;
    CHECK_EQ_INT(pthread_create(&prod, NULL, spsc_producer, &ctx), 0);
    CHECK_EQ_INT(pthread_create(&cons, NULL, spsc_consumer, &ctx), 0);
    pthread_join(prod, NULL);
    pthread_join(cons, NULL);

    CHECK_EQ_INT(ctx.next_prod, ctx.total);
    CHECK_EQ_INT(ctx.next_cons, ctx.total);
    CHECK_EQ_INT(ctx.errors, 0);
    /* 生产者在写满时会 sched_yield 重试，所以最终不应有任何丢弃 */
    CHECK_EQ_INT(whispr_ringbuf_overflow(rb), 0);
    CHECK_EQ_INT(whispr_ringbuf_readable(rb), 0);

    whispr_ringbuf_destroy(rb);
}

/* ============================== 2. 假 VAD / 假 ASR ============================== */

typedef struct {
    bool   current;     /* 最近一个窗口是否判为语音 */
    double threshold;   /* RMS 阈值 */
    size_t windows;
} fake_vad_t;

static void fake_vad_accept(void *ctx, const float *samples, size_t n)
{
    fake_vad_t *v = (fake_vad_t *)ctx;
    if (n == 0) {
        return;
    }
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        double x = (double)samples[i];
        sum += x * x;
    }
    v->current = sqrt(sum / (double)n) > v->threshold;
    v->windows++;
}

static bool fake_vad_detected(void *ctx)
{
    return ((fake_vad_t *)ctx)->current;
}

static void fake_vad_noop(void *ctx)
{
    (void)ctx;
}

typedef struct {
    int  calls;
    int  frees;
    int  delay_us;      /* 模拟真实推理耗时：让"读句缓冲"跨过 feed 的 realloc */
    char last_text[128];

    /* 重入探测：sherpa-onnx 的 recognizer/Stream 不可重入，任何时刻
     * 只允许一个线程在 transcribe 里。并发用例用它断言锁真的生效。 */
    _Atomic int inflight;
    _Atomic int max_inflight;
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
    int now = atomic_fetch_add(&f->inflight, 1) + 1;
    int seen = atomic_load(&f->max_inflight);
    while (now > seen && !atomic_compare_exchange_weak(&f->max_inflight, &seen, now)) {
        /* 重试到把峰值更新上去 */
    }
    if (f->delay_us > 0) {
        /* 真实 SenseVoice 推理要几十~几百毫秒，期间一直读 samples。
         * 这里把这段时间显式拉长，用来暴露"flush 读句缓冲"与
         * "feed 的 realloc" 之间的竞争（并发用例里才会设非 0）。 */
        struct timespec slice = { 0, 1000L * 1000L / 1000L };
        volatile double sink = 0.0;
        for (int usec = f->delay_us; usec > 0; usec -= 1000) {
            for (size_t i = 0; i < n; i += 16) {
                sink += (double)samples[i];
            }
            nanosleep(&slice, NULL);
        }
        (void)sink;
    }
    atomic_fetch_sub(&f->inflight, 1);

    char buf[96];
    int len = snprintf(buf, sizeof(buf), "samples=%zu", n);
    snprintf(f->last_text, sizeof(f->last_text), "%s", buf);
    out->text = (char *)malloc((size_t)len + 1u);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, buf, (size_t)len + 1u);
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

static whispr_asr_engine_t *fake_asr_create(fake_asr_t **impl_out)
{
    whispr_asr_engine_t *engine = (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    fake_asr_t *impl = (fake_asr_t *)calloc(1, sizeof(*impl));
    if (engine == NULL || impl == NULL) {
        free(engine);
        free(impl);
        return NULL;
    }
    engine->name        = "fake";
    engine->init        = fake_asr_init;
    engine->transcribe  = fake_asr_transcribe;
    engine->free_result = fake_asr_free_result;
    engine->destroy     = fake_asr_destroy;
    engine->impl        = impl;
    if (impl_out != NULL) {
        *impl_out = impl;
    }
    return engine;
}

/* ============================== 3. 事件捕获 ============================== */

typedef struct {
    int      partials;
    int      finals;
    uint64_t prev_seq;
    bool     seq_ok;
    int64_t  last_start_ms;
    int64_t  last_end_ms;
    uint64_t last_id;
    char     last_text[128];
    size_t   last_text_len;
    int64_t  first_final_start_ms;
    int64_t  first_final_end_ms;
} event_capture_t;

static void capture_event(void *ctx, const whispr_stream_event_t *ev)
{
    event_capture_t *c = (event_capture_t *)ctx;
    if (c->prev_seq != 0 && ev->seq <= c->prev_seq) {
        c->seq_ok = false;
    }
    c->prev_seq = ev->seq;

    if (ev->kind == WHISPR_STREAM_PARTIAL) {
        c->partials++;
    } else {
        if (c->finals == 0) {
            c->first_final_start_ms = ev->start_ms;
            c->first_final_end_ms   = ev->end_ms;
        }
        c->finals++;
    }
    c->last_start_ms = ev->start_ms;
    c->last_end_ms   = ev->end_ms;
    c->last_id       = ev->id;
    c->last_text_len = ev->text_len;
    snprintf(c->last_text, sizeof(c->last_text), "%s", ev->text != NULL ? ev->text : "");
}

/* ---- 音频生成 ---- */

static void fill_tone(float *buf, size_t n, double seconds_offset, float amplitude)
{
    for (size_t i = 0; i < n; i++) {
        double t = (double)(i + (size_t)(seconds_offset * WHISPR_SAMPLE_RATE))
                   / (double)WHISPR_SAMPLE_RATE;
        buf[i] = amplitude * (float)sin(2.0 * M_PI * 440.0 * t);
    }
}

static void fill_silence(float *buf, size_t n)
{
    memset(buf, 0, n * sizeof(float));
}

typedef struct {
    whispr_stream_t *stream;
    fake_asr_t      *asr;
    event_capture_t  cap;
} harness_t;

static harness_t *harness_new(const whispr_vad_config_t *vad_cfg,
                              const whispr_stream_tuning_t *tuning,
                              fake_vad_t *fake_vad)
{
    harness_t *h = (harness_t *)calloc(1, sizeof(*h));
    if (h == NULL) {
        return NULL;
    }
    h->cap.seq_ok = true;

    whispr_asr_engine_t *asr = fake_asr_create(&h->asr);
    if (asr == NULL) {
        free(h);
        return NULL;
    }

    fake_vad->threshold = 0.02;
    fake_vad->current   = false;

    whispr_vad_iface_t iface;
    iface.ctx      = fake_vad;
    iface.accept   = fake_vad_accept;
    iface.detected = fake_vad_detected;
    iface.clear    = fake_vad_noop;
    iface.drain    = fake_vad_noop;

    h->stream = whispr_stream_create(asr, &iface, vad_cfg);
    if (h->stream == NULL) {
        asr->destroy(asr);
        free(h);
        return NULL;
    }
    if (tuning != NULL) {
        whispr_stream_set_tuning(h->stream, tuning);
    }
    whispr_stream_set_event_fn(h->stream, capture_event, &h->cap);
    return h;
}

static void harness_free(harness_t *h)
{
    if (h == NULL) {
        return;
    }
    whispr_stream_destroy(h->stream);
    free(h);
}

static whispr_vad_config_t test_vad_config(void)
{
    whispr_vad_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.vad_threshold      = 0.5f;
    cfg.vad_min_silence_ms = 500;
    cfg.vad_min_speech_ms  = 250;
    cfg.vad_max_speech_ms  = 15000;
    cfg.window_ms          = 1250;
    cfg.keep_tail_words    = true;
    return cfg;
}

static void feed_tone(whispr_stream_t *stream, double seconds, float amplitude)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE);
    for (size_t done = 0; done < total; done += CHUNK) {
        size_t n = (total - done) < CHUNK ? (total - done) : CHUNK;
        double offset = (double)done / WHISPR_SAMPLE_RATE;
        fill_tone(buf, n, offset, amplitude);
        (void)whispr_stream_feed(stream, buf, n);
    }
}

static void feed_silence(whispr_stream_t *stream, double seconds)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    fill_silence(buf, CHUNK);
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE);
    for (size_t done = 0; done < total; done += CHUNK) {
        size_t n = (total - done) < CHUNK ? (total - done) : CHUNK;
        (void)whispr_stream_feed(stream, buf, n);
    }
}

/* ============================== 4. 状态机用例 ============================== */

static void test_stream_partial_and_final(void)
{
    whispr_vad_config_t vcfg = test_vad_config();
    fake_vad_t fake_vad;
    memset(&fake_vad, 0, sizeof(fake_vad));

    harness_t *h = harness_new(&vcfg, NULL, &fake_vad);
    CHECK(h != NULL);
    if (h == NULL) {
        return;
    }

    /* 2 秒语音：应该有 partial（0.9 s 节流），但还没有 final */
    feed_tone(h->stream, 2.0, 0.5f);
    CHECK(h->cap.partials >= 1);
    CHECK_EQ_INT(h->cap.finals, 0);
    CHECK_EQ_INT(whispr_stream_pending_samples(h->stream) > 0, 1);

    /* 0.6 秒静音（> min_silence 500 ms）：本句定稿 */
    feed_silence(h->stream, 0.6);
    CHECK_EQ_INT(h->cap.finals, 1);
    /* pre-roll 从第一个窗口计入，句首近似 0 */
    CHECK_NEAR(h->cap.last_start_ms, 0.0, 60.0);
    /* 有效语音结束在 2.0 s 附近（允许一个 32 ms 窗口的量化误差） */
    CHECK_NEAR(h->cap.last_end_ms, 2000.0, 60.0);
    /* final 的文本里带着送进 ASR 的样点数：
     * 有效语音 2 s @16k = 32000，加上句首静音垫 300 ms 与句尾余量 100 ms */
    CHECK_EQ_INT(h->cap.last_text_len > 0, 1);
    CHECK(strncmp(h->cap.last_text, "samples=", 8) == 0);
    {
        long voiced = 32000;
        long pad    = (long)WHISPR_STREAM_ASR_HEAD_PAD_MS * WHISPR_SAMPLE_RATE / 1000;
        long tail   = (long)WHISPR_STREAM_ASR_TAIL_MS * WHISPR_SAMPLE_RATE / 1000;
        long samples = strtol(h->cap.last_text + 8, NULL, 10);
        CHECK(samples >= voiced + pad - 1024);
        CHECK(samples <= voiced + pad + tail + 1024);
    }
    /* 每次 transcribe 的结果都还回去了 */
    CHECK_EQ_INT(h->asr->frees, h->asr->calls);
    CHECK(h->cap.seq_ok);

    /* 静音继续喂：不应再产生 final（缓冲里只保留尾部 pre-roll） */
    feed_silence(h->stream, 1.0);
    CHECK_EQ_INT(h->cap.finals, 1);
    CHECK(whispr_stream_pending_samples(h->stream)
          <= (size_t)WHISPR_STREAM_PRE_ROLL_MS * WHISPR_SAMPLE_RATE / 1000
             + WHISPR_VAD_WINDOW_SAMPLES);

    harness_free(h);
}

static void test_stream_max_window_force_split(void)
{
    whispr_vad_config_t vcfg = test_vad_config();
    vcfg.vad_max_speech_ms = 3000;   /* 缩短到 3 s 便于测试 */

    fake_vad_t fake_vad;
    memset(&fake_vad, 0, sizeof(fake_vad));

    harness_t *h = harness_new(&vcfg, NULL, &fake_vad);
    CHECK(h != NULL);
    if (h == NULL) {
        return;
    }

    /* 连续 7 秒语音（中间没有静音）：必须被 3 秒上限切成多句 */
    feed_tone(h->stream, 7.0, 0.5f);
    CHECK(h->cap.finals >= 2);
    /* 第一句的跨度就是 max_speech（3 s） */
    CHECK_NEAR((double)(h->cap.first_final_end_ms - h->cap.first_final_start_ms),
               3000.0, 80.0);
    /* 句子首尾相接，不重叠 */
    CHECK(h->cap.first_final_end_ms <= h->cap.last_end_ms);
    CHECK(h->cap.seq_ok);

    harness_free(h);
}

static void test_stream_flush_and_short_noise(void)
{
    whispr_vad_config_t vcfg = test_vad_config();
    fake_vad_t fake_vad;
    memset(&fake_vad, 0, sizeof(fake_vad));

    harness_t *h = harness_new(&vcfg, NULL, &fake_vad);
    CHECK(h != NULL);
    if (h == NULL) {
        return;
    }

    /* 1) 太短的“语音”（150 ms < min_speech 250 ms）应被丢弃 */
    feed_tone(h->stream, 0.15, 0.5f);
    feed_silence(h->stream, 0.6);
    CHECK_EQ_INT(h->cap.finals, 0);

    /* 2) 正常一句 + pause 语义的 flush：必须立刻定稿 */
    feed_tone(h->stream, 1.0, 0.5f);
    CHECK_EQ_INT(h->cap.finals, 0);
    CHECK_EQ_INT(whispr_stream_flush(h->stream), WHISPR_OK);
    CHECK_EQ_INT(h->cap.finals, 1);
    CHECK_NEAR(h->cap.last_end_ms, 1750.0, 80.0);  /* 150 + 600 + 1000 ms */
    /* 定稿后当前句清零，只剩尾部 pre-roll 作为下一句的句首缓冲 */
    CHECK(whispr_stream_pending_samples(h->stream)
          <= (size_t)WHISPR_STREAM_PRE_ROLL_MS * WHISPR_SAMPLE_RATE / 1000
             + WHISPR_VAD_WINDOW_SAMPLES);

    /* 3) flush 之后再 flush 是空操作 */
    CHECK_EQ_INT(whispr_stream_flush(h->stream), WHISPR_OK);
    CHECK_EQ_INT(h->cap.finals, 1);

    /* 4) reset 丢弃当前句，不产生事件 */
    feed_tone(h->stream, 1.0, 0.5f);
    CHECK(whispr_stream_pending_samples(h->stream)
          > (size_t)WHISPR_STREAM_PRE_ROLL_MS * WHISPR_SAMPLE_RATE / 1000 / 2);
    whispr_stream_reset(h->stream);
    CHECK_EQ_INT(h->cap.finals, 1);
    CHECK_EQ_INT(whispr_stream_pending_samples(h->stream), 0);

    /* 5) 结果释放计数守恒（没有泄漏） */
    CHECK_EQ_INT(h->asr->frees, h->asr->calls);

    harness_free(h);
}

/* ---- 并发回归：feed（采集消费线程）与 flush（事件线程）不能竞争 ---- */
typedef struct {
    pthread_mutex_t mtx;
    int             finals;
    int             partials;
    int             empty_text;
} mt_cap_t;

static void mt_capture_event(void *ctx, const whispr_stream_event_t *ev)
{
    mt_cap_t *c = (mt_cap_t *)ctx;
    if (ev == NULL) {
        return;
    }
    pthread_mutex_lock(&c->mtx);
    if (ev->kind == WHISPR_STREAM_FINAL) {
        c->finals++;
    } else {
        c->partials++;
    }
    if (ev->text == NULL || ev->text_len == 0) {
        c->empty_text++;
    }
    pthread_mutex_unlock(&c->mtx);
}

typedef struct {
    whispr_stream_t *stream;
    _Atomic bool     stop;
    int              rounds;
} mt_feed_arg_t;

static void *mt_feed_thread(void *arg)
{
    mt_feed_arg_t *a = (mt_feed_arg_t *)arg;
    enum { CHUNK = 320 };
    float buf[CHUNK];
    double offset = 0.0;
    while (!atomic_load_explicit(&a->stop, memory_order_acquire)) {
        fill_tone(buf, CHUNK, offset, 0.5f);
        offset += (double)CHUNK / WHISPR_SAMPLE_RATE;
        (void)whispr_stream_feed(a->stream, buf, CHUNK);
        a->rounds++;
    }
    return NULL;
}

/*
 * pause 路径的回归：以前 pause 在事件线程上直接 flush，而采集消费线程可能
 * 正处在 whispr_stream_feed() 里（stream_append 的 realloc + sherpa recognizer
 * 推理），与 flush 并发导致 UAF / 崩溃。现在 streaming 内部用互斥锁串行化，
 * 本用例让一个线程持续 feed、主线程高频 flush，在 ASan 下必须零报错且
 * 状态自洽（事件非空、结果释放守恒）。
 */
static void test_stream_concurrent_flush(void)
{
    whispr_vad_config_t vcfg = test_vad_config();
    fake_vad_t fake_vad;
    memset(&fake_vad, 0, sizeof(fake_vad));
    fake_vad.threshold = 0.02;

    fake_asr_t *asr_impl = NULL;
    whispr_asr_engine_t *asr = fake_asr_create(&asr_impl);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }

    whispr_vad_iface_t iface;
    iface.ctx      = &fake_vad;
    iface.accept   = fake_vad_accept;
    iface.detected = fake_vad_detected;
    iface.clear    = fake_vad_noop;
    iface.drain    = fake_vad_noop;

    whispr_stream_t *stream = whispr_stream_create(asr, &iface, &vcfg);
    CHECK(stream != NULL);
    if (stream == NULL) {
        asr->destroy(asr);
        return;
    }

    mt_cap_t cap;
    memset(&cap, 0, sizeof(cap));
    CHECK_EQ_INT(pthread_mutex_init(&cap.mtx, NULL), 0);
    whispr_stream_set_event_fn(stream, mt_capture_event, &cap);

    /* 让假 ASR 慢下来：flush 侧的读会持续几毫秒，足以和 feed 的 realloc 重叠 */
    asr_impl->delay_us = 4000;

    mt_feed_arg_t arg;
    memset(&arg, 0, sizeof(arg));
    arg.stream = stream;
    atomic_init(&arg.stop, false);

    pthread_t feeder;
    CHECK_EQ_INT(pthread_create(&feeder, NULL, mt_feed_thread, &arg), 0);

    /* 主线程扮演事件线程：高频 flush，与 feed 抢同一份句缓冲/recognizer */
    struct timespec nap = { 0, 3 * 1000 * 1000 };
    for (int i = 0; i < 60; i++) {
        CHECK_EQ_INT(whispr_stream_flush(stream), WHISPR_OK);
        nanosleep(&nap, NULL);
    }

    atomic_store_explicit(&arg.stop, true, memory_order_release);
    pthread_join(feeder, NULL);

    CHECK_EQ_INT(whispr_stream_flush(stream), WHISPR_OK);
    CHECK(arg.rounds > 0);
    CHECK(cap.finals + cap.partials > 0);
    CHECK_EQ_INT(cap.empty_text, 0);
    /* 关键断言：flush 与 feed 从未同时在 transcribe 里（锁生效 + 不可重入） */
    CHECK_EQ_INT(atomic_load(&asr_impl->max_inflight), 1);
    CHECK_EQ_INT(atomic_load(&asr_impl->inflight), 0);
    CHECK_EQ_INT(asr_impl->frees, asr_impl->calls);

    whispr_stream_destroy(stream);
    pthread_mutex_destroy(&cap.mtx);
    asr->destroy(asr);
}

static void test_stream_partial_cadence(void)
{
    whispr_vad_config_t vcfg = test_vad_config();
    whispr_stream_tuning_t tuning;
    memset(&tuning, 0, sizeof(tuning));
    tuning.partial_interval_ms = 500;
    tuning.min_partial_ms      = 200;

    fake_vad_t fake_vad;
    memset(&fake_vad, 0, sizeof(fake_vad));

    harness_t *h = harness_new(&vcfg, &tuning, &fake_vad);
    CHECK(h != NULL);
    if (h == NULL) {
        return;
    }

    feed_tone(h->stream, 3.0, 0.5f);
    /* 3 秒 / 0.5 秒间隔 ~= 6 次，给一点余量 */
    CHECK(h->cap.partials >= 4);
    CHECK(h->cap.partials <= 8);
    CHECK_EQ_INT(h->cap.finals, 0);
    CHECK(h->cap.seq_ok);
    /* partial 的 id 在同一句内保持不变 */
    CHECK_EQ_INT(h->cap.last_id, 0);

    harness_free(h);
}

/* ============================== 5. 文本清洗 ============================== */

static void test_clean_text(void)
{
    char out[WHISPR_ASR_TEXT_MAX];

    whispr_asr_clean_text("<|zh|><|NEUTRAL|><|Speech|><|woitn|>你好，今天我们聊 Emacs。",
                          out, sizeof(out));
    CHECK(strcmp(out, "你好，今天我们聊 Emacs。") == 0);

    /* ▁ -> 空格，并且折叠连续空白 */
    whispr_asr_clean_text("\xe2\x96\x81hello\xe2\x96\x81\xe2\x96\x81world  ",
                          out, sizeof(out));
    CHECK(strcmp(out, "hello world") == 0);

    /* 前导/尾随空白与前导标签组合 */
    whispr_asr_clean_text("  <|en|>  core audio  mixing \t", out, sizeof(out));
    CHECK(strcmp(out, "core audio mixing") == 0);

    /* 残缺标签：只吃掉 '<'，其余保留 */
    whispr_asr_clean_text("<|zh 乱码", out, sizeof(out));
    CHECK(strcmp(out, "|zh 乱码") == 0);

    /* FireRedASR-2 静音特殊 token：含/不含空格都要剥掉，正常 "< b" 保留 */
    whispr_asr_clean_text("< sil >", out, sizeof(out));
    CHECK_EQ_INT(strlen(out), 0);
    whispr_asr_clean_text("你好< sil >世界", out, sizeof(out));
    CHECK(strcmp(out, "你好世界") == 0);
    whispr_asr_clean_text("<sil> 测试 <UNK>", out, sizeof(out));
    CHECK(strcmp(out, "测试") == 0);
    whispr_asr_clean_text("x < y", out, sizeof(out));
    CHECK(strcmp(out, "x < y") == 0);

    CHECK_EQ_INT(whispr_asr_clean_text("", out, sizeof(out)), 0);
    CHECK_EQ_INT(whispr_asr_clean_text(NULL, out, sizeof(out)), 0);

    /* 截断保护：cap 很小时不能写越界 */
    char tiny[8];
    memset(tiny, 0x7f, sizeof(tiny));
    whispr_asr_clean_text("一二三四五六七八九十", tiny, sizeof(tiny));
    CHECK(strlen(tiny) <= sizeof(tiny) - 1);
}

/* ============================== 6. 端到端离线 WAV ============================== */

static char *find_wav_path(void)
{
    static char path[WHISPR_PATH_MAX];
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *dir = (env != NULL && env[0] != '\0') ? env : "~/.whispr/models";

    char base[WHISPR_PATH_MAX];
    if (whispr_expand_path(dir, base, sizeof(base)) != WHISPR_OK) {
        return NULL;
    }
    snprintf(path, sizeof(path), "%s/sense-voice/test_wavs/zh.wav", base);
    if (access(path, R_OK) != 0) {
        return NULL;
    }
    return path;
}

static bool model_files_present(void)
{
    char vad[WHISPR_PATH_MAX];
    char model[WHISPR_PATH_MAX];
    char tokens[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/models/silero_vad.onnx", vad, sizeof(vad)) != WHISPR_OK
        || whispr_expand_path("~/.whispr/models/sense-voice/model.int8.onnx", model,
                              sizeof(model)) != WHISPR_OK
        || whispr_expand_path("~/.whispr/models/sense-voice/tokens.txt", tokens,
                              sizeof(tokens)) != WHISPR_OK) {
        return false;
    }
    return access(vad, R_OK) == 0 && access(model, R_OK) == 0 && access(tokens, R_OK) == 0;
}

static void test_end_to_end_wav(void)
{
    if (!model_files_present()) {
        printf("  skip: 缺少 ~/.whispr/models 下的 Silero/SenseVoice 模型"
               "（先跑 bash scripts/fetch-models.sh）\n");
        return;
    }
    char *wav_path = find_wav_path();
    if (wav_path == NULL) {
        printf("  skip: 找不到 sense-voice/test_wavs/zh.wav\n");
        return;
    }

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);

    whispr_asr_engine_t *asr = whispr_asr_engine_create(WHISPR_ENGINE_SENSEVOICE);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }
    CHECK_EQ_INT(asr->init(asr, &cfg), WHISPR_OK);

    whispr_vad_t *vad = whispr_vad_create(&cfg.vad, cfg.vad_model_path, WHISPR_SAMPLE_RATE);
    CHECK(vad != NULL);
    if (vad == NULL) {
        asr->destroy(asr);
        return;
    }
    whispr_vad_iface_t iface = whispr_vad_iface(vad);

    whispr_stream_t *stream = whispr_stream_create(asr, &iface, &cfg.vad);
    CHECK(stream != NULL);
    if (stream == NULL) {
        whispr_vad_destroy(vad);
        asr->destroy(asr);
        return;
    }

    event_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.seq_ok = true;
    whispr_stream_set_event_fn(stream, capture_event, &cap);

    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm       = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder decoder;
    CHECK_EQ_INT(ma_decoder_init_file(wav_path, &dcfg, &decoder), MA_SUCCESS);

    enum { CHUNK = 1600 };
    float buf[CHUNK];
    uint64_t total = 0;
    for (;;) {
        ma_uint64 got = 0;
        ma_result mr = ma_decoder_read_pcm_frames(&decoder, buf, CHUNK, &got);
        if (got == 0) {
            break;
        }
        (void)whispr_stream_feed(stream, buf, (size_t)got);
        total += got;
        if (mr != MA_SUCCESS && mr != MA_AT_END) {
            break;
        }
    }
    (void)whispr_stream_flush(stream);
    ma_decoder_uninit(&decoder);

    printf("  zh.wav: %llu 帧, final=%d, partial=%d, 末句 [%.2fs, %.2fs]: %s\n",
           (unsigned long long)total, cap.finals, cap.partials,
           (double)cap.first_final_start_ms / 1000.0,
           (double)cap.last_end_ms / 1000.0,
           cap.last_text);

    CHECK(total > 0);
    CHECK(cap.finals >= 1);
    CHECK(cap.last_text_len >= 2);        /* 至少识别出了点东西 */
    CHECK(cap.seq_ok);

    whispr_stream_destroy(stream);
    whispr_vad_destroy(vad);
    asr->destroy(asr);
}

/* ============================== main ============================== */

int main(void)
{
    printf("test_core_pipeline\n");

    printf(" [1/7] ringbuf 基础 + 溢出保护\n");
    test_ringbuf_basics();

    printf(" [2/7] ringbuf SPSC 并发读写\n");
    test_ringbuf_concurrency();

    printf(" [3/7] streaming: partial / 静音切句 / 时间戳\n");
    test_stream_partial_and_final();

    printf(" [4/7] streaming: 15s 硬上限 / flush / 短噪声\n");
    test_stream_max_window_force_split();
    test_stream_flush_and_short_noise();

    printf(" [5/7] streaming: 并发 feed/flush（pause 路径回归）\n");
    test_stream_concurrent_flush();

    printf(" [6/7] partial 节流 + 文本清洗\n");
    test_stream_partial_cadence();
    test_clean_text();

    printf(" [7/7] 端到端离线 WAV 转写（真实 VAD + SenseVoice）\n");
    test_end_to_end_wav();

    if (g_failures != 0) {
        printf("\n%d/%d 项失败\n", g_failures, g_checks);
        return 1;
    }
    printf("\n全部 %d 项检查通过\n", g_checks);
    return 0;
}
