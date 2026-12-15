/*
 * test_v2_firered.c -- V2-3 FireRedASR-2 + CT-Transformer 定稿引擎单测
 *
 * 1. 直接验证 CT-Transformer 标点模型加载/恢复/释放（重复 create/destroy
 *    无泄漏；NULL 句柄优雅降级原样返回）。
 * 2. 直接验证 FireRedASR-2 INT8 引擎加载、transcribe、free_result、destroy。
 * 3. 端到端通过 `whisper-core --stdio` 用 engine="firered" 转写真实会议录音
 *    ~/.whispr/audio/20261215_102114.wav 切出的 30 秒片段（150–180s 与
 *    375–405s）：打印耗时与识别结果，断言耗时远小于 15 秒、产出有效带
 *    标点中文文本、零韩文/零俄文（西里尔）字符。
 *
 * 模型或真实录音缺失时打印 skip，保持离线 CI 友好。
 */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <mach-o/dyld.h>

#include "asr_engine.h"
#include "miniaudio.h"
#include "punct.h"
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

typedef struct {
    bool has_cjk;
    bool has_punct;
    bool has_sentence_punct;
    bool bad_script;     /* 韩文 / 西里尔 */
    size_t cp_count;
} text_stats_t;

static text_stats_t analyze_text(const char *text)
{
    text_stats_t st;
    memset(&st, 0, sizeof(st));
    if (text == NULL) {
        return st;
    }
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        unsigned cp = utf8_next(text, &i, n);
        st.cp_count++;
        if ((cp >= 0xAC00 && cp <= 0xD7A3)     /* Hangul 音节 */
            || (cp >= 0x1100 && cp <= 0x11FF)  /* Hangul Jamo */
            || (cp >= 0x3130 && cp <= 0x318F)  /* Hangul 兼容 Jamo */
            || (cp >= 0x0400 && cp <= 0x04FF)) {
            st.bad_script = true;
        }
        if (cp >= 0x4E00 && cp <= 0x9FFF) {
            st.has_cjk = true;
        }
        if (cp == 0x3002 || cp == 0xFF0C || cp == 0xFF01 || cp == 0xFF1F
            || cp == 0x3001 || cp == 0xFF1A || cp == 0xFF1B
            || cp == ',' || cp == '.' || cp == '!' || cp == '?'
            || cp == ';' || cp == ':') {
            st.has_punct = true;
        }
        if (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F
            || cp == '.' || cp == '!' || cp == '?') {
            st.has_sentence_punct = true;
        }
    }
    return st;
}

/* ==================== 1. CT-Transformer 标点 ==================== */

static void test_punct_ct(const char *mdir)
{
    printf(" [1/3] CT-Transformer 中英标点加载/恢复/释放\n");

    /* NULL 句柄必须原样返回输入 */
    {
        char out[256];
        CHECK_EQ_INT(whispr_punct_add(NULL, "你好世界", out, sizeof(out)),
                     WHISPR_OK);
        CHECK(strcmp(out, "你好世界") == 0);
    }

    /* 重复加载/释放，ASan 下验证无泄漏 */
    for (int pass = 0; pass < 2; pass++) {
        whispr_punct_t *p = whispr_punct_create(mdir);
        CHECK(p != NULL);
        CHECK(whispr_punct_loaded(p));
        if (p == NULL) {
            continue;
        }
        char out[512];
        CHECK_EQ_INT(whispr_punct_add(p, "今天天气不错我们去公园散步吧",
                                      out, sizeof(out)),
                     WHISPR_OK);
        text_stats_t st = analyze_text(out);
        printf("  pass%d: \"%s\" (len=%zu punct=%d)\n",
               pass, out, strlen(out), (int)st.has_punct);
        CHECK(strlen(out) > 0);
        CHECK(st.has_punct);
        whispr_punct_destroy(p);
    }
}

/* ==================== 2. FireRedASR-2 引擎 ==================== */

static float *decode_wav(const char *wav, size_t max_seconds, size_t *out_n)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder dec;
    if (ma_decoder_init_file(wav, &dcfg, &dec) != MA_SUCCESS) {
        return NULL;
    }
    ma_uint64 want = (ma_uint64)(max_seconds * WHISPR_SAMPLE_RATE);
    float *buf = (float *)malloc((size_t)want * sizeof(float));
    if (buf == NULL) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    ma_uint64 got = 0;
    (void)ma_decoder_read_pcm_frames(&dec, buf, want, &got);
    ma_decoder_uninit(&dec);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    *out_n = (size_t)got;
    return buf;
}

