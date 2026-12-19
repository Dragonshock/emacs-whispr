/*
 * vad_silero.c -- Silero VAD（sherpa-onnx C API 封装）
 *
 * 只持有 SherpaOnnxVoiceActivityDetector 一个对象，全部生命周期都在这里
 * 成对销毁（Create / Destroy），不留悬挂指针。
 *
 * 切窗策略：Silero 的 ONNX 图吃固定 512 样点（32 ms @16 kHz），TEN-VAD 吃
 * 256 样点（16 ms）。sherpa 的 AcceptWaveform 内部虽然会缓冲，但为了行为
 * 可预测，我们在这一层就按模型族对齐切片 —— 不论上层喂进来的是 320 样点
 * （20 ms）还是 1600 样点，VAD 看到的序列都完全一样。
 *
 * V5-2b：模型族**按文件名自动识别**（basename 含 "ten-vad" / "ten_vad" 即
 * 走 TEN-VAD 分支）。sherpa-onnx 的 c-api.h 明确规定“只能配置一个模型族”，
 * 同时填 silero_vad 与 ten_vad 时行为由实现定义，因此两个分支严格互斥。
 */
#include "vad_silero.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

/* TEN-VAD 的输入窗口（16 kHz 下 256 样点 = 16 ms），sherpa 要求整除 */
#define WHISPR_TEN_VAD_WINDOW_SAMPLES 256

struct whispr_vad {
    const SherpaOnnxVoiceActivityDetector *vad;
    float pending[WHISPR_VAD_WINDOW_SAMPLES];
    size_t pending_len;
    size_t window_samples;      /* 512（Silero）/ 256（TEN-VAD） */
    int sample_rate;
};

#define VAD_DEBUG(...)                                                          \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-vad: " __VA_ARGS__);                        \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/*
 * 模型族嗅探：只看 basename（最后一个 '/' 之后的子串），大小写不敏感地
 * 匹配 "ten-vad" / "ten_vad"。因此
 *   /nonexistent/ten-vad.onnx   -> TEN-VAD（路径不必存在，这里只判家族）
 *   ~/.whispr/models/silero_vad.onnx -> Silero（"_vad" 不是 "ten_vad"）
 */
static bool vad_is_ten_model(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    const char *base = strrchr(path, '/');
    base = (base != NULL) ? base + 1 : path;

    char lower[WHISPR_PATH_MAX];
    size_t i = 0;
    for (; base[i] != '\0' && i + 1 < sizeof(lower); i++) {
        lower[i] = (char)tolower((unsigned char)base[i]);
    }
    lower[i] = '\0';

    return strstr(lower, "ten-vad") != NULL
           || strstr(lower, "ten_vad") != NULL;
}

