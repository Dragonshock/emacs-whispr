/*
 * test_v4_apple_speech.c -- V4-3：Apple SpeechAnalyzer（ANE）第 4 引擎与桥接层
 *
 * 全部离线、确定性，不依赖网络、TCC 弹窗或本机是否装了语音模型：
 *
 *   1. whispr_apple_clean_punct_spaces 的纯 C 后处理
 *        - 空格 + 中文全角标点（，。！？；：、） 」』】》…～）全部吃掉；
 *        - ASCII 空格与英文标点原样保留；不带空格的中文标点保持不动；
 *        - 缓冲区恰好截断时不切半个 UTF-8 码点、永远 NUL 结尾；
 *        - **边界**：字符串以 0xE3 / 0xE3 0x80 这类被截断的多字节前缀结尾、
 *          或空格后面只剩半个码点时，读的字节数不超过 strlen（ASan 下即越界读）。
 *
 *   2. whispr_apple_query_assets_json 的 JSON 契约
 *        - 总是合法 JSON 对象 + NUL 结尾；缓冲区不足返回 0 且写空串；
 *        - installed_locales 全为下划线形式的规范化标识（无 '-'）；
 *        - zh_CN / en_US / yue_CN 三个状态与 installed_locales 精确一致：
 *          **装了 zh_TW 或 zh_HK 绝不能让 zh_CN 变成 installed**（禁止前缀模糊匹配）。
 *
 *   3. 第 4 引擎在虚表上的形态
 *        - name == "apple"、sliding_window/word_timestamps == false；
 *        - WHISPR_ENGINE_APPLE == 3、WHISPR_ENGINE_COUNT == 4（main.c 槽位索引的哨兵）；
 *        - destroy 可重复调用、last_error 永不为 NULL。
 *
 *   4. init / transcribe 的降级路径（按本机实际资产状态二分）
 *        - 构建未启用（WHISPR_HAS_APPLE_SPEECH=0）或系统不支持或资产没装：
 *          init 必须返回 WHISPR_ERR_MODEL_LOAD 并带非空中文原因，绝不挂死；
 *        - 资产已装：init 成功，空音频 transcribe 返回空结果（ok=true, text=NULL）。
 *
 *   5. --stdio hello 的 apple 增量字段
 *        - apple_speech_ready / apple_speech{installed_locales, zh_cn_status,...}；
 *        - engines 里出现 "apple" 当且仅当 apple_speech_ready；
 *        - engines_loaded / engines_failed 都带 "apple" 布尔位。
 */
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "apple_speech_bridge.h"
#include "asr_engine.h"
#include "miniaudio.h"
#include "whispr_types.h"
#include "yyjson.h"

static int g_failures = 0;
static int g_checks   = 0;
/* 门禁用：WHISPR_TEST_REQUIRE_APPLE=1 时，任何“跳过”都算失败。
 * 默认 0 = 本机没装语音资产时如实打印 SKIP 而不是静默绿。 */
static bool g_require_apple = false;

