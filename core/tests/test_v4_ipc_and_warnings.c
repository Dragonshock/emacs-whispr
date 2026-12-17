/*
 * test_v4_ipc_and_warnings.c -- V4-2：硬件告警状态机 / IPC 协议扩展 / 远场接入
 *
 * 覆盖三块（全部离线、确定性、不依赖真合盖笔记本与真麦克风）：
 *
 *   1. whispr_hw_warn_eval 的 6 组正交状态迁移
 *        a. 内置麦 + 合盖 + 300 ms 全零 -> 唯一 1 条 clamshell_mic_cut，
 *           且绝不叠报 hardware_zero_stream
 *        b. 外接 USB 麦 + 合盖 + 真实非零音频 -> 0 告警（合盖桌面模式 0 误报）
 *        c. 开盖 2000 ms 全零 -> 唯一 1 条 hardware_zero_stream；
 *           50 ms 毛刺不误恢复；>= 200 ms 真实音频 -> 唯一 1 条
 *           mic_stream_recovered（active=false，clears 两条断流告警）
 *        d. 暂停 / 静音期间持续全零 -> 0 告警
 *        e. 会议模式 VOICE_ISOLATION -> 唯一 1 条 active=true，切回
 *           WIDE_SPECTRUM -> 唯一 1 条 active=false；听写模式永不触发
 *        f. 先报 hardware_zero_stream 后锁存合盖位 -> 平滑升级为
 *           clamshell_mic_cut，不重复风暴
 *
 *   2. 通过 `whisper-core --stdio` 实测 IPC 协议扩展
 *        - hello 含 V4 全部诊断字段（mic_mode / preferred_mic_mode /
 *          clamshell_closed / has_clamshell / farfield_agc /
 *          voice_processing / realtime_safe_sink_node）
 *        - set_options 返回 {"state":"options_updated","farfield_agc":...}
 *
 *   3. whispr_stream_set_farfield_agc 两级 DSP 接入
 *        - 关闭（默认）：0 行为偏移，VAD 侧链与 ASR 输入都是原始样点
 *        - 打开：VAD 侧链预增益把远场弱语音唤醒（关闭时同一输入 VAD 不触发）
 *        - 句末 FINAL 送 ASR / FINAL 回调的都是 Stage-B 均衡后的缓冲，
 *          句首 ASR 静音垫保持全零，且原始 s->utt 未被改写（零泄漏）
 *
 *   4. 硬件监控串行队列（实机）：真 dispatch 队列 + 40 ms 定时器 + KVO
 *      生命周期；stop 返回后计数不再增长（排空在飞回调）。
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "asr_engine.h"
#include "audio_capture.h"
#include "streaming.h"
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

#define CHECK_STR_EQ(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        const char *_a = (actual);                                             \
        if (_a == NULL || strcmp(_a, (expected)) != 0) {                       \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n",                  \
                    __FILE__, __LINE__, _a != NULL ? _a : "(null)", (expected));\
        }                                                                      \
    } while (0)

#define CHECK_NEAR_DOUBLE(actual, expected, tol)                               \
    do {                                                                       \
        g_checks++;                                                            \
        double _a = (double)(actual);                                          \
        double _e = (double)(expected);                                        \
        double _t = (double)(tol);                                             \
        if (fabs(_a - _e) > _t) {                                              \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %.6f !~ %.6f\n",                       \
                    __FILE__, __LINE__, _a, _e);                               \
        }                                                                      \
    } while (0)

/* ======================================================================== */
/* 1. 硬件告警边沿状态机                                                    */
/* ======================================================================== */

static whispr_hw_warn_input_t make_input(void)
{
    whispr_hw_warn_input_t in;
    memset(&in, 0, sizeof(in));
    in.clamshell_closed = false;
    in.transport        = WHISPR_TRANSPORT_BUILT_IN;
    in.zero_run_ms      = 0;
    in.valid_run_ms     = 0;
    in.mic_mode         = WHISPR_MIC_MODE_STANDARD;
    in.is_meeting       = false;
    in.paused_or_muted  = false;
    return in;
}