whispr_vad_t *whispr_vad_create(const whispr_vad_config_t *cfg,
                                const char *model_path, int sample_rate)
{
    if (model_path == NULL || model_path[0] == '\0') {
        return NULL;
    }
    if (sample_rate <= 0) {
        sample_rate = WHISPR_SAMPLE_RATE;
    }

    char path[WHISPR_PATH_MAX];
    if (whispr_expand_path(model_path, path, sizeof(path)) != WHISPR_OK) {
        return NULL;
    }

    whispr_vad_config_t defaults;
    if (cfg == NULL) {
        memset(&defaults, 0, sizeof(defaults));
        defaults.vad_threshold      = 0.5f;
        defaults.vad_min_silence_ms = 500;
        defaults.vad_min_speech_ms  = 250;
        defaults.vad_max_speech_ms  = 12000;
        cfg = &defaults;
    }

    const bool   is_ten = vad_is_ten_model(path);
    const float  threshold = cfg->vad_threshold > 0.0f ? cfg->vad_threshold : 0.5f;
    const float  min_silence = (float)cfg->vad_min_silence_ms / 1000.0f;
    const float  min_speech = (float)cfg->vad_min_speech_ms / 1000.0f;
    /*
     * sherpa 的 max_speech_duration 只是"超过后临时抬高阈值鼓励切分"，
     * 并不是硬切。真正的 12 秒硬上限由 streaming.c 用累计样点数强制断句，
     * 这里给一个更宽松的值（2 倍），避免两套机制互相打架。
     */
    const float  max_speech = (float)(cfg->vad_max_speech_ms > 0
                                      ? cfg->vad_max_speech_ms : 12000)
                              * 2.0f / 1000.0f;
    const size_t window_samples = is_ten ? WHISPR_TEN_VAD_WINDOW_SAMPLES
                                        : WHISPR_VAD_WINDOW_SAMPLES;

    SherpaOnnxVadModelConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    if (is_ten) {
        /*
         * 只填 ten_vad：c-api.h 规定 silero_vad.model 与 ten_vad.model
         * 二选一，同时填两个时选哪个由实现定义，绝不能碰运气。
         */
        vcfg.ten_vad.model                = path;
        vcfg.ten_vad.threshold            = threshold;
        vcfg.ten_vad.min_silence_duration = min_silence;
        vcfg.ten_vad.min_speech_duration  = min_speech;
        vcfg.ten_vad.window_size          = WHISPR_TEN_VAD_WINDOW_SAMPLES;
        vcfg.ten_vad.max_speech_duration  = max_speech;
    } else {
        vcfg.silero_vad.model                = path;
        vcfg.silero_vad.threshold            = threshold;
        vcfg.silero_vad.min_silence_duration = min_silence;
        vcfg.silero_vad.min_speech_duration  = min_speech;
        vcfg.silero_vad.window_size          = WHISPR_VAD_WINDOW_SAMPLES;
        vcfg.silero_vad.max_speech_duration  = max_speech;
    }
    vcfg.sample_rate = sample_rate;
    vcfg.num_threads = 1;
    vcfg.provider    = "cpu";
    vcfg.debug       = 0;

    /* 缓冲 60 秒：streaming 每句都会清空队列，不需要更长的历史 */
    const SherpaOnnxVoiceActivityDetector *handle =
        SherpaOnnxCreateVoiceActivityDetector(&vcfg, 60.0f);
    if (handle == NULL) {
        VAD_DEBUG("创建 VAD 失败（模型 %s）", path);
        return NULL;
    }

    whispr_vad_t *vad = (whispr_vad_t *)calloc(1, sizeof(*vad));
    if (vad == NULL) {
        SherpaOnnxDestroyVoiceActivityDetector(handle);
        return NULL;
    }
    vad->vad            = handle;
    vad->sample_rate    = sample_rate;
    vad->window_samples = window_samples;
    VAD_DEBUG("VAD 就绪：%s（%s，窗口 %zu，阈值 %.2f，静音 %d ms）", path,
              is_ten ? "ten-vad" : "silero-vad", vad->window_samples,
              (double)threshold, cfg->vad_min_silence_ms);
    return vad;
}

void whispr_vad_destroy(whispr_vad_t *vad)
{
    if (vad == NULL) {
        return;
    }
    if (vad->vad != NULL) {
        SherpaOnnxDestroyVoiceActivityDetector(vad->vad);
        vad->vad = NULL;
    }
    free(vad);
}

static void vad_flush_window(whispr_vad_t *vad)
{
    if (vad->pending_len == 0) {
        return;
    }
    SherpaOnnxVoiceActivityDetectorAcceptWaveform(vad->vad, vad->pending,
                                                  (int32_t)vad->pending_len);
    vad->pending_len = 0;
}

