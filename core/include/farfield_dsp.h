/*
 * farfield_dsp.h -- 纯 C11 两级远场音频增强（零热路径堆分配）
 *
 * 该模块是为了修复 2026-12-17 线下会议录音暴露的两类真实故障（见
 * dev-docs/notes/004-blueprint-v4-macos27-farfield-speech.md 2.1 节）：
 *
 *   Stage-A（消费线程，流式）
 *     - 100 Hz 二阶 Butterworth 高通滤波器（Direct-Form II Transposed，
 *       双精度系数 + 单精度数据），切掉会议室空调 / 桌面震动的 -31 dBFS
 *       低频轰鸣。16 kHz 下对 50 Hz 提供 >= 12 dB 衰减，1 kHz 通带
 *       < 0.5 dB 衰减。
 *     - VAD 侧链慢速唤醒预增益：给 streaming.c 生成 VAD 副本时使用，
 *       用非对称最小底噪跟踪 + 250 ms 攻击 / 1200 ms 释放的慢速包络，
 *       把 3~4 米外的轻声发言平滑抬到 Silero VAD 门限之上。它**绝不**
 *       修改调用方的输入缓冲（in 只读），也不作用于送入 ASR 的 utt。
 *
 *   Stage-B（句末，离线批处理）
 *     - whispr_farfield_normalize_utterance()：dynaudnorm 风格的对称
 *       150 ms 帧 × 11 抽头高斯窗动态音量均衡。因为整句 s->utt 在定稿
 *       瞬间已完整驻留内存，算法拥有完整的非因果双侧上下文，实时延迟
 *       为 0 ms，且彻底杜绝因果短窗 AGC 的音节抽吸（辅音/元音能量起伏
 *       被误当成整体音量变化，把 ASR 解码拖成重复的“嗯，好的”）。
 *
 * 线程与内存约束（红线）：
 *   - whispr_farfield_dsp_t 内嵌全部滤波与统计状态，init/reset 不做任何
 *     堆分配，process/pregain 热路径零 malloc / 零锁 / 零系统调用。
 *   - Stage-B 对常见单句（帧数 M <= 256，16 kHz 下 38.4 秒）全部帧数组
 *     使用栈缓冲；只有超长离线数组才回退 malloc，OOM 时安全退化为原样
 *     拷贝（宁可不变响，也绝不静音/爆音）。
 *   - 所有函数对 NULL / n == 0 安全，且允许 in == out 原地调用。
 */
#ifndef WHISPR_FARFIELD_DSP_H
#define WHISPR_FARFIELD_DSP_H

#include <stdbool.h>
#include <stddef.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------- Stage-A ------------------------------- */

/* 高通截止频率（Hz）。二阶 Butterworth（Q = 1/sqrt(2)）。 */
#define WHISPR_FARFIELD_HPF_HZ            100.0

/* VAD 侧链预增益参数 */
#define WHISPR_FARFIELD_VAD_TARGET_RMS     0.08f   /* 目标块 RMS（-22 dBFS） */
#define WHISPR_FARFIELD_VAD_MAX_GAIN       4.0f    /* +12 dB 上限 */
#define WHISPR_FARFIELD_VAD_TRIGGER_RMS    0.003f  /* 低于此值的块永不放大 */
#define WHISPR_FARFIELD_VAD_FLOOR_RATIO    1.6f    /* 需高于底噪 1.6 倍 */
#define WHISPR_FARFIELD_VAD_FREEZE_RMS     0.0005f /* 低于此值冻结底噪更新 */
#define WHISPR_FARFIELD_NOISE_FLOOR_INIT   0.006f
#define WHISPR_FARFIELD_NOISE_FLOOR_MIN    0.002f
#define WHISPR_FARFIELD_NOISE_FLOOR_MAX    0.040f
#define WHISPR_FARFIELD_VAD_ATTACK_SEC     0.25f   /* 攻击 ~250 ms */
#define WHISPR_FARFIELD_VAD_RELEASE_SEC    1.20f   /* 释放 ~1200 ms */
#define WHISPR_FARFIELD_NOISE_FALL_SEC     0.25f   /* 底噪下探（快） */
#define WHISPR_FARFIELD_NOISE_RISE_SEC     4.00f   /* 底噪上爬（慢） */
/* 底噪只在“接近底噪”的块上缓慢上爬；明显高于底噪的块视为语音，不参与
 * 更新。否则持续说话会把底噪抬到语音电平，门控与增益会自我关闭。 */
#define WHISPR_FARFIELD_NOISE_TRACK_RATIO  1.15f

/* Stage-A 软限幅膝点：|y| 超过 0.88 后渐近压到 0.9995（绝不硬削波） */
#define WHISPR_FARFIELD_SOFT_KNEE_A        0.88f
#define WHISPR_FARFIELD_SOFT_TOP_A         0.9995f

/* ------------------------------- Stage-B ------------------------------- */