/* 推进一次；返回事件条数（0/1），并把内容拷到一个便于断言的小结构体 */
typedef struct {
    int         count;
    char        code[WHISPR_HW_WARN_CODE_MAX];
    bool        active;
    const char *severity;
    const char *msg;
} warn_capture_t;

static void eval_step(whispr_hw_warn_state_t *st, const whispr_hw_warn_input_t *in,
                      warn_capture_t *cap)
{
    whispr_hw_warning_t w;
    memset(&w, 0, sizeof(w));
    cap->count = whispr_hw_warn_eval(st, in, &w) ? 1 : 0;
    if (cap->count == 1) {
        snprintf(cap->code, sizeof(cap->code), "%s", w.code);
        cap->active   = w.active;
        cap->severity = w.severity;
        cap->msg      = w.msg;
    } else {
        cap->code[0] = '\0';
        cap->active  = false;
        cap->severity = NULL;
        cap->msg      = NULL;
    }
}

/* a. 内置麦 + 合盖 + 全零 >= 300 ms */
static void test_warn_clamshell_cut(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    /* 299 ms 还不到阈值：不报 */
    whispr_hw_warn_input_t in = make_input();
    in.clamshell_closed = true;
    in.zero_run_ms      = 299;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 300 ms 触发唯一一条 error */
    in.zero_run_ms = 300;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "clamshell_mic_cut");
    CHECK(cap.active);
    CHECK_STR_EQ(cap.severity, "error");

    /* 继续全零 / 继续合盖：绝不刷屏、绝不叠报 hardware_zero_stream */
    in.zero_run_ms = 60000;
    for (int i = 0; i < 20; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
    CHECK(st.clamshell_mic_cut);
    CHECK(!st.hardware_zero_stream);

    /* 恢复：连续 200 ms 真实音频 -> 一条 info 恢复事件 */
    in.zero_run_ms  = 0;
    in.valid_run_ms = 200;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "mic_stream_recovered");
    CHECK(!cap.active);
    CHECK_STR_EQ(cap.severity, "info");
    CHECK(!st.clamshell_mic_cut);
    /* 再推一次不重复报 */
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);
}

/* b. 外接 USB 麦 + 合盖 + 真实非零音频 -> 0 误报 */
static void test_warn_external_mic_no_false_positive(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    whispr_hw_warn_input_t in = make_input();
    in.clamshell_closed = true;          /* 合盖桌面模式 */
    in.transport        = WHISPR_TRANSPORT_USB;
    in.zero_run_ms      = 0;
    in.valid_run_ms     = 3000;
    for (int i = 0; i < 10; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }

    /* 蓝牙 / 显示器聚合设备同样 0 误报 */
    in.transport = WHISPR_TRANSPORT_BLUETOOTH;
    for (int i = 0; i < 5; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
    in.transport = WHISPR_TRANSPORT_AGGREGATE;
    for (int i = 0; i < 5; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
    CHECK(!st.clamshell_mic_cut);
    CHECK(!st.hardware_zero_stream);
}

/* c. 开盖 2000 ms 全零 / 50 ms 毛刺 / 200 ms 真实音频恢复 */
static void test_warn_zero_stream_and_recovery(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    whispr_hw_warn_input_t in = make_input();
    in.clamshell_closed = false;

    /* 1999 ms：不报 */
    in.zero_run_ms = 1999;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 2000 ms：唯一一条 warn */
    in.zero_run_ms = 2000;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "hardware_zero_stream");
    CHECK(cap.active);
    CHECK_STR_EQ(cap.severity, "warn");

    /* 500 ms 后再看：不刷屏 */
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 50 ms 毛刺：valid_run 只有 50 ms -> 不误恢复，也不重复报断流 */
    in.valid_run_ms = 50;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);
    CHECK(st.hardware_zero_stream);

    /* 199 ms 真实音频：仍不恢复（迟滞阈值为 200 ms） */
    in.valid_run_ms = 199;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 200 ms：唯一一条 info 恢复事件 */
    in.valid_run_ms = 200;
    in.zero_run_ms  = 0;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "mic_stream_recovered");
    CHECK(!cap.active);
    CHECK_STR_EQ(cap.severity, "info");
    CHECK(!st.hardware_zero_stream);

    /* 再推一次：不重复 */
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);
}

