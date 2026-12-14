/*
 * test_sys_audio.c -- macOS 平台层音频单测（M2-A）
 *
 * 覆盖 M2-A 新增的三块能力：
 *   1. whispr_mac_list_audio_processes()：枚举 CoreAudio 进程对象
 *   2. whiskpr_mac_add/remove_device_listener()：热插拔监听注册/注销
 *   3. whispr_sys_audio_*（Core Audio Process Tap）：
 *        - 参数校验与 NULL 安全
 *        - 目标 PID 不存在时的可控错误（NOT_FOUND）与幂等回滚
 *        - 未授权时的优雅清理（返回 PERM_SYSTEM，不留 Tap / Aggregate）
 *        - 真的开起来时能被消费者侧读成 16 kHz mono float32
 *
 * 全程必须在 ASan/UBSan 下零泄漏、零未定义行为：
 *   cmake -B build-asan -DWHISPR_ENABLE_ASAN=ON && ctest --test-dir build-asan
 *
 * 注意：本单测会真的去碰 CoreAudio（TCC 未授权时也只是拿到清晰错误码），
 * 所以只在 macOS 上构建运行 —— 与 CMakeLists 的 APPLE 限制一致。
 */
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "audio_capture.h"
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
        long _a = (long)(actual);                                              \
        long _e = (long)(expected);                                            \
        if (_a != _e) {                                                        \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %ld != %ld\n",                        \
                    __FILE__, __LINE__, _a, _e);                               \
        }                                                                      \
    } while (0)

/* ============================ 1. 进程枚举 ============================ */

static void test_list_audio_processes(void)
{
    /* out == NULL && max_count == 0 是“只查总数”的合法调用 */
    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total == -WHISPR_ERR_AUDIO_DEVICE) {
        /* macOS < 14.2：整个能力不存在，后续断言没有意义 */
        fprintf(stderr, "skip 进程枚举（macOS < 14.2）\n");
        return;
    }
    CHECK(total >= 0);
    if (total <= 0) {
        fprintf(stderr, "note 进程枚举返回 0 个（当前会话可能没有 CoreAudio 客户端）\n");
        return;
    }

    /* 参数校验：out 为空但 max_count 非 0 必须报错，不能崩 */
    CHECK_EQ_I(whispr_mac_list_audio_processes(NULL, 4), -WHISPR_ERR_INVALID_ARG);

    size_t capacity = (size_t)total;
    whispr_audio_process_t *procs =
        (whispr_audio_process_t *)calloc(capacity, sizeof(*procs));
    CHECK(procs != NULL);
    if (procs == NULL) {
        return;
    }

    int written = whispr_mac_list_audio_processes(procs, capacity);
    CHECK(written >= 0);
    CHECK(written <= total);

    for (int i = 0; i < written; i++) {
        const whispr_audio_process_t *p = &procs[i];
        /* pid 恒 > 0：0/负数是转译失败的残留，绝不能出现在结果里 */
        CHECK(p->pid > 0);
        /* 名称一定非空（App 名 -> 可执行名 -> bundle id -> "pid N" 逐级兜底） */
        CHECK(p->name[0] != '\0');
        CHECK(strlen(p->name) < sizeof(p->name));
        CHECK(strlen(p->bundle_id) < sizeof(p->bundle_id));
    }

    /* 排序约定：正在发声的进程必须全部排在非发声进程之前 */
    bool seen_silent = false;
    for (int i = 0; i < written; i++) {
        if (!procs[i].is_running_output) {
            seen_silent = true;
        } else {
            CHECK(!seen_silent);
        }
    }

    /* 截断：max_count 小于总数时只写前 max_count 个，不越界 */
    if (written > 1) {
        whispr_audio_process_t first;
        memset(&first, 0xA5, sizeof(first));
        CHECK_EQ_I(whispr_mac_list_audio_processes(&first, 1), 1);
        CHECK(first.pid == procs[0].pid);
        CHECK(strcmp(first.name, procs[0].name) == 0);
    }

    free(procs);

    /* 反复枚举不应有任何泄漏（ASan 会盯着这里） */
    for (int round = 0; round < 5; round++) {
        int again = whispr_mac_list_audio_processes(NULL, 0);
        CHECK(again >= 0);
    }
}

/* ========================== 2. 热插拔监听 ========================== */

static _Atomic int g_device_events;

static void on_devices_changed(void *ctx)
{
    (void)ctx;
    /* 回调跑在 CoreAudio 的 dispatch 队列线程上：这里只做原子自增，
     * 与真实实现（whispr_ipc_post_json）一样属于非阻塞动作。 */
    atomic_fetch_add_explicit(&g_device_events, 1, memory_order_relaxed);
}

