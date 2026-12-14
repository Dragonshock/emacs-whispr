/*
 * ipc_server.h -- NDJSON 行协议与 Unix Domain Socket / stdio 传输层
 *
 * 设计要点：
 *
 *   - 传输与协议分层：whispr_ndjson_reader_t 只负责字节流 -> 完整行，
 *     与 fd 无关；whispr_ipc_server_t 负责 kqueue 事件循环、accept、
 *     非阻塞读写与广播；业务命令由调用方注册的 handler 处理。
 *   - 单行硬上限 256 KiB。超长行整行丢弃并回报 line_too_long，
 *     绝不让半行无界增长吃掉内存。
 *   - 粘包 / 半包：一次 read 里的多行逐行派发，跨 read 的半行留在
 *     每连接自己的残行缓冲里。
 *   - socket 模式下客户端 fd 全部非阻塞；每个客户端有独立的待发缓冲，
 *     慢客户端不会阻塞事件循环（缓冲超限则断开该客户端）。
 *   - 发送给客户端的都是 yyjson 序列化出来的单行 JSON + '\n'，
 *     Emacs 侧 process-filter 按行切分即可直接 json-parse-string。
 *
 * 线程模型：单线程事件循环（与 Emacs 一问一答的桌面场景匹配）。
 */
#ifndef WHISPR_IPC_SERVER_H
#define WHISPR_IPC_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"
#include "yyjson.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 限制常量 ============================== */

#define WHISPR_IPC_MAX_LINE       (256u * 1024u)  /* 单行字节上限（不含 '\n'） */
#define WHISPR_IPC_MAX_CLIENTS    8u              /* 同时连接数上限 */
#define WHISPR_IPC_MAX_OUTBUF     (4u * 1024u * 1024u) /* 单客户端待发缓冲上限 */
#define WHISPR_IPC_CMD_MAX        48u             /* cmd 字段最多保留的字节数 */
#define WHISPR_IPC_READ_CHUNK     (64u * 1024u)   /* 单次 read 的栈缓冲大小 */

/* ============================== NDJSON 帧解析 ============================== */

/*
 * 一行完整数据的回调。line 指向 reader 内部缓冲，长度 len 字节，
 * 不以 '\n' 结尾（行尾的 '\r' 已被剥掉），且保证 line[len] == '\0'。
 * line 只在回调期间有效。
 */
typedef void (*whispr_ndjson_line_fn)(const char *line, size_t len, void *ctx);

typedef struct {
    char  *buf;            /* WHISPR_IPC_MAX_LINE + 1 字节，惰性分配 */
    size_t len;            /* 当前残行的字节数 */
    bool   discarding;     /* 当前行已超限，正在丢弃到下一个 '\n' */
    size_t lines_ok;       /* 已成功派发的完整行数（统计用） */
    size_t lines_dropped;  /* 因超长被丢弃的行数（统计用） */
} whispr_ndjson_reader_t;

void whispr_ndjson_reader_init(whispr_ndjson_reader_t *r);
void whispr_ndjson_reader_reset(whispr_ndjson_reader_t *r);
void whispr_ndjson_reader_free(whispr_ndjson_reader_t *r);

/*
 * 喂入任意切分的字节。每遇到完整一行就同步回调一次（空行/纯空白行跳过，
 * 避免客户端多发几个换行把 handler 打爆）。
 *
 * 返回：
 *   WHISPR_OK           全部处理完毕
 *   WHISPR_ERR_OOM      残行缓冲分配失败
 *   WHISPR_ERR_PROTOCOL 本次喂入中有一行因超过上限被丢弃
 *                       （每行只在开始丢弃时报一次，r->lines_dropped 增加）
 *
 * 超长行后仍可继续使用同一个 reader（状态会在下一个 '\n' 处自动复位）。
 */
whispr_error_t whispr_ndjson_feed(whispr_ndjson_reader_t *r,
                                  const char *data, size_t len,
                                  whispr_ndjson_line_fn on_line, void *ctx);

/* ============================== 请求解析 ============================== */

/*
 * 一条已解析的请求。doc 由 whispr_ipc_request_parse 拥有，
 * 必须用 whispr_ipc_request_free 释放。
 */
typedef struct {
    yyjson_doc *doc;
    yyjson_val *root;
    char        cmd[WHISPR_IPC_CMD_MAX]; /* 从 "cmd" 字段复制，超长截断 */
    int         proto;                   /* "proto" 字段；缺省 0（未声明版本） */
} whispr_ipc_request_t;

/*
 * 解析一行 NDJSON 请求。要求根是 JSON 对象且 "cmd" 是非空字符串。
 * 返回 WHISPR_OK / WHISPR_ERR_PROTOCOL（非法 JSON 或缺 cmd）/
 * WHISPR_ERR_OOM。失败时 out 会被置空，可安全再 free。
 */
whispr_error_t whispr_ipc_request_parse(const char *line, size_t len,
                                        whispr_ipc_request_t *out);
void whispr_ipc_request_free(whispr_ipc_request_t *req);

/* 取请求里的字段；没有该字段时返回 NULL，类型不符时也返回 NULL。 */
const yyjson_val *whispr_ipc_request_field(const whispr_ipc_request_t *req, const char *key);
const char       *whispr_ipc_request_str_field(const whispr_ipc_request_t *req, const char *key);

/* ============================== 服务器 ============================== */

typedef struct whispr_ipc_server whispr_ipc_server_t;
typedef struct whispr_ipc_client whispr_ipc_client_t;

typedef enum {
    WHISPR_IPC_REPLY_OK = 0,  /* 继续正常服务 */
    WHISPR_IPC_REPLY_CLOSE,   /* 处理完后关闭这个客户端（stdio 模式即结束进程） */
} whispr_ipc_reply_t;