/* d. 暂停 / 静音期间持续全零 -> 0 告警 */
static void test_warn_paused_muted_suppressed(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    whispr_hw_warn_input_t in = make_input();
    in.clamshell_closed = true;
    in.zero_run_ms      = 600000;   /* 10 分钟全零 */
    in.paused_or_muted  = true;

    for (int i = 0; i < 10; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
    CHECK(!st.clamshell_mic_cut);
    CHECK(!st.hardware_zero_stream);

    /* 取消静音后立刻按真实计数判定（不会“补报”静音期间的旧计数） */
    in.paused_or_muted = false;
    in.zero_run_ms     = 0;         /* 采集层在静音期间已把计数清零 */
    in.valid_run_ms    = 500;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);
}

/* e. 会议模式语音突显告警 / 听写模式永不触发 */
static void test_warn_voice_isolation(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    whispr_hw_warn_input_t in = make_input();
    in.is_meeting = true;
    in.mic_mode   = WHISPR_MIC_MODE_STANDARD;

    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 误开语音突显：唯一一条 active=true */
    in.mic_mode = WHISPR_MIC_MODE_VOICE_ISOLATION;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "voice_isolation_active");
    CHECK(cap.active);
    CHECK_STR_EQ(cap.severity, "warn");
    for (int i = 0; i < 10; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }

    /* 切回宽谱：唯一一条 active=false */
    in.mic_mode = WHISPR_MIC_MODE_WIDE_SPECTRUM;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "voice_isolation_active");
    CHECK(!cap.active);
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 0);

    /* 听写模式（is_meeting=false）下即使语音突显也 0 告警 */
    whispr_hw_warn_state_t st_dictation;
    memset(&st_dictation, 0, sizeof(st_dictation));
    whispr_hw_warn_input_t dict = make_input();
    dict.is_meeting = false;
    dict.mic_mode   = WHISPR_MIC_MODE_VOICE_ISOLATION;
    for (int i = 0; i < 5; i++) {
        eval_step(&st_dictation, &dict, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
    CHECK(!st_dictation.voice_isolation);
}

/* f. 先 hardware_zero_stream，后锁存合盖位 -> 平滑升级不重复风暴 */
static void test_warn_zero_upgrades_to_clamshell(void)
{
    whispr_hw_warn_state_t st;
    memset(&st, 0, sizeof(st));
    warn_capture_t cap;

    whispr_hw_warn_input_t in = make_input();
    in.clamshell_closed = false;
    in.zero_run_ms      = 2500;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "hardware_zero_stream");
    CHECK(st.hardware_zero_stream);

    /* 用户合上了盖：只产生一条 clamshell（升级），不再重复零流告警 */
    in.clamshell_closed = true;
    in.zero_run_ms      = 3000;
    eval_step(&st, &in, &cap);
    CHECK_EQ_INT(cap.count, 1);
    CHECK_STR_EQ(cap.code, "clamshell_mic_cut");
    CHECK(cap.active);
    CHECK(!st.hardware_zero_stream);
    CHECK(st.clamshell_mic_cut);

    for (int i = 0; i < 20; i++) {
        eval_step(&st, &in, &cap);
        CHECK_EQ_INT(cap.count, 0);
    }
}

/* ======================================================================== */
/* 2. --stdio 端到端：hello 增量字段 + set_options                          */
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

/* 从 pipe 读一行（带超时）；返回是否读到 */
static bool read_line(int fd, char *line, size_t cap, double timeout_sec)
{
    size_t len = 0;
    double deadline = 0.0;
    /* 用单调时钟粗粒度轮询：测试不需要高精度 */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + timeout_sec;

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

/* 读到第一条满足条件的 NDJSON（skip 掉 model_ready / devices_changed 等噪声） */
static bool read_json_expect(int fd, const char *ev, char *line, size_t cap,
                             double timeout_sec)
{
    double deadline = 0.0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 + timeout_sec;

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
        const char *got_ev = yyjson_get_str(yyjson_obj_get(root, "ev"));
        bool match = got_ev != NULL && strcmp(got_ev, ev) == 0;
        yyjson_doc_free(doc);
        if (match) {
            return true;
        }
    }
}