#define WHISPR_FARFIELD_FRAME_MS           150     /* 帧长（ms） */
#define WHISPR_FARFIELD_TARGET_PEAK        0.70f   /* 目标帧峰值 */
#define WHISPR_FARFIELD_MAX_GAIN           15.0f   /* +23.5 dB 上限 */
#define WHISPR_FARFIELD_MIN_GAIN           0.25f   /* -12 dB 下限（只压不闷） */
#define WHISPR_FARFIELD_SILENT_RMS         0.0018f /* 纯静音帧判定（RMS） */
#define WHISPR_FARFIELD_SILENT_PEAK        0.005f  /* 纯静音帧判定（峰值） */
#define WHISPR_FARFIELD_GAUSS_RADIUS       5       /* 11 抽头 = 前后各 5 帧 */
#define WHISPR_FARFIELD_GAUSS_TAPS         (2 * WHISPR_FARFIELD_GAUSS_RADIUS + 1)
#define WHISPR_FARFIELD_GAUSS_SIGMA        3.0
#define WHISPR_FARFIELD_STACK_FRAMES       256     /* <= 38.4 s 全栈缓冲 */
#define WHISPR_FARFIELD_SOFT_KNEE_B        0.90f
#define WHISPR_FARFIELD_SOFT_TOP_B         0.995f

/*
 * 两级远场 DSP 的全部状态。调用方（audio_mic / streaming）把它内嵌进自己
 * 的会话结构体，init 之后再也不会重新分配 —— 热路径零堆分配。
 */
typedef struct {
    int    sample_rate;             /* init 传入的采样率，<= 0 表示未初始化 */

    /* --- Stage-A: 100 Hz 二阶 Butterworth HPF（DF2T，双精度状态） --- */
    double hpf_b0, hpf_b1, hpf_b2;  /* 已按 a0 归一化 */
    double hpf_a1, hpf_a2;
    double hpf_z1, hpf_z2;          /* 跨块连续状态 */
    bool   hpf_bypass;              /* 采样率过低时直通 */

    /* --- Stage-A: VAD 侧链慢速唤醒预增益 --- */
    float  vad_noise_floor;         /* 非对称最小底噪跟踪值 */
    float  vad_gain;                /* 当前平滑增益，恒在 [1, 4] */
} whispr_farfield_dsp_t;

/*
 * 初始化（不分配内存）。sample_rate 为原生输入采样率；其它 DSP 参数固定。
 * 传入非法采样率时滤波器直通，VAD 侧链仍按 16 kHz 的默认系数工作。
 * 可重复调用（等价于 reset 到初始状态）。
 */
void whispr_farfield_dsp_init(whispr_farfield_dsp_t *dsp, int sample_rate);

/*
 * 清空滤波状态与增益状态（重新开流 / 切换模式时调用）。
 * 采样率与系数保留，无需重新 init。
 */
void whispr_farfield_dsp_reset(whispr_farfield_dsp_t *dsp);

/*
 * Stage-A：对流式 PCM 就地施加 100 Hz 二阶 Butterworth 高通滤波。
 * 内部状态跨块连续，因此任意块长（20 ms / 320 样点或任意大小）切分都等价。
 */
void whispr_farfield_hpf_process(whispr_farfield_dsp_t *dsp, float *samples, size_t n);

/*
 * Stage-A：VAD 侧链慢速唤醒预增益。
 *
 * 读取只读的 in，把“慢速增益 + 0.88 膝点 tanh 软限幅”后的副本写进 out
 * （out 可以等于 in，但 in 绝不会被原地改写 —— 实现先读后写同一下标）。
 * 纯静音与低底噪下增益稳定回归 1.0f。
 */
void whispr_farfield_vad_pregain(whispr_farfield_dsp_t *dsp,
                                 const float *in, float *out, size_t n);

/*
 * Stage-B：句末对称高斯窗动态音量均衡（dynaudnorm 风格）。
 *
 *   1. 帧长 F = sample_rate * 150 / 1000，帧数 M = ceil(n / F)；
 *   2. 逐帧算 peak / rms；纯静音帧（rms < 0.0018 或 peak < 0.005）增益锁 1.0，
 *      否则 raw_gain = clamp(0.70 / peak, 0.25, 15.0)；
 *   3. 3 帧局部最小值前瞻护峰（防远场轻声后突接近讲爆音削波）；
 *   4. 11 抽头归一化对称高斯核（sigma = 3.0，边界钳位）零相位平滑；
 *   5. 帧间余弦插值逐样点相乘，末端 0.90 膝点 tanh 软限幅（|y| < 0.995）。
 *
 * 允许 in == out；n == 0 直接返回；内存不足时退化为原样拷贝。
 */
void whispr_farfield_normalize_utterance(const float *in, float *out, size_t n,
                                         int sample_rate);

/* ------------------------------ 诊断接口 ------------------------------ */

/* 当前底噪跟踪值（测试用；未初始化时为初始值 0.006f） */
float whispr_farfield_noise_floor(const whispr_farfield_dsp_t *dsp);

/* 当前 VAD 侧链平滑增益（测试用；未初始化时为 1.0f） */
float whispr_farfield_pregain(const whispr_farfield_dsp_t *dsp);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_FARFIELD_DSP_H */
