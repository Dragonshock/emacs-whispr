/*
 * test_ipc.c -- NDJSON 帧解析与请求解析的离线单测（M0-B）
 *
 * 覆盖 IPC 层最容易出内存问题的几处：
 *   - 粘包：一次 feed 里多行
 *   - 半包：一行被任意切分，甚至逐字节喂入
 *   - CRLF / 空行容忍
 *   - 单行上限 256 KiB：刚好达到上限可用，超一个字节整行丢弃
 *   - 超长行之后 reader 仍可继续工作（状态复位）
 *   - 请求解析：缺 cmd / 非对象 / 非法 JSON / proto 边界
 *
 *   cmake --build build && ctest --test-dir build --output-on-failure
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc_server.h"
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

/* 收集回调结果的小工具 */
typedef struct {
    int    count;
    char   lines[8][256];
    size_t lengths[8];
} capture_t;

static void capture_line(const char *line, size_t len, void *ctx)
{
    capture_t *cap = (capture_t *)ctx;
    if (cap->count < 8) {
        size_t n = len < sizeof(cap->lines[0]) - 1 ? len : sizeof(cap->lines[0]) - 1;
        memcpy(cap->lines[cap->count], line, n);
        cap->lines[cap->count][n] = '\0';
        cap->lengths[cap->count] = len;
    }
    cap->count++;
}

static void test_sticky_packets(void)
{
    whispr_ndjson_reader_t reader;
    whispr_ndjson_reader_init(&reader);

    capture_t cap;
    memset(&cap, 0, sizeof(cap));

    const char *chunk = "{\"cmd\":\"hello\"}\n{\"cmd\":\"ping\"}\n{\"cmd\":\"list_devices\"}\n";
    whispr_error_t rc = whispr_ndjson_feed(&reader, chunk, strlen(chunk), capture_line, &cap);

    CHECK(rc == WHISPR_OK);
    CHECK(cap.count == 3);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"hello\"}");
    CHECK_STR_EQ(cap.lines[2], "{\"cmd\":\"list_devices\"}");
    CHECK(reader.lines_ok == 3);
    CHECK(reader.len == 0);

    whispr_ndjson_reader_free(&reader);
}