static void test_ipc_stdio_v4_fields(void)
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
        /* stderr 丢弃：whisper-core 可能打印模型/KVO 警告，不影响断言 */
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
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(in_pipe[1]);
        close(out_pipe[0]);
        return;
    }

    yyjson_doc *doc = yyjson_read(line, strlen(line), 0);
    CHECK(doc != NULL);
    if (doc != NULL) {
        const yyjson_val *root = yyjson_doc_get_root(doc);
        /* proto / engines 必须保持 V3 契约不变 */
        CHECK_EQ_INT(yyjson_get_int(yyjson_obj_get(root, "proto")), WHISPR_PROTO_VERSION);
        const yyjson_val *engines = yyjson_obj_get(root, "engines");
        CHECK(yyjson_is_arr(engines));
        CHECK(yyjson_arr_size(engines) >= 2);
        if (yyjson_is_arr(engines)) {
            bool has_firered = false;
            bool has_sensevoice = false;
            size_t i, n;
            yyjson_val *item;
            yyjson_arr_foreach(engines, i, n, item) {
                const char *name = yyjson_get_str(item);
                if (name == NULL) {
                    continue;
                }
                if (strcmp(name, "firered") == 0) {
                    has_firered = true;
                }
                if (strcmp(name, "sensevoice") == 0) {
                    has_sensevoice = true;
                }
            }
            CHECK(has_firered);
            CHECK(has_sensevoice);
        }

        /* V4 增量诊断字段：7 个全部存在且类型正确 */
        const yyjson_val *mic_mode = yyjson_obj_get(root, "mic_mode");
        CHECK(yyjson_is_str(mic_mode));
        const char *mic_mode_s = yyjson_get_str(mic_mode);
        CHECK(mic_mode_s != NULL
              && (strcmp(mic_mode_s, "standard") == 0
                  || strcmp(mic_mode_s, "wide_spectrum") == 0
                  || strcmp(mic_mode_s, "voice_isolation") == 0
                  || strcmp(mic_mode_s, "unknown") == 0));

        const yyjson_val *pref = yyjson_obj_get(root, "preferred_mic_mode");
        CHECK(yyjson_is_str(pref));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "clamshell_closed")));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "has_clamshell")));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "farfield_agc")));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "voice_processing")));
        CHECK(yyjson_is_bool(yyjson_obj_get(root, "realtime_safe_sink_node")));
        yyjson_doc_free(doc);
    }

    /* set_options：未开流也应无损更新并回显 options_updated */
    const char *opt = "{\"cmd\":\"set_options\",\"farfield_agc\":true}\n";
    CHECK_EQ_INT(write(in_pipe[1], opt, strlen(opt)), (ssize_t)strlen(opt));
    bool got_status = false;
    for (int attempt = 0; attempt < 4 && !got_status; attempt++) {
        if (!read_json_expect(out_pipe[0], "status", line, sizeof(line), 10.0)) {
            break;
        }
        yyjson_doc *sdoc = yyjson_read(line, strlen(line), 0);
        if (sdoc == NULL) {
            continue;
        }
        const yyjson_val *root = yyjson_doc_get_root(sdoc);
        const char *state = yyjson_get_str(yyjson_obj_get(root, "state"));
        if (state != NULL && strcmp(state, "options_updated") == 0) {
            got_status = true;
            CHECK(yyjson_get_bool(yyjson_obj_get(root, "farfield_agc")));
        }
        yyjson_doc_free(sdoc);
    }
    CHECK(got_status);
    if (!got_status) {
        printf("  set_options 未返回 options_updated\n");
    }

    /* 关掉后再开一次，验证可反复热切 */
    const char *opt_off = "{\"cmd\":\"set_options\",\"farfield_agc\":false}\n";
    CHECK_EQ_INT(write(in_pipe[1], opt_off, strlen(opt_off)),
                 (ssize_t)strlen(opt_off));
    bool got_off = false;
    for (int attempt = 0; attempt < 4 && !got_off; attempt++) {
        if (!read_json_expect(out_pipe[0], "status", line, sizeof(line), 10.0)) {
            break;
        }
        yyjson_doc *sdoc = yyjson_read(line, strlen(line), 0);
        if (sdoc == NULL) {
            continue;
        }
        const yyjson_val *root = yyjson_doc_get_root(sdoc);
        const char *state = yyjson_get_str(yyjson_obj_get(root, "state"));
        if (state != NULL && strcmp(state, "options_updated") == 0) {
            got_off = true;
            CHECK(!yyjson_get_bool(yyjson_obj_get(root, "farfield_agc")));
        }
        yyjson_doc_free(sdoc);
    }
    CHECK(got_off);

    const char *bye = "{\"cmd\":\"shutdown\"}\n";
    (void)write(in_pipe[1], bye, strlen(bye));
    (void)read_json_expect(out_pipe[0], "bye", line, sizeof(line), 10.0);

    /* 收尾：最多等 5 秒，超时就 SIGKILL（绝不让测试挂住） */
    bool reaped = false;
    for (int i = 0; i < 50; i++) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        struct timespec nap = { 0, 100 * 1000 * 1000 };
        nanosleep(&nap, NULL);
    }
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    close(in_pipe[1]);
    close(out_pipe[0]);
}