static void test_device_listener(void)
{
    uint64_t gen_before = whispr_mac_device_change_generation();

    /* 参数校验 */
    uint64_t token = 12345;
    CHECK_EQ_I(whispr_mac_add_device_listener(NULL, NULL, &token), WHISPR_ERR_INVALID_ARG);
    CHECK(token == 0);
    CHECK_EQ_I(whispr_mac_add_device_listener(on_devices_changed, NULL, NULL),
               WHISPR_ERR_INVALID_ARG);

    /* 注销无效令牌必须是安全的空操作（幂等），不能崩也不能泄漏 */
    whispr_mac_remove_device_listener(0);
    whispr_mac_remove_device_listener(0xDEADBEEFULL);

    /* 注册 -> 注销 反复循环：每轮都要新建/销毁 block 与队列条目 */
    for (int round = 0; round < 32; round++) {
        uint64_t t = 0;
        CHECK_EQ_I(whispr_mac_add_device_listener(on_devices_changed, NULL, &t), WHISPR_OK);
        CHECK(t != 0);
        whispr_mac_remove_device_listener(t);
        /* 重复注销同一个令牌：静默返回 */
        whispr_mac_remove_device_listener(t);
    }

    /* 多个监听者共存，注销顺序打乱也要各自独立 */
    uint64_t tokens[4] = { 0, 0, 0, 0 };
    static const int order[4] = { 2, 0, 3, 1 };
    for (int i = 0; i < 4; i++) {
        CHECK_EQ_I(whispr_mac_add_device_listener(on_devices_changed, NULL, &tokens[i]),
                   WHISPR_OK);
        CHECK(tokens[i] != 0);
    }
    for (int i = 0; i < 4; i++) {
        whispr_mac_remove_device_listener(tokens[order[i]]);
    }

    /* 代际计数单调不减。注意：HAL 在注册监听时通常立刻回调一次，
     * 所以这里不断言“等于注册前的值”，只断言不回退。 */
    uint64_t gen_after = whispr_mac_device_change_generation();
    CHECK(gen_after >= gen_before);
}

/* ====================== 3. 系统音频能力状态 ====================== */

static void test_sys_audio_caps(void)
{
    CHECK_EQ_I(whispr_mac_sys_audio_caps(NULL), WHISPR_ERR_INVALID_ARG);

    whispr_sys_audio_caps_t caps;
    memset(&caps, 0xA5, sizeof(caps));
    CHECK_EQ_I(whispr_mac_sys_audio_caps(&caps), WHISPR_OK);

    CHECK(caps.permission >= WHISPR_PERM_UNKNOWN);
    CHECK(caps.permission <= WHISPR_PERM_RESTRICTED);
    /* 不支持 Process Tap 的系统上权限状态无从谈起，必须是 UNKNOWN */
    if (!caps.supported) {
        CHECK(caps.permission == WHISPR_PERM_UNKNOWN);
    }
}

/* ========================== 4. Tap 生命周期 ========================== */

static void test_sys_audio_null_and_defaults(void)
{
    /* NULL 全套 API 都必须安全 */
    whispr_sys_audio_stop(NULL);
    whispr_sys_audio_destroy(NULL);
    CHECK_EQ_I(whispr_sys_audio_start(NULL), WHISPR_ERR_INVALID_ARG);
    CHECK(whispr_sys_audio_running(NULL) == false);
    CHECK_EQ_I(whispr_sys_audio_native_rate(NULL), 0);
    CHECK_EQ_I(whispr_sys_audio_native_channels(NULL), 0);
    CHECK_EQ_I(whispr_sys_audio_overflow_samples(NULL), 0);
    CHECK(strcmp(whispr_sys_audio_detail(NULL), "") == 0);

    float buf[64];
    CHECK_EQ_I(whispr_sys_audio_read_16k(NULL, buf, 64), 0);

    /* 默认配置 */
    whispr_sys_audio_t *sa = whispr_sys_audio_create(NULL);
    CHECK(sa != NULL);
    if (sa == NULL) {
        return;
    }
    CHECK(whispr_sys_audio_running(sa) == false);
    CHECK_EQ_I(whispr_sys_audio_native_rate(sa), 0);
    CHECK_EQ_I(whispr_sys_audio_native_channels(sa), 0);

    /* 未启动时读取必须返回 0（而不是碰空缓冲） */
    CHECK_EQ_I(whispr_sys_audio_read_16k(sa, buf, 64), 0);
    /* 未启动时 stop / destroy 都是安全的空操作 */
    whispr_sys_audio_stop(sa);
    whispr_sys_audio_destroy(sa);
}

