/*
 * farfield_dsp.c -- 纯 C11 两级远场音频增强实现
 *
 * 设计要点（对应 dev-docs/notes/004-blueprint-v4-macos27-farfield-speech.md 2.1）：
 *
 *   Stage-A 在消费线程处理流式 PCM（高通 + VAD 侧链预增益），
 *   Stage-B 在句末对完整 s->utt 做非因果对称高斯窗均衡。
 *
 * 本文件不含任何静态/全局可变状态：全部状态都在调用方的
 * whispr_farfield_dsp_t 里，因此多个采集实例（麦克风 + 系统音频）可以
 * 各自持有互不干扰的滤波器。热路径（hpf_process / vad_pregain）不分配
 * 内存、不加锁、不打印。
 */
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "farfield_dsp.h"

static const double kPi = 3.14159265358979323846;

/* ======================== 通用小工具（无堆分配） ======================== */

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/*
 * 软限幅：|x| <= knee 时完全线性（保住原始声学包络），
 * 超过膝点后用 tanh 平滑渐近到 top，保证输出严格 < 1.0f 且绝无硬削波。
 * 正弦输入下 tanh 只引入极小的高次谐波，ASR 前端的 MFCC 基本无感。
 */
static inline float soft_clip(float x, float knee, float top)
{
    float a = fabsf(x);
    if (a <= knee) {
        return x;
    }
    float span = top - knee;
    if (span <= 0.0f) {
        return x >= 0.0f ? knee : -knee;
    }
    float y = knee + span * tanhf((a - knee) / span);
    return x >= 0.0f ? y : -y;
}

/*
 * 一个 n 样点块对应的时间常数系数：target = 1 - exp(-n / (tau * fs))。
 * 用块长而不是样点累加，既省掉逐样本乘法，也保证不同块长下的时间常数一致。
 */
static inline float block_coeff(size_t n, float tau_sec, int sample_rate)
{
    if (n == 0 || tau_sec <= 0.0f || sample_rate <= 0) {
        return 1.0f;
    }
    double x = (double)n / ((double)tau_sec * (double)sample_rate);
    double a = 1.0 - exp(-x);
    if (!(a > 0.0)) {
        return 1.0f;     /* NaN / 极端参数兜底：立即到位，绝不返回负系数 */
    }
    return (float)(a > 1.0 ? 1.0 : a);
}

/* ============================ Stage-A: HPF ============================ */

/*
 * 100 Hz 二阶 Butterworth 高通的 RBJ 双二次设计（双精度）。
 *
 *   Q = 1/sqrt(2)  -> 16 kHz 下 50 Hz 衰减 12.3 dB，1 kHz 通带 -0.0004 dB。
 *
 * 采样率过低（<= 2.5 倍截止频率）时二阶高通会退化成近乎直通甚至振铃，
 * 因此直接旁路 —— 宁可不过滤，也不要给 ASR 送振铃。
 */
static void hpf_design(whispr_farfield_dsp_t *dsp, int sample_rate)
{
    if (dsp == NULL) {
        return;
    }
    dsp->hpf_z1 = 0.0;
    dsp->hpf_z2 = 0.0;

    if (sample_rate <= 0 || (double)sample_rate <= 2.5 * WHISPR_FARFIELD_HPF_HZ) {
        dsp->hpf_bypass = true;
        dsp->hpf_b0 = 1.0;
        dsp->hpf_b1 = 0.0;
        dsp->hpf_b2 = 0.0;
        dsp->hpf_a1 = 0.0;
        dsp->hpf_a2 = 0.0;
        return;
    }

    const double q     = 0.70710678118654752440;   /* 1/sqrt(2)：Butterworth */
    const double fs    = (double)sample_rate;
    const double w0    = 2.0 * kPi * WHISPR_FARFIELD_HPF_HZ / fs;
    const double cw    = cos(w0);
    const double sw    = sin(w0);
    const double alpha = sw / (2.0 * q);
    const double a0    = 1.0 + alpha;

    dsp->hpf_b0 = (1.0 + cw) * 0.5 / a0;
    dsp->hpf_b1 = -(1.0 + cw) / a0;
    dsp->hpf_b2 = (1.0 + cw) * 0.5 / a0;
    dsp->hpf_a1 = -2.0 * cw / a0;
    dsp->hpf_a2 = (1.0 - alpha) / a0;
    dsp->hpf_bypass = false;
}

