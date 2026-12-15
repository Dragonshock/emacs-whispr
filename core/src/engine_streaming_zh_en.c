/*
 * engine_streaming_zh_en.c -- 真流式 480 ms 中英双语 Zipformer 预览引擎
 *
 * 使用 sherpa-onnx 的 OnlineRecognizer / OnlineStream C API：
 *   AcceptWaveform -> while (IsOnlineStreamReady) DecodeOnlineStream
 *                  -> GetOnlineStreamResult -> DestroyOnlineRecognizerResult
 *
 * 资源释放契约：
 *   - 每次 GetOnlineStreamResult 返回的 snapshot 都立即 Destroy；
 *   - destroy 时先销毁 stream，再销毁 recognizer；
 *   - 热路径无堆分配（文本比较用固定缓冲）。
 */
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "online_asr.h"
#include "sherpa-onnx/c-api/c-api.h"

#define ONLINE_TEXT_MAX 4096

typedef struct whispr_online_asr {
    const SherpaOnnxOnlineRecognizer *recognizer;
    const SherpaOnnxOnlineStream     *stream;

    char encoder_path[WHISPR_PATH_MAX];
    char decoder_path[WHISPR_PATH_MAX];
    char joiner_path[WHISPR_PATH_MAX];
    char tokens_path[WHISPR_PATH_MAX];
    char hotwords_file[WHISPR_PATH_MAX];

    char last_text[ONLINE_TEXT_MAX];
} whispr_online_asr_t;

static bool ends_with(const char *s, const char *suffix)
{
    size_t n = strlen(s);
    size_t m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    snprintf(out, cap, "%s/%s", dir, name);
}

/* 优先 int8 量化版本，其次任意匹配文件 */
static bool better_match(const char *candidate, const char *current_path)
{
    if (current_path[0] == '\0') {
        return true;
    }
    const char *slash = strrchr(current_path, '/');
    const char *current = slash != NULL ? slash + 1 : current_path;
    bool cand_int8 = strstr(candidate, "int8") != NULL;
    bool curr_int8 = strstr(current, "int8") != NULL;
    return cand_int8 && !curr_int8;
}

static bool scan_model_dir(const char *dir, whispr_online_asr_t *a)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (!ends_with(name, ".onnx")) {
            continue;
        }
        char full[WHISPR_PATH_MAX];
        join_path(full, sizeof(full), dir, name);

        if (strstr(name, "encoder") != NULL) {
            if (better_match(name, a->encoder_path)) {
                snprintf(a->encoder_path, sizeof(a->encoder_path), "%s", full);
            }
        } else if (strstr(name, "decoder") != NULL) {
            if (better_match(name, a->decoder_path)) {
                snprintf(a->decoder_path, sizeof(a->decoder_path), "%s", full);
            }
        } else if (strstr(name, "joiner") != NULL) {
            if (better_match(name, a->joiner_path)) {
                snprintf(a->joiner_path, sizeof(a->joiner_path), "%s", full);
            }
        }
    }
    closedir(d);

    char tokens[WHISPR_PATH_MAX];
    join_path(tokens, sizeof(tokens), dir, "tokens.txt");
    if (access(tokens, R_OK) == 0) {
        snprintf(a->tokens_path, sizeof(a->tokens_path), "%s", tokens);
    }

    return a->encoder_path[0] != '\0'
        && a->decoder_path[0] != '\0'
        && a->joiner_path[0] != '\0'
        && a->tokens_path[0] != '\0';
}