#define SKIP_OR_FAIL(...)                                                      \
    do {                                                                       \
        fprintf(stderr, "  SKIP: " __VA_ARGS__);                               \
        fputc('\n', stderr);                                                   \
        if (g_require_apple) {                                                 \
            g_checks++;                                                        \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL: WHISPR_TEST_REQUIRE_APPLE=1 时不允许跳过\n"); \
        }                                                                      \
    } while (0)

/* 收尾时等待子进程自行退出的上限；超时才 SIGKILL 兜底 */
#define CHILD_EXIT_TIMEOUT_SEC 10.0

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
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n",                  \
                    __FILE__, __LINE__, _a != NULL ? _a : "(null)", _e);       \
        }                                                                      \
    } while (0)

/* 便捷断言：清理函数结果 = 期望串，且返回字节数 = strlen */
static void check_clean(const char *in, const char *want, size_t cap, int line)
{
    char out[512];
    memset(out, 0xa5, sizeof(out));
    size_t got = whispr_apple_clean_punct_spaces(in, out, cap);
    g_checks++;
    if (strcmp(out, want) != 0 || got != strlen(want)) {
        g_failures++;
        fprintf(stderr, "FAIL %s:%d: clean(\"%s\") = \"%s\"(%zu) != \"%s\"(%zu)\n",
                __FILE__, line, in, out, got, want, strlen(want));
    }
}

#define CHECK_CLEAN(in, want, cap) check_clean((in), (want), (cap), __LINE__)

/* ======================================================================== */
/* 1. 标点前空格清洗（含截断 / 缓冲区边界）                                  */
/* ======================================================================== */

static void test_clean_punct_spaces(void)
{
    /* 典型 SpeechTranscriber 输出：全角标点前多一个半角空格 */
    CHECK_CLEAN("还有一位行 ，那就今天 。", "还有一位行，那就今天。", 512);
    /* 全角空格（U+3000）同样吃掉 */
    CHECK_CLEAN("好的\xE3\x80\x80，谢谢", "好的，谢谢", 512);
    /* 覆盖全部受支持标点 */
    CHECK_CLEAN("行 \xEF\xBC\x8C" "a", "行\xEF\xBC\x8C" "a", 512);   /* ， */
    CHECK_CLEAN("行 \xE3\x80\x82" "a", "行\xE3\x80\x82" "a", 512);   /* 。 */
    CHECK_CLEAN("行 \xEF\xBC\x81" "a", "行\xEF\xBC\x81" "a", 512);   /* ！ */
    CHECK_CLEAN("行 \xEF\xBC\x9F" "a", "行\xEF\xBC\x9F" "a", 512);   /* ？ */
    CHECK_CLEAN("行 \xEF\xBC\x9B" "a", "行\xEF\xBC\x9B" "a", 512);   /* ； */
    CHECK_CLEAN("行 \xEF\xBC\x9A" "a", "行\xEF\xBC\x9A" "a", 512);   /* ： */
    CHECK_CLEAN("行 \xE3\x80\x81" "a", "行\xE3\x80\x81" "a", 512);   /* 、 */
    CHECK_CLEAN("行 \xEF\xBC\x89" "a", "行\xEF\xBC\x89" "a", 512);   /* ） */
    CHECK_CLEAN("行 \xE3\x80\x8D" "a", "行\xE3\x80\x8D" "a", 512);   /* 」 */
    CHECK_CLEAN("行 \xE3\x80\x8F" "a", "行\xE3\x80\x8F" "a", 512);   /* 』 */
    CHECK_CLEAN("行 \xE3\x80\x91" "a", "行\xE3\x80\x91" "a", 512);   /* 】 */
    CHECK_CLEAN("行 \xE3\x80\x8B" "a", "行\xE3\x80\x8B" "a", 512);   /* 》 */
    CHECK_CLEAN("行 \xE2\x80\xA6" "a", "行\xE2\x80\xA6" "a", 512);   /* … */
    CHECK_CLEAN("行 \xEF\xBD\x9E" "a", "行\xEF\xBD\x9E" "a", 512);   /* ～ */

    /* 英文原样：ASCII 空格 + 英文标点绝不被吞 */
    CHECK_CLEAN("hello world .", "hello world .", 512);
    CHECK_CLEAN("a , b", "a , b", 512);
    /* 中文标点前没有空格：不动 */
    CHECK_CLEAN("行，好", "行，好", 512);
    /* 结尾空格：不动 */
    CHECK_CLEAN("行 ", "行 ", 512);
    /* 空串 / NULL：空结果，不是错误 */
    CHECK_CLEAN("", "", 512);
    {
        char out[8];
        memset(out, 0xa5, sizeof(out));
        CHECK_EQ_INT(whispr_apple_clean_punct_spaces(NULL, out, sizeof(out)), 0);
        CHECK_STR_EQ(out, "");
        /* out == NULL / cap == 0：安全返回 0 */
        CHECK_EQ_INT(whispr_apple_clean_punct_spaces("行 ，", NULL, 0), 0);
        char tiny[8];
        memset(tiny, 0xa5, sizeof(tiny));
        CHECK_EQ_INT(whispr_apple_clean_punct_spaces("行 ，", tiny, 0), 0);
        CHECK_EQ_INT(whispr_apple_clean_punct_spaces("行 ，", tiny, 1), 0);
        CHECK_STR_EQ(tiny, "");
    }

    /* 缓冲区截断：cap 只放得下 1 个汉字（3 字节）+ NUL，绝不切半个码点 */
    {
        char out[6];
        memset(out, 0xa5, sizeof(out));
        size_t got = whispr_apple_clean_punct_spaces("你好，世界", out, 4);
        CHECK_STR_EQ(out, "你");
        CHECK_EQ_INT(got, 3);
    }

    /*
     * **越界读哨兵**：这些输入末尾是被截断的多字节前缀 / 半个码点，
     * 实现在判定“空格后是否中文标点”时只能读 strlen 以内的字节。
     * 在 ASan 构建下，多读 1 字节就会直接报 heap-buffer-overflow。
     */
    CHECK_CLEAN("\xE3", "\xE3", 512);
    CHECK_CLEAN("\xE3\x80", "\xE3\x80", 512);
    CHECK_CLEAN(" \xE3", " \xE3", 512);
    CHECK_CLEAN(" \xE3\x80", " \xE3\x80", 512);
    CHECK_CLEAN("行 ，\xE3", "行，\xE3", 512);
    CHECK_CLEAN("\xE3\x80\x80\xE3", "\xE3\x80\x80\xE3", 512);   /* 全角空格 + 半个码点 */
    CHECK_CLEAN("从 ", "从 ", 512);
    CHECK_CLEAN("从 \xE2\x80", "从 \xE2\x80", 512);             /* … 的前两字节 */
}

/* ======================================================================== */
/* 2. 离线语种资产 JSON 契约                                                 */
/* ======================================================================== */

static const char *kStatusAllowed[] = {
    "installed", "downloading", "supported", "unsupported", "unavailable", "unknown"
};

static bool status_is_allowed(const char *s)
{
    for (size_t i = 0; i < sizeof(kStatusAllowed) / sizeof(kStatusAllowed[0]); i++) {
        if (strcmp(s, kStatusAllowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool arr_has_str(const yyjson_val *arr, const char *want)
{
    size_t n = yyjson_arr_size(arr);
    for (size_t i = 0; i < n; i++) {
        const char *s = yyjson_get_str(yyjson_arr_get(arr, i));
        if (s != NULL && strcmp(s, want) == 0) {
            return true;
        }
    }
    return false;
}

/* 规范化标识必须形如 `zh_CN` / `en_US` / `yue_CN` / `es_419`：
 * 恰好一个下划线，前面语言码全小写，后面地区码全大写（或数字）。 */
static bool locale_id_well_formed(const char *id)
{
    if (id == NULL) {
        return false;
    }
    const char *us = strchr(id, '_');
    if (us == NULL || strchr(us + 1, '_') != NULL || us == id || us[1] == '\0') {
        return false;
    }
    for (const char *p = id; p < us; p++) {
        if (!(*p >= 'a' && *p <= 'z')) {
            return false;
        }
    }
    for (const char *p = us + 1; *p != '\0'; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) {
            return false;
        }
    }
    return true;
}

static void test_assets_json(void)
{
    char small[8];
    memset(small, 0xa5, sizeof(small));
    CHECK_EQ_INT(whispr_apple_query_assets_json(NULL, 64), 0);
    CHECK_EQ_INT(whispr_apple_query_assets_json(small, 0), 0);
    CHECK_EQ_INT(whispr_apple_query_assets_json(small, 8), 0);   /* 缓冲区太小 */
    CHECK_STR_EQ(small, "");        /* 太小也要写空串，调用方不用自己清 */

    char json[8192];
    memset(json, 0xa5, sizeof(json));
    int32_t n = whispr_apple_query_assets_json(json, sizeof(json));
    CHECK(n > 0);
    if (n <= 0) {
        return;
    }
    CHECK_EQ_INT(strlen(json), (size_t)n);      /* 返回值 == 字节数（不含 NUL） */
    CHECK_EQ_INT(json[0], '{');
    CHECK_EQ_INT(json[n - 1], '}');

    yyjson_doc *doc = yyjson_read(json, (size_t)n, 0);
    CHECK(doc != NULL);
    if (doc == NULL) {
        return;
    }
    const yyjson_val *root = yyjson_doc_get_root(doc);
    CHECK(yyjson_is_obj(root));

    const yyjson_val *available = yyjson_obj_get(root, "available");
    CHECK(yyjson_is_bool(available));
    const yyjson_val *installed = yyjson_obj_get(root, "installed_locales");
    CHECK(yyjson_is_arr(installed));
    const char *requested = yyjson_get_str(yyjson_obj_get(root, "requested_locale"));
    CHECK_STR_EQ(requested, "zh_CN");           /* 缺省简体，不落 zh_TW */

    /* installed_locales 必须是下划线形式的规范化标识（语言小写 + 地区大写） */
    size_t count = yyjson_arr_size(installed);
    for (size_t i = 0; i < count; i++) {
        const char *id = yyjson_get_str(yyjson_arr_get(installed, i));
        CHECK(id != NULL);
        if (id == NULL) {
            continue;
        }
        CHECK(strchr(id, '-') == NULL);
        CHECK(locale_id_well_formed(id));
    }
    printf("  apple_speech: available=%d installed=%zu%s\n",
           yyjson_get_bool(available) ? 1 : 0, count,
           count > 0 ? "" : "（本机未安装任何离线语种）");

    /* 三条状态必须与 installed_locales 精确对齐：前缀相似不算装了 */
    struct { const char *key, *id; } pairs[] = {
        { "zh_cn_status", "zh_CN" },
        { "en_us_status", "en_US" },
        { "yue_cn_status", "yue_CN" },
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        const char *status = yyjson_get_str(yyjson_obj_get(root, pairs[i].key));
        CHECK(status != NULL);
        if (status == NULL) {
            continue;
        }
        CHECK(status_is_allowed(status));
        bool is_installed = strcmp(status, "installed") == 0;
        bool listed = arr_has_str(installed, pairs[i].id);
        if (is_installed != listed) {
            g_checks++;
            g_failures++;
            fprintf(stderr, "FAIL %s:%d: %s=%s 与 installed_locales(含 %s=%d) 不一致\n",
                    __FILE__, __LINE__, pairs[i].key, status, pairs[i].id,
                    listed ? 1 : 0);
        } else {
            g_checks++;
        }
        /* 极端情形：装了繁体而没装简体时，zh_CN 绝不能因为前缀匹配变 installed */
        if (strcmp(pairs[i].id, "zh_CN") == 0 && !listed
            && (arr_has_str(installed, "zh_TW") || arr_has_str(installed, "zh_HK"))) {
            g_checks++;
            if (is_installed) {
                g_failures++;
                fprintf(stderr, "FAIL %s:%d: zh_TW/zh_HK 被前缀模糊匹配成了 zh_CN\n",
                        __FILE__, __LINE__);
            }
        }
    }
    yyjson_doc_free(doc);
}

/* ======================================================================== */
/* 3. 可用性 + 虚表形态                                                      */
/* ======================================================================== */

static void test_availability(void)
{
    int32_t avail = whispr_apple_is_available();
    CHECK(avail == 0 || avail == 1);
#if !WHISPR_HAS_APPLE_SPEECH
    /* stub 构建（-DWHISPR_ENABLE_APPLE_SPEECH=OFF 或老 SDK）：必须判不可用 */
    CHECK_EQ_INT(avail, 0);
#endif

    /* 与 JSON 里的 available 字段必须是同一个判断 */
    char json[8192];
    if (whispr_apple_query_assets_json(json, sizeof(json)) > 0) {
        yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
        if (doc != NULL) {
            const yyjson_val *root = yyjson_doc_get_root(doc);
            bool json_avail = yyjson_get_bool(yyjson_obj_get(root, "available"));
            CHECK_EQ_INT(json_avail ? 1 : 0, avail);
            yyjson_doc_free(doc);
        }
    }

    /* 句柄为 NULL 时的防御性返回（永不崩、永不挂）
     * 允许 ERR_ARG（新系统上走完参数校验）或 ERR_UNAVAILABLE（老系统 / stub 构建）。 */
    CHECK_EQ_INT(whispr_apple_locale_ready(NULL), -1);
    whispr_apple_destroy(NULL);
    char err[WHISPR_ERRMSG_MAX];
    err[0] = '\0';
    int32_t rrc = whispr_apple_reconfigure(NULL, "zh", err, sizeof(err));
    CHECK(rrc == WHISPR_APPLE_ERR_ARG || rrc == WHISPR_APPLE_ERR_UNAVAILABLE);
    CHECK(err[0] != '\0');
    char text[64];
    err[0] = '\0';
    float dummy[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    int32_t trc = whispr_apple_transcribe(NULL, dummy, 4, WHISPR_SAMPLE_RATE,
                                          text, sizeof(text), err, sizeof(err));
    CHECK(trc == WHISPR_APPLE_ERR_ARG || trc == WHISPR_APPLE_ERR_UNAVAILABLE);
    CHECK(err[0] != '\0');
}

static void test_engine_shape(void)
{
    /* main.c 的 WHISPR_ENGINE_COUNT 槽位缓存靠这两个常量定长，改枚举顺序会静默错位
     * （V5-3a：第 5 引擎 qwen3 追加在 apple 之后，apple 仍为 3，槽位总数升到 5） */
    CHECK_EQ_INT(WHISPR_ENGINE_APPLE, 3);
    CHECK_EQ_INT(WHISPR_ENGINE_COUNT, 5);

    whispr_asr_engine_t *engine = whispr_asr_engine_create(WHISPR_ENGINE_APPLE);
    CHECK(engine != NULL);
    if (engine == NULL) {
        return;
    }
    CHECK_STR_EQ(engine->name, "apple");
    CHECK(engine->sliding_window == false);      /* VAD 切句后整段解码 */
    CHECK(engine->word_timestamps == false);
    CHECK(engine->init != NULL);
    CHECK(engine->transcribe != NULL);
    CHECK(engine->configure != NULL);
    CHECK(engine->free_result != NULL);
    CHECK(engine->destroy != NULL);
    CHECK(engine->impl != NULL);

    /* last_error：永不为 NULL，且是合法空/非空 C 串 */
    const char *why = whispr_engine_apple_last_error();
    CHECK(why != NULL);
    if (why != NULL) {
        CHECK(strlen(why) < WHISPR_ERRMSG_MAX);
    }

    /* 未 init 就 transcribe：不能崩，返回 ENGINE */
    {
        whispr_asr_result_t res;
        float samples[16] = { 0.0f };
        CHECK_EQ_INT(engine->transcribe(engine, samples, 16, WHISPR_SAMPLE_RATE, &res),
                     WHISPR_ERR_ENGINE);
        engine->free_result(engine, &res);
    }

    whispr_asr_engine_destroy(&engine);
    CHECK(engine == NULL);                       /* destroy 必须置空 */
}

/* ======================================================================== */
/* 4. init / transcribe 的实际降级路径                                       */
/* ======================================================================== */

/* 读本机 zh_CN 状态（stub 构建固定 unavailable） */
static const char *local_zh_status(char *json, size_t cap)
{
    if (whispr_apple_query_assets_json(json, cap) <= 0) {
        return "unknown";
    }
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (doc == NULL) {
        return "unknown";
    }
    const yyjson_val *root = yyjson_doc_get_root(doc);
    const char *status = yyjson_get_str(yyjson_obj_get(root, "zh_cn_status"));
    /* status 指向 doc 内存：拷到 json 尾部之外不安全，这里只用于即时比较，
     * 调用方在同一语句内用完即弃。 */
    static char copy[64];
    snprintf(copy, sizeof(copy), "%s", status != NULL ? status : "unknown");
    yyjson_doc_free(doc);
    return copy;
}

/* 合成一段中文语音（离线 macOS `say`）；也可用 WHISPR_TEST_APPLE_WAV 指定现成 WAV */
static bool synth_speech(char *wave_path, size_t cap)
{
    const char *env = getenv("WHISPR_TEST_APPLE_WAV");
    if (env != NULL && env[0] != '\0') {
        snprintf(wave_path, cap, "%s", env);
        return access(wave_path, R_OK) == 0;
    }
    const char *tmpdir = getenv("TMPDIR");
    snprintf(wave_path, cap, "%s/whispr_apple_tts_%d.wav",
             tmpdir != NULL && tmpdir[0] != '\0' ? tmpdir : "/tmp", (int)getpid());
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "say -o \"%s\" --data-format=LEF32@16000 "
             "\"今天下午我们讨论一下下个季度的营销计划，请大家准时参加\" >/dev/null 2>&1",
             wave_path);
    if (system(cmd) != 0) {
        return false;
    }
    return access(wave_path, R_OK) == 0;
}

/* 解码成 16 kHz 单声道 f32（上限 30 s，够验证“输出非空”） */
static float *load_wav_mono16k(const char *path, size_t *out_frames)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, 1,
                                                    WHISPR_SAMPLE_RATE);
    ma_decoder decoder;
    if (ma_decoder_init_file(path, &dcfg, &decoder) != MA_SUCCESS) {
        return NULL;
    }
    const size_t cap = (size_t)WHISPR_SAMPLE_RATE * 30;
    float *buf = (float *)malloc(cap * sizeof(float));
    if (buf == NULL) {
        ma_decoder_uninit(&decoder);
        return NULL;
    }
    ma_uint64 got = 0;
    (void)ma_decoder_read_pcm_frames(&decoder, buf, cap, &got);
    ma_decoder_uninit(&decoder);
    *out_frames = (size_t)got;
    if (got == 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

static void test_init_and_transcribe(void)
{
    char json[8192];
    const char *zh_status = local_zh_status(json, sizeof(json));
    bool installed = strcmp(zh_status, "installed") == 0;
    bool available = whispr_apple_is_available() == 1;

    whispr_config_t cfg;
    whispr_config_defaults(&cfg);
    cfg.lang = WHISPR_LANG_ZH;
    snprintf(cfg.models_dir, sizeof(cfg.models_dir), "%s", "/nonexistent/whispr-test-models");

    whispr_asr_engine_t *engine = whispr_engine_apple_create();
    CHECK(engine != NULL);
    if (engine == NULL) {
        return;
    }

    whispr_error_t rc = engine->init(engine, &cfg);
    printf("  apple init: has_speech=%d available=%d zh_cn=%s -> rc=%d\n",
           WHISPR_HAS_APPLE_SPEECH, available ? 1 : 0, zh_status, (int)rc);

    const char *why = whispr_engine_apple_last_error();

    if (!WHISPR_HAS_APPLE_SPEECH || !available || !installed) {
        /* 没编进来 / 系统不支持 / 资产没装：必须可读地失败，绝不挂死。
         * 但这台机器**没有**真正覆盖 happy path，门禁模式下必须显式失败，
         * 普通模式下打印 SKIP —— 绝不静默绿。 */
        CHECK_EQ_INT(rc, WHISPR_ERR_MODEL_LOAD);
        CHECK(why != NULL && why[0] != '\0');
        if (why != NULL) {
            printf("  reason: %s\n", why);
        }
        /* 失败后 transcribe 仍是干净错误，不崩 */
        whispr_asr_result_t res;
        float samples[16] = { 0.0f };
        CHECK(engine->transcribe(engine, samples, 16, WHISPR_SAMPLE_RATE, &res)
              != WHISPR_OK);
        engine->free_result(engine, &res);
        engine->destroy(engine);
        if (!WHISPR_HAS_APPLE_SPEECH) {
            SKIP_OR_FAIL("本构建 WHISPR_HAS_APPLE_SPEECH=0（WHISPR_ENABLE_APPLE_SPEECH=OFF 或 SDK < 26）");
        } else if (!available) {
            SKIP_OR_FAIL("本机不支持 SpeechTranscriber（需要 macOS 26+）");
        } else {
            SKIP_OR_FAIL("本机未安装 zh_CN 语音资产（zh_cn_status=%s），"
                         "happy path 未被覆盖", zh_status);
        }
        return;
    }

    CHECK_EQ_INT(rc, WHISPR_OK);
    if (rc != WHISPR_OK) {
        engine->destroy(engine);
        return;
    }
    /* init 成功即代表 zh_CN 命中了已安装资产（绝非 zh_TW） */
    CHECK(why != NULL && why[0] == '\0');

    /* 空音频 = 空结果，不是错误，也不该真的去跑 ANE */
    {
        whispr_asr_result_t res;
        CHECK_EQ_INT(engine->transcribe(engine, NULL, 0, WHISPR_SAMPLE_RATE, &res),
                     WHISPR_OK);
        CHECK(res.ok);
        CHECK(res.text == NULL);
        CHECK_EQ_INT(res.len, 0);
        engine->free_result(engine, &res);
    }

    /* 0.5 s 静音：必须给出「文本 或 可读错误」之一，绝不挂死/崩溃。
     * 静音转写结果本身就依赖系统模型版本，故这里只断言契约形态。 */
    {
        const size_t n = WHISPR_SAMPLE_RATE / 2;
        float *samples = (float *)calloc(n, sizeof(float));
        CHECK(samples != NULL);
        if (samples != NULL) {
            whispr_asr_result_t res;
            whispr_error_t trc = engine->transcribe(engine, samples, n,
                                                    WHISPR_SAMPLE_RATE, &res);
            CHECK(trc == WHISPR_OK || trc == WHISPR_ERR_MODEL_LOAD
                  || trc == WHISPR_ERR_ENGINE);
            if (trc == WHISPR_OK) {
                CHECK(res.ok);
                CHECK(res.text == NULL || res.text[res.len] == '\0');
                printf("  0.5 s 静音 -> %zu 字节文本\n", res.len);
            } else {
                const char *e2 = whispr_engine_apple_last_error();
                CHECK(e2 != NULL && e2[0] != '\0');
                printf("  0.5 s 静音 -> 降级：%s\n", e2 != NULL ? e2 : "(null)");
            }
            engine->free_result(engine, &res);
            free(samples);
        }
    }

    /*
     * ---- 真正的 happy path：合成一段中文语音跑 ANE ----
     * 只验证“0.5 s 静音”永远拿不到非空文本，等于 happy path 从未被执行过
     * （上一轮 review 的 P1-2）。这里用系统 `say` 离线合成 4 s 中文语音
     * （或 WHISPR_TEST_APPLE_WAV 指定的现成 WAV），断言：
     *   rc == WHISPR_OK、文本非空、RTF 合理。门禁模式下合成失败也算失败。
     */
    {
        char wav[1024];
        size_t frames = 0;
        float *speech = NULL;
        wav[0] = '\0';
        if (synth_speech(wav, sizeof(wav))) {
            speech = load_wav_mono16k(wav, &frames);
        }
        if (speech == NULL || frames == 0) {
            SKIP_OR_FAIL("无法合成/读取测试语音（`say` 不可用？可设 WHISPR_TEST_APPLE_WAV=…）");
        } else {
            whispr_asr_result_t res;
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            whispr_error_t src = engine->transcribe(engine, speech, frames,
                                                    WHISPR_SAMPLE_RATE, &res);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            double secs = (double)(t1.tv_sec - t0.tv_sec)
                          + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
            double audio_secs = (double)frames / (double)WHISPR_SAMPLE_RATE;
            printf("  ANE happy path: %.2f s 音频 -> rc=%d len=%zu text=\"%s\" "
                   "(%.0f ms, RTF %.3f)\n",
                   audio_secs, (int)src, res.ok ? res.len : (size_t)0,
                   res.text != NULL ? res.text : "", secs * 1000.0,
                   audio_secs > 0 ? secs / audio_secs : 0.0);
            CHECK_EQ_INT(src, WHISPR_OK);
            CHECK(res.ok);
            /* 语音片段必须真的转出文字（空结果 = happy path 没被覆盖） */
            CHECK(res.text != NULL && res.len > 0);
            if (res.text != NULL) {
                CHECK(res.text[res.len] == '\0');
            }
            /* 结果语言标签必须是 zh（zh_CN 命中，不是 zh_TW / en_US） */
            CHECK(strcmp(res.lang, "zh") == 0);
            engine->free_result(engine, &res);
            if (wav[0] != '\0' && getenv("WHISPR_TEST_APPLE_WAV") == NULL) {
                (void)unlink(wav);
            }
        }
        free(speech);
    }

    /* 语种热切换：zh -> en 再切回，必须都给出确定答案（不重建句柄） */
    {
        whispr_config_t en = cfg;
        en.lang = WHISPR_LANG_EN;
        whispr_error_t erc = engine->configure(engine, &en);
        CHECK(erc == WHISPR_OK || erc == WHISPR_ERR_MODEL_LOAD);
        whispr_error_t zrc = engine->configure(engine, &cfg);
        CHECK(zrc == WHISPR_OK || zrc == WHISPR_ERR_MODEL_LOAD);
    }

    engine->destroy(engine);
}

/* ======================================================================== */
/* 5. --stdio hello 的 apple 增量字段                                        */
/* ======================================================================== */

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

static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/*
 * 有界 waitpid：轮询 WNOHANG 直到子进程退出或超时。
 * 返回 true = 已收到子进程；false = 超时（调用方必须再 SIGKILL 兜底）。
 * 绝不像裸 waitpid() 那样无界阻塞 —— 那是本次挂死（父卡 __wait4）的根因。
 */
static bool wait_child_bounded(pid_t pid, double timeout_sec, int *out_status)
{
    double deadline = mono_now() + timeout_sec;
    for (;;) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (out_status != NULL) {
                *out_status = status;
            }
            return true;
        }
        if (r < 0 && errno != EINTR) {
            /* ECHILD 等：已经没有这个子进程，视为已收尾 */
            if (out_status != NULL) {
                *out_status = 0;
            }
            return true;
        }
        if (mono_now() >= deadline) {
            return false;
        }
        struct timespec nap = { 0, 20 * 1000 * 1000 };   /* 20 ms */
        nanosleep(&nap, NULL);
    }
}

/*
 * stdio 子进程的**确定性**收尾（不再依赖 SIGTERM 随机命中主线程去打断 kevent）：
 *
 *   1. 向子进程 stdin 写 {"cmd":"shutdown"} —— 事件循环处理完即置 stop=1 退出；
 *   2. 紧接着关闭 in_pipe[1]（stdin EOF）—— 即使 shutdown 命令没被处理，
 *      stdio 客户端读到 EOF 也会置 stop=1，双保险；
 *   3. 有界等待（CHILD_EXIT_TIMEOUT_SEC）；仍不收尾才 SIGKILL 兜底并 waitpid，
 *      所以整条路径最坏也是有限时长，测试整体永远不会无限挂。
 */
static void shutdown_child(pid_t pid, int in_fd, int out_fd)
{
    static const char kShutdown[] = "{\"cmd\":\"shutdown\"}\n";

    if (in_fd >= 0) {
        (void)write(in_fd, kShutdown, sizeof(kShutdown) - 1);
        close(in_fd);
    }
    if (out_fd >= 0) {
        close(out_fd);
    }

    int status = 0;
    if (!wait_child_bounded(pid, CHILD_EXIT_TIMEOUT_SEC, &status)) {
        fprintf(stderr, "WARN: 子进程 %.2f s 内未退出，SIGKILL 兜底\n",
                CHILD_EXIT_TIMEOUT_SEC);
        kill(pid, SIGKILL);
        /* SIGKILL 不可被忽略/捕获：这里一定会返回 */
        (void)waitpid(pid, &status, 0);
    }

    g_checks++;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        g_failures++;
        fprintf(stderr, "FAIL %s:%d: 子进程未以 0 正常退出（status=0x%x）\n",
                __FILE__, __LINE__, (unsigned)status);
    }
}

static bool read_line(int fd, char *line, size_t cap, double timeout_sec)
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
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) {
            continue;
        }
        char ch;
        ssize_t got = read(fd, &ch, 1);
        if (got <= 0) {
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

static bool read_json_expect(int fd, const char *ev, char *line, size_t cap,
                             double timeout_sec)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + timeout_sec;

    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double t = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        if (t >= deadline) {
            return false;
        }
        if (!read_line(fd, line, cap, deadline - t)) {
            return false;
        }
        yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
        if (doc == NULL) {
            continue;
        }
        const yyjson_val *root = yyjson_doc_get_root(doc);
        const char *got = yyjson_get_str(yyjson_obj_get(root, "ev"));
        bool match = got != NULL && strcmp(got, ev) == 0;
        yyjson_doc_free(doc);
        if (match) {
            return true;
        }
    }
}

