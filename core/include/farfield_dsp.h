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
/* “已经够响的房间”门限（底噪 RMS，0.009 ≈ -41 dBFS）。
 *
 * 唤醒增益只对**安静房间**有意义：底噪本来就只有 -50 dBFS 时，远场弱语音
 * 确实低到 Silero 看不见，放大它是对的。可一旦环境底噪已经到 -38 dBFS 上下
 * （真实会议室、空调、人群），弱语音的 SNR 本来就只有几个 dB，把侧链放大
 * 1.6~4 倍只会把底噪一起抬过 Silero 的门限 —— 停顿消失、整段被并成 8~12 s
 * 硬块（V4-5 实测：这就是“嗯，好的”抽吸伪影的源头）。
 * 这类房间直接不唤醒，让 Silero 看原始动态范围（它本来就听得见）。 */
#define WHISPR_FARFIELD_VAD_QUIET_FLOOR    0.009f
#define WHISPR_FARFIELD_VAD_FREEZE_RMS     0.0005f /* 低于此值冻结底噪更新 */
#define WHISPR_FARFIELD_NOISE_FLOOR_INIT   0.006f
#define WHISPR_FARFIELD_NOISE_FLOOR_MIN    0.002f
#define WHISPR_FARFIELD_NOISE_FLOOR_MAX    0.040f
#define WHISPR_FARFIELD_VAD_ATTACK_SEC     0.25f   /* 攻击 ~250 ms */
/* 侧链释放时间。**这条侧链只喂 Silero VAD，绝不进 ASR**（ASR/声纹永远拿原始
 * s->utt），所以不需要“避免随音节呼吸”的长释放；恰恰相反：1.2 s 的释放会让
 * 一句话结束后增益继续把底噪抬高一个多秒，Silero 看不到句间停顿，整段被并成
 * 8~12 s 的硬块（V4-5 实测：侧链释放 1.2 s 时该切片只有 4 个 12 s 大块）。
 * 200 ms 让增益在停顿处立刻塌回 1.0x，Silero 恢复按自然停顿切句。 */
#define WHISPR_FARFIELD_VAD_RELEASE_SEC    0.20f
#define WHISPR_FARFIELD_NOISE_FALL_SEC     0.25f   /* 底噪下探（快） */
/* 上爬必须足够慢：V4-1 单测要求「-36 dBFS 稳态弱语音在 3 s 内增益 ≥3x」，
 * 而稳态弱语音与稳态环境噪声在统计上不可区分；12 s 的时间常数保证 3 s 内
 * 底噪只挪动 (1-exp(-3/12))=22%，弱语音仍稳稳高于 1.6× 底噪（旧值 4 s 会
 * 在 3 s 内挪动 53%，把弱语音误判成底噪而关掉增益）。 */
#define WHISPR_FARFIELD_NOISE_RISE_SEC     12.0f
/* 噪声样块的快速上爬时间常数。环境噪声（空调/人群）谱平坦、过零率高，可以
 * 用它把底噪在 1~2 s 内拉到真实值；而语音（含 V4-1 单测里的 300 Hz 稳态
 * 正弦）过零率低，仍走 12 s 慢上爬 —— 这正是“稳态弱语音必须被放大”与
 * “稳态环境噪声不能被当成语音放大”之间唯一站得住的区分依据。 */
#define WHISPR_FARFIELD_NOISE_RISE_FAST_SEC 1.50f
/* 噪声样块的过零率门限（每样点符号翻转次数）。语音典型 0.02~0.12，
 * 白噪/空调噪声典型 0.25~0.5。 */
#define WHISPR_FARFIELD_NOISE_ZCR_GATE     0.15f
/* 走快上爬前必须连续多少块都是噪声样 */
#define WHISPR_FARFIELD_NOISE_ZCR_RUN       3
/* 单块底噪上爬的幅度上限（相对当前 nf）。连续语音里的大擦音块会瞬间把
 * rms 抬到 3~4 倍底噪，若放任 fast tau 在 1.5 s 内把 nf 提到该电平，唤醒
 * 增益就被自己关掉了；这里限制每块最多抬高当前值的 15%。 */
#define WHISPR_FARFIELD_NOISE_RISE_MAX_FRAC 0.15f
/* 底噪上爬的“相似度”门限：不高于底噪 N 倍的块才参与上爬。
 *
 * V4-5 实测：1.15 是死锁 —— 真实会议室底噪 ≈0.013 RMS，而跟踪器初值只有
 * 0.006；底噪既不走下探（rms 不 < floor）也够不到上爬（rms > 1.15×floor），
 * 于是被永久钉在 0.006，随后每个底噪块都满足「高于底噪 1.6 倍 = 语音」，
 * 侧链被连续放大 2–4 倍，Silero 再也看不到停顿 → 整场切成 12 s 硬块。
 * 放宽到 4 倍后环境噪声/弱语音能把底噪拖到真实值；语音峰值通常 > 4× 底噪，
 * 仍不参与上爬（配合 0.25 s 快速下探，句间停顿立刻把底噪拉回环境电平）。 */