static void test_firered_engine_direct(const char *mdir)
{
    printf(" [2/3] FireRedASR-2 引擎直接加载/转写/释放\n");

    char wav[WHISPR_PATH_MAX];
    snprintf(wav, sizeof(wav), "%s/firered-asr2/test_wavs/0.wav", mdir);
    if (access(wav, R_OK) != 0) {
        snprintf(wav, sizeof(wav), "%s/firered-asr2/test_wavs/1.wav", mdir);
    }
    if (access(wav, R_OK) != 0) {
        printf("  skip: 没有 firered-asr2/test_wavs 示例音频\n");
        return;
    }

    size_t n = 0;
    float *audio = decode_wav(wav, 10, &n);
    CHECK(audio != NULL);
    if (audio == NULL) {
        return;
    }

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.models_dir, sizeof(cfg.models_dir), "%s", mdir);

    whispr_asr_engine_t *asr = whispr_asr_engine_create(WHISPR_ENGINE_FIRERED);
    CHECK(asr != NULL);
    if (asr != NULL) {
        CHECK(asr->name != NULL && strcmp(asr->name, "firered") == 0);
        double t0 = now_seconds();
        whispr_error_t rc = asr->init(asr, &cfg);
        double t1 = now_seconds();
        CHECK_EQ_INT(rc, WHISPR_OK);
        if (rc == WHISPR_OK) {
            whispr_asr_result_t res;
            whispr_asr_result_init(&res);
            double t2 = now_seconds();
            rc = asr->transcribe(asr, audio, n, WHISPR_SAMPLE_RATE, &res);
            double t3 = now_seconds();
            CHECK_EQ_INT(rc, WHISPR_OK);
            CHECK(res.text != NULL && res.len > 0);
            if (res.text != NULL) {
                text_stats_t st = analyze_text(res.text);
                printf("  direct: init=%.2fs transcribe=%.2fs text=\"%s\"\n",
                       t1 - t0, t3 - t2, res.text);
                CHECK(st.has_cjk);
                CHECK_EQ_INT(st.bad_script, 0);
            }
            asr->free_result(asr, &res);
            CHECK(res.text == NULL);
        }
        asr->destroy(asr);
    }
    free(audio);
}

/* ==================== 3. --stdio 端到端 ==================== */

static bool sibling_binary(const char *name, char *out, size_t cap)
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

/* 把 src 录音的 [offset_sec, offset_sec + len_sec) 写成 16k mono f32 WAV */
static bool write_wav_slice(const char *src, double offset_sec, double len_sec,
                            const char *dst)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;
    ma_decoder dec;
    if (ma_decoder_init_file(src, &dcfg, &dec) != MA_SUCCESS) {
        return false;
    }
    ma_uint64 skip = (ma_uint64)(offset_sec * WHISPR_SAMPLE_RATE);
    if (ma_decoder_seek_to_pcm_frame(&dec, skip) != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return false;
    }
    ma_encoder_config ecfg = ma_encoder_config_init(ma_encoding_format_wav,
                                                    ma_format_f32,
                                                    WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    ma_encoder enc;
    if (ma_encoder_init_file(dst, &ecfg, &enc) != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return false;
    }
    ma_uint64 total = (ma_uint64)(len_sec * WHISPR_SAMPLE_RATE);
    float buf[1600];
    bool ok = true;
    while (total > 0) {
        ma_uint64 want = total < 1600 ? total : 1600;
        ma_uint64 got = 0;
        ma_result mr = ma_decoder_read_pcm_frames(&dec, buf, want, &got);
        if (got == 0) {
            break;
        }
        ma_uint64 written = 0;
        if (ma_encoder_write_pcm_frames(&enc, buf, got, &written) != MA_SUCCESS
            || written != got) {
            ok = false;
            break;
        }
        total -= got;
        if (mr != MA_SUCCESS && mr != MA_AT_END) {
            break;
        }
    }
    ma_encoder_uninit(&enc);
    ma_decoder_uninit(&dec);
    return ok;
}

typedef struct {
    char   text[WHISPR_ASR_TEXT_MAX * 4];
    size_t len;
    bool   done;
    bool   error;
    double elapsed;
} stdio_result_t;

static void append_text(stdio_result_t *r, const char *txt)
{
    if (r == NULL || txt == NULL || txt[0] == '\0') {
        return;
    }
    size_t n = strlen(txt);
    if (r->len > 0 && r->len + 1 < sizeof(r->text)) {
        r->text[r->len++] = ' ';
    }
    if (r->len + n >= sizeof(r->text)) {
        n = sizeof(r->text) - 1 - r->len;
    }
    if (n > 0) {
        memcpy(r->text + r->len, txt, n);
        r->len += n;
    }
    r->text[r->len] = '\0';
}

