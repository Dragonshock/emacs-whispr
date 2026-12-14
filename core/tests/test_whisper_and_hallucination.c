/*
 * test_whisper_and_hallucination.c -- M3 离线单测
 *
 * 覆盖四个部分（都不需要麦克风/系统音频权限）：
 *
 *   1. 反幻觉与死循环抑制（whispr_suppress_hallucinations）：
 *      已知字幕幻觉、中文单字循环、英文单词循环、2 单元短语循环，
 *      以及“正常叠词必须保留”（对对 / 哈哈哈 / yes yes）。
 *
 *   2. Local Agreement（whispr_la_*）：
 *      - 连续两轮解码一致才提交（第一轮永远不提交）；
 *      - 距窗口尾部 < 400 ms 的单元不提交；
 *      - 中文安全退回 2 个单元（稳定前缀不落在半个词上）；
 *      - 稳定性单调：后续解码改口不会把已提交前缀改短；
 *      - compose 组装出的 partial 永远以稳定前缀开头。
 *
 *   3. --idle-timeout：真的 fork/exec 一份 whisper-core --socket，
 *      验证“无活跃录音且无 Socket 客户端连接”超时后自动退出（默认 60 s，
 *      测试用 2 s），并且 socket 文件被清理。
 *
 *   4. engine_whisper 实机推理：加载 ggml-tiny.bin（或 large-v3-turbo-q8_0）
 *      跑英文 / 中文 WAV，断言文本、语种、词级时间戳，并走一遍
 *      streaming.c 的滑窗 + Local Agreement 全链路（partial + final）。
 *      模型或 WAV 缺失时打印 skip 而不是失败（离线 CI 友好）。
 *
 *   cmake --build build && ctest --test-dir build --output-on-failure
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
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

#define CHECK_STR_EQ(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        const char *_a = (actual);                                             \
        const char *_e = (expected);                                           \
        if (_a == NULL || strcmp(_a, _e) != 0) {                               \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__,        \
                    __LINE__, _a != NULL ? _a : "(null)", _e);                 \
        }                                                                      \
    } while (0)

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ==================== 1. 反幻觉 / 死循环抑制 ==================== */

static void expect_suppressed(const char *in, const char *expected)
{
    char out[WHISPR_ASR_TEXT_MAX];
    size_t n = whispr_suppress_hallucinations(in, out, sizeof(out));
    CHECK_EQ_INT(n, strlen(expected));
    CHECK_STR_EQ(out, expected);
}

static void test_hallucination_video_artifacts(void)
{
    printf(" [1/6] 反幻觉：片尾字幕 / 静音幻觉\n");

    /* 整句就是静音幻觉 -> 整体丢弃 */
    expect_suppressed("Thank you.", "");
    expect_suppressed("Thanks for watching!", "");
    expect_suppressed("  谢谢观看  ", "");
    expect_suppressed("字幕由Amara.org社区提供", "");
    expect_suppressed("请不吝点赞 订阅 转发 打赏支持明镜与点点栏目", "");

    /* 中文片尾字幕（带空格/不带空格都要命中） */
    expect_suppressed("大家好，今天聊聊录音。请不吝点赞 订阅 转发 打赏支持明镜与点点栏目",
                      "大家好，今天聊聊录音。");
    expect_suppressed("今天我们聊了双引擎。字幕由Amara.org社区提供",
                      "今天我们聊了双引擎。");

    /* 英文片尾字幕 */
    expect_suppressed("Welcome to the demo. Subtitles by the Amara.org community",
                      "Welcome to the demo.");
    expect_suppressed("That is it. www.youtube.com", "That is it.");

    /* 只有标点/空白的输出等于没说话 */
    expect_suppressed("。。。", "");
    expect_suppressed("   ", "");
    expect_suppressed("", "");

    /* 正常句子一个字都不能少 */
    expect_suppressed("We discussed the mixing pipeline today.", 
                      "We discussed the mixing pipeline today.");
    expect_suppressed("今天讨论了混音管线。", "今天讨论了混音管线。");
}

