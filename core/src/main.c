/*
 * main.c -- whisper-core 守护进程入口
 *
 * 职责边界：
 *   - 解析 CLI（--stdio / --socket / --idle-timeout / --version）
 *   - 处理 SIGINT / SIGTERM，优雅退出并让 ipc_server 删掉自己的 socket 文件
 *   - 把 NDJSON 命令翻译成业务动作
 *
 * M1 新增的命令（都在本文件里接线）：
 *   start            开麦克风流：TCC 检查 -> 加载模型 -> VAD -> streaming -> mic
 *   pause / resume   暂停时先把当前句收尾成 final，恢复后继续
 *   stop             收尾当前句、停设备、释放 VAD/streaming
 *   toggle           没跑就 start，在跑就 stop
 *   transcribe_file  离线解码本地 WAV/MP3/FLAC -> 同一套 VAD + SenseVoice
 *
 * M2-A 新增（macOS 平台层能力，混音在 M2-B 接入会话）：
 *   list_audio_processes  枚举正在使用 CoreAudio 的 App 进程（按 PID 定向内录的候选）
 *   设备热插拔             kAudioHardwarePropertyDevices -> 广播 {"ev":"devices_changed"}
 *   hello / list_devices   额外带 system_audio（Process Tap 支持与权限状态）
 *
 * 线程边界：
 *   - 事件循环线程（本文件所有 handler）只做命令解析与状态机切换
 *   - 音频消费线程（audio_mic 内部）跑 ASR 并通过 whispr_ipc_post_json()
 *     线程安全地把 partial/final/level 投递给事件循环
 *
 * stdout 一行只允许出现 NDJSON 事件（--version/--help 除外），
 * 排障信息全部走 stderr。
 */
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "asr_engine.h"
#include "audio_capture.h"
#include "audio_mic.h"
#include "ipc_server.h"
#include "miniaudio.h"
#include "streaming.h"
#include "vad_silero.h"
#include "whispr_types.h"
#include "yyjson.h"

/* 信号处理器只置位标志 + 写服务器 stop 标志（都是异步信号安全的操作） */
static whispr_ipc_server_t *volatile g_server = NULL;
static volatile sig_atomic_t g_signal_number = 0;

/*
 * 设备热插拔事件的目标服务器。监听回调跑在 CoreAudio 的 dispatch 队列线程上，
 * 不能直接碰 g_server（它同时被信号处理器访问）。退出时先把它清零再注销监听，
 * 这样哪怕有一个 block 正在执行，也只会看到一个空目标然后直接返回。
 */
static _Atomic(whispr_ipc_server_t *) g_device_target;

static void on_devices_changed(void *ctx)
{
    (void)ctx;
    whispr_ipc_server_t *srv = atomic_load_explicit(&g_device_target, memory_order_acquire);
    if (srv == NULL) {
        return;
    }
    /* 线程安全投递（互斥队列 + self-pipe 唤醒事件循环）：
     * 不重启音频流、不阻塞 HAL 回调，只推一条事件。 */
    static const char kEvent[] = "{\"ev\":\"devices_changed\"}";
    (void)whispr_ipc_post_json(srv, kEvent, sizeof(kEvent) - 1);
}

/*
 * 成对撤销热插拔监听：先置空目标（在飞回调只会读到 NULL 立刻返回），
 * 再注销监听。whispr_mac_remove_device_listener() 内部会 dispatch_sync
 * 排空监听队列，返回后保证没有回调还在用 g_device_target / server，
 * 因此调用方可以安全地紧接着释放 server。
 *
 * 所有退出路径（启动失败 / 正常运行结束）都必须走这里，不能只在正常
 * 退出时清理：注册监听早于 listen/attach，若失败路径直接 free(server)，
 * 监听仍指向已释放的 server，任意热插拔都会 UAF。
 */
static void release_device_listener(uint64_t token)
{
    atomic_store_explicit(&g_device_target, NULL, memory_order_release);
    whispr_mac_remove_device_listener(token);   /* 令牌为 0 时静默返回 */
}

static void on_fatal_signal(int signo)
{
    g_signal_number = signo;
    if (g_server != NULL) {
        whispr_ipc_server_stop(g_server);
    }
}

/* ============================== 会话 ============================== */

/*
 * 整个进程只有一份会话。模型（237 MB INT8）加载一次就一直缓存到退出，
 * 避免每次 start 都阻塞几秒；VAD 与 streaming 有内部状态，则每次 start
 * 都新建、stop 时销毁 —— 这样第二次开录不会带着上一次的语音/静音计数。
 */
typedef struct {
    whispr_ipc_server_t *srv;
    whispr_config_t      cfg;

    whispr_asr_engine_t *asr;       /* 缓存，进程级 */
    whispr_vad_t        *vad;       /* 每会话 */
    whispr_stream_t     *stream;    /* 每会话 */
    whispr_mic_t        *mic;       /* 每会话 */
    bool                 running;   /* 麦克风流是否开着 */
    bool                 paused;
} whispr_session_t;

static whispr_session_t g_session;

/* ============================== 事件构造 ============================== */

static void post_doc(whispr_session_t *s, yyjson_mut_doc *doc)
{
    if (s->srv != NULL && doc != NULL) {
        if (whispr_ipc_post_doc(s->srv, doc) != WHISPR_OK) {
            /* 队列满了就丢这一条：音频线程绝不能因此阻塞 */
        }
    }
}

