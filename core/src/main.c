/*
 * main.c -- whisper-core 守护进程入口
 *
 * 职责边界：
 *   - 解析 CLI（--stdio / --socket / --idle-timeout / --version）
 *   - 处理 SIGINT / SIGTERM，优雅退出并让 ipc_server 删掉自己的 socket 文件
 *   - 把 NDJSON 命令翻译成业务动作（hello / list_devices / ping / shutdown）
 *
 * 传输、帧解析与 JSON 编解码都在 ipc_server.c；本文件只负责“回复什么”。
 * stdout 一行只允许出现 NDJSON 事件（--version/--help 除外），
 * 排障信息全部走 stderr。
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio_capture.h"
#include "ipc_server.h"
#include "whispr_types.h"
#include "yyjson.h"

/* 信号处理器只置位标志 + 写服务器 stop 标志（都是异步信号安全的操作） */
static whispr_ipc_server_t *volatile g_server = NULL;
static volatile sig_atomic_t g_signal_number = 0;

static void on_fatal_signal(int signo)
{
    g_signal_number = signo;
    if (g_server != NULL) {
        whispr_ipc_server_stop(g_server);
    }
}

/* ============================== CLI ============================== */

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

static void reply_hello(whispr_ipc_client_t *client)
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

    add_permissions(doc, root);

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

    (void)whispr_ipc_send_doc(client, doc);

    yyjson_mut_doc_free(doc);
    free(devices);
}

/* ============================== 命令分发 ============================== */

static whispr_ipc_reply_t handle_request(whispr_ipc_server_t *srv,
                                         whispr_ipc_client_t *client,
                                         const whispr_ipc_request_t *req,
                                         void *userdata)
{
    (void)userdata;

    if (srv == NULL || req == NULL) {
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "hello") == 0) {
        /* proto 缺省（0）按兼容处理；显式声明了不兼容版本才报错 */
        if (req->proto != 0 && req->proto != WHISPR_PROTO_VERSION) {
            char message[WHISPR_ERRMSG_MAX];
            snprintf(message, sizeof(message),
                     "协议版本不兼容：客户端 %d，本机 %d", req->proto, WHISPR_PROTO_VERSION);
            whispr_ipc_send_error(client, "protocol_version", message);
            return WHISPR_IPC_REPLY_OK;
        }
        reply_hello(client);
        return WHISPR_IPC_REPLY_OK;
    }

    if (strcmp(req->cmd, "list_devices") == 0) {
        reply_devices(client);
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

    if (strcmp(req->cmd, "shutdown") == 0) {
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
                          "未知命令；M0-B 支持 hello / list_devices / ping / shutdown");
    return WHISPR_IPC_REPLY_OK;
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

    whispr_ipc_server_t *server = whispr_ipc_server_new(cli.mode);
    if (server == NULL) {
        fprintf(stderr, "whisper-core: 无法初始化 IPC 服务器（kqueue 或内存分配失败）\n");
        return 1;
    }
    g_server = server;

    whispr_error_t rc;
    if (cli.mode == WHISPR_RUN_STDIO) {
        rc = whispr_ipc_server_attach_stdio(server);
        if (rc != WHISPR_OK) {
            fprintf(stderr, "whisper-core: 无法接入 stdin/stdout：%s\n", whispr_error_str(rc));
            g_server = NULL;
            whispr_ipc_server_free(server);
            return 1;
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
            g_server = NULL;
            whispr_ipc_server_free(server);
            return 1;
        }
    }

    int exit_code = whispr_ipc_server_run(server, cli.idle_timeout_sec,
                                          handle_request, NULL);

    g_server = NULL;
    whispr_ipc_server_free(server);   /* 内部会删掉自己创建的 socket 文件 */
    return exit_code;
}
