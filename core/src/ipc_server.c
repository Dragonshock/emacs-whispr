/*
 * ipc_server.c -- NDJSON 行协议 + kqueue 事件循环（Unix Socket / stdio）
 *
 * 数据流：
 *   read(2) 字节流 -> whispr_ndjson_feed() 切成完整行 -> whispr_ipc_request_parse()
 *   -> handler（main.c 的命令分发）-> yyjson 序列化单行 -> write(2)
 *
 * 所有 fd 在 socket 模式下都是非阻塞的：慢客户端只会拖慢它自己的待发
 * 缓冲（超过 WHISPR_IPC_MAX_OUTBUF 就断开它），不会卡住事件循环，也不会
 * 让别的客户端收不到事件。
 */
#include "ipc_server.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ============================== 日志 ============================== */

/* 排障日志只在 WHISPR_DEBUG=1 时输出；协议错误等真正的异常始终打到 stderr，
 * stdout 在 stdio 模式下只允许出现 NDJSON 事件。 */
static bool debug_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("WHISPR_DEBUG");
        cached = (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0) ? 1 : 0;
    }
    return cached == 1;
}

#define IPC_DEBUG(...)                                                          \
    do {                                                                        \
        if (debug_enabled()) {                                                  \
            fprintf(stderr, "whisper-core: " __VA_ARGS__);                      \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

#define IPC_WARN(...)                                                           \
    do {                                                                        \
        fprintf(stderr, "whisper-core: " __VA_ARGS__);                          \
        fputc('\n', stderr);                                                    \
    } while (0)

/* ============================== 数据结构 ============================== */

struct whispr_ipc_client {
    struct whispr_ipc_client *next;
    whispr_ipc_server_t      *srv;

    int  fd;            /* 读端：socket 为连接 fd，stdio 为 STDIN_FILENO */
    int  write_fd;      /* 写端：socket 与 fd 相同，stdio 为 STDOUT_FILENO */
    bool is_stdio;

    whispr_ndjson_reader_t reader;

    char  *out;         /* 待发字节（含末尾 '\n'） */
    size_t out_len;
    size_t out_cap;
    bool   write_registered;

    bool closing;       /* handler 要求关闭 / 对端半关闭，flush 完就断开 */
    bool   broken;      /* 连接已坏，等待回收 */
};

#define WHISPR_IPC_POST_MAX 4096u  /* 待广播事件队列上限（防止消费线程刷爆内存） */

struct whispr_ipc_server {
    whispr_run_mode_t mode;

    char path[WHISPR_PATH_MAX];
    int  listen_fd;
    int  kq;

    volatile sig_atomic_t stop;
    int  exit_code;
    bool busy;      /* 有长任务在跑（麦克风会话），空闲退出被抑制 */

    struct whispr_ipc_client *clients;
    size_t client_count;
    size_t max_clients;

    /* socket 文件所有权（dev + ino），用于只删除自己创建的那个文件 */
    bool  sock_owned;
    dev_t sock_dev;
    ino_t sock_ino;

    /* ---- 跨线程事件投递（self-pipe 唤醒事件循环）---- */
    char            post_tag;      /* kevent udata 哨兵地址（用于区分监听 fd） */
    pthread_mutex_t post_lock;
    bool            post_lock_inited;
    int             post_pipe[2];  /* [0] 读（注册到 kqueue）/ [1] 写 */
    char          **post_items;    /* 待广播的 JSON 行（不含 '\n'） */
    size_t          post_len;
    size_t          post_cap;
    uint64_t        post_dropped;  /* 队列满时丢掉的条数 */
};

/* ============================== 小工具 ============================== */

static int64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int set_blocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

static int kq_update(whispr_ipc_server_t *srv, int fd, int16_t filter,
                     uint16_t flags, void *udata)
{
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)fd, filter, flags, 0, 0, udata);
    return kevent(srv->kq, &kev, 1, NULL, 0, NULL);
}

/* 展开前导 "~"；不调用 getpwuid，HOME 是启动进程唯一可信的家目录来源 */
static whispr_error_t expand_path(const char *in, char *out, size_t cap)
{
    if (in == NULL || in[0] == '\0' || out == NULL || cap == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            return WHISPR_ERR_INVALID_ARG;
        }
        int n = snprintf(out, cap, "%s%s", home, in + 1);
        if (n < 0 || (size_t)n >= cap) {
            return WHISPR_ERR_INVALID_ARG;
        }
        return WHISPR_OK;
    }
    size_t n = strlen(in);
    if (n >= cap) {
        return WHISPR_ERR_INVALID_ARG;
    }
    memcpy(out, in, n + 1);
    return WHISPR_OK;
}

