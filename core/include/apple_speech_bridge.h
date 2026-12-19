/*
 * apple_speech_bridge.h -- Apple SpeechAnalyzer（ANE）引擎的纯 C ABI 桥接
 *
 * 设计红线（V4-3）：
 *   - **零头文件污染**：Swift 侧不生成也不暴露任何 `-Swift.h`，所有入口都由
 *     `@_cdecl` 导出成扁平 C 函数；跨语言不共享 malloc/free，所有输出写入
 *     调用方传入的缓冲区。
 *   - Swift 只在 macOS 26+ SDK 上编译（由 CMake 的 `whispr_apple_speech`
 *     独立静态库承载，编译宏 `WHISPR_HAS_APPLE_SPEECH` 判定）。老 SDK 或
 *     `-DWHISPR_ENABLE_APPLE_SPEECH=OFF` 时由 `apple_speech_bridge_stub.c`
 *     提供同一套符号，C 侧调用代码零分支、零破坏。
 *   - 返回码非零即失败，`err_buf` 里带可直接展示给用户的中文说明
 *     （例如“语种离线模型正在后台下载”），绝不会挂死调用线程。
 */
#ifndef WHISPR_APPLE_SPEECH_BRIDGE_H
#define WHISPR_APPLE_SPEECH_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回码（与 whispr_error_t 解耦：桥接层只表达自己的语义，引擎适配器再映射） */
#define WHISPR_APPLE_OK             0   /* 成功 */
#define WHISPR_APPLE_ERR_UNAVAILABLE 1  /* 本机系统 / 本构建不提供 SpeechAnalyzer */
#define WHISPR_APPLE_ERR_ASSETS     2   /* 语种离线资产未安装（已在后台异步下载） */
#define WHISPR_APPLE_ERR_ENGINE     3   /* 转写失败 / 超时 / 内部错误 */
#define WHISPR_APPLE_ERR_ARG        4   /* 参数非法（空句柄 / 缓冲区太小） */

/*
 * 运行期可用性：1 = 可用的 SpeechTranscriber（macOS 26+ 且硬件/系统支持），
 * 0 = 不可用。本函数永远不会阻塞（不碰 async API），可安全用于 hello 握手。
 */
int32_t whispr_apple_is_available(void);

/*
 * 查询离线语种资产，写出一个 UTF-8 JSON **对象** 字符串（总是 NUL 结尾）：
 *
 *   {
 *     "available": true,
 *     "installed_locales": ["en_US","yue_CN","zh_CN", ...],   // 规范化下划线标识
 *     "zh_cn_status": "installed" | "downloading" | "supported" | "unsupported",
 *     "en_us_status": "...",
 *     "yue_cn_status": "...",
 *     "requested_locale": "zh_CN"
 *   }
 *
 * 判定以 `SpeechTranscriber.installedLocales` 归一化后的精确标识为准，
 * 绝不用前缀模糊匹配（实测 `"zh"` 的前缀匹配会错误命中 `zh_TW` 繁体）。
 * 返回写入的字节数（不含 '\0'）；0 表示失败/缓冲区太小（此时 out_json 被写成
 * 空串，调用方不会拿到半截 JSON）。
 */
int32_t whispr_apple_query_assets_json(char *out_json, size_t out_cap);

/*
 * 创建引擎句柄。lang_code 接受 "auto" / "zh" / "zh-CN" / "zh_CN" / "en" /
 * "en-US" / "yue" / "yue_CN" / 任意 BCP-47 语种码。
 *
 * 失败返回 NULL 并把原因写入 err_buf。语种受支持但离线资产未安装时**仍然
 * 返回句柄**：后续 transcribe 会立即返回 WHISPR_APPLE_ERR_ASSETS 并附带
 * 下载进度提示，同时在后台拉起系统下载，绝不阻塞调用线程。
 */
void *whispr_apple_create(const char *lang_code, char *err_buf, size_t err_cap);