static void emit_status(whispr_session_t *s, const char *state)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "status");
    yyjson_mut_obj_add_str(doc, root, "state", state);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/* ============================== 音频回调 ============================== */

/* 消费线程：一块 16 kHz f32 PCM 到手，交给滑窗调度器 */
static void on_mic_block(void *ctx, const float *samples, size_t n_frames)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (s->stream == NULL) {
        return;
    }
    (void)whispr_stream_feed(s->stream, samples, n_frames);
}

/* 消费线程：10 Hz 音量电平（平方根压缩后的 0..1） */
static void on_mic_level(void *ctx, float level)
{
    whispr_session_t *s = (whispr_session_t *)ctx;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "level");
    yyjson_mut_obj_add_real(doc, root, "mic", (double)level);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/* 消费线程 / 事件循环线程（transcribe_file）：partial / final */
static void on_stream_event(void *ctx, const whispr_stream_event_t *ev)
{
    whispr_session_t *s = (whispr_session_t *)ctx;
    if (ev == NULL || ev->text == NULL || ev->text_len == 0) {
        return;
    }

    bool is_final = (ev->kind == WHISPR_STREAM_FINAL);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", is_final ? "final" : "partial");
    yyjson_mut_obj_add_uint(doc, root, "seq", ev->seq);
    yyjson_mut_obj_add_uint(doc, root, "id", ev->id);
    yyjson_mut_obj_add_real(doc, root, "start", (double)ev->start_ms / 1000.0);
    yyjson_mut_obj_add_real(doc, root, "end", (double)ev->end_ms / 1000.0);
    yyjson_mut_obj_add_str(doc, root, "speaker", "me");
    yyjson_mut_obj_add_bool(doc, root, "final", is_final);
    yyjson_mut_obj_add_str(doc, root, "text", ev->text);
    post_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

/* ============================== 模型/VAD 生命周期 ============================== */

/* 只加载一次；失败时释放干净，下次命令可以重试 */
static whispr_error_t session_ensure_asr(whispr_session_t *s)
{
    if (s->asr != NULL) {
        return WHISPR_OK;
    }

    whispr_asr_engine_t *engine = whispr_asr_engine_create(s->cfg.engine);
    if (engine == NULL) {
        return WHISPR_ERR_MODEL_LOAD;   /* 目前只有 sensevoice；whisper 属于 M3 */
    }

    emit_status(s, "loading_model");
    whispr_error_t rc = engine->init(engine, &s->cfg);
    if (rc != WHISPR_OK) {
        engine->destroy(engine);
        return rc;
    }
    s->asr = engine;
    emit_status(s, "model_ready");
    return WHISPR_OK;
}

static void session_teardown_audio(whispr_session_t *s)
{
    if (s->mic != NULL) {
        whispr_mic_stop(s->mic);
        whispr_mic_destroy(s->mic);
        s->mic = NULL;
    }
    if (s->stream != NULL) {
        whispr_stream_destroy(s->stream);
        s->stream = NULL;
    }
    if (s->vad != NULL) {
        whispr_vad_destroy(s->vad);
        s->vad = NULL;
    }
    s->running = false;
    s->paused  = false;
}

/* ============================== 命令行参数 ============================== */

typedef struct {
    whispr_run_mode_t mode;
    char   socket_path[WHISPR_PATH_MAX];
    int    idle_timeout_sec;
} whispr_cli_t;

static void print_version(void)
{
    printf("whisper-core %s (proto %d)\n", WHISPR_VERSION, WHISPR_PROTO_VERSION);
}

static void print_usage(FILE *out)
{
    fprintf(out,
            "whisper-core %s -- emacs-whispr 本地实时语音转写核心\n"
            "\n"
            "用法: whisper-core [选项]\n"
            "\n"
            "  --stdio                  从 stdin 读 NDJSON 命令、向 stdout 写事件（测试/调试）\n"
            "  --socket <path>          监听 Unix Domain Socket（默认 %s）\n"
            "  --idle-timeout <sec>     无客户端连接时自动退出前等待的秒数（默认 60，0 = 不退出）\n"
            "  --version                打印版本后退出\n"
            "  -h, --help               显示本帮助\n"
            "\n"
            "命令: hello / list_devices / list_audio_processes / ping / shutdown / start /\n"
            "      pause / resume / stop / toggle / transcribe_file\n"
            "单行 NDJSON 上限 256 KiB；每条命令必须在同一行内。\n"
            "环境变量 WHISPR_DEBUG=1 打开 stderr 排障日志。\n",
            WHISPR_VERSION, WHISPR_DEFAULT_SOCKET);
}

static bool parse_int(const char *text, long min, long max, long *out)
{
    if (text == NULL || text[0] == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || (end != NULL && *end != '\0')) {
        return false;
    }
    if (value < min || value > max) {
        return false;
    }
    *out = value;
    return true;
}

/* 返回值：-1 = 参数错误（已打印提示），0 = 解析完成，1 = 已处理完（版本/帮助） */
static int parse_args(int argc, char **argv, whispr_cli_t *cli)
{
    memset(cli, 0, sizeof(*cli));
    cli->mode = WHISPR_RUN_SOCKET;
    cli->idle_timeout_sec = 60;
    snprintf(cli->socket_path, sizeof(cli->socket_path), "%s", WHISPR_DEFAULT_SOCKET);

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--version") == 0 || strcmp(arg, "-v") == 0) {
            print_version();
            return 1;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 1;
        }
        if (strcmp(arg, "--stdio") == 0) {
            cli->mode = WHISPR_RUN_STDIO;
            continue;
        }
        if (strcmp(arg, "--socket") == 0 || strncmp(arg, "--socket=", 9) == 0) {
            const char *value = NULL;
            if (arg[8] == '=') {
                value = arg + 9;
            } else if (i + 1 < argc) {
                value = argv[++i];
            }
            if (value == NULL || value[0] == '\0') {
                fprintf(stderr, "whisper-core: --socket 需要一个路径参数\n");
                return -1;
            }
            if (strlen(value) >= sizeof(cli->socket_path)) {
                fprintf(stderr, "whisper-core: socket 路径过长（上限 %zu 字节）\n",
                        sizeof(cli->socket_path) - 1);
                return -1;
            }
            snprintf(cli->socket_path, sizeof(cli->socket_path), "%s", value);
            continue;
        }
        if (strcmp(arg, "--idle-timeout") == 0 || strncmp(arg, "--idle-timeout=", 15) == 0) {
            const char *value = NULL;
            if (arg[14] == '=') {
                value = arg + 15;
            } else if (i + 1 < argc) {
                value = argv[++i];
            }
            long seconds = 0;
            if (!parse_int(value, 0, 86400, &seconds)) {
                fprintf(stderr, "whisper-core: --idle-timeout 需要 0..86400 的整数秒\n");
                return -1;
            }
            cli->idle_timeout_sec = (int)seconds;
            continue;
        }

        fprintf(stderr, "whisper-core: 未知参数 %s（--help 查看用法）\n", arg);
        return -1;
    }

    return 0;
}