static void test_partial_packets(void)
{
    whispr_ndjson_reader_t reader;
    whispr_ndjson_reader_init(&reader);

    capture_t cap;
    memset(&cap, 0, sizeof(cap));

    /* 半包：一行被拆成三段，中间不能派发任何事件 */
    CHECK(whispr_ndjson_feed(&reader, "{\"cmd\":\"hel", 11, capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 0);
    CHECK(whispr_ndjson_feed(&reader, "lo\",\"pro", 8, capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 0);
    CHECK(whispr_ndjson_feed(&reader, "to\":1}\n", 8, capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 1);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"hello\",\"proto\":1}");

    /* 逐字节喂入，验证残行缓冲在任何切分点都成立 */
    whispr_ndjson_reader_reset(&reader);
    memset(&cap, 0, sizeof(cap));
    const char *line = "{\"cmd\":\"ping\"}\n";
    for (size_t i = 0; i < strlen(line); i++) {
        whispr_ndjson_feed(&reader, line + i, 1, capture_line, &cap);
    }
    CHECK(cap.count == 1);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"ping\"}");

    whispr_ndjson_reader_free(&reader);
}

static void test_crlf_and_blank_lines(void)
{
    whispr_ndjson_reader_t reader;
    whispr_ndjson_reader_init(&reader);

    capture_t cap;
    memset(&cap, 0, sizeof(cap));

    const char *chunk = "\n\r\n   \n{\"cmd\":\"ping\"}\r\n\t\n";
    CHECK(whispr_ndjson_feed(&reader, chunk, strlen(chunk), capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 1);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"ping\"}");

    whispr_ndjson_reader_free(&reader);
}

static void test_line_length_limit(void)
{
    whispr_ndjson_reader_t reader;
    whispr_ndjson_reader_init(&reader);

    capture_t cap;
    memset(&cap, 0, sizeof(cap));

    /* 刚好 WHISPR_IPC_MAX_LINE 个字符（不含换行）必须被接受 */
    size_t max = WHISPR_IPC_MAX_LINE;
    char *exact = (char *)malloc(max + 2);
    CHECK(exact != NULL);
    if (exact == NULL) {
        whispr_ndjson_reader_free(&reader);
        return;
    }
    memset(exact, 'x', max);
    exact[max] = '\n';
    exact[max + 1] = '\0';

    CHECK(whispr_ndjson_feed(&reader, exact, max + 1, capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 1);
    CHECK(cap.lengths[0] == max);
    free(exact);

    /* 超一个字节：整行丢弃、返回 ERR_PROTOCOL、不得回调 */
    memset(&cap, 0, sizeof(cap));
    char *too_long = (char *)malloc(max + 3);
    CHECK(too_long != NULL);
    if (too_long == NULL) {
        whispr_ndjson_reader_free(&reader);
        return;
    }
    memset(too_long, 'y', max + 1);
    too_long[max + 1] = '\n';
    too_long[max + 2] = '\0';

    CHECK(whispr_ndjson_feed(&reader, too_long, max + 2, capture_line, &cap) == WHISPR_ERR_PROTOCOL);
    CHECK(cap.count == 0);
    CHECK(reader.lines_dropped == 1);
    free(too_long);

    /* 超长行之后状态必须复位，后续正常行还能派发 */
    const char *after = "{\"cmd\":\"ping\"}\n";
    CHECK(whispr_ndjson_feed(&reader, after, strlen(after), capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 1);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"ping\"}");

    /* 超长行分多次喂入（没有换行）也要被逐段丢弃，不能无界增长 */
    memset(&cap, 0, sizeof(cap));
    size_t dropped_before = reader.lines_dropped;
    bool saw_overflow = false;
    char blob[4096];
    memset(blob, 'z', sizeof(blob));
    for (int i = 0; i < 80; i++) {   /* 80 * 4 KiB = 320 KiB */
        if (whispr_ndjson_feed(&reader, blob, sizeof(blob), capture_line, &cap)
            == WHISPR_ERR_PROTOCOL) {
            saw_overflow = true;
        }
    }
    CHECK(saw_overflow);                       /* 越限的那一刻就报错，不让调用方等到换行 */
    CHECK(reader.lines_dropped == dropped_before + 1);
    CHECK(cap.count == 0);
    CHECK(reader.len == 0);
    CHECK(reader.discarding == true);

    /* 换行结束超长行，reader 回到可用状态，后续行照常派发 */
    const char *end = "\n{\"cmd\":\"hello\"}\n";
    CHECK(whispr_ndjson_feed(&reader, end, strlen(end), capture_line, &cap) == WHISPR_OK);
    CHECK(cap.count == 1);
    CHECK_STR_EQ(cap.lines[0], "{\"cmd\":\"hello\"}");

    whispr_ndjson_reader_free(&reader);
}

#define PARSE(text, req) whispr_ipc_request_parse((text), strlen(text), (req))

static void test_request_parse(void)
{
    whispr_ipc_request_t req;

    CHECK(PARSE("{\"cmd\":\"hello\",\"proto\":1}", &req) == WHISPR_OK);
    CHECK_STR_EQ(req.cmd, "hello");
    CHECK(req.proto == 1);
    CHECK(req.root != NULL);
    CHECK(whispr_ipc_request_field(&req, "cmd") != NULL);
    CHECK_STR_EQ(whispr_ipc_request_str_field(&req, "cmd"), "hello");
    CHECK(whispr_ipc_request_field(&req, "missing") == NULL);
    whispr_ipc_request_free(&req);
    CHECK(req.doc == NULL);

    /* proto 缺省 = 0（未声明版本） */
    CHECK(PARSE("{\"cmd\":\"ping\"}", &req) == WHISPR_OK);
    CHECK(req.proto == 0);
    whispr_ipc_request_free(&req);

    /* cmd 不是字符串 */
    CHECK(PARSE("{\"cmd\":1}", &req) == WHISPR_ERR_PROTOCOL);
    /* 缺 cmd */
    CHECK(PARSE("{\"proto\":1}", &req) == WHISPR_ERR_PROTOCOL);
    /* 空 cmd */
    CHECK(PARSE("{\"cmd\":\"\"}", &req) == WHISPR_ERR_PROTOCOL);
    /* 根不是对象 */
    CHECK(PARSE("[1,2,3]", &req) == WHISPR_ERR_PROTOCOL);
    /* 非法 JSON */
    CHECK(PARSE("{\"cmd\":", &req) == WHISPR_ERR_PROTOCOL);
    /* 一行里夹带垃圾（必须是恰好一个 JSON 值） */
    CHECK(PARSE("{\"cmd\":\"ping\"} trailing", &req) == WHISPR_ERR_PROTOCOL);
    CHECK(PARSE("{\"cmd\":\"ping\"}{\"cmd\":\"ping\"}", &req) == WHISPR_ERR_PROTOCOL);
    /* 空行 */
    CHECK(PARSE("", &req) == WHISPR_ERR_PROTOCOL);

    /* proto 是负数时收敛到 0，不让它冒充“已声明版本” */
    CHECK(PARSE("{\"cmd\":\"ping\",\"proto\":-5}", &req) == WHISPR_OK);
    CHECK(req.proto == 0);
    whispr_ipc_request_free(&req);

    /* 超长 cmd 必须被安全截断，不能写穿缓冲 */
    char huge[512];
    memset(huge, 'a', sizeof(huge));
    /* 手工拼一个 {"cmd":"aaaa...","proto":1} */
    char json[600];
    int prefix = snprintf(json, sizeof(json), "{\"cmd\":\"");
    memcpy(json + prefix, huge, 400);
    int at = prefix + 400;
    json[at++] = '"';
    json[at++] = '}';
    CHECK(whispr_ipc_request_parse(json, (size_t)at, &req) == WHISPR_OK);
    CHECK(strlen(req.cmd) == WHISPR_IPC_CMD_MAX - 1);
    whispr_ipc_request_free(&req);
}

static void test_reader_null_safety(void)
{
    /* 防御性接口：NULL 入参不能崩 */
    whispr_ndjson_reader_init(NULL);
    whispr_ndjson_reader_reset(NULL);
    whispr_ndjson_reader_free(NULL);
    CHECK(whispr_ndjson_feed(NULL, "x", 1, NULL, NULL) == WHISPR_ERR_INVALID_ARG);
    CHECK(whispr_ipc_request_parse(NULL, 0, NULL) == WHISPR_ERR_INVALID_ARG);
    whispr_ipc_request_free(NULL);
    CHECK(whispr_ipc_server_path(NULL) == NULL);
    whispr_ipc_server_stop(NULL);
    whispr_ipc_server_free(NULL);
}

int main(void)
{
    test_sticky_packets();
    test_partial_packets();
    test_crlf_and_blank_lines();
    test_line_length_limit();
    test_request_parse();
    test_reader_null_safety();

    if (g_failures != 0) {
        fprintf(stderr, "test_ipc: %d/%d 项检查失败\n", g_failures, g_checks);
        return 1;
    }
    printf("test_ipc: 全部 %d 项检查通过\n", g_checks);
    return 0;
}
