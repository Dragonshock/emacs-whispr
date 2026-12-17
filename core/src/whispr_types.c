/*
 * whispr_types.c -- whispr_types.h 中声明的小工具实现
 *
 * 保持纯 C，不依赖任何第三方库，方便单测与 ObjC 平台层共用。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "whispr_types.h"

const char *whispr_perm_status_str(whispr_perm_status_t s)
{
    switch (s) {
    case WHISPR_PERM_UNKNOWN:        return "unknown";
    case WHISPR_PERM_NOT_DETERMINED: return "not_determined";
    case WHISPR_PERM_AUTHORIZED:     return "authorized";
    case WHISPR_PERM_DENIED:         return "denied";
    case WHISPR_PERM_RESTRICTED:     return "restricted";
    }
    return "unknown";
}

const char *whispr_device_kind_str(whispr_device_kind_t k)
{
    switch (k) {
    case WHISPR_DEV_UNKNOWN:     return "unknown";
    case WHISPR_DEV_INPUT:       return "input";
    case WHISPR_DEV_OUTPUT:      return "output";
    case WHISPR_DEV_SYSTEM_TAP:  return "system_tap";
    }
    return "unknown";
}

const char *whispr_transport_str(whispr_transport_t t)
{
    switch (t) {
    case WHISPR_TRANSPORT_UNKNOWN:   return "unknown";
    case WHISPR_TRANSPORT_BUILT_IN:  return "built-in";
    case WHISPR_TRANSPORT_USB:       return "usb";
    case WHISPR_TRANSPORT_BLUETOOTH: return "bluetooth";
    case WHISPR_TRANSPORT_AGGREGATE: return "aggregate";
    case WHISPR_TRANSPORT_VIRTUAL:   return "virtual";
    }
    return "unknown";
}

const char *whispr_meeting_mode_str(whispr_meeting_mode_t m)
{
    switch (m) {
    case WHISPR_MEETING_DICTATION: return "dictation";
    case WHISPR_MEETING_OFFLINE:   return "offline";
    case WHISPR_MEETING_ONLINE:    return "online";
    }
    return "dictation";
}

const char *whispr_farfield_setting_str(whispr_farfield_setting_t f)
{
    switch (f) {
    case WHISPR_FARFIELD_AUTO: return "auto";
    case WHISPR_FARFIELD_ON:   return "on";
    case WHISPR_FARFIELD_OFF:  return "off";
    }
    return "auto";
}

const char *whispr_mic_mode_str(whispr_mic_mode_t m)
{
    switch (m) {
    case WHISPR_MIC_MODE_UNKNOWN:         return "unknown";
    case WHISPR_MIC_MODE_STANDARD:        return "standard";
    case WHISPR_MIC_MODE_WIDE_SPECTRUM:   return "wide_spectrum";
    case WHISPR_MIC_MODE_VOICE_ISOLATION: return "voice_isolation";
    }
    return "unknown";
}

const char *whispr_error_str(whispr_error_t e)
{
    switch (e) {
    case WHISPR_OK:                 return "ok";
    case WHISPR_ERR_INVALID_ARG:    return "invalid_argument";
    case WHISPR_ERR_NOT_FOUND:      return "not_found";
    case WHISPR_ERR_PERM_MIC:       return "permission_microphone";
    case WHISPR_ERR_PERM_SYSTEM:    return "permission_system_audio";
    case WHISPR_ERR_AUDIO_DEVICE:   return "audio_device";
    case WHISPR_ERR_AUDIO_OPEN:     return "audio_open";
    case WHISPR_ERR_MODEL_LOAD:     return "model_load";
    case WHISPR_ERR_ENGINE:         return "engine";
    case WHISPR_ERR_IPC:            return "ipc";
    case WHISPR_ERR_PROTOCOL:       return "protocol";
    case WHISPR_ERR_BUSY:           return "busy";
    case WHISPR_ERR_OOM:            return "out_of_memory";
    case WHISPR_ERR_INTERNAL:       return "internal";
    }
    return "internal";
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void whispr_config_defaults(whispr_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));

    cfg->engine   = WHISPR_ENGINE_SENSEVOICE;
    cfg->lang     = WHISPR_LANG_AUTO;
    cfg->run_mode = WHISPR_RUN_SOCKET;

    copy_str(cfg->socket_path,     sizeof(cfg->socket_path),     WHISPR_DEFAULT_SOCKET);
    copy_str(cfg->models_dir,      sizeof(cfg->models_dir),      WHISPR_DEFAULT_MODELS_DIR);
    copy_str(cfg->vad_model_path,  sizeof(cfg->vad_model_path),  "~/.whispr/models/silero_vad.onnx");
    copy_str(cfg->asr_model_path,  sizeof(cfg->asr_model_path),  "~/.whispr/models/sense-voice/model.int8.onnx");
    copy_str(cfg->asr_tokens_path, sizeof(cfg->asr_tokens_path), "~/.whispr/models/sense-voice/tokens.txt");
    copy_str(cfg->whisper_model_path, sizeof(cfg->whisper_model_path),
             "~/.whispr/models/whisper/ggml-large-v3-turbo-q8_0.bin");
    cfg->hotwords_text[0] = '\0';
    cfg->hotwords_file[0] = '\0';

    cfg->mic_uid[0]        = '\0';  /* 空 = 系统默认输入设备 */
    cfg->system_audio      = false;
    cfg->system_audio_pid  = 0;
    cfg->save_audio_path[0] = '\0';
    cfg->streaming_preview = true;
    cfg->level_hz          = 10;
    cfg->idle_exit_seconds = 60;

    /* V4 默认值与 V3 行为等价：听写模式、远场增强 auto（不生效）、
     * 不启用 VoiceProcessingIO。IPC start 未显式传 meeting_mode 时由
     * main.c 按 system_audio 自动推导，单测/脚本行为零偏移。 */
    cfg->meeting_mode     = WHISPR_MEETING_DICTATION;
    cfg->farfield_agc     = WHISPR_FARFIELD_AUTO;
    cfg->voice_processing = false;

    cfg->vad.vad_threshold     = 0.5f;
    cfg->vad.vad_min_silence_ms = 500;
    cfg->vad.vad_min_speech_ms  = 250;
    cfg->vad.vad_max_speech_ms  = 12000;
    cfg->vad.window_ms          = 1250;
    cfg->vad.keep_tail_words    = true;
}

whispr_error_t whispr_expand_path(const char *in, char *out, size_t cap)
{
    if (in == NULL || out == NULL || cap == 0) {
        return WHISPR_ERR_INVALID_ARG;
    }

    const char *tail = in;
    size_t prefix_len = 0;

    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            return WHISPR_ERR_INVALID_ARG;
        }
        prefix_len = strlen(home);
        if (prefix_len >= cap) {
            return WHISPR_ERR_INVALID_ARG;
        }
        memcpy(out, home, prefix_len);
        tail = in + 1;   /* 跳过 '~'，保留后面的 "/..." */
    } else if (in[0] == '~') {
        return WHISPR_ERR_INVALID_ARG;  /* "~user/..." 不支持，避免猜错家目录 */
    }

    size_t tail_len = strlen(tail);
    if (prefix_len + tail_len >= cap) {
        return WHISPR_ERR_INVALID_ARG;
    }
    memcpy(out + prefix_len, tail, tail_len + 1);
    return WHISPR_OK;
}
