/*
 * mixer.h -- 双流（麦克风 + 系统音频）弹性混音、RMS 时间轴与说话人推断
 *
 * ============================ 设计要点 ============================
 * 1) **麦克风是主时钟**：whispr_mixer_process() 每收到一块麦克风 PCM，
 *    就推进同样长度的输出块。系统音频从不驱动输出 —— 它只是被“弹性地”
 *    消费掉。因此麦克风静音时输出零样本，主时钟依旧照常前进。
 *
 * 2) 两路音频分属不同硬件时钟域（麦克风 48 kHz 晶体 vs 系统 Tap 的
 *    48 kHz 晶体），长期运行必然有几十~几百 ppm 的相对漂移。这里用
 *    一个内部 FIFO 作为弹性缓冲：每块把系统音频源里“已就绪”的帧全部
 *    搬进 FIFO，测其水位，用**平滑 PI 控制器**把水位拉到目标中位
 *    （默认 40 ms），控制量是系统音频的**读取步长**（±0.5% 以内）。
 *    相位用连续插值维护（跨块保留小数相位），听感无感知，却彻底消除
 *    数小时会议的累积错位与缓冲溢出。
 *
 * 3) 混音 = 每路独立增益 -> 相加 -> tanhf 软限幅，永远落在 [-1, 1]，
 *    双人同时大声说话也不会硬截断削波。
 *
 * 4) 双轨 RMS 时间轴按**累计输出样点数**切分（默认 20 ms 一片），用
 *    可增长数组保存，绝不 300 秒截断。说话人推断只用这条时间轴：
 *    区间加权平均能量过门限、且两路能量比超过 1.15 才下结论，灰区/
 *    平局保留上一句的标签，句子定稿后不再闪烁。
 *
 * 5) 可选把最终混音实时写进 16 kHz mono WAV（ma_encoder），close/destroy
 *    时回填 WAV 头长度，随时可播放。
 *
 * 线程约定：mixer 只在**一个**消费线程里调用 process / set_muted，
 * close / destroy 必须在该线程停止之后（与 audio_mic 的 pause_and_sync
 * 同一套规矩）；infer_speaker 可以在 flush 期间由事件线程调用 —— 前提
 * 是消费线程已被 pause_and_sync 挡住。
 */
#ifndef WHISPR_MIXER_H
#define WHISPR_MIXER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_mixer whispr_mixer_t;

/*
 * 系统音频源：把最多 max_frames 帧 16 kHz mono float32 写进 dst，返回
 * 实际帧数（0 表示当前没有数据）。真实接线是
 * whispr_sys_audio_read_16k()，离线单测里换成可精确构造时钟漂移的假源。
 *
 * 调用发生在消费线程上（不是实时硬件回调），允许内部重采样。
 */
typedef size_t (*whispr_mixer_sys_read_fn)(void *ctx, float *dst, size_t max_frames);

/* 时间轴上一片（默认 20 ms）的双轨 RMS 能量 */
typedef struct {
    double start_sec;   /* 片起点（从会话开始算） */
    double end_sec;     /* 片终点 */
    float  mic_rms;     /* 麦克风原始 RMS（未乘增益、未软限幅） */
    float  sys_rms;     /* 系统音频原始 RMS */
} whispr_mixer_slice_t;

typedef struct {
    /* 每路独立增益。默认 1.0 —— 语音识别对绝对电平不敏感，增益主要给
     * 用户调“我方偏小 / 对方偏大”的听感。 */
    double mic_gain;
    double sys_gain;

    /* 水位目标中位与死区（毫秒）。死区内不修正，避免来回抖动。 */
    double target_level_ms;     /* 默认 40 */
    double deadband_ms;         /* 默认 8 */

    /* 读取步长修正上限（0.005 = ±0.5%）。 */
    double max_rate_adjust;

    /* 平滑 PI 参数：ratio = 1 + kp*e + integral，integral += ki*e*dt。
     * e 是去掉死区后的归一化水位误差（(水位-目标)/目标）。 */
    double kp;                  /* 默认 0.001 */
    double ki;                  /* 默认 0.0002 */

    /* 水位测量的 EMA 系数（每块更新一次）；越小越平滑、响应越慢。 */
    double smooth;              /* 默认 0.05 */

    /* 输出块长度（毫秒），默认 20 ms（320 帧 @16 kHz）。 */
    double block_ms;

    /* 弹性 FIFO 容量（秒）。必须大于系统音频环形缓冲的深度，否则一次
     * “追帧”搬空对方缓冲时会把 FIFO 撑爆。默认 2.5 s。 */
    double sys_buffer_seconds;

    /* 说话人推断：区间平均 RMS 门限与优势比。 */
    double speaker_threshold;   /* 默认 0.003 */
    double speaker_ratio;       /* 默认 1.15 */

    /* 可选：把最终混音实时写成 16 kHz mono WAV。空/NULL = 不写。
     * 支持 ~ 展开；stop/close 时回填 WAV 头。 */
    const char *save_audio_path;

    /* 系统音频源；NULL = 纯麦克风（不混音、sys_rms 恒 0）。 */
    whispr_mixer_sys_read_fn sys_read;
    void                    *sys_read_ctx;
} whispr_mixer_config_t;