/*
 * 目标 PID 不存在：必须在创建任何 CoreAudio 对象之前就失败，
 * 并且失败是幂等的（反复 start 都是同一个错误、不泄漏）。
 * 用一个必然不存在的 PID，避免依赖本机的进程快照。
 */
static void test_sys_audio_missing_target(void)
{
    whispr_sys_audio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.target_pid = 999999;

    whispr_sys_audio_t *sa = whispr_sys_audio_create(&cfg);
    CHECK(sa != NULL);
    if (sa == NULL) {
        return;
    }

    whispr_error_t rc = whispr_sys_audio_start(sa);
    /* 老系统上整个能力不存在，会先死在版本检查上 */
    CHECK(rc == WHISPR_ERR_NOT_FOUND || rc == WHISPR_ERR_AUDIO_DEVICE
          || rc == WHISPR_ERR_PERM_SYSTEM);
    CHECK(whispr_sys_audio_running(sa) == false);
    CHECK(whispr_sys_audio_detail(sa)[0] != '\0');

    /* 幂等：重试拿到同一个错误码，且前一次没有任何残留 */
    for (int round = 0; round < 3; round++) {
        CHECK_EQ_I(whispr_sys_audio_start(sa), rc);
        CHECK(whispr_sys_audio_running(sa) == false);
        CHECK_EQ_I(whispr_sys_audio_native_rate(sa), 0);
    }

    whispr_sys_audio_stop(sa);      /* 没启动过，必须是空操作 */
    whispr_sys_audio_destroy(sa);
}

/*
 * 无授权路径 + 真实采集路径。
 *
 * require_permission = true 时，未授权必须返回 WHISPR_ERR_PERM_SYSTEM，
 * 且不留任何 Tap / Aggregate / IOProc；已授权（或 macOS 15+ 允许仅授权
 * 系统音频）时会真的开起来，此时校验交付格式与停止行为。
 */
static void test_sys_audio_permission_and_capture(void)
{
    whispr_sys_audio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.require_permission = true;
    cfg.ring_capacity      = 8192;   /* 故意给小一点，覆盖分配路径 */

    whispr_sys_audio_t *sa = whispr_sys_audio_create(&cfg);
    CHECK(sa != NULL);
    if (sa == NULL) {
        return;
    }

    whispr_error_t rc = whispr_sys_audio_start(sa);

    if (rc == WHISPR_ERR_PERM_SYSTEM) {
        /* 关键的“优雅清理”断言：错误可控、状态干净、detail 可读 */
        CHECK(whispr_sys_audio_running(sa) == false);
        CHECK(whispr_sys_audio_native_rate(sa) == 0);
        CHECK(whispr_sys_audio_native_channels(sa) == 0);
        CHECK(whispr_sys_audio_detail(sa)[0] != '\0');

        float sink[32];
        CHECK_EQ_I(whispr_sys_audio_read_16k(sa, sink, 32), 0);

        /* 反复失败不能累积 Tap / Aggregate / 缓冲（ASan + 计数不变） */
        for (int round = 0; round < 3; round++) {
            CHECK_EQ_I(whispr_sys_audio_start(sa), WHISPR_ERR_PERM_SYSTEM);
            CHECK(whispr_sys_audio_running(sa) == false);
        }
        fprintf(stderr, "note 未授权系统音频捕获：%s\n", whispr_sys_audio_detail(sa));
    } else if (rc == WHISPR_ERR_AUDIO_DEVICE) {
        /* macOS < 14.2 或格式不符合预期：同样是可控错误 + 干净状态 */
        CHECK(whispr_sys_audio_running(sa) == false);
        CHECK(whispr_sys_audio_detail(sa)[0] != '\0');
        fprintf(stderr, "note 无法启动系统音频采集：%s\n", whispr_sys_audio_detail(sa));
    } else {
        CHECK_EQ_I(rc, WHISPR_OK);
        CHECK(whispr_sys_audio_running(sa) == true);

        uint32_t rate  = whispr_sys_audio_native_rate(sa);
        uint32_t chans = whispr_sys_audio_native_channels(sa);
        CHECK(rate >= 8000 && rate <= 384000);
        CHECK(chans >= 1);

        /* 重复 start 是幂等的：不会重复建 Tap */
        CHECK_EQ_I(whispr_sys_audio_start(sa), WHISPR_OK);

        /* 消费侧读取：必须交付 <= 请求帧数，且值是有限、有界的浮点 */
        float buf[512];
        size_t got_total = 0;
        for (int i = 0; i < 8; i++) {
            size_t n = whispr_sys_audio_read_16k(sa, buf, 160);
            CHECK(n <= 160);
            for (size_t k = 0; k < n; k++) {
                CHECK(isfinite(buf[k]));
                CHECK(fabsf(buf[k]) <= 8.0f);   /* 下混平均不会放大电平 */
            }
            got_total += n;
            if (n == 0) {
                struct timespec nap = { 0, 20 * 1000 * 1000 };
                nanosleep(&nap, NULL);
            }
        }
        fprintf(stderr, "note 系统音频采集已启动：%u Hz / %u 声道，读到 %zu 帧@16k\n",
                (unsigned)rate, (unsigned)chans, got_total);

        /* 停止：状态立刻归零，读取返回 0 */
        whispr_sys_audio_stop(sa);
        CHECK(whispr_sys_audio_running(sa) == false);
        CHECK_EQ_I(whispr_sys_audio_read_16k(sa, buf, 160), 0);
        whispr_sys_audio_stop(sa);   /* 幂等 */

        /* 停止后仍可再次启动（Tap / Aggregate 全部重建，不复用半死对象） */
        CHECK_EQ_I(whispr_sys_audio_start(sa), WHISPR_OK);
        CHECK(whispr_sys_audio_running(sa) == true);
        whispr_sys_audio_stop(sa);
        CHECK(whispr_sys_audio_running(sa) == false);
    }

    whispr_sys_audio_destroy(sa);
}