static void process_ndjson_line(char *line, stdio_result_t *res, double t0)
{
    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    if (doc == NULL) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *ev = yyjson_get_str(yyjson_obj_get(root, "ev"));
    if (ev != NULL && strcmp(ev, "final") == 0) {
        const char *txt = yyjson_get_str(yyjson_obj_get(root, "text"));
        append_text(res, txt);
    } else if (ev != NULL && strcmp(ev, "error") == 0) {
        const char *code = yyjson_get_str(yyjson_obj_get(root, "code"));
        const char *msg  = yyjson_get_str(yyjson_obj_get(root, "message"));
        fprintf(stderr, "  transcribe error: %s: %s\n",
                code != NULL ? code : "?", msg != NULL ? msg : "?");
        res->error = true;
        res->done  = true;
        res->elapsed = now_seconds() - t0;
    } else if (ev != NULL && strcmp(ev, "status") == 0) {
        const char *state = yyjson_get_str(yyjson_obj_get(root, "state"));
        if (state != NULL && strcmp(state, "transcribe_done") == 0) {
            res->done = true;
            res->elapsed = now_seconds() - t0;
        }
    }
    yyjson_doc_free(doc);
}

/* 启动 whisper-core --stdio，发一条 transcribe_file，收集所有 final 文本 */
static bool run_transcribe_stdio(const char *binary, const char *wav_path,
                                 stdio_result_t *out)
{
    memset(out, 0, sizeof(*out));
    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0) {
        return false;
    }
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }

    pid_t pid = fork();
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
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execl(binary, "whisper-core", "--stdio", (char *)NULL);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    char cmd[WHISPR_PATH_MAX + 128];
    int cn = snprintf(cmd, sizeof(cmd),
                      "{\"cmd\":\"transcribe_file\",\"path\":\"%s\",\"engine\":\"firered\"}\n",
                      wav_path);
    double t0 = now_seconds();
    bool sent = cn > 0 && write(in_pipe[1], cmd, (size_t)cn) == cn;

    char line[65536];
    size_t line_len = 0;
    double deadline = t0 + 60.0;
    bool got_line_eof = false;
    while (!out->done && sent && !got_line_eof && now_seconds() < deadline) {
        double remain = deadline - now_seconds();
        struct pollfd pfd;
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, remain > 0 ? (int)(remain * 1000.0) : 0);
        if (pr <= 0) {
            break;
        }
        char buf[4096];
        ssize_t got = read(out_pipe[0], buf, sizeof(buf));
        if (got <= 0) {
            got_line_eof = true;
            break;
        }
        for (ssize_t i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[line_len] = '\0';
                if (line_len > 0) {
                    process_ndjson_line(line, out, t0);
                }
                line_len = 0;
                if (out->done) {
                    break;
                }
            } else if (line_len + 1 < sizeof(line)) {
                line[line_len++] = c;
            }
        }
    }

    /* 关闭子进程（shutdown 或直接 L/HUP） */
    const char *bye = "{\"cmd\":\"shutdown\"}\n";
    (void)write(in_pipe[1], bye, strlen(bye));
    close(in_pipe[1]);
    close(out_pipe[0]);

    int status = 0;
    bool reaped = false;
    double wait_deadline = now_seconds() + 5.0;
    while (now_seconds() < wait_deadline) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    return sent;
}