/* ============================== 回复构造 ============================== */

static void add_permissions(yyjson_mut_doc *doc, yyjson_mut_val *root)
{
    yyjson_mut_val *permissions = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, permissions, "mic",
                           whispr_perm_status_str(whispr_mac_mic_permission()));
    yyjson_mut_obj_add_str(doc, permissions, "system",
                           whispr_perm_status_str(whispr_mac_sys_audio_permission()));
    yyjson_mut_obj_add_val(doc, root, "permissions", permissions);
}

/*
 * 系统内录能力状态（hello / list_devices / doctor 共用）。
 *
 *   api        : "process_tap"（macOS 14.2+，免 BlackHole）或 "none"
 *   permission : TCC 探测结果，仅作参考（macOS 15+ 系统音频捕获与屏幕录制
 *                权限可能解耦，真正的判据是 start 时 CreateProcessTap 的结果）
 */
static void add_system_audio_status(yyjson_mut_doc *doc, yyjson_mut_val *root)
{
    whispr_sys_audio_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    (void)whispr_mac_sys_audio_caps(&caps);

    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, obj, "supported", caps.supported);
    yyjson_mut_obj_add_str(doc, obj, "api", caps.supported ? "process_tap" : "none");
    yyjson_mut_obj_add_str(doc, obj, "permission", whispr_perm_status_str(caps.permission));
    yyjson_mut_obj_add_str(doc, obj, "min_macos", "14.2");
    /* 本进程当前的系统音频采集状态（M2-B 接入混音后会变成 active） */
    yyjson_mut_obj_add_bool(doc, obj, "capturing", false);
    yyjson_mut_obj_add_val(doc, root, "system_audio", obj);
}

/*
 * 把发声 App 进程列表写成 JSON 数组（key 由调用方决定）。
 * only_running 为真时只保留当前真的在往输出设备送音频的进程。
 * 枚举失败时不报错，只是给一个空数组 —— 不能因为设备查询而把整条
 * hello / list_devices 回复弄成 error。
 */
static void add_audio_processes(yyjson_mut_doc *doc, yyjson_mut_val *root,
                                bool only_running, const char *key)
{
    yyjson_mut_val *array = yyjson_mut_arr(doc);

    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total > 0) {
        whispr_audio_process_t *procs =
            (whispr_audio_process_t *)calloc((size_t)total, sizeof(*procs));
        if (procs != NULL) {
            int written = whispr_mac_list_audio_processes(procs, (size_t)total);
            for (int i = 0; i < written; i++) {
                if (only_running && !procs[i].is_running_output) {
                    continue;
                }
                yyjson_mut_val *item = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_int(doc, item, "pid", (int64_t)procs[i].pid);
                /* strcpy 变体是必须的：yyjson 的 add_str 只存指针不复制，
                 * 而 procs 在序列化之前就被 free 了（UAF）。 */
                yyjson_mut_obj_add_strcpy(doc, item, "name", procs[i].name);
                yyjson_mut_obj_add_strcpy(doc, item, "bundle_id", procs[i].bundle_id);
                yyjson_mut_obj_add_bool(doc, item, "is_running_output",
                                       procs[i].is_running_output);
                yyjson_mut_arr_append(array, item);
            }
            free(procs);
        }
    }

    yyjson_mut_obj_add_val(doc, root, key, array);
}