static void test_ipc_hello_apple_fields(void)
{
    char binary[WHISPR_PATH_MAX];
    if (!sibling_binary("whisper-core", binary, sizeof(binary))) {
        printf("  skip: 找不到同目录下的 whisper-core（只在 ctest 下跑）\n");
        return;
    }

    int in_pipe[2], out_pipe[2];
    CHECK_EQ_INT(pipe(in_pipe), 0);
    CHECK_EQ_INT(pipe(out_pipe), 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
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

    if (!read_json_expect(out_pipe[0], "hello", line, sizeof(line), 20.0)) {
        CHECK(0 && "hello 超时");
        shutdown_child(pid, in_pipe[1], out_pipe[0]);
        return;
    }

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    CHECK(doc != NULL);
    if (doc != NULL) {
        const yyjson_val *root = yyjson_doc_get_root(doc);

        const yyjson_val *ready = yyjson_obj_get(root, "apple_speech_ready");
        CHECK(yyjson_is_bool(ready));
        bool apple_ready = yyjson_get_bool(ready);
        /* 与进程内同一个判定必须一致 */
        CHECK_EQ_INT(apple_ready ? 1 : 0, whispr_apple_is_available() == 1 ? 1 : 0);

        const yyjson_val *speech = yyjson_obj_get(root, "apple_speech");
        CHECK(yyjson_is_obj(speech));
        if (yyjson_is_obj(speech)) {
            const yyjson_val *avail = yyjson_obj_get(speech, "available");
            CHECK(yyjson_is_bool(avail));
            CHECK_EQ_INT(yyjson_get_bool(avail) ? 1 : 0, apple_ready ? 1 : 0);
            CHECK(yyjson_is_arr(yyjson_obj_get(speech, "installed_locales")));
            const char *zh = yyjson_get_str(yyjson_obj_get(speech, "zh_cn_status"));
            const char *en = yyjson_get_str(yyjson_obj_get(speech, "en_us_status"));
            const char *yue = yyjson_get_str(yyjson_obj_get(speech, "yue_cn_status"));
            CHECK(zh != NULL && status_is_allowed(zh));
            CHECK(en != NULL && status_is_allowed(en));
            CHECK(yue != NULL && status_is_allowed(yue));
            CHECK_STR_EQ(yyjson_get_str(yyjson_obj_get(speech, "requested_locale")),
                         "zh_CN");
        }

        /* engines：基线三引擎在前，"apple" 当且仅当可用时出现 */
        const yyjson_val *engines = yyjson_obj_get(root, "engines");
        CHECK(yyjson_is_arr(engines));
        bool has_apple = arr_has_str(engines, "apple");
        CHECK_EQ_INT(has_apple ? 1 : 0, apple_ready ? 1 : 0);
        CHECK(arr_has_str(engines, "firered"));
        CHECK(arr_has_str(engines, "sensevoice"));

        /* engines_loaded / engines_failed 都带 apple 布尔位 */
        const yyjson_val *loaded = yyjson_obj_get(root, "engines_loaded");
        const yyjson_val *failed = yyjson_obj_get(root, "engines_failed");
        CHECK(yyjson_is_bool(yyjson_obj_get(loaded, "apple")));
        CHECK(yyjson_is_bool(yyjson_obj_get(failed, "apple")));

        yyjson_doc_free(doc);
    }

    shutdown_child(pid, in_pipe[1], out_pipe[0]);
}

/* ======================================================================== */

int main(void)
{
    /* 收尾时要向子进程 stdin 写 shutdown；子进程已经死掉时 write 会拿到
     * EPIPE，默认的 SIGPIPE 会直接把本测试打死成信号退出（没有 FAIL 行）。 */
    signal(SIGPIPE, SIG_IGN);
    {
        const char *req = getenv("WHISPR_TEST_REQUIRE_APPLE");
        g_require_apple = (req != NULL && req[0] != '\0' && strcmp(req, "0") != 0);
    }

    printf("test_v4_apple_speech\n");
    test_clean_punct_spaces();
    test_assets_json();
    test_availability();
    test_engine_shape();
    test_init_and_transcribe();
    test_ipc_hello_apple_fields();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("PASSED: %d checks\n", g_checks);
    return 0;
}