/* 文本清洗：剥 <|...|> 标签、▁ -> 空格、折叠空白，并丢弃韩文/西里尔字符 */
static void clean_online_text(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (in == NULL) {
        return;
    }

    size_t n = strlen(in);
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        if (in[i] == '<' && i + 1 < n && in[i + 1] == '|') {
            const char *close = strstr(in + i + 2, "|>");
            if (close != NULL) {
                i = (size_t)(close - in) + 2;
                continue;
            }
            i++;
            continue;
        }

        unsigned char c0 = (unsigned char)in[i];
        /* ▁ (U+2581) 词边界 -> 空格 */
        if (c0 == 0xE2 && i + 2 < n && (unsigned char)in[i + 1] == 0x96
            && (unsigned char)in[i + 2] == 0x81) {
            i += 3;
            if (o > 0 && out[o - 1] != ' ' && o + 1 < cap) {
                out[o++] = ' ';
            }
            continue;
        }

        if (c0 == ' ' || c0 == '\t' || c0 == '\r' || c0 == '\n') {
            if (o > 0 && out[o - 1] != ' ' && o + 1 < cap) {
                out[o++] = ' ';
            }
            i++;
            continue;
        }

        if (c0 < 0x80) {
            if (o + 1 < cap) {
                out[o++] = (char)c0;
            }
            i++;
            continue;
        }

        /* 解码一个 UTF-8 码点，决定是否保留 */
        size_t len = 0;
        unsigned cp = 0;
        if ((c0 & 0xE0) == 0xC0 && i + 1 < n) {
            len = 2;
            cp = ((unsigned)(c0 & 0x1F) << 6)
                 | ((unsigned char)in[i + 1] & 0x3F);
        } else if ((c0 & 0xF0) == 0xE0 && i + 2 < n) {
            len = 3;
            cp = ((unsigned)(c0 & 0x0F) << 12)
                 | (((unsigned char)in[i + 1] & 0x3F) << 6)
                 | ((unsigned char)in[i + 2] & 0x3F);
        } else if ((c0 & 0xF8) == 0xF0 && i + 3 < n) {
            len = 4;
            cp = ((unsigned)(c0 & 0x07) << 18)
                 | (((unsigned char)in[i + 1] & 0x3F) << 12)
                 | (((unsigned char)in[i + 2] & 0x3F) << 6)
                 | ((unsigned char)in[i + 3] & 0x3F);
        } else {
            i++;    /* 非法字节跳过 */
            continue;
        }

        bool drop = (cp >= 0xAC00 && cp <= 0xD7A3)   /* Hangul 音节 */
                 || (cp >= 0x1100 && cp <= 0x11FF)   /* Hangul Jamo */
                 || (cp >= 0x3130 && cp <= 0x318F)   /* Hangul 兼容 Jamo */
                 || (cp >= 0x0400 && cp <= 0x04FF);  /* Cyrillic */
        if (!drop && o + len < cap) {
            memcpy(out + o, in + i, len);
            o += len;
        }
        i += len;
    }

    while (o > 0 && out[o - 1] == ' ') {
        o--;
    }
    out[o] = '\0';
}

static void destroy_impl(whispr_online_asr_t *a)
{
    if (a == NULL) {
        return;
    }
    if (a->stream != NULL) {
        SherpaOnnxDestroyOnlineStream(a->stream);
        a->stream = NULL;
    }
    if (a->recognizer != NULL) {
        SherpaOnnxDestroyOnlineRecognizer(a->recognizer);
        a->recognizer = NULL;
    }
    free(a);
}