void whispr_farfield_dsp_init(whispr_farfield_dsp_t *dsp, int sample_rate)
{
    if (dsp == NULL) {
        return;
    }
    memset(dsp, 0, sizeof(*dsp));
    dsp->sample_rate = sample_rate > 0 ? sample_rate : WHISPR_SAMPLE_RATE;
    hpf_design(dsp, sample_rate);
    dsp->vad_noise_floor = WHISPR_FARFIELD_NOISE_FLOOR_INIT;
    dsp->vad_gain        = 1.0f;
}

void whispr_farfield_dsp_reset(whispr_farfield_dsp_t *dsp)
{
    if (dsp == NULL) {
        return;
    }
    dsp->hpf_z1 = 0.0;
    dsp->hpf_z2 = 0.0;
    dsp->vad_noise_floor = WHISPR_FARFIELD_NOISE_FLOOR_INIT;
    dsp->vad_gain        = 1.0f;
    dsp->zcr_high_run    = 0;
}

void whispr_farfield_hpf_process(whispr_farfield_dsp_t *dsp, float *samples, size_t n)
{
    if (dsp == NULL || samples == NULL || n == 0) {
        return;
    }
    if (dsp->hpf_bypass) {
        return;
    }

    /* Direct-Form II Transposed：每样点 5 次乘加，状态用 double 累加，
     * 长时间流式处理也不会因单精度舍入在低频处漂移。 */
    const double b0 = dsp->hpf_b0, b1 = dsp->hpf_b1, b2 = dsp->hpf_b2;
    const double a1 = dsp->hpf_a1, a2 = dsp->hpf_a2;
    double z1 = dsp->hpf_z1, z2 = dsp->hpf_z2;

    for (size_t i = 0; i < n; i++) {
        const double x = (double)samples[i];
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        samples[i] = (float)y;
    }

    /* 合盖全零流会让 IIR 状态衰减到次正规数（denormal），在 x86/ARM 上
     * 每次乘法都可能触发微码陷阱把 1 ms 的处理拖成几十 ms。这里把
     * 已经小到听不见的状态直接 flush 成 0，杜绝整段静音的 CPU 抖动。 */
    if (fabs(z1) < 1e-30) {
        z1 = 0.0;
    }
    if (fabs(z2) < 1e-30) {
        z2 = 0.0;
    }
    dsp->hpf_z1 = z1;
    dsp->hpf_z2 = z2;
}

/* ==================== Stage-A: VAD 侧链慢速唤醒预增益 ==================== */

/* 过零率：每样点的符号翻转次数（0~1） */
static float block_zcr(const float *x, size_t n)
{
    if (x == NULL || n < 2) {
        return 0.0f;
    }
    size_t flips = 0;
    float prev = x[0];
    for (size_t i = 1; i < n; i++) {
        const float cur = x[i];
        if ((prev < 0.0f && cur >= 0.0f) || (prev >= 0.0f && cur < 0.0f)) {
            flips++;
        }
        prev = cur;
    }
    return (float)flips / (float)(n - 1);
}

/*
 * 非对称底噪跟踪（Stage-A 侧链与 Stage-B 均衡共用）。
 * 下探快（0.25 s）、上爬慢（12 s）、上爬门限 4x：环境噪声能收敛，连续语音
 * 抬不动它（语音峰值通常远高于 4x 底噪）。
 */