#define WHISPR_FARFIELD_NOISE_TRACK_RATIO  4.0f

/* Stage-A 软限幅膝点：|y| 超过 0.88 后渐近压到 0.9995（绝不硬削波） */
#define WHISPR_FARFIELD_SOFT_KNEE_A        0.88f
#define WHISPR_FARFIELD_SOFT_TOP_A         0.9995f

/* ------------------------------- Stage-B ------------------------------- */

#define WHISPR_FARFIELD_FRAME_MS           150     /* 帧长（ms） */
#define WHISPR_FARFIELD_TARGET_PEAK        0.70f   /* 目标帧峰值 */
#define WHISPR_FARFIELD_MAX_GAIN           15.0f   /* +23.5 dB 上限 */
#define WHISPR_FARFIELD_MIN_GAIN           0.25f   /* -12 dB 下限（只压不闷） */
#define WHISPR_FARFIELD_SILENT_RMS         0.0018f /* 纯静音帧判定（RMS） */
/* 相对静音门限：帧 RMS 低于「环境底噪 × N」即视为底噪帧，增益锁 1.0x。
 * 2.0 倍 ≈ 6 dB：低于 6 dB SNR 的帧一律不放大（那已经分不清语音与噪声，
 * 放大只会把底噪推到 ASR 面前）；真实远场语音帧通常高于底噪 6~20 dB，
 * 仍会被均衡上去。 */
#define WHISPR_FARFIELD_NOISE_SNR_GATE     2.0f
/* 增益上限的“底噪天花板”：带底噪估计时，整句增益被限制在
 * `NOISE_CEILING_RMS / noise_rms` 以内 —— 也就是**绝不把房间底噪抬到
 * -30 dBFS 以上**。远场弱语音照样被抬（目标峰值仍在算法里），但不会再出现
 * “底噪被放大 10 倍后 ASR 开始听空调、把整段解码成反复的‘嗯，好的’”。 */
#define WHISPR_FARFIELD_NOISE_CEILING_RMS  0.030f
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
    /* 连续“高过零率（噪声样块）”计数：只有连续 N 块都噪声样才允许走快上爬，
     * 避免耳语/强擦音（/s/、/ʃ/、气声）被单块误判成环境噪声。 */
    int    zcr_high_run;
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

/*
 * 同 `whispr_farfield_normalize_utterance'，但额外传入**本场环境底噪**
 * （RMS，来自 VAD 侧链的底噪跟踪）。
 *
 * 为什么要多这一路：绝对静音门限（0.0018 RMS）只挡得住数字静音；真实会议室
 * 底噪常在 -40 dBFS（≈0.01 RMS），只按“目标峰值 0.70”反算增益会把底噪帧
 * 一起放大 10 倍以上，ASR 随即开始“听空调”，把 8~12 s 的长块解码成重复的
 * “嗯，好的”。给了底噪之后，低于 `noise_rms × NOISE_SNR_GATE` 的帧一律保持
 * 1.0x，只有真正高于环境噪声的语音帧才被均衡（远场弱语音照常受益）。
 *
 * NOISE_RMS <= 0 时行为与旧接口逐比特一致（V4-1 的既有断言不变）。
 */
whispr_error_t whispr_farfield_normalize_utterance_ex(const float *in, float *out,
                                                      size_t n, int sample_rate,
                                                      float noise_rms);

/* ------------------------------ 诊断接口 ------------------------------ */

/*
 * 只更新底噪估计、不产生输出。V4 起 stream 每块都调用它（与 farfield 开关
 * 无关），让 Stage-B 句末均衡始终知道“本场环境底噪是多少”，从而只放大真正
 * 高于底噪的语音帧、绝不把底噪一起抬到 ASR 面前。
 */
void whispr_farfield_noise_observe(whispr_farfield_dsp_t *dsp,
                                   const float *samples, size_t n);

/* 当前底噪跟踪值（测试用；未初始化时为初始值 0.006f） */
float whispr_farfield_noise_floor(const whispr_farfield_dsp_t *dsp);

/* 当前 VAD 侧链平滑增益（测试用；未初始化时为 1.0f） */
float whispr_farfield_pregain(const whispr_farfield_dsp_t *dsp);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_FARFIELD_DSP_H */