/* ======================================================================== */
/* 3. 硬件监控串行队列（实机：真 dispatch 队列 + 定时器 + KVO 生命周期）     */
/* ======================================================================== */

static _Atomic int g_tick_calls;

static uint64_t stub_u64(void *ctx)
{
    (void)ctx;
    atomic_fetch_add_explicit(&g_tick_calls, 1, memory_order_relaxed);
    return 0;
}

static bool stub_bool(void *ctx)
{
    (void)ctx;
    return true;   /* 暂停中：状态机不会产生任何告警 */
}

static whispr_transport_t stub_transport(void *ctx)
{
    (void)ctx;
    return WHISPR_TRANSPORT_BUILT_IN;
}

static int g_warn_calls;

static void stub_warning(void *ctx, const whispr_hw_warning_t *w)
{
    (void)ctx;
    (void)w;
    g_warn_calls++;
}

static void test_hw_monitor_lifecycle(void)
{
    atomic_store_explicit(&g_tick_calls, 0, memory_order_relaxed);
    g_warn_calls = 0;

    whispr_hw_monitor_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.zero_run_ms     = stub_u64;
    cfg.valid_run_ms    = stub_u64;
    cfg.transport       = stub_transport;
    cfg.paused_or_muted = stub_bool;
    cfg.on_warning      = stub_warning;
    cfg.ctx             = NULL;
    cfg.is_meeting      = false;
    cfg.interval_ms     = 40;
    cfg.first_check_ms  = 20;

    whispr_hw_monitor_t *m = whispr_mac_hw_monitor_start(&cfg);
    CHECK(m != NULL);
    if (m == NULL) {
        return;
    }

    /* 等若干次 tick：证明自建串行队列上的定时器真的在跑 */
    struct timespec nap = { 0, 200 * 1000 * 1000 };
    nanosleep(&nap, NULL);
    int ticks = atomic_load_explicit(&g_tick_calls, memory_order_relaxed);
    CHECK(ticks >= 2);

    /* 暂停中，状态机不得产生任何告警 */
    CHECK_EQ_INT(g_warn_calls, 0);

    /* stop 必须在返回时排空在飞回调：之后计数不再增长 */
    whispr_mac_hw_monitor_stop(m);
    int after_stop = atomic_load_explicit(&g_tick_calls, memory_order_relaxed);
    nanosleep(&nap, NULL);
    int later = atomic_load_explicit(&g_tick_calls, memory_order_relaxed);
    CHECK_EQ_INT(later, after_stop);

    /* NULL 安全 */
    whispr_mac_hw_monitor_stop(NULL);
    whispr_mac_hw_monitor_set_meeting(NULL, true);
}

/* ======================================================================== */
/* 4. streaming 两级远场接入（假 ASR + 假 VAD）                              */
/* ======================================================================== */

typedef struct {
    double threshold;
    bool   current;
} tf_vad_t;

static void tf_vad_accept(void *ctx, const float *samples, size_t n)
{
    tf_vad_t *v = (tf_vad_t *)ctx;
    if (n == 0) {
        return;
    }
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        double x = (double)samples[i];
        sum += x * x;
    }
    v->current = sqrt(sum / (double)n) > v->threshold;
}