static void noise_track_update(whispr_farfield_dsp_t *dsp, float rms, float zcr,
                               size_t n, int sr)
{
    if (dsp == NULL || !(rms >= WHISPR_FARFIELD_VAD_FREEZE_RMS)) {
        /* 硬件全零流（合盖/静音）冻结更新：否则 30 s 全零把底噪拉到 0，
         * 恢复出声后第一句会被误判成巨量“高于底噪”的语音。 */
        return;
    }
    float nf = dsp->vad_noise_floor;
    bool update = false;
    float tau = 0.0f;
    if (rms < nf) {
        /* 环境变安静：快速下探，立即跟上真实噪声底 */
        update = true;
        tau    = WHISPR_FARFIELD_NOISE_FALL_SEC;
    } else if (rms < nf * WHISPR_FARFIELD_NOISE_TRACK_RATIO) {
        /*
         * 不高于底噪 4 倍：允许上爬。噪声样块（谱平坦、高过零率）走快速
         * 时间常数，让底噪在 1~2 s 内收敛到真实环境电平；语音/乐音样块走
         * 12 s 慢上爬，不会被误当成底噪而关掉唤醒增益。
         *
         * 快上爬需要**连续 3 块**都是噪声样：耳语、气声、强擦音（/s/、/ʃ/）
         * 的单块过零率同样很高，若一块就切快 tau，1.5 s 内就能把底噪抬到
         * 语音电平、把唤醒增益关掉。
         */
        const bool zcr_high = zcr >= WHISPR_FARFIELD_NOISE_ZCR_GATE;
        if (zcr_high) {
            if (dsp->zcr_high_run < WHISPR_FARFIELD_NOISE_ZCR_RUN) {
                dsp->zcr_high_run++;
            }
        } else {
            dsp->zcr_high_run = 0;
        }
        update = true;
        tau    = (dsp->zcr_high_run >= WHISPR_FARFIELD_NOISE_ZCR_RUN)
                     ? WHISPR_FARFIELD_NOISE_RISE_FAST_SEC
                     : WHISPR_FARFIELD_NOISE_RISE_SEC;
    } else {
        /*
         * 明显高于底噪 4 倍 = 大声语音：**不更新底噪**（否则说 2 秒话就把
         * 底噪抬到语音电平），并且要把“高过零率连续计数”复位。
         *
         * V4-5 R4：这个复位不能省 —— 计数原来只在“允许上爬”的分支里维护，
         * 大声块既不增加也不清零，于是「3 块噪样 → 1 块大声语音 → 1 块耳语」
         * 里那块耳语仍会看到 run>=3 而走 1.5 s 快 tau，单块就把底噪顶到
         * +15% 封顶、连续几次就把唤醒增益关掉。大声语音必须打断这个序列。
         */
        dsp->zcr_high_run = 0;
    }

    if (update) {
        float next = nf + (rms - nf) * block_coeff(n, tau, sr);
        if (next > nf) {
            /* 单块上爬幅度封顶：连续语音里的擦音块不能一次把底噪抬上去 */
            const float cap = nf + nf * WHISPR_FARFIELD_NOISE_RISE_MAX_FRAC;
            if (next > cap) {
                next = cap;
            }
        }
        nf = next;
        nf = clampf(nf, WHISPR_FARFIELD_NOISE_FLOOR_MIN,
                    WHISPR_FARFIELD_NOISE_FLOOR_MAX);
        if (!isfinite(nf)) {
            nf = WHISPR_FARFIELD_NOISE_FLOOR_INIT;
        }
        dsp->vad_noise_floor = nf;
    }
}

/*
 * 只更新底噪估计、不产生任何输出（供 Stage-B 在远场开关关闭时也能拿到
 * “本场环境底噪”）。热路径只做一次 RMS 累加，零分配、零调用外部库。
 */
void whispr_farfield_noise_observe(whispr_farfield_dsp_t *dsp,
                                   const float *samples, size_t n)
{
    if (dsp == NULL || samples == NULL || n == 0) {
        return;
    }
    const int sr = dsp->sample_rate > 0 ? dsp->sample_rate : WHISPR_SAMPLE_RATE;
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        const double v = (double)samples[i];
        sum += v * v;
    }
    const float rms = (float)sqrt(sum / (double)n);
    noise_track_update(dsp, rms, block_zcr(samples, n), n, sr);
}