static void test_hallucination_repeats(void)
{
    printf(" [2/6] 反幻觉：中文/英文异常重复与正常叠词\n");

    /* 中文单字死循环：连续 > 3 次折成 2 次 */
    expect_suppressed("这这这这这这个", "这这个");
    expect_suppressed("的的的的的的的", "的的");
    /* 中文双字短语死循环（>3 次） */
    expect_suppressed("谢谢大家谢谢大家谢谢大家谢谢大家", "谢谢大家谢谢大家");
    /* 英文单词死循环 */
    expect_suppressed("yes yes yes yes yes", "yes yes");
    expect_suppressed("the the the the the the end", "the the end");

    /* 正常叠词 / 语气重复必须保留 */
    expect_suppressed("对对", "对对");
    expect_suppressed("哈哈哈", "哈哈哈");
    expect_suppressed("yes yes", "yes yes");
    expect_suppressed("okay okay okay", "okay okay okay");   /* 3 次属于正常语气 */
    expect_suppressed("很好很好", "很好很好");

    /* 正常内容不被破坏 */
    expect_suppressed("我们明天早上九点开会。", "我们明天早上九点开会。");
    expect_suppressed("the meeting starts at nine", "the meeting starts at nine");
}

/* ==================== 2. Local Agreement ==================== */

/* 把一行文本按 LA 的单元粒度拆开太麻烦，这里直接给“逐单元结束时间” */
static void la_feed(whispr_la_t *la, const char *text, const int64_t *ends, size_t n_ends,
                    int64_t window_end_ms, whispr_la_result_t *out)
{
    whispr_la_decode_t dec;
    memset(&dec, 0, sizeof(dec));
    dec.text           = text;
    dec.window_end_ms  = window_end_ms;
    dec.unit_end_ms    = ends;
    dec.unit_end_count = n_ends;
    dec.span_ms        = 0;
    whispr_error_t rc = whispr_la_feed(la, &dec, out);
    CHECK_EQ_INT(rc, WHISPR_OK);
}