/* 填一套默认值（所有字段都可单独覆盖） */
void whispr_mixer_config_defaults(whispr_mixer_config_t *cfg);

/*
 * 创建 mixer。返回 NULL 表示参数非法 / 内存不足 / WAV 打不开；
 * out_error（可传 NULL）给出具体错误码。
 */
whispr_mixer_t *whispr_mixer_create(const whispr_mixer_config_t *cfg,
                                    whispr_error_t *out_error);

/*
 * 处理一块麦克风 PCM（主时钟），把混音结果写进 out，返回输出帧数。
 *
 * 输出帧数恒等于 n（16 kHz mono 1:1，麦克风不做重采样）——只有从系统
 * 音频 FIFO 取样本时步长才会在 ±0.5% 内浮动。out 可以传 NULL：此时
 * 照常推进时钟、写 WAV、记录 RMS 时间轴，只是不交付音频。
 *
 * 当 n 不是 block 帧数的整数倍时，最后不足一块的部分按“短块”处理。
 */
size_t whispr_mixer_process(whispr_mixer_t *m, const float *mic, size_t n,
                            float *out, size_t out_cap);

/* 热静音：麦克风静音 -> 输出只剩系统音频（主时钟继续）；系统音频静音
 * -> 输出只剩麦克风，同时照常消费 FIFO 以保持水位（不积压旧音频）。 */
void whispr_mixer_set_mic_muted(whispr_mixer_t *m, bool muted);
void whispr_mixer_set_sys_muted(whispr_mixer_t *m, bool muted);
bool whispr_mixer_mic_muted(const whispr_mixer_t *m);
bool whispr_mixer_sys_muted(const whispr_mixer_t *m);

/* ---------------------------- RMS 时间轴 ---------------------------- */

size_t whispr_mixer_slice_count(const whispr_mixer_t *m);

/* 读取第 index 片；越界或 m 为空返回 false。 */
bool whispr_mixer_slice_at(const whispr_mixer_t *m, size_t index,
                           whispr_mixer_slice_t *out);

/* 累计输出样点数（= 时间轴的样点坐标，单调递增） */
uint64_t whispr_mixer_output_frames(const whispr_mixer_t *m);

/*
 * 推断 [start_sec, end_sec) 区间属于谁：
 *   "system"  系统音频占优（sys >= mic * speaker_ratio，且过门限）
 *   "me"      麦克风占优（mic >= sys * speaker_ratio，且过门限）
 *   prev_speaker  灰区 / 平局 / 区间内没有数据（prev 为 NULL 时返回 ""）
 *
 * 返回的是静态字符串或调用方传入的 prev_speaker 指针，调用方不要释放。
 */
const char *whispr_mixer_infer_speaker(const whispr_mixer_t *m,
                                       double start_sec, double end_sec,
                                       const char *prev_speaker);

/*
 * 读取 [start_sec, end_sec) 区间的双轨 RMS（按时间轴片加权能量后开方，
 * 与 infer_speaker 同一算法）。区间与时间轴无交集/参数非法返回 false，
 * 成功返回 true（两路能量为 0 也可能返回 true）。
 * 供 main.c 判断 mic_dominant_hint：mic_rms >= sys_rms * 2.0 且 mic_rms >= 0.01。
 */
bool whispr_mixer_segment_rms(const whispr_mixer_t *m,
                              double start_sec, double end_sec,
                              float *out_mic_rms, float *out_sys_rms);

/* ------------------------- 电平 / 诊断读数 ------------------------- */

/* 最近一块的实时电平（0..1，sqrt 压缩，与 audio_mic 的口径一致）。
 * 静音时迅速衰减到 0。 */
float whispr_mixer_mic_level(const whispr_mixer_t *m);
float whispr_mixer_sys_level(const whispr_mixer_t *m);

/* 当前系统音频水位（毫秒）、读取步长、FIFO 欠载/溢出计数 */
double   whispr_mixer_sys_level_ms(const whispr_mixer_t *m);
double   whispr_mixer_rate_ratio(const whispr_mixer_t *m);
uint64_t whispr_mixer_sys_underruns(const whispr_mixer_t *m);
uint64_t whispr_mixer_sys_overflows(const whispr_mixer_t *m);

/* 实际写入 WAV 的路径（未写盘时为空串） */
const char *whispr_mixer_audio_path(const whispr_mixer_t *m);

/* 结束 WAV（回填头长度）。幂等；之后仍可继续 process（只是不再落盘）。 */
void whispr_mixer_close(whispr_mixer_t *m);

/* close + 释放全部内存。NULL 安全。 */
void whispr_mixer_destroy(whispr_mixer_t *m);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_MIXER_H */