/* 逐级创建父目录（0700：socket 所在目录不允许别人进来捣乱） */
static whispr_error_t mkdir_parents(const char *path, mode_t mode)
{
    char tmp[WHISPR_PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) {
        return WHISPR_ERR_INVALID_ARG;
    }
    memcpy(tmp, path, n + 1);

    char *slash = strrchr(tmp, '/');
    if (slash == NULL || slash == tmp) {
        return WHISPR_OK;   /* 相对路径无目录 / 根目录下，无需创建 */
    }
    *slash = '\0';

    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
            return WHISPR_ERR_IPC;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return WHISPR_ERR_IPC;
    }
    return WHISPR_OK;
}

/* 路径上是否已经有活着的实例在 listen（用于区分陈旧 socket 与正在运行的服务） */
static bool unix_socket_alive(const char *path)
{
    size_t path_len = strlen(path);
    if (path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return false;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, path_len + 1);

    bool alive = connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0;
    close(fd);
    return alive;
}

/* ============================== NDJSON 帧解析 ============================== */

void whispr_ndjson_reader_init(whispr_ndjson_reader_t *r)
{
    if (r == NULL) {
        return;
    }
    memset(r, 0, sizeof(*r));
}

void whispr_ndjson_reader_reset(whispr_ndjson_reader_t *r)
{
    if (r == NULL) {
        return;
    }
    r->len = 0;
    r->discarding = false;
}

void whispr_ndjson_reader_free(whispr_ndjson_reader_t *r)
{
    if (r == NULL) {
        return;
    }
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

static bool line_is_blank(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r') {
            return false;
        }
    }
    return true;
}

whispr_error_t whispr_ndjson_feed(whispr_ndjson_reader_t *r, const char *data,
                                  size_t len, whispr_ndjson_line_fn on_line, void *ctx)
{
    if (r == NULL || (data == NULL && len > 0)) {
        return WHISPR_ERR_INVALID_ARG;
    }

    whispr_error_t result = WHISPR_OK;

    for (size_t i = 0; i < len; i++) {
        char ch = data[i];

        if (ch == '\n') {
            if (r->discarding) {
                /* 超长行的结尾：复位状态，下一个字节开始新的一行。
                 * ERR_PROTOCOL 已经在开始丢弃的那一刻报过了。 */
                r->discarding = false;
                r->len = 0;
                continue;
            }
            if (r->len == 0) {
                continue;   /* 空行 */
            }
            size_t n = r->len;
            if (n > 0 && r->buf[n - 1] == '\r') {
                n--;        /* 容忍 CRLF */
            }
            r->buf[n] = '\0';
            r->len = 0;
            if (!line_is_blank(r->buf, n)) {
                if (on_line != NULL) {
                    r->lines_ok++;
                    on_line(r->buf, n, ctx);
                }
            }
            continue;
        }

        if (r->discarding) {
            continue;       /* 丢弃超长行剩余字节 */
        }

        if (r->len >= WHISPR_IPC_MAX_LINE) {
            /* 再收一个字节就超过单行上限：整行作废，丢弃到下一个 '\n'。
             * 这里就向调用方报错（每行只报一次），客户端能立刻收到
             * line_too_long，而不用等到换行才被通知。 */
            r->discarding = true;
            r->len = 0;
            r->lines_dropped++;
            result = WHISPR_ERR_PROTOCOL;
            continue;
        }

        if (r->buf == NULL) {
            r->buf = (char *)malloc(WHISPR_IPC_MAX_LINE + 1u);
            if (r->buf == NULL) {
                return WHISPR_ERR_OOM;
            }
        }
        r->buf[r->len++] = ch;
    }

    return result;
}

/* ============================== 请求解析 ============================== */

whispr_error_t whispr_ipc_request_parse(const char *line, size_t len,
                                        whispr_ipc_request_t *out)
{
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (line == NULL || len == 0) {
        return WHISPR_ERR_PROTOCOL;
    }

    yyjson_read_err err;
    /* 严格模式（不带 STOP_WHEN_DONE）：一行必须恰好是一个 JSON 值，
     * 行内夹带垃圾内容一律按协议错误拒绝，而不是静默忽略后半行。 */
    yyjson_doc *doc = yyjson_read_opts((char *)(uintptr_t)line, len, 0, NULL, &err);
    if (doc == NULL) {
        return err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? WHISPR_ERR_OOM
                                                               : WHISPR_ERR_PROTOCOL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return WHISPR_ERR_PROTOCOL;
    }

    yyjson_val *cmd_val = yyjson_obj_get(root, "cmd");
    const char *cmd = yyjson_get_str(cmd_val);
    if (cmd == NULL || cmd[0] == '\0') {
        yyjson_doc_free(doc);
        return WHISPR_ERR_PROTOCOL;
    }

    out->doc  = doc;
    out->root = root;
    /* cmd 只用于 strcmp，按字节截断不会影响判断；协议里的命令都是 ASCII */
    snprintf(out->cmd, sizeof(out->cmd), "%.*s", (int)(sizeof(out->cmd) - 1u), cmd);

    yyjson_val *proto_val = yyjson_obj_get(root, "proto");
    if (yyjson_is_int(proto_val)) {
        int64_t v = yyjson_get_sint(proto_val);
        if (v < 0) {
            v = 0;
        } else if (v > INT_MAX) {
            v = INT_MAX;
        }
        out->proto = (int)v;
    }
    return WHISPR_OK;
}

