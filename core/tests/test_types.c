/*
 * test_types.c -- whispr_types.h / whispr_types.c 的离线单测（M0-A）
 *
 * 纯 C11、零第三方依赖、无音频/模型 IO，可在任何 CI 上直接跑：
 *   cmake --build build && ctest --test-dir build --output-on-failure
 *
 * 覆盖：
 *   - 编译期常量（采样率 / 帧长 / 缓冲上限）互相自洽
 *   - whispr_config_defaults() 填出的默认值符合设计约束
 *   - 枚举 -> 字符串映射对全部取值都不落空
 *   - 链接冒烟：whispr_core 静态库确实提供了 yyjson 与 miniaudio 符号
 *     （R1 曾把 .c 塞进 target_link_libraries，导致单测既缺 -I 也缺实现）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "whispr_types.h"

/* 下面两个头文件不定义实现宏：只拿声明，实现来自 whispr_core 静态库 */
#include "yyjson.h"
#include "miniaudio.h"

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

#define CHECK_STR_EQ(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        const char *_a = (actual);                                             \
        if (_a == NULL || strcmp(_a, (expected)) != 0) {                       \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n",                  \
                    __FILE__, __LINE__, _a ? _a : "(null)", (expected));       \
        }                                                                      \
    } while (0)

static void test_constants(void)
{
    /* 16 kHz / 20 ms 一帧 = 320 samples；VAD 与 ASR 都按这个块推进 */
    CHECK(WHISPR_SAMPLE_RATE == 16000);
    CHECK(WHISPR_CHANNELS == 1);
    CHECK(WHISPR_SAMPLE_BYTES == (int)sizeof(float));
    CHECK(WHISPR_FRAME_SAMPLES == 320);
    CHECK(WHISPR_FRAME_SAMPLES == (WHISPR_SAMPLE_RATE * WHISPR_FRAME_MS) / 1000);

    /* 定长缓冲：热路径不允许分配内存，所以上限必须够大且是编译期常量 */
    CHECK(WHISPR_UID_MAX > 0);
    CHECK(WHISPR_TEXT_MAX > WHISPR_WORD_MAX);
    CHECK(WHISPR_PROTO_VERSION >= 1);

    CHECK(WHISPR_VERSION != NULL && WHISPR_VERSION[0] != '\0');
    CHECK_STR_EQ(WHISPR_BUNDLE_ID, "com.emacs-whispr.whispercore");
}

static void test_config_defaults(void)
{
    whispr_config_t cfg;
    memset(&cfg, 0xA5, sizeof(cfg));   /* 脏内存，验证函数确实完整初始化 */

    whispr_config_defaults(&cfg);

    CHECK(cfg.engine == WHISPR_ENGINE_SENSEVOICE);
    CHECK(cfg.lang == WHISPR_LANG_AUTO);
    CHECK(cfg.run_mode == WHISPR_RUN_SOCKET);

    CHECK_STR_EQ(cfg.socket_path, WHISPR_DEFAULT_SOCKET);
    CHECK_STR_EQ(cfg.models_dir, WHISPR_DEFAULT_MODELS_DIR);
    CHECK(strstr(cfg.vad_model_path, "silero_vad.onnx") != NULL);
    CHECK(strstr(cfg.asr_model_path, "sense-voice") != NULL);
    CHECK(strstr(cfg.asr_tokens_path, "tokens.txt") != NULL);

    /* 默认走系统默认麦克风，且不抢占系统音频（会议模式需显式开启） */
    CHECK(cfg.mic_uid[0] == '\0');
    CHECK(cfg.system_audio == false);
    CHECK(cfg.system_audio_pid == 0);
    CHECK(cfg.save_audio_path[0] == '\0');

    CHECK(cfg.level_hz > 0);
    CHECK(cfg.idle_exit_seconds >= 0);
    CHECK(cfg.hotword_count == 0);

    /* VAD 默认值必须落在合理区间，否则 M1 会一上来就疯狂断句 */
    CHECK(cfg.vad.vad_threshold > 0.0f && cfg.vad.vad_threshold < 1.0f);
    CHECK(cfg.vad.vad_min_silence_ms > 0);
    CHECK(cfg.vad.vad_min_speech_ms > 0);
    CHECK(cfg.vad.vad_max_speech_ms > cfg.vad.vad_min_speech_ms);
    CHECK(cfg.vad.window_ms > 0);
    CHECK(cfg.vad.keep_tail_words == true);

    /* 路径字段必须 NUL 结尾，避免后续 strlen 越界 */
    CHECK(cfg.socket_path[sizeof(cfg.socket_path) - 1] == '\0');
    CHECK(cfg.models_dir[sizeof(cfg.models_dir) - 1] == '\0');
}

static void test_config_defaults_null(void)
{
    /* NULL 不能崩（M0-B 的参数解析会先把结构体清零） */
    whispr_config_defaults(NULL);
}

static void test_enum_strings(void)
{
    static const whispr_perm_status_t perms[] = {
        WHISPR_PERM_UNKNOWN, WHISPR_PERM_NOT_DETERMINED, WHISPR_PERM_AUTHORIZED,
        WHISPR_PERM_DENIED,  WHISPR_PERM_RESTRICTED,
    };
    for (size_t i = 0; i < sizeof(perms) / sizeof(perms[0]); i++) {
        const char *s = whispr_perm_status_str(perms[i]);
        CHECK(s != NULL && s[0] != '\0');
    }
    CHECK_STR_EQ(whispr_perm_status_str(WHISPR_PERM_AUTHORIZED), "authorized");
    /* 越界取值也必须返回可打印字符串而不是 NULL */
    CHECK(whispr_perm_status_str((whispr_perm_status_t)999) != NULL);

    static const whispr_error_t errs[] = {
        WHISPR_OK, WHISPR_ERR_INVALID_ARG, WHISPR_ERR_NOT_FOUND,
        WHISPR_ERR_PERM_MIC, WHISPR_ERR_PERM_SYSTEM, WHISPR_ERR_AUDIO_DEVICE,
        WHISPR_ERR_AUDIO_OPEN, WHISPR_ERR_MODEL_LOAD, WHISPR_ERR_ENGINE,
        WHISPR_ERR_IPC, WHISPR_ERR_PROTOCOL, WHISPR_ERR_BUSY,
        WHISPR_ERR_OOM, WHISPR_ERR_INTERNAL,
    };
    for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++) {
        const char *s = whispr_error_str(errs[i]);
        CHECK(s != NULL && s[0] != '\0');
    }
    CHECK_STR_EQ(whispr_error_str(WHISPR_OK), "ok");
    CHECK_STR_EQ(whispr_error_str(WHISPR_ERR_OOM), "out_of_memory");
    CHECK(whispr_error_str((whispr_error_t)999) != NULL);
}