static void reply_hello(whispr_ipc_client_t *client, whispr_session_t *s)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "ev", "hello");
    yyjson_mut_obj_add_int(doc, root, "proto", WHISPR_PROTO_VERSION);
    yyjson_mut_obj_add_str(doc, root, "version", WHISPR_VERSION);

    yyjson_mut_val *engines = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, engines, "sensevoice");
    yyjson_mut_arr_add_str(doc, engines, "whisper");
    yyjson_mut_obj_add_val(doc, root, "engines", engines);

    yyjson_mut_obj_add_bool(doc, root, "running", s->running);
    yyjson_mut_obj_add_bool(doc, root, "paused", s->paused);
    yyjson_mut_obj_add_bool(doc, root, "model_loaded", s->asr != NULL);

    add_permissions(doc, root);
    add_system_audio_status(doc, root);

    if (whispr_ipc_send_doc(client, doc) != WHISPR_OK) {
        /* 连接已坏，调用方会在事件循环里回收 */
    }
    yyjson_mut_doc_free(doc);
}

static void reply_devices(whispr_ipc_client_t *client)
{
    int total = whispr_mac_list_input_devices(NULL, 0);
    if (total < 0) {
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-total)),
                              "无法枚举 CoreAudio 输入设备");
        return;
    }

    size_t capacity = (size_t)total;
    whispr_device_t *devices = NULL;
    if (capacity > 0) {
        devices = (whispr_device_t *)calloc(capacity, sizeof(*devices));
        if (devices == NULL) {
            whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
            return;
        }
    }

    int written = whispr_mac_list_input_devices(devices, capacity);
    if (written < 0) {
        free(devices);
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-written)),
                              "无法枚举 CoreAudio 输入设备");
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        free(devices);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "devices");

    yyjson_mut_val *array = yyjson_mut_arr(doc);
    const char *default_uid = NULL;
    for (int i = 0; i < written; i++) {
        const whispr_device_t *dev = &devices[i];
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, item, "uid", dev->uid);
        yyjson_mut_obj_add_str(doc, item, "name", dev->name);
        yyjson_mut_obj_add_str(doc, item, "kind", whispr_device_kind_str(dev->kind));
        yyjson_mut_obj_add_str(doc, item, "transport", whispr_transport_str(dev->transport));
        yyjson_mut_obj_add_int(doc, item, "channels", (int64_t)dev->channels);
        yyjson_mut_obj_add_int(doc, item, "sample_rate", (int64_t)dev->sample_rate);
        yyjson_mut_obj_add_bool(doc, item, "is_default", dev->is_default);
        yyjson_mut_obj_add_bool(doc, item, "is_virtual", dev->is_virtual);
        yyjson_mut_obj_add_bool(doc, item, "is_alive", dev->is_alive);
        yyjson_mut_arr_append(array, item);

        if (dev->is_default) {
            default_uid = dev->uid;   /* 指向 devices 数组，序列化期间有效 */
        }
    }
    yyjson_mut_obj_add_val(doc, root, "devices", array);

    if (default_uid != NULL) {
        yyjson_mut_obj_add_str(doc, root, "default_uid", default_uid);
    } else {
        yyjson_mut_obj_add_null(doc, root, "default_uid");
    }

    /* 协议约定：list_devices 一并返回“当前发声 App 列表”与系统内录能力，
     * 这样 Emacs 一次请求就能同时刷新设备栏与内录候选列表。 */
    add_system_audio_status(doc, root);
    add_audio_processes(doc, root, true, "audio_processes");

    (void)whispr_ipc_send_doc(client, doc);

    yyjson_mut_doc_free(doc);
    free(devices);
}

/*
 * list_audio_processes：枚举全部连着 CoreAudio 的 App 进程。
 * 供 Emacs 让用户挑选“只录这个 App”的目标（结果里的 pid 直接可以写
 * 进 start 请求的 system_audio_pid）。
 */
static void reply_audio_processes(whispr_ipc_client_t *client)
{
    int total = whispr_mac_list_audio_processes(NULL, 0);
    if (total < 0) {
        whispr_error_t err = (whispr_error_t)(-total);
        whispr_ipc_send_error(client, whispr_error_str(err),
                              err == WHISPR_ERR_AUDIO_DEVICE
                                  ? "需要 macOS 14.2+ 才能枚举 CoreAudio 进程对象"
                                  : "无法枚举 CoreAudio 进程对象");
        return;
    }

    size_t capacity = (size_t)total;
    whispr_audio_process_t *procs = NULL;
    if (capacity > 0) {
        procs = (whispr_audio_process_t *)calloc(capacity, sizeof(*procs));
        if (procs == NULL) {
            whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
            return;
        }
    }

    int written = whispr_mac_list_audio_processes(procs, capacity);
    if (written < 0) {
        free(procs);
        whispr_ipc_send_error(client, whispr_error_str((whispr_error_t)(-written)),
                              "无法枚举 CoreAudio 进程对象");
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        free(procs);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "audio_processes");
    yyjson_mut_obj_add_int(doc, root, "count", (int64_t)written);

    yyjson_mut_val *array = yyjson_mut_arr(doc);
    for (int i = 0; i < written; i++) {
        const whispr_audio_process_t *p = &procs[i];
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, item, "pid", (int64_t)p->pid);
        /* 同上：值必须复制进 doc，不能依赖 p 的生命周期 */
        yyjson_mut_obj_add_strcpy(doc, item, "name", p->name);
        yyjson_mut_obj_add_strcpy(doc, item, "bundle_id", p->bundle_id);
        yyjson_mut_obj_add_bool(doc, item, "is_running_output", p->is_running_output);
        yyjson_mut_arr_append(array, item);
    }
    yyjson_mut_obj_add_val(doc, root, "processes", array);

    add_system_audio_status(doc, root);

    (void)whispr_ipc_send_doc(client, doc);

    yyjson_mut_doc_free(doc);
    free(procs);
}