void whispr_farfield_vad_pregain(whispr_farfield_dsp_t *dsp,
                                 const float *in, float *out, size_t n)
{
    if (dsp == NULL || in == NULL || out == NULL || n == 0) {
        return;
    }

    const int sr = dsp->sample_rate > 0 ? dsp->sample_rate : WHISPR_SAMPLE_RATE;

    /* 1) 当前块能量与峰值（同一个循环，热路径零额外开销） */
    double sum = 0.0;
    float peak = 0.0f;
    for (size_t i = 0; i < n; i++) {
        const double v = (double)in[i];
        sum += v * v;
        const float a = (float)(v < 0.0 ? -v : v);
        if (a > peak) {
            peak = a;
        }
    }
    const float rms = (float)sqrt(sum / (double)n);

    /* 2) 非对称底噪跟踪（细节见 noise_track_update） */
    noise_track_update(dsp, rms, block_zcr(in, n), n, sr);

    /* 3) 目标增益：只有真正“高于底噪的弱语音”才放大，且**只在安静房间里**
     *    才做唤醒（底噪已达 -38 dBFS 的房间，放大只会淹没 Silero 的停顿）。 */
    float target = 1.0f;
    const bool room_loud = dsp->vad_noise_floor >= WHISPR_FARFIELD_VAD_QUIET_FLOOR;
    const bool voiced = !room_loud
                        && (rms > dsp->vad_noise_floor * WHISPR_FARFIELD_VAD_FLOOR_RATIO)
                        && (rms >= WHISPR_FARFIELD_VAD_TRIGGER_RMS);
    if (voiced) {
        target = clampf(WHISPR_FARFIELD_VAD_TARGET_RMS / rms,
                        1.0f, WHISPR_FARFIELD_VAD_MAX_GAIN);
        /*
         * 按本块峰值再压一道：唤醒增益只该把“弱语音”抬起来，不该把已经
         * 不弱的语音推进软限幅（V4-5 实测：把 rms≈0.03 的响语音按 0.08 目标
         * 放大 2.6 倍后峰值越过 0.88 膝点，波形被压扁，FireRed 直接对整块
         * 返回空文本）。峰值上限取膝点以下，保证输出永远线性。
         */
        if (peak > 0.0f) {
            const float by_peak = WHISPR_FARFIELD_SOFT_KNEE_A / peak;
            if (by_peak < target) {
                target = by_peak;
            }
        }
        target = clampf(target, 1.0f, WHISPR_FARFIELD_VAD_MAX_GAIN);
    }

    /* 4) 非对称平滑：提升慢、回落更慢，避免增益随音节起伏呼吸 */
    const float g0 = dsp->vad_gain;
    const float tau = (target > g0) ? WHISPR_FARFIELD_VAD_ATTACK_SEC
                                    : WHISPR_FARFIELD_VAD_RELEASE_SEC;
    float g = g0 + (target - g0) * block_coeff(n, tau, sr);
    g = clampf(g, 1.0f, WHISPR_FARFIELD_VAD_MAX_GAIN);
    if (!isfinite(g)) {
        g = 1.0f;
    }
    dsp->vad_gain = g;

    /* 5) 施加（原地安全：先读 in[i] 再写 out[i]） */
    if (g <= 1.0001f && g >= 0.9999f) {
        /*
         * 增益恰好 1.0：**逐比特透传**。
         *
         * 这里绝不能再走一遍软限幅：即便 g == 1.0，膝点 0.88 以上的样本也会
         * 被压（>0.88 的远场近讲样本并不罕见），侧链波形因此与原始音频不同，
         * Silero 的判定跟着变 —— V4-5 实测这会凭空把段落并成 8~12 s 大块。
         * 不放大时就应该什么都不做。
         */
        if (out != in) {
            memcpy(out, in, n * sizeof(float));
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            out[i] = soft_clip(in[i] * g, WHISPR_FARFIELD_SOFT_KNEE_A,
                               WHISPR_FARFIELD_SOFT_TOP_A);
        }
    }
}

/* ============ Stage-B: 句末对称高斯窗动态音量均衡（dynaudnorm） ============ */

