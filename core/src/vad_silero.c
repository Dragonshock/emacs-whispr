/*
 * vad_silero.c -- Silero VAD（sherpa-onnx C API 封装）
 *
 * 只持有 SherpaOnnxVoiceActivityDetector 一个对象，全部生命周期都在这里
 * 成对销毁（Create / Destroy），不留悬挂指针。
 *
 * 切窗策略：Silero 的 ONNX 图吃固定 512 样点（32 ms @16 kHz）。sherpa 的
 * AcceptWaveform 内部虽然会缓冲，但为了行为可预测，我们在这一层就按 512
 * 对齐切片 —— 不论上层喂进来的是 320 样点（20 ms）还是 1600 样点，
 * VAD 看到的序列都完全一样。
 */
#include "vad_silero.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

struct whispr_vad {
    const SherpaOnnxVoiceActivityDetector *vad;
    float pending[WHISPR_VAD_WINDOW_SAMPLES];
    size_t pending_len;
    int sample_rate;
};

#define VAD_DEBUG(...)                                                          \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-vad: " __VA_ARGS__);                        \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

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

    SherpaOnnxVadModelConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.silero_vad.model                = path;
    vcfg.silero_vad.threshold            = cfg->vad_threshold > 0.0f
                                               ? cfg->vad_threshold : 0.5f;
    vcfg.silero_vad.min_silence_duration = (float)cfg->vad_min_silence_ms / 1000.0f;
    vcfg.silero_vad.min_speech_duration  = (float)cfg->vad_min_speech_ms / 1000.0f;
    vcfg.silero_vad.window_size          = WHISPR_VAD_WINDOW_SAMPLES;
    /*
     * sherpa 的 max_speech_duration 只是"超过后临时抬高阈值鼓励切分"，
     * 并不是硬切。真正的 12 秒硬上限由 streaming.c 用累计样点数强制断句，
     * 这里给一个更宽松的值（2 倍），避免两套机制互相打架。
     */
    vcfg.silero_vad.max_speech_duration  = (float)(cfg->vad_max_speech_ms > 0
                                                   ? cfg->vad_max_speech_ms : 12000)
                                           * 2.0f / 1000.0f;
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
    vad->vad         = handle;
    vad->sample_rate = sample_rate;
    VAD_DEBUG("VAD 就绪：%s（阈值 %.2f，静音 %d ms）", path,
              (double)vcfg.silero_vad.threshold, cfg->vad_min_silence_ms);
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

    while (n > 0) {
        size_t room = WHISPR_VAD_WINDOW_SAMPLES - vad->pending_len;
        size_t take = n < room ? n : room;
        memcpy(vad->pending + vad->pending_len, samples, take * sizeof(float));
        vad->pending_len += take;
        samples += take;
        n       -= take;

        if (vad->pending_len == WHISPR_VAD_WINDOW_SAMPLES) {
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