/* ============================== 命令：start / pause / resume / stop ============================== */

/* 从请求里取可选字段覆盖 cfg（只影响后续的 start） */
static void apply_start_options(whispr_session_t *s, const whispr_ipc_request_t *req)
{
    const char *value = NULL;

    value = whispr_ipc_request_str_field(req, "engine");
    if (value != NULL) {
        if (strcmp(value, "whisper") == 0) {
            s->cfg.engine = WHISPR_ENGINE_WHISPER;
        } else if (strcmp(value, "sensevoice") == 0) {
            s->cfg.engine = WHISPR_ENGINE_SENSEVOICE;
        }
    }

    value = whispr_ipc_request_str_field(req, "lang");
    if (value != NULL) {
        if (strcmp(value, "zh") == 0) {
            s->cfg.lang = WHISPR_LANG_ZH;
        } else if (strcmp(value, "en") == 0) {
            s->cfg.lang = WHISPR_LANG_EN;
        } else if (strcmp(value, "auto") == 0) {
            s->cfg.lang = WHISPR_LANG_AUTO;
        }
    }

    value = whispr_ipc_request_str_field(req, "mic_uid");
    if (value != NULL) {
        snprintf(s->cfg.mic_uid, sizeof(s->cfg.mic_uid), "%s", value);
    }

    value = whispr_ipc_request_str_field(req, "save_audio_path");
    if (value != NULL) {
        snprintf(s->cfg.save_audio_path, sizeof(s->cfg.save_audio_path), "%s", value);
    }

    const yyjson_val *field = NULL;

    field = whispr_ipc_request_field(req, "level_hz");
    if (yyjson_is_int(field)) {
        int hz = (int)yyjson_get_sint(field);
        if (hz > 0 && hz <= 100) {
            s->cfg.level_hz = hz;
        }
    }

    field = whispr_ipc_request_field(req, "vad_threshold");
    if (yyjson_is_num(field)) {
        double v = yyjson_get_num(field);
        if (v > 0.0 && v <= 1.0) {
            s->cfg.vad.vad_threshold = (float)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_min_silence_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 50 && v <= 5000) {
            s->cfg.vad.vad_min_silence_ms = (int)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_min_speech_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 0 && v <= 5000) {
            s->cfg.vad.vad_min_speech_ms = (int)v;
        }
    }

    field = whispr_ipc_request_field(req, "vad_max_speech_ms");
    if (yyjson_is_int(field)) {
        int64_t v = yyjson_get_sint(field);
        if (v >= 1000 && v <= 120000) {
            s->cfg.vad.vad_max_speech_ms = (int)v;
        }
    }
}

/*
 * 开流。权限检查必须排在**最前面**：
 *   denied / restricted -> 直接 error 事件并返回，绝不打开设备（否则就是
 *   静默录一段全零音频，用户以为在转写其实什么都没发生）。
 */
static whispr_error_t session_start(whispr_session_t *s, const whispr_ipc_request_t *req,
                                    const char **detail)
{
    *detail = NULL;

    whispr_perm_status_t perm = whispr_mac_mic_permission();
    if (perm == WHISPR_PERM_DENIED || perm == WHISPR_PERM_RESTRICTED) {
        *detail = (perm == WHISPR_PERM_DENIED)
                      ? "麦克风权限被拒绝：请到「系统设置 > 隐私与安全性 > 麦克风」勾选 WhisperCore，然后重新 start"
                      : "麦克风被系统策略限制（家长控制 / MDM），无法开录";
        return WHISPR_ERR_PERM_MIC;
    }

    if (req != NULL) {
        apply_start_options(s, req);
    }

    session_teardown_audio(s);

    whispr_error_t rc = session_ensure_asr(s);
    if (rc != WHISPR_OK) {
        *detail = "模型加载失败（检查 ~/.whispr/models/，可运行 scripts/fetch-models.sh）";
        return rc;
    }

    /* VAD：每次开录都新建，避免带上上一次的语音/静音计数 */
    s->vad = whispr_vad_create(&s->cfg.vad, s->cfg.vad_model_path, WHISPR_SAMPLE_RATE);
    if (s->vad == NULL) {
        *detail = "Silero VAD 加载失败（~/.whispr/models/silero_vad.onnx）";
        return WHISPR_ERR_MODEL_LOAD;
    }

    whispr_vad_iface_t iface = whispr_vad_iface(s->vad);
    s->stream = whispr_stream_create(s->asr, &iface, &s->cfg.vad);
    if (s->stream == NULL) {
        session_teardown_audio(s);
        *detail = "滑窗调度器初始化失败（内存不足？）";
        return WHISPR_ERR_OOM;
    }
    whispr_stream_set_event_fn(s->stream, on_stream_event, s);

    s->mic = whispr_mic_create(&s->cfg);
    if (s->mic == NULL) {
        session_teardown_audio(s);
        *detail = "采集器初始化失败（内存不足？）";
        return WHISPR_ERR_OOM;
    }

    rc = whispr_mic_start(s->mic, on_mic_block, on_mic_level, s);
    if (rc != WHISPR_OK) {
        session_teardown_audio(s);
        switch (rc) {
        case WHISPR_ERR_PERM_MIC:
            *detail = "麦克风权限不足，拒绝开录";
            break;
        case WHISPR_ERR_AUDIO_DEVICE:
            *detail = "找不到指定麦克风（uid 可能已失效），请重新 list_devices";
            break;
        default:
            *detail = "无法打开麦克风设备";
            break;
        }
        return rc;
    }

    s->running = true;
    s->paused  = false;
    whispr_ipc_server_set_busy(s->srv, true);

    /* 一条信息量足够的 started 事件：设备名 + 原生采样率便于排查重采样 */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc != NULL) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "status");
        yyjson_mut_obj_add_str(doc, root, "state", "started");
        yyjson_mut_obj_add_str(doc, root, "engine", s->asr != NULL ? s->asr->name : "");
        yyjson_mut_obj_add_str(doc, root, "device", whispr_mic_device_name(s->mic));
        yyjson_mut_obj_add_int(doc, root, "native_sample_rate",
                               (int64_t)whispr_mic_native_sample_rate(s->mic));
        yyjson_mut_obj_add_int(doc, root, "sample_rate", WHISPR_SAMPLE_RATE);
        yyjson_mut_obj_add_bool(doc, root, "paused", false);
        post_doc(s, doc);
        yyjson_mut_doc_free(doc);
    }
    return WHISPR_OK;
}

