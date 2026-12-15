/*
 * test_v2_streaming_online.c -- V2-2 真流式 480 ms 中英预览引擎单测
 *
 * 加载真实 ~/.whispr/models/streaming-zh-en/ Zipformer transducer，
 * 把 ~/.whispr/audio/20261215_102114.wav 的 15 秒真实会议切片按 20 ms
 * 块逐块喂入 whispr_online_asr_accept：
 *   - 必须产出多次递增的中英预览文本，且不含韩文/西里尔字符；
 *   - 15 秒音频真流式增量解码总耗时 < 5 秒（RTF << 0.4）；
 *   - reset 后可干净解码第二段音频；
 *   - 每次 GetOnlineStreamResult 都被销毁，ASan 下零泄漏。
 *
 * 模型或真实录音缺失时打印 skip，保持离线 CI 友好。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "asr_engine.h"
#include "miniaudio.h"
#include "online_asr.h"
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

static void models_dir(char *out, size_t cap)
{
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *dir = (env != NULL && env[0] != '\0') ? env : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(dir, out, cap) != WHISPR_OK) {
        out[0] = '\0';
    }
}

/* 解码真实会议录音的 [offset_sec, offset_sec + len_sec) 为 16k mono f32 */
static float *decode_wav_slice(const char *wav, double offset_sec, double len_sec,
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
    if (ma_decoder_seek_to_pcm_frame(&dec, skip) != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return NULL;
    }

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

static unsigned utf8_next(const char *s, size_t *i, size_t n)
{
    unsigned char c = (unsigned char)s[*i];
    if (c < 0x80) {
        (*i)++;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && *i + 1 < n) {
        unsigned cp = ((unsigned)(c & 0x1F) << 6)
                      | ((unsigned char)s[*i + 1] & 0x3F);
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

static void analyze_text(const char *text, bool *has_hangul_cyrillic,
                         bool *has_cjk, bool *has_ascii_alpha)
{
    bool bad_script = false;
    bool cjk = false;
    bool alpha = false;
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        unsigned cp = utf8_next(text, &i, n);
        if ((cp >= 0xAC00 && cp <= 0xD7A3)     /* Hangul 音节 */
            || (cp >= 0x1100 && cp <= 0x11FF)  /* Hangul Jamo */
            || (cp >= 0x3130 && cp <= 0x318F)  /* Hangul 兼容 Jamo */
            || (cp >= 0x0400 && cp <= 0x04FF)) {
            bad_script = true;
        }
        if (cp >= 0x4E00 && cp <= 0x9FFF) {
            cjk = true;
        }
        if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) {
            alpha = true;
        }
    }
    if (has_hangul_cyrillic != NULL) {
        *has_hangul_cyrillic = bad_script;
    }
    if (has_cjk != NULL) {
        *has_cjk = cjk;
    }
    if (has_ascii_alpha != NULL) {
        *has_ascii_alpha = alpha;
    }
}

typedef struct {
    int    changes;
    int    len_increases;
    size_t max_len;
    bool   bad_script;
    char   first_text[WHISPR_ASR_TEXT_MAX];
    char   last_text[WHISPR_ASR_TEXT_MAX];
} run_stats_t;

static void feed_chunks(whispr_online_asr_t *online, const float *audio, size_t n,
                        run_stats_t *st)
{
    memset(st, 0, sizeof(*st));
    char out[WHISPR_ASR_TEXT_MAX];
    size_t chunk = WHISPR_FRAME_SAMPLES;   /* 20 ms @ 16 kHz = 320 */
    for (size_t done = 0; done < n; done += chunk) {
        size_t cur = (n - done < chunk) ? (n - done) : chunk;
        out[0] = '\0';
        bool changed = whispr_online_asr_accept(online, audio + done, cur,
                                                out, sizeof(out));
        size_t len = strlen(out);
        bool bad = false;
        analyze_text(out, &bad, NULL, NULL);
        if (bad) {
            st->bad_script = true;
        }
        if (changed) {
            st->changes++;
            if (len > st->max_len) {
                st->len_increases++;
                st->max_len = len;
            }
            if (st->first_text[0] == '\0' && len > 0) {
                snprintf(st->first_text, sizeof(st->first_text), "%s", out);
            }
            snprintf(st->last_text, sizeof(st->last_text), "%s", out);
        }
    }
}

int main(void)
{
    printf("test_v2_streaming_online\n");

    char mdir[WHISPR_PATH_MAX];
    models_dir(mdir, sizeof(mdir));
    if (mdir[0] == '\0') {
        printf("  skip: 无法解析模型目录\n");
        return 0;
    }
    char sdir[WHISPR_PATH_MAX];
    snprintf(sdir, sizeof(sdir), "%s/streaming-zh-en", mdir);
    if (access(sdir, R_OK | X_OK) != 0) {
        printf("  skip: 没有 %s（bash scripts/fetch-models.sh --v2）\n", sdir);
        return 0;
    }

    char wav[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/audio/20261215_102114.wav", wav, sizeof(wav))
            != WHISPR_OK
        || access(wav, R_OK) != 0) {
        printf("  skip: 找不到真实会议录音 ~/.whispr/audio/20261215_102114.wav\n");
        return 0;
    }

    const double slice_offset = 10.0;
    const double slice_secs   = 15.0;
    size_t n1 = 0;
    float *audio1 = decode_wav_slice(wav, slice_offset, slice_secs, &n1);
    CHECK(audio1 != NULL);
    if (audio1 == NULL) {
        return 1;
    }
    double audio_secs = (double)n1 / (double)WHISPR_SAMPLE_RATE;

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.models_dir, sizeof(cfg.models_dir), "%s", mdir);
    cfg.hotwords_file[0] = '\0';

    whispr_online_asr_t *online = whispr_online_asr_create(&cfg);
    CHECK(online != NULL);
    if (online == NULL) {
        free(audio1);
        return 1;
    }

    /* ---- 1. 15 秒真实音频真流式增量解码 ---- */
    run_stats_t st;
    double t0 = now_seconds();
    feed_chunks(online, audio1, n1, &st);
    double elapsed = now_seconds() - t0;
    double rtf = elapsed / audio_secs;

    printf("  streaming(%.1fs): %.3f s  RTF=%.3f  changes=%d len_inc=%d final_len=%zu\n",
           audio_secs, elapsed, rtf, st.changes, st.len_increases, st.max_len);
    printf("  preview: \"%s\"\n", st.last_text);

    CHECK_EQ_INT(st.bad_script, 0);
    CHECK(st.changes >= 2);
    CHECK(st.len_increases >= 2);
    CHECK(st.max_len > 0);
    CHECK(strlen(st.last_text) >= strlen(st.first_text));
    CHECK(elapsed < 5.0);
    CHECK(rtf < 0.4);

    bool bad = false, has_cjk = false, has_alpha = false;
    analyze_text(st.last_text, &bad, &has_cjk, &has_alpha);
    CHECK_EQ_INT(bad, 0);
    CHECK(has_cjk);
    CHECK(has_alpha);

    /* ---- 2. reset 后干净解码第二段音频 ---- */
    whispr_online_asr_reset(online);

    /* reset 清空“上次文本”：空输入不会误报变化 */
    {
        char empty_out[64];
        CHECK(!whispr_online_asr_accept(online, audio1, 0, empty_out,
                                        sizeof(empty_out)));
        CHECK_EQ_INT((int)strlen(empty_out), 0);
    }

    size_t n2 = 0;
    float *audio2 = decode_wav_slice(wav, 30.0, 5.0, &n2);
    CHECK(audio2 != NULL);
    if (audio2 != NULL) {
        run_stats_t st2;
        double t2 = now_seconds();
        feed_chunks(online, audio2, n2, &st2);
        double elapsed2 = now_seconds() - t2;
        printf("  reset+second(%.1fs): %.3f s  changes=%d final_len=%zu\n",
               (double)n2 / WHISPR_SAMPLE_RATE, elapsed2,
               st2.changes, st2.max_len);
        printf("  preview2: \"%s\"\n", st2.last_text);

        CHECK_EQ_INT(st2.bad_script, 0);
        CHECK(st2.changes >= 1);
        CHECK(st2.max_len > 0);
        CHECK(elapsed2 < 5.0);
        free(audio2);
    }

    whispr_online_asr_destroy(online);

    /* ---- 3. hotwords_file 缺失/不可读必须安全回退 greedy_search ---- */
    {
        char missing_hw[WHISPR_PATH_MAX];
        snprintf(missing_hw, sizeof(missing_hw),
                 "/tmp/whispr-no-such-hotwords-%ld.txt", (long)getpid());
        whispr_config_t hcfg = cfg;
        snprintf(hcfg.hotwords_file, sizeof(hcfg.hotwords_file), "%s",
                 missing_hw);
        whispr_online_asr_t *fb = whispr_online_asr_create(&hcfg);
        CHECK(fb != NULL);
        if (fb != NULL) {
            char out[WHISPR_ASR_TEXT_MAX];
            bool ok = false;
            for (size_t off = 0; off < n1 && !ok; off += WHISPR_FRAME_SAMPLES) {
                size_t cur = (n1 - off < WHISPR_FRAME_SAMPLES)
                                 ? (n1 - off)
                                 : WHISPR_FRAME_SAMPLES;
                out[0] = '\0';
                if (whispr_online_asr_accept(fb, audio1 + off, cur, out,
                                             sizeof(out))) {
                    ok = true;
                }
            }
            CHECK(ok);
            whispr_online_asr_destroy(fb);
        }

        char unreadable_hw[] = "/tmp/whispr-hw-XXXXXX";
        int fd = mkstemp(unreadable_hw);
        CHECK(fd >= 0);
        if (fd >= 0) {
            const char *content = "测试 1.0\n";
            (void)write(fd, content, strlen(content));
            close(fd);
            (void)chmod(unreadable_hw, 0);
            if (access(unreadable_hw, R_OK) != 0) {
                whispr_config_t ucfg = cfg;
                snprintf(ucfg.hotwords_file, sizeof(ucfg.hotwords_file), "%s",
                         unreadable_hw);
                whispr_online_asr_t *ufb = whispr_online_asr_create(&ucfg);
                CHECK(ufb != NULL);
                if (ufb != NULL) {
                    whispr_online_asr_destroy(ufb);
                }
            }
            (void)chmod(unreadable_hw, 0600);
            unlink(unreadable_hw);
        }

        /* 目录不是普通文件，也应按缺失热词回退 */
        whispr_config_t dcfg = cfg;
        snprintf(dcfg.hotwords_file, sizeof(dcfg.hotwords_file), "/tmp");
        whispr_online_asr_t *dfb = whispr_online_asr_create(&dcfg);
        CHECK(dfb != NULL);
        if (dfb != NULL) {
            whispr_online_asr_destroy(dfb);
        }

        /* 含 # 注释、空行、冒号、GLM 5.4 的用户热词文件绝不能导致 sherpa-onnx SIGABRT */
        char noisy_hw[] = "/tmp/whispr-hw-noisy-XXXXXX";
        int nfd = mkstemp(noisy_hw);
        CHECK(nfd >= 0);
        if (nfd >= 0) {
            const char *noisy =
                "# comment line\n"
                "\n"
                "千问, DeepSeek、Emacs\n"
                "GLM 5.4 # inline comment\n"
                "foo:bar\n"
                "对公转账\n";
            (void)write(nfd, noisy, strlen(noisy));
            close(nfd);
            whispr_config_t ncfg = cfg;
            snprintf(ncfg.hotwords_file, sizeof(ncfg.hotwords_file), "%s", noisy_hw);
            whispr_online_asr_t *nfb = whispr_online_asr_create(&ncfg);
            CHECK(nfb != NULL);
            if (nfb != NULL) {
                char out[WHISPR_ASR_TEXT_MAX];
                out[0] = '\0';
                (void)whispr_online_asr_accept(nfb, audio1,
                                               n1 < 16000 ? n1 : 16000,
                                               out, sizeof(out));
                whispr_online_asr_destroy(nfb);
            }
            unlink(noisy_hw);
        }
    }

    free(audio1);

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
