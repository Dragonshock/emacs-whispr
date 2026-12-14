/*
 * main.c -- M0-A 占位入口
 *
 * 真正的参数解析（--socket / --stdio）、kqueue 事件循环与空闲退出在 M0-B 实现。
 * 现在只负责：打印版本与编译期自检信息，确认构建链路（C11 + yyjson +
 * miniaudio + sherpa-onnx dylib 链接）是通的，然后以 0 退出。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "whispr_types.h"

#include "yyjson.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

/* sherpa-onnx C API：链接期验证 dylib 与头文件路径正确 */
#include "sherpa-onnx/c-api/c-api.h"

/* miniaudio 只验证头文件可被包含（实现单元在 M1 的 audio_mic.c 中定义） */
#include "miniaudio.h"

static const char *whispr_defaults_str(whispr_engine_t e)
{
    switch (e) {
    case WHISPR_ENGINE_SENSEVOICE: return "sensevoice";
    case WHISPR_ENGINE_WHISPER:    return "whisper";
    }
    return "unknown";
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("whisper-core %s (proto %d)\n", WHISPR_VERSION, WHISPR_PROTO_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("whisper-core %s\n"
                   "  M0-A 占位构建产物；--socket/--stdio 在 M0-B 实现。\n"
                   "  --version  打印版本后退出\n", WHISPR_VERSION);
            return 0;
        }
    }

    /* 用 yyjson 拼一条 hello 形态的消息，顺带验证 yyjson 真的能工作 */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "ev", "hello");
    yyjson_mut_obj_add_int(doc, root, "proto", WHISPR_PROTO_VERSION);
    yyjson_mut_obj_add_str(doc, root, "version", WHISPR_VERSION);
    yyjson_mut_obj_add_str(doc, root, "engine", whispr_defaults_str(WHISPR_ENGINE_SENSEVOICE));
    yyjson_mut_obj_add_int(doc, root, "sample_rate", WHISPR_SAMPLE_RATE);
    yyjson_mut_obj_add_int(doc, root, "frame_samples", WHISPR_FRAME_SAMPLES);
    yyjson_mut_obj_add_bool(doc, root, "lsuielement", true);

    char *json = yyjson_mut_write(doc, 0, NULL);
    if (json == NULL) {
        fprintf(stderr, "whisper-core: yyjson 序列化失败\n");
        yyjson_mut_doc_free(doc);
        return 1;
    }

    printf("whisper-core %s (proto %d, %d Hz)\n", WHISPR_VERSION,
           WHISPR_PROTO_VERSION, WHISPR_SAMPLE_RATE);
    printf("  arch        : %s\n",
#if defined(__aarch64__) || defined(__arm64__)
           "arm64"
#elif defined(__x86_64__)
           "x86_64"
#else
           "unknown"
#endif
    );
    printf("  miniaudio   : %s\n", ma_version_string());
    printf("  sherpa-onnx : %s (onnxruntime %s)\n",
           SherpaOnnxGetVersionStr(), SherpaOnnxGetOnnxruntimeVersionStr());
    printf("  probe       : %s\n", json);

    free(json);
    yyjson_mut_doc_free(doc);
    return 0;
}