static void test_end_to_end_stdio(const char *binary, const char *wav_src)
{
    printf(" [3/3] --stdio 端到端 engine=firered 真实录音 30s 切片\n");

    static const double kOffsets[2] = { 150.0, 375.0 };
    static const double kLen = 30.0;
    for (int i = 0; i < 2; i++) {
        char slice[WHISPR_PATH_MAX];
        snprintf(slice, sizeof(slice), "/tmp/whispr-v2-firered-%d-%ld.wav",
                 i, (long)getpid());
        bool wrote = write_wav_slice(wav_src, kOffsets[i], kLen, slice);
        CHECK(wrote);
        if (!wrote) {
            continue;
        }

        stdio_result_t res;
        bool spawned = run_transcribe_stdio(binary, slice, &res);
        CHECK(spawned);
        CHECK(res.done);
        CHECK(!res.error);

        text_stats_t st = analyze_text(res.text);
        printf("  slice[%.0f-%.0fs]: %.2f s  chars=%zu cjk=%d punct=%d sent=%d bad=%d\n",
               kOffsets[i], kOffsets[i] + kLen, res.elapsed,
               strlen(res.text), (int)st.has_cjk, (int)st.has_punct,
               (int)st.has_sentence_punct, (int)st.bad_script);
        printf("  result: \"%s\"\n", res.text);

        CHECK(res.elapsed > 0.0);
        /* 远小于 15 秒（含进程启动 + 模型加载 + 30s 音频定稿）。
         * ASan/UBSan 插桩会带来约 1.5x 固定开销，仅在该构建下放宽断言，
         * 正常/发布构建严格保持在 12 秒以内。 */
#if defined(__SANITIZE_ADDRESS__)
        const double elapsed_limit = 25.0;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
        const double elapsed_limit = 25.0;
#else
        const double elapsed_limit = 12.0;
#endif
#else
        const double elapsed_limit = 12.0;
#endif
        CHECK(res.elapsed < elapsed_limit);
        CHECK(strlen(res.text) > 0);
        CHECK(st.has_cjk);
        CHECK(st.has_punct);
        CHECK(st.has_sentence_punct);
        CHECK_EQ_INT(st.bad_script, 0);
        CHECK(strstr(res.text, "unk") == NULL);

        unlink(slice);
    }

    /* 英文真实片段回归：FireRed 偶发英文无空格粘连，标点/大小写/拆词后必须
     * 不再出现超长连续 ASCII 字母串（阈值 18，覆盖一次整句粘连事故）。 */
    char en_src[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/audio/20261215_223505.wav", en_src,
                           sizeof(en_src)) == WHISPR_OK
        && access(en_src, R_OK) == 0) {
        char slice[WHISPR_PATH_MAX];
        snprintf(slice, sizeof(slice), "/tmp/whispr-v2-firered-en-%ld.wav",
                 (long)getpid());
        if (write_wav_slice(en_src, 60.5, 8.0, slice)) {
            stdio_result_t res;
            bool spawned = run_transcribe_stdio(binary, slice, &res);
            CHECK(spawned);
            CHECK(res.done);
            CHECK(!res.error);
            size_t max_run = 0, cur = 0;
            for (size_t k = 0; res.text[k] != '\0'; k++) {
                unsigned char c = (unsigned char)res.text[k];
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                    cur++;
                    if (cur > max_run) {
                        max_run = cur;
                    }
                } else {
                    cur = 0;
                }
            }
            printf("  english-slice[60.5-68.5s]: %.2f s max_ascii_run=%zu\n",
                   res.elapsed, max_run);
            printf("  result: \"%s\"\n", res.text);
            CHECK(strlen(res.text) > 0);
            CHECK(max_run <= 18);
            unlink(slice);
        }
    }
}

int main(void)
{
    printf("test_v2_firered\n");

    char mdir[WHISPR_PATH_MAX];
    models_dir(mdir, sizeof(mdir));
    if (mdir[0] == '\0') {
        printf("  skip: 无法解析模型目录\n");
        return 0;
    }
    char frdir[WHISPR_PATH_MAX];
    snprintf(frdir, sizeof(frdir), "%s/firered-asr2", mdir);
    if (access(frdir, R_OK | X_OK) != 0) {
        printf("  skip: 没有 %s（bash scripts/fetch-models.sh --v2）\n", frdir);
        return 0;
    }
    char punct_model[WHISPR_PATH_MAX];
    snprintf(punct_model, sizeof(punct_model), "%s/punct-zh-en/model.int8.onnx", mdir);
    if (access(punct_model, R_OK) != 0) {
        snprintf(punct_model, sizeof(punct_model), "%s/punct-zh-en/model.onnx", mdir);
        if (access(punct_model, R_OK) != 0) {
            printf("  skip: 没有 CT-Transformer 标点模型（bash scripts/fetch-models.sh --punct）\n");
            return 0;
        }
    }

    test_punct_ct(mdir);
    test_firered_engine_direct(mdir);

    char wav_src[WHISPR_PATH_MAX];
    if (whispr_expand_path("~/.whispr/audio/20261215_102114.wav", wav_src,
                           sizeof(wav_src)) != WHISPR_OK
        || access(wav_src, R_OK) != 0) {
        printf("  skip: 找不到真实会议录音 ~/.whispr/audio/20261215_102114.wav\n");
    } else {
        char binary[WHISPR_PATH_MAX];
        if (!sibling_binary("whisper-core", binary, sizeof(binary))) {
            printf("  skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        } else {
            test_end_to_end_stdio(binary, wav_src);
        }
    }

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
