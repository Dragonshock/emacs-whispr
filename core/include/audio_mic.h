/*
 * audio_mic.h -- 物理麦克风采集（miniaudio）与 16 kHz float32 交付
 *
 * 线程模型（三道明确分工，红线就写在这里）：
 *
 *   1. 硬件回调线程（miniaudio data_callback）
 *      —— 只做 whispr_ringbuf_write()。不分配、不加锁、不日志、不重采样。
 *      采样率转换是 miniaudio 自己在设备线程里用**状态化**
 *      ma_data_converter / ma_resampler（含抗混叠低通，跨回调连续维护
 *      滤波器状态）完成的，不是我们逐块线性插值。
 *
 *   2. 消费线程（本模块自己 pthread_create 出来的）
 *      —— 从环形缓冲读 16 kHz f32、可选用 ma_encoder 同步写 WAV、
 *      每 100 ms 算一次 RMS 音量（平方根压缩到 0..1），然后把 PCM 块
 *      交给上层（streaming 滑窗调度器）。ASR 推理也跑在这个线程上，
 *      所以永远不会阻塞硬件回调。
 *
 *   3. 事件循环线程（ipc_server）
 *      —— 收消费线程投递的事件（线程安全队列 + self-pipe 唤醒）。
 */
#ifndef WHISPR_AUDIO_MIC_H
#define WHISPR_AUDIO_MIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_mic whispr_mic_t;

/* 环形缓冲积压超过该阈值时跳过中间 partial 推理，防止延迟雪崩（400 ms） */
#define WHISPR_MIC_DEFER_PARTIAL_MS 400
#define WHISPR_MIC_DEFER_PARTIAL_FRAMES \
    ((WHISPR_SAMPLE_RATE * WHISPR_MIC_DEFER_PARTIAL_MS) / 1000)

/*
 * 收到一块 16 kHz float32 单声道 PCM（在消费线程上调用）。
 * defer_partial=true 表示环形缓冲里还有超过 400 ms 的积压，下游应跳过
 * 中间 partial、只推进 VAD 与句末 final，追平后自动恢复 partial。
 */
typedef void (*whispr_mic_block_fn)(void *ctx, const float *samples, size_t n_frames,
                                    bool defer_partial);

/* 音量电平：0.0 ~ 1.0，已做平方根压缩（在消费线程上调用） */
typedef void (*whispr_mic_level_fn)(void *ctx, float level);

/* 创建采集器（此时不打开设备）。cfg 会被拷贝一份。 */
whispr_mic_t *whispr_mic_create(const whispr_config_t *cfg);

void whispr_mic_destroy(whispr_mic_t *mic);

/*
 * 打开设备并启动消费线程。
 *
 * 开流前会显式检查 whispr_mac_mic_permission()：
 *   DENIED / RESTRICTED -> 立即返回 WHISPR_ERR_PERM_MIC，绝不静默开录
 *   NOT_DETERMINED      -> 继续（由 TCC 在真正取流时弹框），并返回 OK
 * 设备打不开返回 WHISPR_ERR_AUDIO_OPEN / WHISPR_ERR_AUDIO_DEVICE
 * （uid 不存在 -> DEVICE，便于客户端提示"设备已拔出"）。
 *
 * cfg->voice_processing == true 时优先走 V4 的 AVAudioEngine +
 * VoiceProcessingIO 后端（whispr_vp_mic_*，外放免提回声消除），启动失败会自动
 * 安全回退到 miniaudio AUHAL 并打印一次原因（录音绝不因可选后端失败而中断）。
 */
whispr_error_t whispr_mic_start(whispr_mic_t *mic,
                                whispr_mic_block_fn on_block,
                                whispr_mic_level_fn on_level,
                                void *ctx);

/* 暂停/恢复向滑窗调度器交付音频（电平事件仍然推送，UI 不掉线） */
void whispr_mic_set_paused(whispr_mic_t *mic, bool paused);