void whispr_ipc_request_free(whispr_ipc_request_t *req)
{
    if (req == NULL) {
        return;
    }
    if (req->doc != NULL) {
        yyjson_doc_free(req->doc);
    }
    memset(req, 0, sizeof(*req));
}

const yyjson_val *whispr_ipc_request_field(const whispr_ipc_request_t *req, const char *key)
{
    if (req == NULL || req->root == NULL || key == NULL) {
        return NULL;
    }
    return yyjson_obj_get(req->root, key);
}

const char *whispr_ipc_request_str_field(const whispr_ipc_request_t *req, const char *key)
{
    const yyjson_val *val = whispr_ipc_request_field(req, key);
    return yyjson_is_str(val) ? yyjson_get_str(val) : NULL;
}

/* ============================== 客户端缓冲 ============================== */

static whispr_error_t client_append(whispr_ipc_client_t *c, const char *data, size_t len)
{
    if (c == NULL || data == NULL || len == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (c->broken) {
        return WHISPR_ERR_IPC;
    }
    if (len > WHISPR_IPC_MAX_OUTBUF || c->out_len > WHISPR_IPC_MAX_OUTBUF - len) {
        IPC_WARN("客户端待发缓冲超过 %u 字节，断开该连接", WHISPR_IPC_MAX_OUTBUF);
        c->broken = true;
        return WHISPR_ERR_IPC;
    }
    if (c->out_len + len > c->out_cap) {
        size_t cap = c->out_cap != 0 ? c->out_cap : 4096u;
        while (cap < c->out_len + len) {
            cap *= 2u;
        }
        char *grown = (char *)realloc(c->out, cap);
        if (grown == NULL) {
            c->broken = true;
            return WHISPR_ERR_OOM;
        }
        c->out = grown;
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return WHISPR_OK;
}

static void client_set_write_interest(whispr_ipc_client_t *c, bool want)
{
    if (c->is_stdio || c->srv == NULL) {
        return;   /* stdio 的 stdout 是阻塞写，不需要事件订阅 */
    }
    if (want == c->write_registered) {
        return;
    }
    if (want) {
        if (kq_update(c->srv, c->fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, c) == 0) {
            c->write_registered = true;
        }
    } else {
        (void)kq_update(c->srv, c->fd, EVFILT_WRITE, EV_DELETE, NULL);
        c->write_registered = false;
    }
}

static whispr_error_t client_flush(whispr_ipc_client_t *c)
{
    while (c->out_len > 0) {
        ssize_t n = write(c->write_fd, c->out, c->out_len);
        if (n > 0) {
            if ((size_t)n >= c->out_len) {
                c->out_len = 0;
            } else {
                memmove(c->out, c->out + n, c->out_len - (size_t)n);
                c->out_len -= (size_t)n;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            client_set_write_interest(c, true);
            return WHISPR_OK;
        }
        c->broken = true;
        return WHISPR_ERR_IPC;
    }
    client_set_write_interest(c, false);
    return WHISPR_OK;
}

/* ============================== 发送 ============================== */

whispr_error_t whispr_ipc_send_line(whispr_ipc_client_t *client,
                                    const char *json, size_t len)
{
    if (client == NULL || json == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (client->broken) {
        return WHISPR_ERR_IPC;
    }

    whispr_error_t rc = client_append(client, json, len);
    if (rc == WHISPR_OK) {
        rc = client_append(client, "\n", 1);
    }
    if (rc == WHISPR_OK) {
        rc = client_flush(client);
    }
    return rc;
}

whispr_error_t whispr_ipc_send_doc(whispr_ipc_client_t *client, yyjson_mut_doc *doc)
{
    if (client == NULL || doc == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (client->broken) {
        return WHISPR_ERR_IPC;
    }

    char *json = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, NULL);
    if (json == NULL) {
        return WHISPR_ERR_OOM;
    }
    whispr_error_t rc = whispr_ipc_send_line(client, json, strlen(json));
    free(json);
    return rc;
}

whispr_error_t whispr_ipc_send_error(whispr_ipc_client_t *client,
                                     const char *code, const char *message)
{
    if (client == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return WHISPR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "error");
    yyjson_mut_obj_add_str(doc, root, "code", code != NULL ? code : "error");
    yyjson_mut_obj_add_str(doc, root, "message", message != NULL ? message : "");

    whispr_error_t rc = whispr_ipc_send_doc(client, doc);
    yyjson_mut_doc_free(doc);
    return rc;
}

size_t whispr_ipc_broadcast_doc(whispr_ipc_server_t *srv, yyjson_mut_doc *doc)
{
    if (srv == NULL || doc == NULL) {
        return 0;
    }
    size_t sent = 0;
    for (whispr_ipc_client_t *c = srv->clients; c != NULL; c = c->next) {
        if (c->broken || c->closing) {
            continue;
        }
        if (whispr_ipc_send_doc(c, doc) == WHISPR_OK) {
            sent++;
        }
    }
    return sent;
}

/* ============================== 跨线程事件投递 ============================== */

whispr_error_t whispr_ipc_post_json(whispr_ipc_server_t *srv,
                                    const char *json, size_t len)
{
    if (srv == NULL || json == NULL || len == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (!srv->post_lock_inited) {
        return WHISPR_ERR_IPC;
    }

    /* 先在调用线程把内容拷贝好：调用方返回后可以立即复用/释放自己的缓冲 */
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return WHISPR_ERR_OOM;
    }
    memcpy(copy, json, len);
    copy[len] = '\0';

    pthread_mutex_lock(&srv->post_lock);

    if (srv->post_len >= WHISPR_IPC_POST_MAX) {
        /* 事件循环长时间被 ASR 占着、客户端又不读：丢最旧的，绝不无界增长 */
        free(srv->post_items[0]);
        memmove(&srv->post_items[0], &srv->post_items[1],
                (srv->post_len - 1) * sizeof(char *));
        srv->post_len--;
        srv->post_dropped++;
    }

    if (srv->post_len == srv->post_cap) {
        size_t cap = srv->post_cap != 0 ? srv->post_cap * 2u : 32u;
        char **grown = (char **)realloc(srv->post_items, cap * sizeof(char *));
        if (grown == NULL) {
            pthread_mutex_unlock(&srv->post_lock);
            free(copy);
            return WHISPR_ERR_OOM;
        }
        srv->post_items = grown;
        srv->post_cap   = cap;
    }
    srv->post_items[srv->post_len++] = copy;

    pthread_mutex_unlock(&srv->post_lock);

    /* 唤醒事件循环。管道满（EAGAIN）也没关系：里面那个字节已经代表“有待发”。 */
    if (srv->post_pipe[1] >= 0) {
        ssize_t n = write(srv->post_pipe[1], "x", 1);
        (void)n;
    }
    return WHISPR_OK;
}

whispr_error_t whispr_ipc_post_doc(whispr_ipc_server_t *srv, yyjson_mut_doc *doc)
{
    if (srv == NULL || doc == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    char *json = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, NULL);
    if (json == NULL) {
        return WHISPR_ERR_OOM;
    }
    whispr_error_t rc = whispr_ipc_post_json(srv, json, strlen(json));
    free(json);
    return rc;
}

/* 事件循环线程：把已排队的事件全部广播出去 */
static void post_drain(whispr_ipc_server_t *srv)
{
    if (srv == NULL) {
        return;
    }

    /* 先把唤醒字节读干净（不清空的话 kevent 会一直报可读） */
    if (srv->post_pipe[0] >= 0) {
        char buf[256];
        while (read(srv->post_pipe[0], buf, sizeof(buf)) > 0) {
            /* 只是唤醒信号，内容无意义 */
        }
    }

    char  **batch = NULL;
    size_t  count = 0;

    pthread_mutex_lock(&srv->post_lock);
    if (srv->post_len > 0) {
        batch         = srv->post_items;
        count         = srv->post_len;
        srv->post_items = NULL;
        srv->post_len   = 0;
        srv->post_cap   = 0;
    }
    pthread_mutex_unlock(&srv->post_lock);

    if (batch == NULL) {
        return;
    }

    for (size_t i = 0; i < count; i++) {
        const char *json = batch[i];
        size_t len = strlen(json);
        for (whispr_ipc_client_t *c = srv->clients; c != NULL; c = c->next) {
            if (c->broken || c->closing) {
                continue;
            }
            (void)whispr_ipc_send_line(c, json, len);
        }
        free(batch[i]);
    }
    free(batch);
}

void whispr_ipc_flush_posts(whispr_ipc_server_t *srv)
{
    post_drain(srv);
}

/* ============================== 客户端生命周期 ============================== */

static whispr_ipc_client_t *client_new(whispr_ipc_server_t *srv, int fd,
                                       int write_fd, bool is_stdio)
{
    whispr_ipc_client_t *c = (whispr_ipc_client_t *)calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    c->srv      = srv;
    c->fd       = fd;
    c->write_fd = write_fd;
    c->is_stdio = is_stdio;
    whispr_ndjson_reader_init(&c->reader);

    c->next = srv->clients;
    srv->clients = c;
    srv->client_count++;
    return c;
}

static void client_destroy(whispr_ipc_server_t *srv, whispr_ipc_client_t *c)
{
    if (srv == NULL || c == NULL) {
        return;
    }
    for (whispr_ipc_client_t **pp = &srv->clients; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    if (srv->client_count > 0) {
        srv->client_count--;
    }

    if (c->fd >= 0 && !c->is_stdio) {
        (void)kq_update(srv, c->fd, EVFILT_READ, EV_DELETE, NULL);
        if (c->write_registered) {
            (void)kq_update(srv, c->fd, EVFILT_WRITE, EV_DELETE, NULL);
        }
        close(c->fd);
    }

    bool was_stdio = c->is_stdio;
    whispr_ndjson_reader_free(&c->reader);
    free(c->out);
    free(c);

    if (was_stdio) {
        /* stdin 结束（EOF 或出错）就是 stdio 会话结束 */
        srv->exit_code = 0;
        srv->stop = 1;
    }
}

/* 回收 broken（连接坏了）与已 flush 完的 closing 客户端 */
static void clients_sweep(whispr_ipc_server_t *srv)
{
    whispr_ipc_client_t *c = srv->clients;
    while (c != NULL) {
        whispr_ipc_client_t *next = c->next;
        if (c->broken || (c->closing && c->out_len == 0)) {
            IPC_DEBUG("断开客户端（%s）", c->is_stdio ? "stdio" : "socket");
            client_destroy(srv, c);
        }
        c = next;
    }
}

/* ============================== 读事件 ============================== */

struct line_ctx {
    whispr_ipc_server_t *srv;
    whispr_ipc_client_t *client;
    whispr_ipc_handler_t handler;
    void                *userdata;
};

static void handle_line(const char *line, size_t len, void *ctx)
{
    struct line_ctx *lc = (struct line_ctx *)ctx;
    whispr_ipc_client_t *client = lc->client;

    if (client == NULL || client->broken || client->closing) {
        return;
    }

    whispr_ipc_request_t req;
    whispr_error_t rc = whispr_ipc_request_parse(line, len, &req);
    if (rc != WHISPR_OK) {
        IPC_DEBUG("丢弃无法解析的请求行（%zu 字节）：%s",
                  len, rc == WHISPR_ERR_OOM ? "内存不足" : "非法 JSON 或缺 cmd");
        whispr_ipc_send_error(client, "bad_request",
                              "请求必须是含非空 cmd 字符串的 JSON 对象（单行 NDJSON）");
        return;
    }

    IPC_DEBUG("收到命令 %s（proto %d）", req.cmd, req.proto);

    whispr_ipc_reply_t reply = lc->handler(lc->srv, client, &req, lc->userdata);
    whispr_ipc_request_free(&req);

    if (reply == WHISPR_IPC_REPLY_CLOSE) {
        client->closing = true;
    }
}

static void client_on_readable(whispr_ipc_server_t *srv, whispr_ipc_client_t *c,
                               whispr_ipc_handler_t handler, void *userdata)
{
    char buf[WHISPR_IPC_READ_CHUNK];
    struct line_ctx lc = { srv, c, handler, userdata };

    for (;;) {
        ssize_t n = read(c->fd, buf, sizeof(buf));
        if (n > 0) {
            whispr_error_t rc = whispr_ndjson_feed(&c->reader, buf, (size_t)n,
                                                   handle_line, &lc);
            if (rc == WHISPR_ERR_OOM) {
                IPC_WARN("接收缓冲分配失败，断开客户端");
                c->broken = true;
                return;
            }
            if (rc == WHISPR_ERR_PROTOCOL) {
                IPC_WARN("客户端发来超过 %u 字节的单行，已丢弃", WHISPR_IPC_MAX_LINE);
                whispr_ipc_send_error(c, "line_too_long",
                                      "单行 NDJSON 超过 256 KiB 上限，已丢弃该行");
            }
            if (c->broken || c->closing || srv->stop) {
                return;
            }
            continue;
        }
        if (n == 0) {
            /* 对端半关闭：停掉读订阅，把已有的回复 flush 完再断开 */
            if (!c->is_stdio) {
                (void)kq_update(srv, c->fd, EVFILT_READ, EV_DELETE, NULL);
            }
            c->closing = true;
            if (client_flush(c) != WHISPR_OK) {
                c->broken = true;
            }
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        IPC_DEBUG("read 失败（fd %d）：%s", c->fd, strerror(errno));
        c->broken = true;
        return;
    }
}

static void client_on_writable(whispr_ipc_client_t *c)
{
    /* flush 完之后如果已经处于 closing，下一轮 clients_sweep() 会回收它 */
    (void)client_flush(c);
}

/*
 * 关闭前把待发数据尽量写完：最多等 timeout_ms 毫秒。
 *
 * shutdown 的 {"ev":"bye"} 往往就是连接上的最后几字节：如果这里直接
 * free 客户端，对端只能看到 EOF，收不到回复。等待有硬上限，慢客户端
 * 不会拖住进程退出。
 */
static void client_drain(whispr_ipc_client_t *c, int timeout_ms)
{
    if (c == NULL || c->is_stdio || c->broken || c->out_len == 0) {
        return;   /* stdio 的 stdout 是阻塞写，本来就已写完 */
    }

    int64_t deadline = now_ms() + timeout_ms;
    while (c->out_len > 0 && !c->broken) {
        if (client_flush(c) != WHISPR_OK) {
            return;
        }
        if (c->out_len == 0) {
            return;
        }
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            return;
        }
        struct pollfd pfd;
        pfd.fd      = c->fd;
        pfd.events  = POLLOUT;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, (int)left);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc <= 0) {
            return;
        }
    }
}

/* ============================== accept ============================== */

static void accept_clients(whispr_ipc_server_t *srv)
{
    for (;;) {
        int fd = accept(srv->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) {
                return;
            }
            IPC_WARN("accept 失败：%s", strerror(errno));
            return;
        }
        set_cloexec(fd);
        if (set_nonblock(fd) != 0) {
            close(fd);
            continue;
        }
        if (srv->client_count >= srv->max_clients) {
            IPC_WARN("连接数已达上限 %zu，拒绝新客户端", srv->max_clients);
            close(fd);
            continue;
        }
        whispr_ipc_client_t *c = client_new(srv, fd, fd, false);
        if (c == NULL) {
            close(fd);
            continue;
        }
        if (kq_update(srv, fd, EVFILT_READ, EV_ADD | EV_ENABLE, c) != 0) {
            IPC_WARN("注册读事件失败（fd %d）：%s", fd, strerror(errno));
            c->broken = true;
            continue;
        }
        IPC_DEBUG("新客户端连接（fd %d，当前 %zu 个）", fd, srv->client_count);
    }
}

/* ============================== 服务器生命周期 ============================== */

whispr_ipc_server_t *whispr_ipc_server_new(whispr_run_mode_t mode)
{
    if (mode != WHISPR_RUN_SOCKET && mode != WHISPR_RUN_STDIO) {
        return NULL;
    }
    whispr_ipc_server_t *srv = (whispr_ipc_server_t *)calloc(1, sizeof(*srv));
    if (srv == NULL) {
        return NULL;
    }
    srv->mode        = mode;
    srv->listen_fd   = -1;
    srv->max_clients = WHISPR_IPC_MAX_CLIENTS;
    srv->post_pipe[0] = -1;
    srv->post_pipe[1] = -1;

    srv->kq = kqueue();
    if (srv->kq < 0) {
        free(srv);
        return NULL;
    }
    set_cloexec(srv->kq);

    /* 跨线程事件投递基础设施：互斥锁 + self-pipe */
    if (pthread_mutex_init(&srv->post_lock, NULL) != 0) {
        close(srv->kq);
        free(srv);
        return NULL;
    }
    srv->post_lock_inited = true;

    if (pipe(srv->post_pipe) != 0) {
        pthread_mutex_destroy(&srv->post_lock);
        srv->post_lock_inited = false;
        close(srv->kq);
        free(srv);
        return NULL;
    }
    set_cloexec(srv->post_pipe[0]);
    set_cloexec(srv->post_pipe[1]);
    (void)set_nonblock(srv->post_pipe[0]);
    (void)set_nonblock(srv->post_pipe[1]);

    if (kq_update(srv, srv->post_pipe[0], EVFILT_READ, EV_ADD | EV_ENABLE,
                  &srv->post_tag) != 0) {
        close(srv->post_pipe[0]);
        close(srv->post_pipe[1]);
        pthread_mutex_destroy(&srv->post_lock);
        srv->post_lock_inited = false;
        close(srv->kq);
        free(srv);
        return NULL;
    }
    return srv;
}

whispr_error_t whispr_ipc_server_listen(whispr_ipc_server_t *srv, const char *path)
{
    if (srv == NULL || srv->mode != WHISPR_RUN_SOCKET) {
        return WHISPR_ERR_INVALID_ARG;
    }

    whispr_error_t rc = expand_path(path, srv->path, sizeof(srv->path));
    if (rc != WHISPR_OK) {
        return rc;
    }
    rc = mkdir_parents(srv->path, 0700);
    if (rc != WHISPR_OK) {
        IPC_WARN("无法创建 socket 父目录：%s", srv->path);
        return rc;
    }

    struct stat st;
    if (lstat(srv->path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            IPC_WARN("%s 已存在且不是 socket，拒绝覆盖", srv->path);
            return WHISPR_ERR_INVALID_ARG;
        }
        if (unix_socket_alive(srv->path)) {
            IPC_DEBUG("%s 上已有实例在监听", srv->path);
            return WHISPR_ERR_BUSY;
        }
        IPC_DEBUG("清理陈旧 socket 文件 %s", srv->path);
        if (unlink(srv->path) != 0 && errno != ENOENT) {
            IPC_WARN("无法删除陈旧 socket 文件 %s：%s", srv->path, strerror(errno));
            return WHISPR_ERR_IPC;
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        IPC_WARN("socket() 失败：%s", strerror(errno));
        return WHISPR_ERR_IPC;
    }
    set_cloexec(fd);

    size_t path_len = strlen(srv->path);
    if (path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        IPC_WARN("socket 路径过长（%zu 字节）：%s", path_len, srv->path);
        close(fd);
        return WHISPR_ERR_INVALID_ARG;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, srv->path, path_len + 1);
    socklen_t addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1);

    if (bind(fd, (struct sockaddr *)&addr, addr_len) != 0) {
        IPC_WARN("bind %s 失败：%s", srv->path, strerror(errno));
        close(fd);
        return WHISPR_ERR_IPC;
    }

    /* 只允许当前用户连接：NDJSON 里有麦克风音频转写结果，属于隐私数据 */
    if (chmod(srv->path, 0600) != 0) {
        IPC_WARN("chmod 0600 %s 失败：%s", srv->path, strerror(errno));
    }

    if (listen(fd, (int)WHISPR_IPC_MAX_CLIENTS) != 0) {
        IPC_WARN("listen %s 失败：%s", srv->path, strerror(errno));
        unlink(srv->path);
        close(fd);
        return WHISPR_ERR_IPC;
    }

    if (set_nonblock(fd) != 0) {
        unlink(srv->path);
        close(fd);
        return WHISPR_ERR_IPC;
    }

    srv->listen_fd = fd;
    if (lstat(srv->path, &st) == 0) {
        srv->sock_owned = true;
        srv->sock_dev   = st.st_dev;
        srv->sock_ino   = st.st_ino;
    }

    if (kq_update(srv, fd, EVFILT_READ, EV_ADD | EV_ENABLE, NULL) != 0) {
        IPC_WARN("注册监听事件失败：%s", strerror(errno));
        unlink(srv->path);
        close(fd);
        srv->listen_fd = -1;
        srv->sock_owned = false;
        return WHISPR_ERR_IPC;
    }

    IPC_DEBUG("监听 %s（权限 0600）", srv->path);
    return WHISPR_OK;
}

whispr_error_t whispr_ipc_server_attach_stdio(whispr_ipc_server_t *srv)
{
    if (srv == NULL || srv->mode != WHISPR_RUN_STDIO) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (srv->clients != NULL) {
        return WHISPR_ERR_IPC;
    }

    /* stdout 必须是阻塞的：Emacs 侧短时间不读时宁可让本进程等一下，
     * 也不能丢事件或写半个 JSON 行。 */
    (void)set_blocking(STDOUT_FILENO);

    whispr_ipc_client_t *c = client_new(srv, STDIN_FILENO, STDOUT_FILENO, true);
    if (c == NULL) {
        return WHISPR_ERR_OOM;
    }
    if (kq_update(srv, STDIN_FILENO, EVFILT_READ, EV_ADD | EV_ENABLE, c) != 0) {
        IPC_WARN("注册 stdin 读事件失败：%s", strerror(errno));
        client_destroy(srv, c);
        srv->stop = 0;   /* client_destroy 会把 stdio 视为会话结束 */
        srv->exit_code = 0;
        return WHISPR_ERR_IPC;
    }
    IPC_DEBUG("stdio 模式：从 stdin 读命令，向 stdout 写事件");
    return WHISPR_OK;
}

int whispr_ipc_server_run(whispr_ipc_server_t *srv, int idle_timeout_sec,
                          whispr_ipc_handler_t handler, void *userdata)
{
    if (srv == NULL || handler == NULL) {
        return 1;
    }

    srv->stop = 0;
    srv->exit_code = 0;

    /* 空闲自动退出只在 socket 模式生效：--stdio 是同步测试通道，
     * 读完 stdin 自然就结束了。录音状态在 M1 接入后同样参与“是否空闲”。 */
    int64_t idle_timeout_ms = (srv->mode == WHISPR_RUN_SOCKET && idle_timeout_sec > 0)
                              ? (int64_t)idle_timeout_sec * 1000
                              : 0;
    int64_t idle_since = now_ms();
    size_t  prev_clients = srv->client_count;
    bool    prev_busy = srv->busy;

    while (!srv->stop) {
        struct timespec ts_buf;
        struct timespec *ts = NULL;

        if (idle_timeout_ms > 0 && srv->client_count == 0 && !srv->busy) {
            int64_t left = idle_timeout_ms - (now_ms() - idle_since);
            if (left <= 0) {
                IPC_DEBUG("连续 %d 秒没有客户端，优雅退出", idle_timeout_sec);
                break;
            }
            ts_buf.tv_sec  = (time_t)(left / 1000);
            ts_buf.tv_nsec = (long)((left % 1000) * 1000000L);
            ts = &ts_buf;
        }

        struct kevent events[16];
        int n = kevent(srv->kq, NULL, 0, events, 16, ts);
        if (n < 0) {
            if (errno == EINTR) {
                continue;   /* 信号打断了等待：回循环顶部检查 stop */
            }
            IPC_WARN("kevent 失败：%s", strerror(errno));
            srv->exit_code = 1;
            break;
        }

        for (int i = 0; i < n; i++) {
            struct kevent *ev = &events[i];

            if (ev->flags & EV_ERROR) {
                IPC_DEBUG("kqueue 事件错误（ident %d）：%s",
                          (int)ev->ident, strerror((int)ev->data));
                continue;
            }

            if (ev->udata == &srv->post_tag) {
                /* 跨线程投递的事件：在这里（主线程）统一广播 */
                post_drain(srv);
                continue;
            }

            if (ev->udata == NULL) {
                /* 监听 fd 的读事件 */
                if (ev->filter == EVFILT_READ && (int)ev->ident == srv->listen_fd) {
                    accept_clients(srv);
                }
                continue;
            }

            whispr_ipc_client_t *c = (whispr_ipc_client_t *)ev->udata;
            if (ev->filter == EVFILT_READ) {
                client_on_readable(srv, c, handler, userdata);
            } else if (ev->filter == EVFILT_WRITE) {
                client_on_writable(c);
            }
            if (srv->stop) {
                break;
            }
        }

        clients_sweep(srv);

        if (srv->client_count == 0 && (prev_clients > 0 || prev_busy)) {
            idle_since = now_ms();   /* 最后一个客户端刚走 / 刚结束长任务，重新计时 */
        }
        prev_clients = srv->client_count;
        prev_busy    = srv->busy;
    }

    return srv->exit_code;
}

void whispr_ipc_server_set_busy(whispr_ipc_server_t *srv, bool busy)
{
    if (srv != NULL) {
        srv->busy = busy;
    }
}

void whispr_ipc_server_stop(whispr_ipc_server_t *srv)
{
    if (srv != NULL) {
        srv->stop = 1;
    }
}

void whispr_ipc_server_free(whispr_ipc_server_t *srv)
{
    if (srv == NULL) {
        return;
    }

    /* 还留在跨线程队列里的最后一批事件（例如 shutdown 前那条 status）先送出去 */
    post_drain(srv);

    /* 先给每个客户端最多 100 ms 把已入队的回复写完（shutdown 的 bye 就在里面） */
    for (whispr_ipc_client_t *c = srv->clients; c != NULL; c = c->next) {
        client_drain(c, 100);
    }

    while (srv->clients != NULL) {
        client_destroy(srv, srv->clients);
    }

    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }

    /* 只删自己创建的那个 socket 文件：启动后可能有人（新实例）把它换掉了 */
    if (srv->sock_owned && srv->path[0] != '\0') {
        struct stat st;
        if (lstat(srv->path, &st) == 0 && S_ISSOCK(st.st_mode)
            && st.st_dev == srv->sock_dev && st.st_ino == srv->sock_ino) {
            if (unlink(srv->path) == 0) {
                IPC_DEBUG("已删除 socket 文件 %s", srv->path);
            }
        }
    }

    if (srv->kq >= 0) {
        close(srv->kq);
    }

    /* 跨线程投递资源 */
    if (srv->post_items != NULL) {
        for (size_t i = 0; i < srv->post_len; i++) {
            free(srv->post_items[i]);
        }
        free(srv->post_items);
        srv->post_items = NULL;
        srv->post_len   = 0;
    }
    if (srv->post_pipe[0] >= 0) {
        close(srv->post_pipe[0]);
        srv->post_pipe[0] = -1;
    }
    if (srv->post_pipe[1] >= 0) {
        close(srv->post_pipe[1]);
        srv->post_pipe[1] = -1;
    }
    if (srv->post_lock_inited) {
        pthread_mutex_destroy(&srv->post_lock);
        srv->post_lock_inited = false;
    }
    free(srv);
}

const char *whispr_ipc_server_path(const whispr_ipc_server_t *srv)
{
    return srv != NULL ? srv->path : NULL;
}