static void session_stop(whispr_session_t *s)
{
    if (s->mic != NULL) {
        /* 先关闸并等消费线程退出 on_block，再 stop（stop 自己也会 join，
         * 这里多一道同步是为了让逻辑在任何调用顺序下都成立） */
        whispr_mic_pause_and_sync(s->mic);
        whispr_mic_stop(s->mic);
    }
    if (s->stream != NULL && s->running) {
        /* 把缓冲区里剩下的语音收尾成 final（stop 也绝不丢最后一句话） */
        (void)whispr_stream_flush(s->stream);
    }
    session_teardown_audio(s);
}

/* ============================== 命令：transcribe_file ============================== */

static whispr_ipc_reply_t cmd_transcribe_file(whispr_ipc_server_t *srv,
                                              whispr_ipc_client_t *client,
                                              whispr_session_t *s,
                                              const whispr_ipc_request_t *req)
{
    const char *path_arg = whispr_ipc_request_str_field(req, "path");
    if (path_arg == NULL || path_arg[0] == '\0') {
        whispr_ipc_send_error(client, "invalid_argument", "transcribe_file 需要 \"path\" 字段");
        return WHISPR_IPC_REPLY_OK;
    }

    if (s->running) {
        whispr_ipc_send_error(client, "busy",
                              "麦克风采集正在进行中，先 stop 再 transcribe_file");
        return WHISPR_IPC_REPLY_OK;
    }

    char path[WHISPR_PATH_MAX];
    if (whispr_expand_path(path_arg, path, sizeof(path)) != WHISPR_OK) {
        whispr_ipc_send_error(client, "invalid_argument", "path 过长或含不支持的 ~user 展开");
        return WHISPR_IPC_REPLY_OK;
    }

    apply_start_options(s, req);

    whispr_error_t rc = session_ensure_asr(s);
    if (rc != WHISPR_OK) {
        whispr_ipc_send_error(client, whispr_error_str(rc),
                              "模型加载失败（检查 ~/.whispr/models/，可运行 scripts/fetch-models.sh）");
        return WHISPR_IPC_REPLY_OK;
    }

    whispr_vad_t *vad = whispr_vad_create(&s->cfg.vad, s->cfg.vad_model_path,
                                          WHISPR_SAMPLE_RATE);
    if (vad == NULL) {
        whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_MODEL_LOAD),
                              "Silero VAD 加载失败（~/.whispr/models/silero_vad.onnx）");
        return WHISPR_IPC_REPLY_OK;
    }
    whispr_vad_iface_t iface = whispr_vad_iface(vad);

    whispr_stream_t *stream = whispr_stream_create(s->asr, &iface, &s->cfg.vad);
    if (stream == NULL) {
        whispr_vad_destroy(vad);
        whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
        return WHISPR_IPC_REPLY_OK;
    }
    whispr_stream_set_event_fn(stream, on_stream_event, s);

    /* 解码配置：直接要 16 kHz mono f32，miniaudio 内部用状态化转换器
     * （同样的抗混叠重采样）把 44.1/48 kHz 的下采样一次做对。 */
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32,
                                                    WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm       = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder decoder;
    ma_result mr = ma_decoder_init_file(path, &dcfg, &decoder);
    if (mr != MA_SUCCESS) {
        whispr_stream_destroy(stream);
        whispr_vad_destroy(vad);
        whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_NOT_FOUND),
                              "无法解码该音频文件（支持 WAV / MP3 / FLAC）");
        return WHISPR_IPC_REPLY_OK;
    }

    emit_status(s, "transcribing");

    /* 每次 1600 帧（100 ms）喂一遍，和实时路径完全同一套调度器 */
    enum { CHUNK_FRAMES = 1600 };
    float *chunk = (float *)malloc(CHUNK_FRAMES * sizeof(float));
    if (chunk == NULL) {
        ma_decoder_uninit(&decoder);
        whispr_stream_destroy(stream);
        whispr_vad_destroy(vad);
        whispr_ipc_send_error(client, whispr_error_str(WHISPR_ERR_OOM), "内存不足");
        return WHISPR_IPC_REPLY_OK;
    }

    uint64_t total_frames = 0;
    for (;;) {
        ma_uint64 got = 0;
        mr = ma_decoder_read_pcm_frames(&decoder, chunk, CHUNK_FRAMES, &got);
        if (got == 0) {
            break;
        }
        (void)whispr_stream_feed(stream, chunk, (size_t)got);
        total_frames += got;
        if (mr != MA_SUCCESS && mr != MA_AT_END) {
            break;
        }
    }
    (void)whispr_stream_flush(stream);

    int64_t last_end_ms = whispr_stream_last_end_ms(stream);

    free(chunk);
    ma_decoder_uninit(&decoder);
    whispr_stream_destroy(stream);
    whispr_vad_destroy(vad);

    /* 事件是投递到队列的，这里在主线程立即排一次，保证 transcribe_file
     * 返回前客户端已经拿到全部 final（stdio 场景尤其重要）。 */
    whispr_ipc_flush_posts(srv);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc != NULL) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "status");
        yyjson_mut_obj_add_str(doc, root, "state", "transcribe_done");
        yyjson_mut_obj_add_str(doc, root, "path", path);
        yyjson_mut_obj_add_int(doc, root, "samples", (int64_t)total_frames);
        yyjson_mut_obj_add_real(doc, root, "duration",
                                (double)total_frames / (double)WHISPR_SAMPLE_RATE);
        yyjson_mut_obj_add_real(doc, root, "last_end",
                                (double)last_end_ms / 1000.0);
        (void)whispr_ipc_send_doc(client, doc);
        yyjson_mut_doc_free(doc);
    }

    return WHISPR_IPC_REPLY_OK;
}