/*
 * 暂停采集，并**同步等待**消费线程从正在执行的 on_block（=流式调度器
 * feed + ASR 推理）里退出来。
 *
 * 返回后保证：直到再次 whispr_mic_set_paused(mic, false) 之前，消费线程
 * 绝不会再调用 on_block；且所有已经交付的音频都已经 feed 完毕。
 *
 * 事件循环线程要做 whispr_stream_flush() / 读取 stream 状态时，必须先调这个
 * （而不是只调 whispr_mic_set_paused）：否则 flush 会与消费线程的 feed
 * 并发读写同一份句缓冲，并让不可重入的 sherpa recognizer 被两个线程同时用。
 */
void whispr_mic_pause_and_sync(whispr_mic_t *mic);

/* 停止设备、join 消费线程、关闭 WAV。可重复调用。 */
void whispr_mic_stop(whispr_mic_t *mic);

/* 累计因写满被丢弃的样点数（SPSC 溢出计数，应该长期保持 0） */
uint64_t whispr_mic_overflow_samples(const whispr_mic_t *mic);

/* 实际打开的设备名（未打开时为空串） */
const char *whispr_mic_device_name(const whispr_mic_t *mic);

/* 硬件原生采样率（未打开时 0）。用于排障：16000 表示没有发生重采样。 */
uint32_t whispr_mic_native_sample_rate(const whispr_mic_t *mic);

/* ================== V4：远场增强 / 静音 / 物理流健康 ================== */

/*
 * 远场增强热开关（默认 false）。0 ms 原子生效，只影响下游 streaming 的
 * Stage-A VAD 预增益与 Stage-B 句末均衡；100 Hz 高通由 hpf_enabled 独立控制
 * （听写模式也要开，防喷麦与空调低频）。不重启设备、不断 WAV、不重置时间轴。
 *
 * 可安全地从 IPC 线程调用：它只做一次原子存储，不触碰任何属于消费线程的
 * DSP 状态（高通状态跨模式连续，重置只会制造瞬态爆音）。
 */
void whispr_mic_set_farfield(whispr_mic_t *mic, bool enabled);

/*
 * 热静音标记（默认 false）。它只用于**抑制全零看门狗的误报**：用户主动
 * 静音期间上游会喂零样本，若继续计时就会被误判成硬件断流。音频交付与
 * 时间轴推进仍由调用方的 on_block 决定（main.c 负责喂等长零样本）。
 */
void whispr_mic_set_muted(whispr_mic_t *mic, bool muted);

/* Stage-A 100 Hz 二阶 Butterworth 高通开关（默认 true，听写/会议都开）。 */
void whispr_mic_set_hpf(whispr_mic_t *mic, bool enabled);

/*
 * 物理流健康读数（原子快照，供 hw_monitor 的 500 ms 定时器读取）：
 *
 *   zero_run_ms   连续「原始 PCM 全零」（|x| <= 1e-7f，高通**之前**统计）的
 *                 毫秒数。遇到任何真实非零信号就停止累加。
 *   valid_run_ms  连续「真实非零信号」的毫秒数。只有累计 >= 200 ms 才会把
 *                 zero_run_ms 清零（200 ms 迟滞），防止单个毛刺把断流告警
 *                 反复闪烁清掉。
 *
 * pause / mute 期间两个计数器都清零（用户主动静音绝不报硬件故障）。
 */
uint64_t whispr_mic_zero_run_ms(const whispr_mic_t *mic);
uint64_t whispr_mic_valid_run_ms(const whispr_mic_t *mic);

/*
 * 当前采集设备的物理传输类型。只有 WHISPR_TRANSPORT_BUILT_IN 的内置麦在
 * 合盖时会被 Apple Silicon 的霍尔传感器硬件切断；外接 USB / 蓝牙 / 显示器麦
 * 合盖照常工作，hw_monitor 据此实现 0 误报。
 */
whispr_transport_t whispr_mic_transport(const whispr_mic_t *mic);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_AUDIO_MIC_H */