whispr_error_t whispr_vad_accept(whispr_vad_t *vad, const float *samples, size_t n)
{
    if (vad == NULL || (samples == NULL && n > 0)) {
        return WHISPR_ERR_INVALID_ARG;
    }

    /* 按本次实例的窗口切片（256 / 512）；防御性地夹到 pending[] 容量内，
     * 保证任何情况下都不会写出 pending[WHISPR_VAD_WINDOW_SAMPLES] 边界。 */
    size_t window = vad->window_samples;
    if (window == 0 || window > WHISPR_VAD_WINDOW_SAMPLES) {
        window = WHISPR_VAD_WINDOW_SAMPLES;
    }

    while (n > 0) {
        size_t room = window - vad->pending_len;
        size_t take = n < room ? n : room;
        memcpy(vad->pending + vad->pending_len, samples, take * sizeof(float));
        vad->pending_len += take;
        samples += take;
        n       -= take;

        if (vad->pending_len == window) {
            vad_flush_window(vad);
        }
    }
    return WHISPR_OK;
}

bool whispr_vad_detected(const whispr_vad_t *vad)
{
    if (vad == NULL || vad->vad == NULL) {
        return false;
    }
    return SherpaOnnxVoiceActivityDetectorDetected(vad->vad) != 0;
}

bool whispr_vad_has_segment(const whispr_vad_t *vad)
{
    if (vad == NULL || vad->vad == NULL) {
        return false;
    }
    return SherpaOnnxVoiceActivityDetectorEmpty(vad->vad) == 0;
}

const float *whispr_vad_front(whispr_vad_t *vad, size_t *n, int64_t *start)
{
    if (vad == NULL || vad->vad == NULL) {
        return NULL;
    }
    const SherpaOnnxSpeechSegment *seg = SherpaOnnxVoiceActivityDetectorFront(vad->vad);
    if (seg == NULL) {
        return NULL;
    }
    if (n != NULL) {
        *n = (size_t)seg->n;
    }
    if (start != NULL) {
        *start = (int64_t)seg->start;
    }
    return seg->samples;
}

void whispr_vad_pop(whispr_vad_t *vad)
{
    if (vad == NULL || vad->vad == NULL) {
        return;
    }
    /* 顺序不能反：先取 Front 的副本，再 Pop 让 sherpa 释放队列项 */
    const SherpaOnnxSpeechSegment *seg = SherpaOnnxVoiceActivityDetectorFront(vad->vad);
    if (seg != NULL) {
        SherpaOnnxDestroySpeechSegment(seg);
    }
    SherpaOnnxVoiceActivityDetectorPop(vad->vad);
}

void whispr_vad_drain(whispr_vad_t *vad)
{
    if (vad == NULL || vad->vad == NULL) {
        return;
    }
    while (SherpaOnnxVoiceActivityDetectorEmpty(vad->vad) == 0) {
        const SherpaOnnxSpeechSegment *seg =
            SherpaOnnxVoiceActivityDetectorFront(vad->vad);
        if (seg != NULL) {
            SherpaOnnxDestroySpeechSegment(seg);
        }
        SherpaOnnxVoiceActivityDetectorPop(vad->vad);
    }
}

void whispr_vad_clear(whispr_vad_t *vad)
{
    if (vad == NULL || vad->vad == NULL) {
        return;
    }
    vad->pending_len = 0;
    SherpaOnnxVoiceActivityDetectorClear(vad->vad);
}

/* ============================== 接口视图 ============================== */

static void iface_accept(void *ctx, const float *samples, size_t n)
{
    (void)whispr_vad_accept((whispr_vad_t *)ctx, samples, n);
}

static bool iface_detected(void *ctx)
{
    return whispr_vad_detected((const whispr_vad_t *)ctx);
}

static void iface_clear(void *ctx)
{
    whispr_vad_clear((whispr_vad_t *)ctx);
}

static void iface_drain(void *ctx)
{
    whispr_vad_drain((whispr_vad_t *)ctx);
}

whispr_vad_iface_t whispr_vad_iface(whispr_vad_t *vad)
{
    whispr_vad_iface_t iface;
    iface.ctx      = vad;
    iface.accept   = iface_accept;
    iface.detected = iface_detected;
    iface.clear    = iface_clear;
    iface.drain    = iface_drain;
    return iface;
}