/* ============================== 命令分发 ============================== */

static whispr_ipc_reply_t dispatch_request(whispr_ipc_server_t *srv,
                                           whispr_ipc_client_t *client,
                                           const whispr_ipc_request_t *req,
                                           void *userdata)
{
    whispr_session_t *s = (whispr_session_t *)userdata;

    if (srv == NULL || req == NULL || s == NULL) {
        return WHISPR_IPC_REPLY_OK;
    }
    s->srv = srv;

    if (strcmp(req->cmd, "hello") == 0) {
        /* proto 缺省（0）按兼容处理；显式声明了不兼容版本才报错 */
        if (req->proto != 0 && req->proto != WHISPR_PROTO_VERSION) {
            char message[WHISPR_ERRMSG_MAX];
            snprintf(message, sizeof(message),
                     "协议版本不兼容：客户端 %d，本机 %d", req->proto, WHISPR_PROTO_VERSION);
            whispr_ipc_send_error(client, "protocol_version", message);
            return WHISPR_IPC_REPLY_OK;
        }
        reply_hello(client, s);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_devices") == 0) {
        reply_devices(client);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_audio_processes") == 0) {
        reply_audio_processes(client);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "ping") == 0) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc == NULL) {
            return WHISPR_IPC_REPLY_OK;
        }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "ev", "pong");
        (void)whispr_ipc_send_doc(client, doc);
        yyjson_mut_doc_free(doc);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "start") == 0) {
        const char *detail = NULL;
        whispr_error_t rc = session_start(s, req, &detail);
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_PERM_MIC ? "permission_microphone"
                                                            : whispr_error_str(rc),
                                  detail != NULL ? detail : "无法开始录音");
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "pause") == 0) {
        if (!s->running) {
            whispr_ipc_send_error(client, "not_running", "当前没有正在进行的采集");
            return WHISPR_IPC_REPLY_OK;
        }
        /* 暂停前先把当前句收尾成 final，避免半句话永远停在 partial。
         *
         * 关键：必须先用 pause_and_sync() 把消费线程挡在 on_block 外面，
         * 否则这里 flush 会和消费线程的 whispr_stream_feed 并发：
         *   - stream_append 的 realloc 与 flush 读句缓冲竞争 -> UAF/崩溃
         *   - 同一个 sherpa-onnx recognizer/Stream 被两个线程并发 transcribe
         * pause_and_sync 返回时保证「没有任何 on_block 在执行，且恢复前
         * 不会再进入」，此时 flush 才是单线程独占的。 */
        if (s->mic != NULL) {
            whispr_mic_pause_and_sync(s->mic);
        }
        if (s->stream != NULL) {
            (void)whispr_stream_flush(s->stream);
        }
        s->paused = true;
        emit_status(s, "paused");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "resume") == 0) {
        if (!s->running) {
            whispr_ipc_send_error(client, "not_running", "当前没有正在进行的采集");
            return WHISPR_IPC_REPLY_OK;
        }
        if (s->mic != NULL) {
            whispr_mic_set_paused(s->mic, false);
        }
        s->paused = false;
        emit_status(s, "resumed");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "stop") == 0) {
        if (!s->running) {
            emit_status(s, "stopped");
            return WHISPR_IPC_REPLY_OK;
        }
        session_stop(s);
        emit_status(s, "stopped");
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "toggle") == 0) {
        if (s->running) {
            session_stop(s);
            emit_status(s, "stopped");
            return WHISPR_IPC_REPLY_OK;
        }
        const char *detail = NULL;
        whispr_error_t rc = session_start(s, req, &detail);
        if (rc != WHISPR_OK) {
            whispr_ipc_send_error(client,
                                  rc == WHISPR_ERR_PERM_MIC ? "permission_microphone"
                                                            : whispr_error_str(rc),
                                  detail != NULL ? detail : "无法开始录音");
        }
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "transcribe_file") == 0) {
        return cmd_transcribe_file(srv, client, s, req);
    }

    if (strcmp(req->cmd, "shutdown") == 0) {
        if (s->running) {
            session_stop(s);
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "ev", "bye");
            yyjson_mut_obj_add_str(doc, root, "reason", "shutdown");
            (void)whispr_ipc_send_doc(client, doc);
            yyjson_mut_doc_free(doc);
        }
        whispr_ipc_server_stop(srv);
        return WHISPR_IPC_REPLY_OK;
    }

    whispr_ipc_send_error(client, "unknown_command",
                          "未知命令；支持 hello / list_devices / list_audio_processes / ping / "
                          "shutdown / start / pause / resume / stop / toggle / transcribe_file");
    return WHISPR_IPC_REPLY_OK;
}