static void test_local_agreement(void)
{
    printf(" [3/6] Local Agreement：两轮一致 + 时间阀 + 中文退回\n");

    whispr_la_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.holdback_ms        = 400;
    cfg.cjk_holdback_units = 2;

    /* ---------- 英文：第一轮绝不提交，第二轮才冻结 ---------- */
    {
        whispr_la_t *la = whispr_la_create(&cfg);
        CHECK(la != NULL);
        if (la == NULL) {
            return;
        }
        whispr_la_result_t out;

        const int64_t ends1[] = { 200, 400, 600, 800, 900 };
        la_feed(la, "hello world how are you", ends1, 5, 1000, &out);
        CHECK_EQ_INT(out.grew, 0);          /* 只有一轮，无“一致”可言 */
        CHECK_EQ_INT(out.stable_len, 0);

        const int64_t ends2[] = { 200, 400, 600, 800, 900, 1100 };
        la_feed(la, "hello world how are you doing", ends2, 6, 1400, &out);
        CHECK_EQ_INT(out.grew, 1);
        CHECK_EQ_INT(out.committed_units, 5);
        CHECK_STR_EQ(out.stable, "hello world how are you");
        /* 时间阀：doing 的结束时间 1100 > 1400-400=1000，不提交 */
        CHECK_EQ_INT(out.stable_end_ms, 900);

        /* 第三轮：窗口继续长，doing 才变稳定 */
        const int64_t ends3[] = { 200, 400, 600, 800, 900, 1200, 1300 };
        la_feed(la, "hello world how are you doing today", ends3, 7, 1600, &out);
        CHECK_EQ_INT(out.grew, 1);
        CHECK_STR_EQ(out.stable, "hello world how are you doing");
        CHECK_EQ_INT(out.committed_units, 6);

        /* partial 组装：稳定前缀 + 未稳定尾部，必须以稳定前缀开头 */
        {
            char composed[WHISPR_ASR_TEXT_MAX];
            size_t cn = whispr_la_compose(la, composed, sizeof(composed));
            CHECK(cn > 0);
            CHECK(strncmp(composed, "hello world how are you doing", 29) == 0);
            CHECK(strstr(composed, "today") != NULL);
        }

        /* 稳定性单调：模型改口（更长窗口给出不同前缀）不能把已提交前缀改短 */
        const int64_t ends4[] = { 200, 400 };
        la_feed(la, "hello there", ends4, 2, 2000, &out);
        CHECK_EQ_INT(out.grew, 0);
        CHECK_STR_EQ(out.stable, "hello world how are you doing");

        whispr_la_reset(la);
        const int64_t ends5[] = { 100 };
        la_feed(la, "fresh", ends5, 1, 500, &out);
        CHECK_EQ_INT(out.stable_len, 0);
        CHECK_EQ_INT(out.committed_units, 0);

        whispr_la_destroy(&la);
        CHECK(la == NULL);
    }

    /* ---------- 中文：稳定前缀不落在半个词上（尾部退回 2 个单元） ---------- */
    {
        whispr_la_t *la = whispr_la_create(&cfg);
        CHECK(la != NULL);
        if (la == NULL) {
            return;
        }
        whispr_la_result_t out;

        /* 第一轮：8 个字，无参考，不提交 */
        const int64_t ends1[] = { 100, 200, 300, 400, 500, 600, 700, 800 };
        la_feed(la, "我们今天讨论关键", ends1, 8, 2000, &out);
        CHECK_EQ_INT(out.stable_len, 0);

        /* 第二轮：完全一致，理论上可提交 8 个单元；
         * 但末单元“键”是汉字，退回 2 个单元 -> 只提交前 6 个字 */
        la_feed(la, "我们今天讨论关键", ends1, 8, 2000, &out);
        CHECK_EQ_INT(out.grew, 1);
        CHECK_EQ_INT(out.committed_units, 6);
        CHECK_STR_EQ(out.stable, "我们今天讨论");

        /* 第三轮：多一个字，但两轮公共前缀只多出 2 个单元（“关”“键”），
         * 退回 2 个后等于已提交长度 -> 不再增长（保守但安全） */
        const int64_t ends2[] = { 100, 200, 300, 400, 500, 600, 700, 800, 900 };
        la_feed(la, "我们今天讨论关键词", ends2, 9, 2000, &out);
        CHECK_EQ_INT(out.grew, 0);
        CHECK_EQ_INT(out.committed_units, 6);
        CHECK_STR_EQ(out.stable, "我们今天讨论");

        /* 第四轮：句尾有中文标点，公共前缀 9 个单元，仍是“词”结尾 -> 退回到 7 */
        const int64_t ends3[] = { 100, 200, 300, 400, 500, 600, 700, 800, 900, 950 };
        la_feed(la, "我们今天讨论关键词。", ends3, 10, 2000, &out);
        CHECK_EQ_INT(out.grew, 1);
        CHECK_EQ_INT(out.committed_units, 7);
        CHECK_STR_EQ(out.stable, "我们今天讨论关");

        /* 第五轮：末单元是中文标点（不是汉字），不再退回，整句定稿 */
        la_feed(la, "我们今天讨论关键词。", ends3, 10, 2000, &out);
        CHECK_EQ_INT(out.grew, 1);
        CHECK_EQ_INT(out.committed_units, 10);
        CHECK_STR_EQ(out.stable, "我们今天讨论关键词。");

        whispr_la_destroy(&la);
    }

    /* ---------- 不给时间戳时走线性外推，且不会崩 ---------- */
    {
        whispr_la_t *la = whispr_la_create(NULL);   /* NULL = 默认 400 / 2 */
        CHECK(la != NULL);
        if (la != NULL) {
            whispr_la_result_t out;
            whispr_la_decode_t dec;
            memset(&dec, 0, sizeof(dec));
            dec.text = "some words here";
            dec.window_end_ms = 2000;
            dec.span_ms = 2000;
            (void)whispr_la_feed(la, &dec, &out);
            (void)whispr_la_feed(la, &dec, &out);
            CHECK(out.stable_len > 0);
            whispr_la_destroy(&la);
        }
    }
}

/* ==================== 3. --idle-timeout 自动退出 ==================== */

/* 取当前可执行文件所在目录（build/ 或 build-asan/），拼出 whisper-core 的路径 */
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