whispr_online_asr_t *whispr_online_asr_create(const whispr_config_t *cfg)
{
    whispr_online_asr_t *a = (whispr_online_asr_t *)calloc(1, sizeof(*a));
    if (a == NULL) {
        return NULL;
    }

    char models_dir[WHISPR_PATH_MAX];
    const char *src = (cfg != NULL && cfg->models_dir[0] != '\0')
                          ? cfg->models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(src, models_dir, sizeof(models_dir)) != WHISPR_OK) {
        destroy_impl(a);
        return NULL;
    }

    char stream_dir[WHISPR_PATH_MAX];
    char with_sub[WHISPR_PATH_MAX];
    snprintf(with_sub, sizeof(with_sub), "%s/streaming-zh-en", models_dir);
    if (access(with_sub, R_OK | X_OK) == 0) {
        snprintf(stream_dir, sizeof(stream_dir), "%s", with_sub);
    } else if (access(models_dir, R_OK | X_OK) == 0) {
        snprintf(stream_dir, sizeof(stream_dir), "%s", models_dir);
    } else {
        destroy_impl(a);
        return NULL;
    }

    if (!scan_model_dir(stream_dir, a)) {
        destroy_impl(a);
        return NULL;
    }

    bool use_hotwords = false;
    if (cfg != NULL && cfg->hotwords_file[0] != '\0') {
        if (whispr_expand_path(cfg->hotwords_file, a->hotwords_file,
                               sizeof(a->hotwords_file)) == WHISPR_OK) {
            struct stat hw_st;
            if (stat(a->hotwords_file, &hw_st) == 0
                && S_ISREG(hw_st.st_mode)
                && access(a->hotwords_file, R_OK) == 0) {
                use_hotwords = true;
            } else {
                a->hotwords_file[0] = '\0';
            }
        } else {
            a->hotwords_file[0] = '\0';
        }
        /* 热词文件缺失/不可读时安全回退 greedy_search，绝不阻断初始化。 */
    }

    SherpaOnnxOnlineRecognizerConfig rc;
    memset(&rc, 0, sizeof(rc));
    rc.feat_config.sample_rate = WHISPR_SAMPLE_RATE;
    rc.feat_config.feature_dim = 80;

    rc.model_config.transducer.encoder = a->encoder_path;
    rc.model_config.transducer.decoder = a->decoder_path;
    rc.model_config.transducer.joiner  = a->joiner_path;
    rc.model_config.tokens             = a->tokens_path;
    rc.model_config.num_threads        = 2;
    rc.model_config.provider           = "cpu";
    rc.model_config.debug              = 0;

    if (use_hotwords) {
        rc.decoding_method  = "modified_beam_search";
        rc.max_active_paths = 4;
        rc.hotwords_file    = a->hotwords_file;
        rc.hotwords_score   = 1.5f;
    } else {
        rc.decoding_method  = "greedy_search";
        rc.max_active_paths = 4;
    }

    a->recognizer = SherpaOnnxCreateOnlineRecognizer(&rc);
    if (a->recognizer == NULL && use_hotwords) {
        /* 热词路径创建失败时同样回退 greedy_search，保证可用性。 */
        rc.decoding_method = "greedy_search";
        rc.hotwords_file   = NULL;
        rc.hotwords_score  = 0.0f;
        a->recognizer = SherpaOnnxCreateOnlineRecognizer(&rc);
    }
    if (a->recognizer == NULL) {
        destroy_impl(a);
        return NULL;
    }

    a->stream = SherpaOnnxCreateOnlineStream(a->recognizer);
    if (a->stream == NULL) {
        destroy_impl(a);
        return NULL;
    }

    a->last_text[0] = '\0';
    return a;
}

bool whispr_online_asr_accept(whispr_online_asr_t *online,
                              const float *samples, size_t n_samples,
                              char *out_text, size_t out_cap)
{
    if (out_text != NULL && out_cap > 0) {
        out_text[0] = '\0';
    }
    if (online == NULL || online->recognizer == NULL || online->stream == NULL
        || samples == NULL || n_samples == 0 || n_samples > (size_t)INT32_MAX
        || out_text == NULL || out_cap == 0) {
        return false;
    }

    SherpaOnnxOnlineStreamAcceptWaveform(online->stream, WHISPR_SAMPLE_RATE,
                                         samples, (int32_t)n_samples);

    while (SherpaOnnxIsOnlineStreamReady(online->recognizer, online->stream)) {
        SherpaOnnxDecodeOnlineStream(online->recognizer, online->stream);
    }

    const SherpaOnnxOnlineRecognizerResult *res =
        SherpaOnnxGetOnlineStreamResult(online->recognizer, online->stream);
    char cleaned[ONLINE_TEXT_MAX];
    if (res != NULL) {
        clean_online_text(res->text, cleaned, sizeof(cleaned));
        SherpaOnnxDestroyOnlineRecognizerResult(res);
    } else {
        cleaned[0] = '\0';
    }

    snprintf(out_text, out_cap, "%s", cleaned);
    if (strcmp(cleaned, online->last_text) != 0) {
        snprintf(online->last_text, sizeof(online->last_text), "%s", cleaned);
        return true;
    }
    return false;
}

void whispr_online_asr_reset(whispr_online_asr_t *online)
{
    if (online == NULL || online->recognizer == NULL || online->stream == NULL) {
        return;
    }
    SherpaOnnxOnlineStreamReset(online->recognizer, online->stream);
    online->last_text[0] = '\0';
}

void whispr_online_asr_destroy(whispr_online_asr_t *online)
{
    destroy_impl(online);
}