/*
 * 命令处理器。返回 REPLY_CLOSE 时该客户端会在待发数据 flush 后断开。
 * 想终止整个服务器（shutdown 命令）就调用 whispr_ipc_server_stop()。
 */
typedef whispr_ipc_reply_t (*whispr_ipc_handler_t)(whispr_ipc_server_t *srv,
                                                   whispr_ipc_client_t *client,
                                                   const whispr_ipc_request_t *req,
                                                   void *userdata);

/*
 * 创建服务器并按 mode 准备传输：
 *   WHISPR_RUN_SOCKET -> 还需要 whispr_ipc_server_listen(path)
 *   WHISPR_RUN_STDIO  -> 还需要 whispr_ipc_server_attach_stdio()
 * 失败返回 NULL（kqueue 创建失败 / 内存不足）。
 */
whispr_ipc_server_t *whispr_ipc_server_new(whispr_run_mode_t mode);

/*
 * 监听 Unix Domain Socket。
 *
 * 会做的事：展开 "~"、创建父目录（0700）、检查路径上是否已有 socket
 * （能连上说明已有实例在跑 -> WHISPR_ERR_BUSY；连不上说明是陈旧文件 -> 删除）、
 * bind、chmod 0600、非阻塞 listen、注册到 kqueue。
 */
whispr_error_t whispr_ipc_server_listen(whispr_ipc_server_t *srv, const char *path);

/* 把 stdin 作为唯一客户端接入（stdout 用于回写事件，行缓冲 flush）。 */
whispr_error_t whispr_ipc_server_attach_stdio(whispr_ipc_server_t *srv);

/*
 * 事件循环。当前没有客户端且连续 idle_timeout_sec 秒无活动时优雅返回 0；
 * idle_timeout_sec <= 0 表示永不因空闲退出（stdio 模式忽略空闲超时）。
 * 返回进程退出码（0 = 正常，1 = 循环内致命错误）。
 */
int whispr_ipc_server_run(whispr_ipc_server_t *srv, int idle_timeout_sec,
                          whispr_ipc_handler_t handler, void *userdata);

/*
 * 请求服务器退出。只写一个 volatile sig_atomic_t，可以在信号处理器里调用。
 */
void whispr_ipc_server_stop(whispr_ipc_server_t *srv);

/* 关闭全部连接、删除自己的 socket 文件（只删 dev/ino 匹配的那个）、释放内存。 */
void whispr_ipc_server_free(whispr_ipc_server_t *srv);

/* 实际监听/使用的 socket 路径（已展开 ~；stdio 模式为空串） */
const char *whispr_ipc_server_path(const whispr_ipc_server_t *srv);

/*
 * 标记“服务器正在做长任务”（例如麦克风会话进行中）。
 * busy 为真时空闲超时不会触发自动退出 —— 否则客户端意外断开会让一段
 * 正在录制的会话在 idle-timeout 秒后被进程退出杀掉。
 */
void whispr_ipc_server_set_busy(whispr_ipc_server_t *srv, bool busy);

/* ============================== 发送 ============================== */

/*
 * 发送一个已经序列化好的单行 JSON（不含 '\n'，函数会自动补）。
 * 返回 WHISPR_ERR_IPC 表示连接已坏（客户端会被标记断开）。
 */
whispr_error_t whispr_ipc_send_line(whispr_ipc_client_t *client,
                                    const char *json, size_t len);

/*
 * 序列化并发送一个 yyjson mut doc（不接管所有权，调用方负责 free）。
 * 序列化失败返回 WHISPR_ERR_OOM / WHISPR_ERR_IPC。
 */
whispr_error_t whispr_ipc_send_doc(whispr_ipc_client_t *client, yyjson_mut_doc *doc);

/* 发送 {"ev":"error","code":...,"message":...} */
whispr_error_t whispr_ipc_send_error(whispr_ipc_client_t *client,
                                     const char *code, const char *message);

/* 把同一条事件推给所有客户端，返回成功入队的客户端数。 */
size_t whispr_ipc_broadcast_doc(whispr_ipc_server_t *srv, yyjson_mut_doc *doc);

/*
 * 线程安全的事件投递（M1 起音频消费线程要用）。
 *
 * 事件循环是单线程的（kqueue + 每个客户端自己的缓冲），所以任何一个
 * 非事件循环线程都不能直接调用 broadcast/send_line —— 那会和主线程
 * 同时改同一个 client 的待发缓冲。这里的做法是：
 *
 *   post_json()  ->  pthread_mutex 保护的待发队列 + 往 self-pipe 写一个字节
 *   事件循环     ->  EVFILT_READ 看到 pipe 可读，在**主线程**里广播出去
 *
 * json/len 是一整条已序列化的 JSON（不含 '\n'）。函数内部会拷贝一份，
 * 调用方返回值后可以直接 free。任何线程、任何时候都可以调用。
 *
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_OOM。
 */
whispr_error_t whispr_ipc_post_json(whispr_ipc_server_t *srv,
                                    const char *json, size_t len);

/* 便捷封装：序列化 yyjson doc 后投递（序列化在调用线程完成） */
whispr_error_t whispr_ipc_post_doc(whispr_ipc_server_t *srv, yyjson_mut_doc *doc);

/*
 * 在**事件循环线程**里立即把已排队的事件广播出去。
 * 命令处理器内部会推送事件（例如 transcribe_file 的 final）时，回到 kevent
 * 之前先排空一次，客户端才能在这一条命令的响应顺序里看到它们。
 */
void whispr_ipc_flush_posts(whispr_ipc_server_t *srv);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_IPC_SERVER_H */