/* 帧增益工作区：常见单句走栈，超长离线数组才回退堆 */
typedef struct {
    float  stack[5][WHISPR_FARFIELD_STACK_FRAMES];
    float *peak;
    float *rms;
    float *raw_gain;
    float *min_gain;
    float *smooth_gain;
    bool   heap;
} gain_arrays_t;

static bool gain_arrays_alloc(gain_arrays_t *ga, size_t m)
{
    if (ga == NULL || m == 0) {
        return false;
    }
    memset(ga, 0, sizeof(*ga));

    if (m <= WHISPR_FARFIELD_STACK_FRAMES) {
        ga->peak        = ga->stack[0];
        ga->rms         = ga->stack[1];
        ga->raw_gain    = ga->stack[2];
        ga->min_gain    = ga->stack[3];
        ga->smooth_gain = ga->stack[4];
        ga->heap        = false;
        return true;
    }

    float *block = (float *)malloc(m * 5u * sizeof(float));
    if (block == NULL) {
        return false;
    }
    ga->peak        = block;
    ga->rms         = block + m;
    ga->raw_gain    = block + 2u * m;
    ga->min_gain    = block + 3u * m;
    ga->smooth_gain = block + 4u * m;
    ga->heap        = true;
    return true;
}

static void gain_arrays_free(gain_arrays_t *ga)
{
    if (ga == NULL || !ga->heap) {
        return;
    }
    /* 五段都来自同一个 block，从第一段起释放即可 */
    free(ga->peak);
    ga->peak = ga->rms = ga->raw_gain = ga->min_gain = ga->smooth_gain = NULL;
    ga->heap = false;
}

/* 11 抽头归一化对称高斯核（sigma = 3.0，radius = 5） */
static void gauss_kernel(float *k, float *sum_out)
{
    const double sigma = WHISPR_FARFIELD_GAUSS_SIGMA;
    double sum = 0.0;
    for (int i = 0; i < WHISPR_FARFIELD_GAUSS_TAPS; i++) {
        const double d = (double)(i - WHISPR_FARFIELD_GAUSS_RADIUS);
        const double v = exp(-(d * d) / (2.0 * sigma * sigma));
        k[i] = (float)v;
        sum += v;
    }
    if (sum <= 0.0) {
        for (int i = 0; i < WHISPR_FARFIELD_GAUSS_TAPS; i++) {
            k[i] = 1.0f / (float)WHISPR_FARFIELD_GAUSS_TAPS;
        }
        *sum_out = 1.0f;
        return;
    }
    for (int i = 0; i < WHISPR_FARFIELD_GAUSS_TAPS; i++) {
        k[i] = (float)((double)k[i] / sum);
    }
    *sum_out = (float)sum;
}