static bool tf_vad_detected(void *ctx)
{
    return ((tf_vad_t *)ctx)->current;
}

static void tf_vad_noop(void *ctx)
{
    (void)ctx;
}

#define TF_CAPTURE_MAX 65536

typedef struct {
    int    calls;
    int    finals;
    float  last_peak;
    size_t last_len;
    float  last[TF_CAPTURE_MAX];
} tf_asr_t;

static whispr_error_t tf_asr_transcribe(whispr_asr_engine_t *self,
                                        const float *samples, size_t n,
                                        int sample_rate, whispr_asr_result_t *out)
{
    (void)sample_rate;
    tf_asr_t *f = (tf_asr_t *)self->impl;
    whispr_asr_result_init(out);
    f->calls++;
    f->last_len = n;

    float peak = 0.0f;
    size_t copy = n < TF_CAPTURE_MAX ? n : TF_CAPTURE_MAX;
    for (size_t i = 0; i < n; i++) {
        float a = fabsf(samples[i]);
        if (a > peak) {
            peak = a;
        }
    }
    for (size_t i = 0; i < copy; i++) {
        f->last[i] = samples[i];
    }
    f->last_peak = peak;

    const char *text = "远场测试";
    out->text = (char *)malloc(strlen(text) + 1);
    if (out->text == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(out->text, text, strlen(text) + 1);
    out->len = strlen(text);
    out->ok  = true;
    return WHISPR_OK;
}

static void tf_asr_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *r)
{
    (void)self;
    free(r->text);
    whispr_asr_result_init(r);
}

static void tf_asr_destroy(whispr_asr_engine_t *self)
{
    free(self->impl);
    free(self);
}

