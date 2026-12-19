/*
 * diarizer.h -- 3D-Speaker CAM++ 多人物声纹识别、在线余弦聚类与持久化
 *
 * 封装 sherpa-onnx 的 SherpaOnnxSpeakerEmbeddingExtractor：
 *   默认模型 ~/.whispr/models/speaker/campplus_zh_en.onnx（num_threads=2,
 *   provider="cpu"），每句定稿音频提取 192 维 L2 归一化声纹，在当前会话内
 *   做在线余弦聚类（最多 16 簇）。
 *
 * 语义摘要：
 *   - 句长 >= 3.0 s：先比对 ~/.whispr/voiceprints 目录的 *.vec 已注册声纹，最高
 *     余弦 >= 0.62 时直接命中注册人名并同步为会话簇；否则比对会话簇，
 *     最高余弦 >= 0.45 归入并用 EMA（0.8 old + 0.2 new）更新质心后重归一化；
 *     低于 0.45 且未满 16 簇时新建 spk1 / spk2 …（若双轨提示麦克风绝对
 *     主导且尚无 me 簇则建为 me）；满 16 簇归入最佳簇。
 *   - 句长 < 3.0 s（“嗯”“好的”等短应答 / 噪声段）：绝不新建簇。最高余弦
 *     >= 0.40 归入最佳簇，否则沿用 last_speaker，再兜底 me（若
 *     mic_dominant_hint）或 spk1。
 *   - mic_dominant_hint == true 时，若命中自动命名 spkN 簇且尚无 me 簇，
 *     将该簇重命名为 me，避免本机麦克风说话被记成陌生 spkN。
 *   - rename 只改簇的显示 label（id 保持稳定），并按 id 或当前 label 匹配；
 *     enroll 将质心原子写入 <voiceprints_dir>/<safe_name>.vec（权限 0600，
 *     目录 0700），严格拒绝路径穿越与控制字符。
 *
 * 线程安全：内部 pthread_mutex_t 保护全部簇/声纹状态与 extractor 调用
 * （identify 在消费线程，rename/enroll/list 在 IPC 事件循环线程）。
 * 资源释放：所有 sherpa online stream / embedding / extractor 严格成对释放。
 */
#ifndef WHISPR_DIARIZER_H
#define WHISPR_DIARIZER_H

#include <stdbool.h>
#include <stddef.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WHISPR_DIARIZER_MAX_SPEAKERS 16u
#define WHISPR_DIARIZER_LABEL_MAX    64u

typedef struct whispr_diarizer whispr_diarizer_t;

/* 当前会话里的一个说话人簇（list_speakers 输出项） */
typedef struct {
    char   id[16];                          /* 稳定内部标识：spk1/spk2/me */
    char   label[WHISPR_DIARIZER_LABEL_MAX];/* 显示名（可改名/注册名） */
    size_t count;                           /* 本会话归属该簇的句数 */
    bool   enrolled;                        /* 是否已保存声纹 */
} whispr_diarizer_speaker_t;

/*
 * 创建声纹识别器。
 *   model_path       模型路径，支持 "~"；NULL/空 = 默认
 *                    ~/.whispr/models/speaker/campplus_zh_en.onnx
 *   voiceprints_dir  注册声纹目录，支持 "~"；NULL/空 = 默认
 *                    ~/.whispr/voiceprints
 * 失败（模型缺失/加载失败/内存不足）返回 NULL。
 */
whispr_diarizer_t *whispr_diarizer_create(const char *model_path,
                                          const char *voiceprints_dir);

void whispr_diarizer_destroy(whispr_diarizer_t *d);

/*
 * 重置会话状态：清空当前会话临时簇/计数/last_speaker，并从
 * voiceprints_dir 重新加载全部 *.vec 注册声纹（损坏文件跳过，不阻断会话）。
 */
whispr_error_t whispr_diarizer_reset_session(whispr_diarizer_t *d);

/*
 * 对一句 16 kHz 单声道原始 PCM 提取声纹并归属说话人。
 *   samples,n_samples  原始未降噪音频（借用，不接管）
 *   sample_rate        必须为 WHISPR_SAMPLE_RATE (16000)
 *   mic_dominant_hint  双轨能量显示本句由麦克风绝对主导时为 true
 *   out_label/out_cap  输出 UTF-8 说话人标签（总是 NUL 结尾）
 * 返回 WHISPR_OK 并写出标签（极短/无可提取声纹时优雅回退到 last_speaker /
 * me / spk1，而不是失败）；参数非法返回 WHISPR_ERR_INVALID_ARG。
 */
whispr_error_t whispr_diarizer_identify(whispr_diarizer_t *d,
                                        const float *samples, size_t n_samples,
                                        int sample_rate, bool mic_dominant_hint,
                                        char *out_label, size_t out_cap);

/*
 * 纯声纹比较（V5-2a 停顿谷换轮切分用）：只对两段音频各提取一次 192 维
 * L2 归一化嵌入并计算余弦相似度，**绝不修改任何会话簇 / 计数 /
 * last_speaker**（不调用 identify，也不建簇）。线程安全：内部持同一把 mutex，
 * 因此可以在消费线程（streaming 定稿）与声纹线程（identify）之间并发调用。
 *   seg_a,n_a / seg_b,n_b  16 kHz mono float32 原始 PCM（借用，不接管）
 *   sample_rate            必须为 WHISPR_SAMPLE_RATE (16000)
 *   out_cosine             成功时写 [-1.0f, 1.0f] 的余弦相似度
 * 参数非法（NULL / 采样率不符 / 任一段 < 0.4 s 即 < 6400 样点）返回
 * WHISPR_ERR_INVALID_ARG；某段未能抽出有效声纹返回 WHISPR_ERR_ENGINE；
 * 成功返回 WHISPR_OK。所有 sherpa stream / embedding 严格成对释放。
 */
whispr_error_t whispr_diarizer_compare_segments(whispr_diarizer_t *d,
                                               const float *seg_a, size_t n_a,
                                               const float *seg_b, size_t n_b,
                                               int sample_rate,
                                               float *out_cosine);

/*
 * 把匹配 old_label（簇 id 或当前 label）的簇重命名成 new_label。
 * new_label 必须非空、长度合法且不含路径分隔符/控制字符/".."。
 * 同步更新 last_speaker（若其指向被改名的簇）。
 */
whispr_error_t whispr_diarizer_rename(whispr_diarizer_t *d,
                                      const char *old_label,
                                      const char *new_label);

/*
 * 注册某簇声纹：将匹配 speaker_label（id 或 label）的簇质心以原子方式写入
 * <voiceprints_dir>/<save_name>.vec（目录 0700、文件 0600），同时更新簇的
 * label = save_name、enrolled = true，并立即加入内存注册表。
 * out_path（可空）返回最终文件路径。非法 save_name 返回 WHISPR_ERR_INVALID_ARG。
 */
whispr_error_t whispr_diarizer_enroll(whispr_diarizer_t *d,
                                      const char *speaker_label,
                                      const char *save_name,
                                      char *out_path, size_t out_cap);

/*
 * 列出当前会话全部说话人簇（最多写 max_items 项），返回实际写入项数。
 * d 或 out_items 为 NULL / max_items == 0 时返回 0。
 */
size_t whispr_diarizer_list(const whispr_diarizer_t *d,
                            whispr_diarizer_speaker_t *out_items,
                            size_t max_items);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_DIARIZER_H */