static void test_link_smoke(void)
{
    /* miniaudio：符号来自 whispr_core（miniaudio_impl.c 单实现单元） */
    const char *ma_ver = ma_version_string();
    CHECK(ma_ver != NULL && ma_ver[0] != '\0');

    /* yyjson：模板同 main.c 的 hello probe，最少限度地序列化一次 */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    CHECK(doc != NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "hello");
    yyjson_mut_obj_add_int(doc, root, "proto", WHISPR_PROTO_VERSION);

    char *json = yyjson_mut_write(doc, 0, NULL);
    CHECK(json != NULL);
    if (json != NULL) {
        CHECK(strstr(json, "\"ev\":\"hello\"") != NULL);
        CHECK(strstr(json, "\"proto\":1") != NULL);

        /* 回读一遍，验证读接口也链接完整 */
        yyjson_doc *rdoc = yyjson_read(json, strlen(json), 0);
        CHECK(rdoc != NULL);
        if (rdoc != NULL) {
            yyjson_val *rroot = yyjson_doc_get_root(rdoc);
            CHECK(yyjson_is_obj(rroot));
            CHECK_STR_EQ(yyjson_get_str(yyjson_obj_get(rroot, "ev")), "hello");
            yyjson_doc_free(rdoc);
        }
        free(json);
    }
    yyjson_mut_doc_free(doc);
}

int main(void)
{
    test_constants();
    test_config_defaults();
    test_config_defaults_null();
    test_enum_strings();
    test_link_smoke();

    if (g_failures != 0) {
        fprintf(stderr, "test_types: %d/%d 项检查失败\n", g_failures, g_checks);
        return 1;
    }
    printf("test_types: 全部 %d 项检查通过\n", g_checks);
    return 0;
}