static void normalize_core(const float *in, float *out, size_t n,
                           int sample_rate, float noise_rms)
{
    if (in == NULL || out == NULL || n == 0) {
        return;
    }
    if (sample_rate <= 0) {
        sample_rate = WHISPR_SAMPLE_RATE;
    }

    size_t frame = (size_t)(((long long)sample_rate * (long long)WHISPR_FARFIELD_FRAME_MS) / 1000);
    if (frame < 1) {
        frame = 1;
    }
    const size_t m = (n + frame - 1) / frame;

    gain_arrays_t ga;
    if (!gain_arrays_alloc(&ga, m)) {
        /* OOM：安全退化为原样拷贝（绝不放大、绝不静音） */
        if (out != in) {
            memmove(out, in, n * sizeof(float));
        }
        return;
    }

    /* --- 1) 逐帧峰值 / RMS --- */
    for (size_t i = 0; i < m; i++) {
        const size_t start = i * frame;
        size_t len = n - start;
        if (len > frame) {
            len = frame;
        }
        const float *p = in + start;
        float peak = 0.0f;
        double sum = 0.0;
        for (size_t k = 0; k < len; k++) {
            const float a = fabsf(p[k]);
            if (a > peak) {
                peak = a;
            }
            const double v = (double)p[k];
            sum += v * v;
        }
        ga.peak[i] = peak;
        ga.rms[i]  = len > 0 ? (float)sqrt(sum / (double)len) : 0.0f;
    }

    /* 相对底噪门：noise_rms <= 0 时完全关闭（旧接口的逐比特兼容路径） */
    const float rel_gate = noise_rms > 0.0f
                               ? noise_rms * WHISPR_FARFIELD_NOISE_SNR_GATE
                               : 0.0f;
    /* 增益上限：带底噪估计时，绝不把环境底噪抬到 NOISE_CEILING_RMS 以上 */
    float gain_cap = WHISPR_FARFIELD_MAX_GAIN;
    if (noise_rms > 0.0f) {
        const float by_noise = WHISPR_FARFIELD_NOISE_CEILING_RMS / noise_rms;
        if (by_noise < gain_cap) {
            gain_cap = by_noise;
        }
        if (gain_cap < 1.0f) {
            gain_cap = 1.0f;
        }
    }

    /*
     * 块级判定：如果本句绝大多数帧都压在底噪门限之下，说明这一整段就是
     * “噪声里夹着一点人声”的糊块（VAD 硬切出来的 8~12 s 大段常见）。
     * 对这种块做整体音量均衡只会把底噪一起抬到 ASR 面前，解码立刻退化成
     * 反复的“嗯，好的”。这类块整段不放大，交回原始动态范围。
     *
     * 注意：**这里刻意没有“整句按底噪早退”** —— 底噪 ≥ -41 dBFS 是真实会议室
     * 的常态，早退会让远场均衡在真实场景里整体失效。是否均衡只由下面的
     * 逐帧 SNR 门 / 增益天花板 / 噪声主导块判定决定。
     * （V4-1 旧接口 noise_rms = 0 时全部不触发，行为逐比特不变。）
     */
    if (rel_gate > 0.0f && m > 0) {
        size_t gated = 0;
        for (size_t i = 0; i < m; i++) {
            if (ga.rms[i] < rel_gate) {
                gated++;
            }
        }
        /* >= 60% 的帧在底噪门限以下即视为“噪声主导块”，整段不放大。
         * 60%（而不是 70%）的依据：V4-5 R3 实测那个 8.64 s 的糊块正好落在
         * 64%（37/58 帧）—— 它被 1.8x 均衡后 FireRed 就吐“嗯，好的”；跳过
         * 后同一段解码成正常句子。真正的人声句子里超过一个百分点的帧都远高于
         * 底噪，不会被这个门槛误伤（V4-1 单测路径 noise_rms=0，完全不触发）。 */
        if (gated * 10 >= m * 6) {
            if (out != in) {
                memmove(out, in, n * sizeof(float));
            }
            gain_arrays_free(&ga);
            return;
        }
    }

    /* --- 2) 帧目标增益：纯静音/底噪帧锁 1.0，有效语音帧按目标峰值反算 --- */
    for (size_t i = 0; i < m; i++) {
        if (ga.rms[i] < WHISPR_FARFIELD_SILENT_RMS || ga.peak[i] < WHISPR_FARFIELD_SILENT_PEAK
            || (rel_gate > 0.0f && ga.rms[i] < rel_gate)) {
            /* 句首句尾的纯底噪帧绝不放大：否则 30 秒静音会被拉成满幅噪声，
             * ASR 直接开始"听"空调并输出幻觉。 */
            ga.raw_gain[i] = 1.0f;
            continue;
        }
        const float g = WHISPR_FARFIELD_TARGET_PEAK / ga.peak[i];
        const float hi = gain_cap < WHISPR_FARFIELD_MAX_GAIN ? gain_cap
                                                             : WHISPR_FARFIELD_MAX_GAIN;
        ga.raw_gain[i] = clampf(g, WHISPR_FARFIELD_MIN_GAIN, hi);
    }

    /*
     * --- 3) 3 帧局部最小值前瞻护峰 ---
     *
     * 只做平滑不够：一句远场轻声后紧跟一声近讲“砰”，高斯核会把两侧的
     * 15x 增益渗进爆音帧，把 0.89 的脉冲放大到 10 倍。先对原始增益取
     * ±1 帧最小值，让高声压帧两侧的增益提前塌下来（这正是 dynaudnorm
     * 里 lookahead 的作用），再交给高斯核平滑。
     */
    for (size_t i = 0; i < m; i++) {
        const size_t lo = (i > 0) ? i - 1 : 0;
        const size_t hi = (i + 1 < m) ? i + 1 : m - 1;
        float g = ga.raw_gain[lo];
        if (ga.raw_gain[i] < g) {
            g = ga.raw_gain[i];
        }
        if (ga.raw_gain[hi] < g) {
            g = ga.raw_gain[hi];
        }
        ga.min_gain[i] = g;
    }

    /* --- 4) 11 抽头归一化对称高斯平滑（边界钳位延拓）--- */
    float kernel[WHISPR_FARFIELD_GAUSS_TAPS];
    float kernel_sum = 1.0f;
    gauss_kernel(kernel, &kernel_sum);
    (void)kernel_sum;   /* 只用于诊断；核已归一化 */

    for (size_t i = 0; i < m; i++) {
        float acc = 0.0f;
        for (int t = 0; t < WHISPR_FARFIELD_GAUSS_TAPS; t++) {
            long long idx = (long long)i + (long long)(t - WHISPR_FARFIELD_GAUSS_RADIUS);
            if (idx < 0) {
                idx = 0;
            } else if (idx >= (long long)m) {
                idx = (long long)m - 1;
            }
            acc += ga.min_gain[(size_t)idx] * kernel[t];
        }
        ga.smooth_gain[i] = acc;
    }

    /* --- 5) 帧间余弦插值逐样点相乘 + 软限幅 --- */
    /* 256 级余弦插值权重表：每帧只算一次，逐样点查表，避免每样点一次 cosf */
    enum { WTAB = 257 };
    float wtab[WTAB];
    for (int t = 0; t < WTAB; t++) {
        const float tt = (float)t / (float)(WTAB - 1);
        wtab[t] = 0.5f - 0.5f * cosf((float)kPi * tt);
    }

    const float inv_frame = 1.0f / (float)frame;
    for (size_t i = 0; i < m; i++) {
        const size_t start = i * frame;
        size_t len = n - start;
        if (len > frame) {
            len = frame;
        }
        const float g0 = ga.smooth_gain[i];
        const float g1 = (i + 1 < m) ? ga.smooth_gain[i + 1] : g0;

        const float *src = in + start;
        float       *dst = out + start;
        for (size_t k = 0; k < len; k++) {
            int ti = (int)((float)k * inv_frame * (float)(WTAB - 1));
            if (ti < 0) {
                ti = 0;
            } else if (ti >= WTAB) {
                ti = WTAB - 1;
            }
            const float g = g0 + (g1 - g0) * wtab[ti];
            dst[k] = soft_clip(src[k] * g, WHISPR_FARFIELD_SOFT_KNEE_B,
                               WHISPR_FARFIELD_SOFT_TOP_B);
        }
    }

    gain_arrays_free(&ga);
}

/* ============================== 诊断接口 ============================== */

float whispr_farfield_noise_floor(const whispr_farfield_dsp_t *dsp)
{
    return dsp != NULL ? dsp->vad_noise_floor : 0.0f;
}

float whispr_farfield_pregain(const whispr_farfield_dsp_t *dsp)
{
    return dsp != NULL ? dsp->vad_gain : 1.0f;
}

/* ===================== Stage-B：带环境底噪的均衡入口 ===================== */

void whispr_farfield_normalize_utterance(const float *in, float *out, size_t n,
                                         int sample_rate)
{
    /* 旧接口：noise_rms = 0 -> 相对底噪门关闭，行为与 V4-1 逐比特一致 */
    normalize_core(in, out, n, sample_rate, 0.0f);
}

whispr_error_t whispr_farfield_normalize_utterance_ex(const float *in, float *out,
                                                      size_t n, int sample_rate,
                                                      float noise_rms)
{
    if (in == NULL || out == NULL || n == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }
    normalize_core(in, out, n, sample_rate, noise_rms);
    return WHISPR_OK;
}