/*
 * 默认配置（require_permission = false）：以 AudioHardwareCreateProcessTap
 * 的真实结果为准 —— 这是零 BlackHole 内录的主路径，必须真能开起来并交付
 * 16 kHz mono float32（macOS 15+ 的系统音频授权与屏幕录制权限解耦时，
 * 只靠 preflight 会把可用路径误判成未授权）。
 */
static void test_sys_audio_default_capture(void)
{
    whispr_sys_audio_t *sa = whispr_sys_audio_create(NULL);
    CHECK(sa != NULL);
    if (sa == NULL) {
        return;
    }

    whispr_error_t rc = whispr_sys_audio_start(sa);
    CHECK(rc == WHISPR_OK || rc == WHISPR_ERR_PERM_SYSTEM
          || rc == WHISPR_ERR_AUDIO_DEVICE);

    if (rc != WHISPR_OK) {
        CHECK(whispr_sys_audio_running(sa) == false);
        CHECK(whispr_sys_audio_detail(sa)[0] != '\0');
        float sink[32];
        CHECK_EQ_I(whispr_sys_audio_read_16k(sa, sink, 32), 0);
        fprintf(stderr, "note 默认配置未能开内录：%s\n", whispr_sys_audio_detail(sa));
        whispr_sys_audio_destroy(sa);
        return;
    }

    CHECK(whispr_sys_audio_running(sa) == true);
    uint32_t rate  = whispr_sys_audio_native_rate(sa);
    uint32_t chans = whispr_sys_audio_native_channels(sa);
    CHECK(rate >= 8000 && rate <= 384000);
    CHECK(chans >= 1);

    /* 原生采样率一定是常见值（Tap 默认跟输出设备：48k / 44.1k / 96k ...） */
    CHECK(rate == 48000 || rate == 44100 || rate == 88200 || rate == 96000
          || rate == 32000 || rate == 16000);

    float buf[320];
    size_t got_total = 0;
    for (int i = 0; i < 12; i++) {
        size_t n = whispr_sys_audio_read_16k(sa, buf, 320);
        CHECK(n <= 320);
        for (size_t k = 0; k < n; k++) {
            CHECK(isfinite(buf[k]));
            CHECK(fabsf(buf[k]) <= 8.0f);
        }
        got_total += n;
        if (n == 0) {
            struct timespec nap = { 0, 10 * 1000 * 1000 };
            nanosleep(&nap, NULL);
        }
    }
    fprintf(stderr, "note 默认配置内录：%u Hz / %u 声道 -> 16 kHz mono，读到 %zu 帧\n",
            (unsigned)rate, (unsigned)chans, got_total);

    whispr_sys_audio_stop(sa);
    CHECK(whispr_sys_audio_running(sa) == false);
    whispr_sys_audio_destroy(sa);
}

int main(void)
{
    fprintf(stderr, "=== test_sys_audio (M2-A Process Tap / 进程枚举 / 热插拔) ===\n");

    test_list_audio_processes();
    test_device_listener();
    test_sys_audio_caps();
    test_sys_audio_null_and_defaults();
    test_sys_audio_missing_target();
    test_sys_audio_permission_and_capture();
    test_sys_audio_default_capture();

    fprintf(stderr, "=== %d checks, %d failures ===\n", g_checks, g_failures);
    if (g_failures != 0) {
        fprintf(stderr, "test_sys_audio: FAILED\n");
        return 1;
    }
    printf("test_sys_audio: OK (%d checks)\n", g_checks);
    return 0;
}