/*
 * handler 包装：命令处理器里产生的事件（status / error / final）是投递到
 * 线程安全队列的。这里在回到 kevent 之前立刻排一次，保证“命令 -> 它自己的
 * 事件”之间的顺序对客户端是确定的，也避免客户端在这一轮就断开时丢事件。
 */
static whispr_ipc_reply_t handle_request(whispr_ipc_server_t *srv,
                                         whispr_ipc_client_t *client,
                                         const whispr_ipc_request_t *req,
                                         void *userdata)
{
    whispr_ipc_reply_t reply = dispatch_request(srv, client, req, userdata);
    whispr_ipc_flush_posts(srv);
    return reply;
}

/* ============================== main ============================== */

int main(int argc, char **argv)
{
    whispr_cli_t cli;
    int parsed = parse_args(argc, argv, &cli);
    if (parsed > 0) {
        return 0;
    }
    if (parsed < 0) {
        return 2;
    }

    /* 客户端读完就断时不要被 SIGPIPE 打死，write 会返回 EPIPE/ECONNRESET */
    signal(SIGPIPE, SIG_IGN);

    /* 不设 SA_RESTART：让 kevent 以 EINTR 返回，事件循环才能及时看到 stop */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    memset(&g_session, 0, sizeof(g_session));
    whispr_config_defaults(&g_session.cfg);
    g_session.cfg.run_mode = cli.mode;

    whispr_ipc_server_t *server = whispr_ipc_server_new(cli.mode);
    if (server == NULL) {
        fprintf(stderr, "whisper-core: 无法初始化 IPC 服务器（kqueue 或内存分配失败）\n");
        return 1;
    }
    g_session.srv = server;
    g_server = server;

    /* 设备热插拔监听：变更时向所有客户端广播 {"ev":"devices_changed"}，
     * 不打断正在运行的音频流（mic / tap 都用自己的设备句柄，不依赖列表）。
     * 注册失败只告警：没监听照样能录，只是 Emacs 侧不会自动刷新设备栏。 */
    uint64_t device_listener_token = 0;
    atomic_store_explicit(&g_device_target, server, memory_order_release);
    if (whispr_mac_add_device_listener(on_devices_changed, NULL, &device_listener_token)
        != WHISPR_OK) {
        atomic_store_explicit(&g_device_target, NULL, memory_order_release);
        fprintf(stderr,
                "whisper-core: 设备热插拔监听注册失败（不影响录音，但 Emacs 不会自动刷新设备）\n");
    }

    whispr_error_t rc;
    if (cli.mode == WHISPR_RUN_STDIO) {
        rc = whispr_ipc_server_attach_stdio(server);
        if (rc != WHISPR_OK) {
            fprintf(stderr, "whisper-core: 无法接入 stdin/stdout：%s\n", whispr_error_str(rc));
            goto fail_start;
        }
    } else {
        rc = whispr_ipc_server_listen(server, cli.socket_path);
        if (rc != WHISPR_OK) {
            if (rc == WHISPR_ERR_BUSY) {
                fprintf(stderr, "whisper-core: %s 上已有 WhisperCore 实例在运行\n",
                        whispr_ipc_server_path(server));
            } else {
                fprintf(stderr, "whisper-core: 无法监听 %s：%s\n",
                        cli.socket_path, whispr_error_str(rc));
            }
            goto fail_start;
        }
    }

    int exit_code = whispr_ipc_server_run(server, cli.idle_timeout_sec,
                                          handle_request, &g_session);

    /* 退出前先断开热插拔监听（置空目标 + 注销 + 排空在飞回调），
     * 之后才允许释放 server。 */
    release_device_listener(device_listener_token);

    /* 退出前把音频链路收干净：join 消费线程、停设备、释放模型 */
    session_stop(&g_session);
    whispr_asr_engine_destroy(&g_session.asr);
    g_session.srv = NULL;
    g_server = NULL;
    whispr_ipc_server_free(server);   /* 内部会删掉自己创建的 socket 文件 */
    return exit_code;

fail_start:
    /* 启动失败（含 WHISPR_ERR_BUSY 第二实例）：与正常退出路径同样成对
     * 撤销监听 —— free(server) 内部可能耗时上百毫秒逐个 drain 客户端，
     * 期间监听若仍指向 server 就是跨线程 UAF。 */
    release_device_listener(device_listener_token);
    g_session.srv = NULL;
    g_server = NULL;
    whispr_ipc_server_free(server);
    return 1;
}