/*
 * 就地切换语种（不重建句柄；模型资产缺失时同样只是标记，不阻塞）。
 * 返回 WHISPR_APPLE_OK 或 WHISPR_APPLE_ERR_ARG（语种不可识别）。
 */
int32_t whispr_apple_reconfigure(void *handle, const char *lang_code,
                                 char *err_buf, size_t err_cap);

/*
 * 转写一段 16 kHz（或 sample_rate 指定的）单声道 float32 PCM。
 * 成功返回 WHISPR_APPLE_OK 并写出 UTF-8 文本（可能为空串 = 无人声）；
 * 语种资产缺失返回 WHISPR_APPLE_ERR_ASSETS（err_buf 里是进度提示）；
 * 失败/超时返回 WHISPR_APPLE_ERR_ENGINE。
 *
 * 阻塞上限由音频时长推导（≈ 5× 时长，且 >= 8 s），内部用
 * Task.detached + DispatchSemaphore 同步回调用线程 —— 调用方是
 * streaming.c 的消费线程 / 离线转写路径，主线程的 kqueue 循环永不被阻塞。
 */
int32_t whispr_apple_transcribe(void *handle, const float *samples,
                                size_t n_samples, int32_t sample_rate,
                                char *out_text, size_t out_cap,
                                char *err_buf, size_t err_cap);

/*
 * 设置（或清空）句柄的转写热词表（V5-3b）。
 *
 * hotwords_csv 是调用方给的 UTF-8 词表，可混用 ASCII 逗号 / 中文逗号（，）/
 * 顿号（、）/ 换行分隔；Swift 侧负责切分、trim、去空、去重，并限制为最多
 * 128 个词条、单条最多 64 个字符。解析结果用 NSLock 保护地挂在句柄上，
 * 下一次 whispr_apple_transcribe() 会把它写进 AnalysisContext 的
 * `contextualStrings[.general]`（SpeechAnalyzer 的原生热词偏置）。
 *
 * hotwords_csv == NULL 或空串（含只有分隔符/空白）表示**清空**热词。
 * 跨语言零 malloc：词表由 Swift 自己解析拷贝，调用方缓冲区调用返回即可失效。
 *
 * 返回 WHISPR_APPLE_OK / WHISPR_APPLE_ERR_ARG（handle == NULL）/
 * WHISPR_APPLE_ERR_UNAVAILABLE（本构建未启用或本机 < macOS 26）。
 * **热词下发失败绝不能影响正常转写**：调用方（engine_apple.c）只记 debug 日志。
 */
int32_t whispr_apple_set_hotwords(void *handle, const char *hotwords_csv,
                                  char *err_buf, size_t err_cap);

/*
 * 句柄对应语种的离线资产是否已就绪：1 = 就绪，0 = 未安装（已在后台下载），
 * -1 = 句柄无效。同步调用（内部带超时），用于引擎 init 时快速失败并给出
 * 可读的下载提示，避免“录了一场但一个字都没转写出来”。
 */
int32_t whispr_apple_locale_ready(void *handle);

/* 释放句柄（NULL 安全）。 */
void whispr_apple_destroy(void *handle);

/* ==========================================================================
 * C 侧适配器辅助（由 core/src/engine_apple.c 实现，纯 C11、无 Swift 依赖）
 * ========================================================================== */

/*
 * 清理 SpeechTranscriber 偶发的中文全角标点前多余空格：
 *   "还有一位行 ，那就今天 。"  ->  "还有一位行，那就今天。"
 * 只删除“ASCII/全角空格 + 中文标点”这一种组合，其它空白与英文标点原样保留。
 * in/out 不可重叠；out 总是 NUL 结尾。返回写入字节数。
 */
size_t whispr_apple_clean_punct_spaces(const char *in, char *out, size_t cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_APPLE_SPEECH_BRIDGE_H */