static void test_idle_timeout_exit(void)
{
    printf(" [4/6] --idle-timeout：无客户端时自动退出并清理 socket\n");

    char binary[WHISPR_PATH_MAX];
    if (!sibling_binary("whisper-core", binary, sizeof(binary))) {
        printf("  skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        return;
    }

    char dir_template[] = "/tmp/whispr-idle-XXXXXX";
    char *dir = mkdtemp(dir_template);
    CHECK(dir != NULL);
    if (dir == NULL) {
        return;
    }
    char socket_path[WHISPR_PATH_MAX];
    snprintf(socket_path, sizeof(socket_path), "%s/core.sock", dir);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* 子进程：exec 真的二进制，stdio 丢到 /dev/null */
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        execl(binary, "whisper-core", "--socket", socket_path,
              "--idle-timeout", "2", (char *)NULL);
        _exit(127);
    }

    /* 等 socket 出现（最多 5 s） */
    double deadline = now_seconds() + 5.0;
    bool appeared = false;
    while (now_seconds() < deadline) {
        struct stat st;
        if (stat(socket_path, &st) == 0) {
            appeared = true;
            break;
        }
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    CHECK(appeared);

    double started = now_seconds();
    int status = 0;
    bool exited = false;
    while (now_seconds() - started < 15.0) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            exited = true;
            break;
        }
        struct timespec ts = { 0, 50 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    double elapsed = now_seconds() - started;

    CHECK(exited);
    if (exited) {
        CHECK(WIFEXITED(status));
        CHECK_EQ_INT(WEXITSTATUS(status), 0);
        /* 2 s 超时 + 启动开销：给足余量，但必须明显早于默认的 60 s */
        CHECK(elapsed >= 1.0);
        CHECK(elapsed <= 10.0);
        printf("  idle-exit: %.2f s 后退出，exit_code=%d\n",
               elapsed, WEXITSTATUS(status));
    } else {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }

    /* socket 文件必须被清理（优雅释放而不是被 SIGKILL） */
    CHECK(access(socket_path, F_OK) != 0);
    rmdir(dir);
}

/* ==================== 4. whisper 实机推理 ==================== */

static void models_dir(char *out, size_t cap)
{
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *dir = (env != NULL && env[0] != '\0') ? env : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(dir, out, cap) != WHISPR_OK) {
        out[0] = '\0';
    }
}

/* 与 engine_whisper 的解析顺序保持一致：turbo-q8_0 -> turbo -> tiny */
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

static bool find_wav(const char *name, char *out, size_t cap)
{
    char dir[WHISPR_PATH_MAX];
    models_dir(dir, sizeof(dir));
    if (dir[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s/sense-voice/test_wavs/%s", dir, name);
    return access(out, R_OK) == 0;
}

/* 用 miniaudio 解码成 16 kHz 单声道 f32 */
static float *decode_wav(const char *path, size_t *n_samples)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm       = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder decoder;
    if (ma_decoder_init_file(path, &dcfg, &decoder) != MA_SUCCESS) {
        return NULL;
    }

    ma_uint64 total = 0;
    if (ma_decoder_get_length_in_pcm_frames(&decoder, &total) != MA_SUCCESS || total == 0) {
        ma_decoder_uninit(&decoder);
        return NULL;
    }
    float *buf = (float *)malloc((size_t)total * sizeof(float));
    if (buf == NULL) {
        ma_decoder_uninit(&decoder);
        return NULL;
    }
    ma_uint64 got = 0;
    (void)ma_decoder_read_pcm_frames(&decoder, buf, total, &got);
    ma_decoder_uninit(&decoder);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    *n_samples = (size_t)got;
    return buf;
}

static void test_whisper_engine_direct(void)
{
    printf(" [5/6] engine_whisper 实机推理（Metal GPU）\n");

#if !defined(WHISPR_HAS_WHISPER_CPP) || !WHISPR_HAS_WHISPER_CPP
    printf("  skip: 本构建没有编入 whisper.cpp（WHISPR_HAS_WHISPER_CPP=0）\n");
    return;
#else
    char model[WHISPR_PATH_MAX];
    if (!find_whisper_model(model, sizeof(model))) {
        printf("  skip: 没有 whisper 模型（bash scripts/fetch-models.sh --whisper-tiny）\n");
        return;
    }
    char wav_en[WHISPR_PATH_MAX];
    char wav_zh[WHISPR_PATH_MAX];
    bool have_en = find_wav("en.wav", wav_en, sizeof(wav_en));
    bool have_zh = find_wav("zh.wav", wav_zh, sizeof(wav_zh));
    if (!have_en && !have_zh) {
        printf("  skip: 找不到 test WAV（sense-voice/test_wavs/）\n");
        return;
    }

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.whisper_model_path, sizeof(cfg.whisper_model_path), "%s", model);
    cfg.lang = WHISPR_LANG_EN;
    /* 热词透传：会拼进 initial_prompt（“以下是人名与技术术语：…”） */
    snprintf(cfg.hotwords_text, sizeof(cfg.hotwords_text),
             "Kubernetes,Whisper,Emacs");

    whispr_asr_engine_t *asr = whispr_asr_engine_create(WHISPR_ENGINE_WHISPER);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }
    CHECK(asr->sliding_window);
    CHECK(asr->word_timestamps);
    CHECK_STR_EQ(asr->name, "whisper");
    CHECK_EQ_INT(asr->init(asr, &cfg), WHISPR_OK);
    /* init 幂等 */
    CHECK_EQ_INT(asr->init(asr, &cfg), WHISPR_OK);

    int checked_files = 0;
    for (int pass = 0; pass < 2; pass++) {
        const char *path = pass == 0 ? (have_en ? wav_en : NULL)
                                     : (have_zh ? wav_zh : NULL);
        if (path == NULL) {
            continue;
        }
        size_t n = 0;
        float *pcm = decode_wav(path, &n);
        CHECK(pcm != NULL);
        if (pcm == NULL) {
            continue;
        }

        /* 语言：英文用 en，中文用 auto（中英混说场景） */
        cfg.lang = (pass == 0) ? WHISPR_LANG_EN : WHISPR_LANG_AUTO;
        if (asr->configure != NULL) {
            CHECK_EQ_INT(asr->configure(asr, &cfg), WHISPR_OK);
        }

        whispr_asr_result_t res;
        double t0 = now_seconds();
        whispr_error_t rc = asr->transcribe(asr, pcm, n, WHISPR_SAMPLE_RATE, &res);
        double dt = now_seconds() - t0;
        CHECK_EQ_INT(rc, WHISPR_OK);
        CHECK(res.ok);
        CHECK(res.text != NULL);
        CHECK(res.len >= 2);
        /* 词/分段级时间戳：tiny 以上都有 */
        CHECK(res.word_count > 0);
        CHECK(res.seg_end_ms > 0);
        CHECK(res.seg_end_ms >= res.seg_start_ms);
        if (res.word_count > 0) {
            CHECK(res.words[0].end_ms >= res.words[0].start_ms);
        }
        printf("  %s: %.2fs -> [%.1f, %.1f ms] words=%zu lang=%s text=%s\n",
               pass == 0 ? "en.wav" : "zh.wav", dt,
               (double)res.seg_start_ms, (double)res.seg_end_ms,
               res.word_count, res.lang, res.text != NULL ? res.text : "");

        if (pass == 0) {
            CHECK_EQ_INT(strcmp(res.lang, "en"), 0);
        }
        asr->free_result(asr, &res);
        CHECK(res.text == NULL);

        free(pcm);
        checked_files++;
    }
    CHECK(checked_files > 0);
    asr->destroy(asr);