static whispr_asr_engine_t *tf_asr_create(tf_asr_t **impl_out)
{
    whispr_asr_engine_t *engine =
        (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    tf_asr_t *impl = (tf_asr_t *)calloc(1, sizeof(*impl));
    if (engine == NULL || impl == NULL) {
        free(engine);
        free(impl);
        return NULL;
    }
    engine->name        = "fake";
    engine->transcribe  = tf_asr_transcribe;
    engine->free_result = tf_asr_free_result;
    engine->destroy     = tf_asr_destroy;
    engine->impl        = impl;
    if (impl_out != NULL) {
        *impl_out = impl;
    }
    return engine;
}

typedef struct {
    int          finals;
    float        peak;
    const float *audio;
    size_t       audio_len;
    float        snapshot[TF_CAPTURE_MAX];
    size_t       snapshot_len;
} tf_events_t;

static void tf_capture_event(void *ctx, const whispr_stream_event_t *ev)
{
    tf_events_t *c = (tf_events_t *)ctx;
    if (ev->kind != WHISPR_STREAM_FINAL) {
        return;
    }
    c->finals++;
    c->audio     = ev->audio_samples;
    c->audio_len = ev->audio_len;
    c->peak      = 0.0f;
    size_t n = ev->audio_len < TF_CAPTURE_MAX ? ev->audio_len : TF_CAPTURE_MAX;
    if (ev->audio_samples != NULL) {
        for (size_t i = 0; i < ev->audio_len; i++) {
            float a = fabsf(ev->audio_samples[i]);
            if (a > c->peak) {
                c->peak = a;
            }
        }
        for (size_t i = 0; i < n; i++) {
            c->snapshot[i] = ev->audio_samples[i];
        }
    }
    c->snapshot_len = n;
}

/* 生成远场弱语音：440 Hz 正弦，峰值 amplitude */
static void fill_weak_speech(float *buf, size_t n, size_t offset, float amplitude)
{
    for (size_t i = 0; i < n; i++) {
        double t = (double)(i + offset) / (double)WHISPR_SAMPLE_RATE;
        buf[i] = amplitude * (float)sin(2.0 * M_PI * 440.0 * t);
    }
}

static void feed_amp(whispr_stream_t *stream, double seconds, float amplitude)
{
    enum { CHUNK = 320 };
    float buf[CHUNK];
    size_t total = (size_t)(seconds * WHISPR_SAMPLE_RATE);
    for (size_t done = 0; done < total; done += CHUNK) {
        size_t n = (total - done) < CHUNK ? (total - done) : CHUNK;
        fill_weak_speech(buf, n, done, amplitude);
        (void)whispr_stream_feed(stream, buf, n);
    }
}

/*
 * 模拟真实远场会议的一小段：先 0.5 s 空调底噪（让 VAD 侧链的底噪跟踪
 * 落到真实环境值），再来 3 s 3~4 米外的微弱人声。
 */
static void feed_farfield_scene(whispr_stream_t *stream, bool flush_after)
{
    feed_amp(stream, 0.5, 0.0015f);   /* 房间底噪 RMS ~0.00106 */
    feed_amp(stream, 3.0, 0.008f);    /* 远场弱语音 RMS ~0.00566 */
    if (flush_after) {
        (void)whispr_stream_flush(stream);
    }
}

static void feed_weak_speech(whispr_stream_t *stream, double seconds, float amplitude,
                             bool flush_after)
{
    feed_amp(stream, seconds, amplitude);
    if (flush_after) {
        (void)whispr_stream_flush(stream);
    }
}

static whispr_vad_config_t tf_vad_config(void)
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

static void test_stream_farfield_dsp(void)
{
    whispr_vad_config_t vcfg = tf_vad_config();

    /* ---- A. 默认（farfield 关闭）与打开前后开关查询 ---- */
    {
        tf_vad_t vad;
        memset(&vad, 0, sizeof(vad));
        vad.threshold = 0.003;   /* 能检出弱语音，只看“原始样点是否被改写” */

        tf_asr_t *asr_impl = NULL;
        whispr_asr_engine_t *asr = tf_asr_create(&asr_impl);
        CHECK(asr != NULL);

        whispr_vad_iface_t iface;
        memset(&iface, 0, sizeof(iface));
        iface.ctx      = &vad;
        iface.accept   = tf_vad_accept;
        iface.detected = tf_vad_detected;
        iface.clear    = tf_vad_noop;
        iface.drain    = tf_vad_noop;

        whispr_stream_t *s = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(s != NULL);
        CHECK(!whispr_stream_farfield_agc(s));   /* 默认 false：单测零偏移 */

        tf_events_t ev;
        memset(&ev, 0, sizeof(ev));
        whispr_stream_set_event_fn(s, tf_capture_event, &ev);

        feed_weak_speech(s, 3.0, 0.01f, true);
        CHECK(ev.finals >= 1);
        if (ev.finals >= 1) {
            /* 关闭时 ASR 直接拿原始样点：峰值就是输入的 0.01 */
            CHECK(asr_impl->last_peak > 0.008f && asr_impl->last_peak < 0.012f);
            /* FINAL 回调拿到的也是原始 s->utt（未均衡） */
            CHECK(ev.peak > 0.008f && ev.peak < 0.012f);
            /* 句首 300 ms 静音垫必须全零 */
            size_t head = (size_t)(WHISPR_STREAM_ASR_HEAD_PAD_MS
                                   * WHISPR_SAMPLE_RATE / 1000);
            for (size_t i = 0; i < head && i < ev.snapshot_len; i++) {
                CHECK(ev.snapshot[i] == 0.0f);
                if (ev.snapshot[i] != 0.0f) {
                    break;
                }
            }
        }

        /* 打开再关闭：纯原子切换，不崩溃 */
        whispr_stream_set_farfield_agc(s, true);
        CHECK(whispr_stream_farfield_agc(s));
        whispr_stream_set_farfield_agc(s, false);
        CHECK(!whispr_stream_farfield_agc(s));

        whispr_stream_destroy(s);
        asr->destroy(asr);
    }

    /* ---- B. farfield 关闭时，同一弱语音不会被 VAD 侧链唤醒 ---- */
    {
        tf_vad_t vad;
        memset(&vad, 0, sizeof(vad));
        vad.threshold = 0.02;    /* 弱语音原始 RMS ~0.007 < 0.02 */

        tf_asr_t *asr_impl = NULL;
        whispr_asr_engine_t *asr = tf_asr_create(&asr_impl);
        whispr_vad_iface_t iface;
        memset(&iface, 0, sizeof(iface));
        iface.ctx      = &vad;
        iface.accept   = tf_vad_accept;
        iface.detected = tf_vad_detected;
        iface.clear    = tf_vad_noop;
        iface.drain    = tf_vad_noop;

        whispr_stream_t *s = whispr_stream_create(asr, &iface, &vcfg);
        CHECK(s != NULL);
        CHECK(!whispr_stream_farfield_agc(s));

        tf_events_t ev;
        memset(&ev, 0, sizeof(ev));
        whispr_stream_set_event_fn(s, tf_capture_event, &ev);

        feed_weak_speech(s, 3.0, 0.01f, true);
        CHECK_EQ_INT(ev.finals, 0);
        CHECK_EQ_INT(asr_impl->calls, 0);

        /* ---- C. 打开 farfield：VAD 侧链预增益唤醒远场弱语音 ---- */
        whispr_stream_set_farfield_agc(s, true);
        CHECK(whispr_stream_farfield_agc(s));
        feed_farfield_scene(s, true);
        CHECK(ev.finals >= 1);
        if (ev.finals >= 1) {
            /* 侧链被放大到 VAD 门限之上（否则根本不会有 final） */
            CHECK(vad.current);
            /* ASR 输入是 Stage-B 均衡后的缓冲：0.008 峰值的远场弱语音被
             * 抬到约 0.12（15x 上限内），原始只有 0.008。 */
            CHECK(asr_impl->last_peak > 0.05f);
            CHECK(asr_impl->last_peak < 1.0f);
            /* FINAL 回调与 ASR 拿到的是同一份均衡音频 */
            CHECK_NEAR_DOUBLE(ev.peak, asr_impl->last_peak, 1e-6);

            size_t head = (size_t)(WHISPR_STREAM_ASR_HEAD_PAD_MS
                                   * WHISPR_SAMPLE_RATE / 1000);
            for (size_t i = 0; i < head && i < ev.snapshot_len; i++) {
                CHECK(ev.snapshot[i] == 0.0f);
                if (ev.snapshot[i] != 0.0f) {
                    break;
                }
            }
            /* 绝不削波 / 无 NaN */
            for (size_t i = 0; i < ev.snapshot_len; i++) {
                CHECK(isfinite(ev.snapshot[i]));
                CHECK(fabsf(ev.snapshot[i]) < 1.0f);
                if (!isfinite(ev.snapshot[i]) || fabsf(ev.snapshot[i]) >= 1.0f) {
                    break;
                }
            }
        }

        /* 关闭后恢复原始路径（0 行为偏移） */
        whispr_stream_set_farfield_agc(s, false);
        CHECK(!whispr_stream_farfield_agc(s));

        whispr_stream_destroy(s);
        asr->destroy(asr);
    }
}

/* ======================================================================== */

int main(void)
{
    printf("test_v4_ipc_and_warnings\n");

    printf(" [1/6] 内置麦合盖 >= 300ms 全零 -> 唯一 clamshell_mic_cut\n");
    test_warn_clamshell_cut();

    printf(" [2/6] 外接 USB/蓝牙麦合盖 + 非零音频 -> 0 误报\n");
    test_warn_external_mic_no_false_positive();

    printf(" [3/6] 开盖 2000ms 全零 -> zero_stream + 200ms 恢复\n");
    test_warn_zero_stream_and_recovery();

    printf(" [4/6] 暂停/静音期间全零 -> 0 告警\n");
    test_warn_paused_muted_suppressed();

    printf(" [5/6] 会议语音突显告警 / 听写永不触发\n");
    test_warn_voice_isolation();

    printf(" [6/6] zero_stream -> clamshell 平滑升级\n");
    test_warn_zero_upgrades_to_clamshell();

    printf(" [IPC] --stdio hello 增量字段与 set_options\n");
    test_ipc_stdio_v4_fields();

    printf(" [DSP] streaming 两级远场接入（假 ASR + 静音/弱语音）\n");
    test_stream_farfield_dsp();

    printf(" [HW] com.emacs-whispr.hw_monitor 队列/定时器/KVO 生命周期\n");
    test_hw_monitor_lifecycle();

    if (g_failures == 0) {
        printf("OK: %d checks passed\n", g_checks);
        return 0;
    }
    fprintf(stderr, "FAILED: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