#endif
}

/* ---- streaming 全链路：whisper 滑窗 + Local Agreement ---- */

typedef struct {
    int    partials;
    int    finals;
    size_t last_len;
    char   last_text[WHISPR_ASR_TEXT_MAX];
    /* 稳定性：只看“已冻结”前缀（Local Agreement committed 部分）。
     * 未冻结的尾部按设计允许被下一轮整窗解码改写（实测 large-v3-turbo-q8_0
     * 会把首轮的 "The travel" 改成 "The tribal"），不能拿整段 partial 文本
     * 做前缀断言 —— 那样只会在旧 CI 的 ggml-tiny 上碰巧成立。 */
    bool   prefix_stable;
    size_t frozen_len;                  /* 上一轮观察到的已冻结前缀字节数 */
    char   frozen[WHISPR_ASR_TEXT_MAX]; /* 上一轮已冻结前缀的快照 */
    bool   seq_ok;
    uint64_t prev_seq;
    const whispr_stream_t *stream;      /* 读已冻结前缀长度用 */
} capture_t;

static void capture_event(void *ctx, const whispr_stream_event_t *ev)
{
    capture_t *c = (capture_t *)ctx;
    if (c->prev_seq != 0 && ev->seq <= c->prev_seq) {
        c->seq_ok = false;
    }
    c->prev_seq = ev->seq;

    if (ev->kind == WHISPR_STREAM_PARTIAL) {
        c->partials++;

        /* 契约：已冻结前缀只增不减，且本次正文以它开头。 */
        size_t frozen = c->stream != NULL ? whispr_stream_stable_len(c->stream) : 0;
        if (frozen < c->frozen_len || ev->text_len < frozen
            || (c->frozen_len > 0 && strncmp(ev->text, c->frozen, c->frozen_len) != 0)) {
            c->prefix_stable = false;
        }
        if (frozen >= sizeof(c->frozen)) {
            frozen = sizeof(c->frozen) - 1;
        }
        if (frozen > 0) {
            memcpy(c->frozen, ev->text, frozen);
            c->frozen[frozen] = '\0';
        }
        c->frozen_len = frozen;
    } else {
        c->finals++;
        snprintf(c->last_text, sizeof(c->last_text), "%s",
                 ev->text != NULL ? ev->text : "");
        c->last_len = ev->text_len;
    }
}

static void test_whisper_streaming_pipeline(void)
{
    printf(" [6/6] streaming 滑窗 + Local Agreement 全链路\n");

#if !defined(WHISPR_HAS_WHISPER_CPP) || !WHISPR_HAS_WHISPER_CPP
    printf("  skip: 本构建没有编入 whisper.cpp\n");
    return;
#else
    char model[WHISPR_PATH_MAX];
    char wav[WHISPR_PATH_MAX];
    if (!find_whisper_model(model, sizeof(model)) || !find_wav("en.wav", wav, sizeof(wav))) {
        printf("  skip: 缺少 whisper 模型或 en.wav\n");
        return;
    }

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    snprintf(cfg.whisper_model_path, sizeof(cfg.whisper_model_path), "%s", model);
    cfg.lang = WHISPR_LANG_EN;

    char vad_path[WHISPR_PATH_MAX];
    {
        char base[WHISPR_PATH_MAX];
        models_dir(base, sizeof(base));
        snprintf(vad_path, sizeof(vad_path), "%s/silero_vad.onnx", base);
    }
    if (access(vad_path, R_OK) != 0) {
        printf("  skip: 缺少 silero_vad.onnx\n");
        return;
    }

    whispr_asr_engine_t *asr = whispr_asr_engine_create(WHISPR_ENGINE_WHISPER);
    CHECK(asr != NULL);
    if (asr == NULL) {
        return;
    }
    CHECK_EQ_INT(asr->init(asr, &cfg), WHISPR_OK);

    whispr_vad_t *vad = whispr_vad_create(&cfg.vad, vad_path, WHISPR_SAMPLE_RATE);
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
    /* 引擎声明了 sliding_window，调度器必须真的切到滑窗模式 */
    CHECK(whispr_stream_uses_sliding_window(stream));

    capture_t cap;
    memset(&cap, 0, sizeof(cap));
    cap.seq_ok       = true;
    cap.prefix_stable = true;
    cap.stream       = stream;
    whispr_stream_set_event_fn(stream, capture_event, &cap);

    size_t n = 0;
    float *pcm = decode_wav(wav, &n);
    CHECK(pcm != NULL);
    if (pcm != NULL) {
        /* 100 ms 一块喂进去，和实时路径完全一致 */
        enum { CHUNK = 1600 };
        for (size_t done = 0; done < n; done += CHUNK) {
            size_t take = (n - done) < CHUNK ? (n - done) : CHUNK;
            (void)whispr_stream_feed(stream, pcm + done, take);
        }
        (void)whispr_stream_flush(stream);

        printf("  en.wav: %zu 帧, partial=%d final=%d 末句: %s\n",
               n, cap.partials, cap.finals, cap.last_text);
        CHECK(cap.partials >= 2);       /* 1.25 s 步长，7 s 音频至少 4 次 */
        CHECK_EQ_INT(cap.finals, 1);
        CHECK(cap.last_len >= 4);
        CHECK(cap.seq_ok);
        /* 稳定前缀单调：已冻结的部分只增不减，尾部允许改写 */
        CHECK(cap.prefix_stable);
        CHECK(cap.frozen_len > 0);      /* 至少冻结过一个词，否则等于没测 */
        free(pcm);
    }

    whispr_stream_destroy(stream);
    whispr_vad_destroy(vad);
    asr->destroy(asr);
#endif
}

/* ==================== main ==================== */

int main(void)
{
    printf("test_whisper_and_hallucination\n");

    test_hallucination_video_artifacts();
    test_hallucination_repeats();
    test_local_agreement();
    test_idle_timeout_exit();
    test_whisper_engine_direct();
    test_whisper_streaming_pipeline();

    if (g_failures != 0) {
        printf("\n%d/%d 项失败\n", g_failures, g_checks);
        return 1;
    }
    printf("\n全部 %d 项检查通过\n", g_checks);
    return 0;
}
