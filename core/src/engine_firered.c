/*
 * engine_firered.c -- FireRedASR-2 zh_en INT8 高精度离线定稿引擎
 *
 * 模型目录自动发现（cfg->models_dir/firered-asr2/ 或 models_dir 自身）：
 *   *encoder*.onnx   （优先 int8）
 *   *decoder*.onnx   （优先 int8）
 *   tokens.txt
 *
 * 解码出文本并清洗后：若 CT-Transformer 标点模型可用且结果末尾尚无句末
 * 标点，则调用 whispr_punct_add() 恢复中英文标点；标点模型缺失时自动
 * 降级为原样返回清洗后的文本。
 *
 * 所有 SherpaOnnxOfflineStream / OfflineRecognizerResult / 标点结果字符串
 * 都严格成对释放。
 */
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "asr_engine.h"
#include "punct.h"
#include "sherpa-onnx/c-api/c-api.h"

typedef struct {
    const SherpaOnnxOfflineRecognizer *recognizer;
    whispr_punct_t *punct;
    bool  inited;
    int   sample_rate;
    char  encoder_path[WHISPR_PATH_MAX];
    char  decoder_path[WHISPR_PATH_MAX];
    char  tokens_path[WHISPR_PATH_MAX];
} firered_impl_t;

#define FR_DEBUG(...)                                                           \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-asr(firered): " __VA_ARGS__);               \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

static bool fr_ends_with(const char *s, const char *suffix)
{
    size_t n = strlen(s);
    size_t m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

static bool fr_better_match(const char *candidate, const char *current_path)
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

static bool fr_scan_dir(const char *dir, firered_impl_t *impl)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }
    impl->encoder_path[0] = '\0';
    impl->decoder_path[0] = '\0';
    impl->tokens_path[0]  = '\0';

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (!fr_ends_with(name, ".onnx")) {
            continue;
        }
        char full[WHISPR_PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (n <= 0 || (size_t)n >= sizeof(full)) {
            continue;
        }
        if (strstr(name, "encoder") != NULL) {
            if (fr_better_match(name, impl->encoder_path)) {
                snprintf(impl->encoder_path, sizeof(impl->encoder_path), "%s", full);
            }
        } else if (strstr(name, "decoder") != NULL) {
            if (fr_better_match(name, impl->decoder_path)) {
                snprintf(impl->decoder_path, sizeof(impl->decoder_path), "%s", full);
            }
        }
    }
    closedir(d);

    char tokens[WHISPR_PATH_MAX];
    int tn = snprintf(tokens, sizeof(tokens), "%s/tokens.txt", dir);
    if (tn > 0 && (size_t)tn < sizeof(tokens) && access(tokens, R_OK) == 0) {
        snprintf(impl->tokens_path, sizeof(impl->tokens_path), "%s", tokens);
    }

    return impl->encoder_path[0] != '\0'
        && impl->decoder_path[0] != '\0'
        && impl->tokens_path[0] != '\0';
}

static bool fr_find_model_dir(const whispr_config_t *cfg, char *out, size_t cap,
                              firered_impl_t *impl)
{
    char base[WHISPR_PATH_MAX];
    const char *src = (cfg != NULL && cfg->models_dir[0] != '\0')
                          ? cfg->models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(src, base, sizeof(base)) != WHISPR_OK) {
        return false;
    }

    char sub[WHISPR_PATH_MAX];
    int n = snprintf(sub, sizeof(sub), "%s/firered-asr2", base);
    if (n > 0 && (size_t)n < sizeof(sub) && fr_scan_dir(sub, impl)) {
        snprintf(out, cap, "%s", sub);
        return true;
    }
    if (fr_scan_dir(base, impl)) {
        snprintf(out, cap, "%s", base);
        return true;
    }
    return false;
}

/* 丢弃 FireRed 特殊 token（<unk>/< blank > 等）与韩文/西里尔字符 */
static size_t fr_filter_scripts(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (in == NULL) {
        return 0;
    }
    size_t n = strlen(in);
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c0 = (unsigned char)in[i];
        if (c0 < 0x80) {
            /* 剥掉 <unk> / < unk > / <blank> / <sos> / <eos> / <pad> */
            if (c0 == '<') {
                size_t j = i + 1;
                while (j < n && in[j] != '>' && j - i < 16
                       && (in[j] == ' ' || (in[j] >= 'a' && in[j] <= 'z'))) {
                    j++;
                }
                if (j < n && in[j] == '>') {
                    char tok[24];
                    size_t tlen = j - i + 1;
                    if (tlen < sizeof(tok)) {
                        memcpy(tok, in + i, tlen);
                        tok[tlen] = '\0';
                        if (strstr(tok, "unk") != NULL
                            || strstr(tok, "blank") != NULL
                            || strstr(tok, "sos") != NULL
                            || strstr(tok, "eos") != NULL
                            || strstr(tok, "pad") != NULL) {
                            i = j + 1;
                            continue;
                        }
                    }
                }
            }
            if (o + 1 < cap) {
                out[o++] = (char)c0;
            }
            i++;
            continue;
        }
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
            i++;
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
    return o;
}

/* 返回文本末尾（忽略尾部空白）是否已带句末标点 */
static bool fr_has_sentence_end(const char *text)
{
    if (text == NULL) {
        return false;
    }
    size_t n = strlen(text);
    while (n > 0 && (text[n - 1] == ' ' || text[n - 1] == '\t'
                     || text[n - 1] == '\r' || text[n - 1] == '\n')) {
        n--;
    }
    if (n == 0) {
        return false;
    }
    char last = text[n - 1];
    if (last == '.' || last == '!' || last == '?') {
        return true;
    }
    /* 中文句末标点：。！？ (UTF-8) */
    if (n >= 3) {
        unsigned char a = (unsigned char)text[n - 3];
        unsigned char b = (unsigned char)text[n - 2];
        unsigned char c = (unsigned char)text[n - 1];
        if (a == 0xE3 && b == 0x80 && c == 0x82) {           /* 。 U+3002 */
            return true;
        }
        if (a == 0xEF && b == 0xBC && (c == 0x81 || c == 0x9F)) {
            return true;                                     /* ！ / ？ */
        }
    }
    return false;
}

static whispr_error_t firered_init(whispr_asr_engine_t *self,
                                   const whispr_config_t *cfg)
{
    firered_impl_t *impl = (firered_impl_t *)self->impl;
    if (impl == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (impl->inited) {
        return WHISPR_OK;
    }

    char found_dir[WHISPR_PATH_MAX];
    if (!fr_find_model_dir(cfg, found_dir, sizeof(found_dir), impl)) {
        FR_DEBUG("未找到 FireRedASR-2 模型文件（需要 encoder/decoder onnx + tokens.txt）");
        return WHISPR_ERR_MODEL_LOAD;
    }

    impl->sample_rate = WHISPR_SAMPLE_RATE;

    SherpaOnnxOfflineRecognizerConfig rc;
    memset(&rc, 0, sizeof(rc));
    rc.feat_config.sample_rate = WHISPR_SAMPLE_RATE;
    rc.feat_config.feature_dim = 80;

    rc.model_config.fire_red_asr.encoder = impl->encoder_path;
    rc.model_config.fire_red_asr.decoder = impl->decoder_path;
    rc.model_config.tokens               = impl->tokens_path;
    rc.model_config.num_threads          = 4;
    rc.model_config.provider             = "cpu";
    rc.model_config.debug                = 0;

    rc.decoding_method  = "greedy_search";
    rc.max_active_paths = 4;

    const SherpaOnnxOfflineRecognizer *rec = SherpaOnnxCreateOfflineRecognizer(&rc);
    if (rec == NULL) {
        FR_DEBUG("创建 FireRedASR-2 recognizer 失败（encoder=%s decoder=%s tokens=%s）",
                 impl->encoder_path, impl->decoder_path, impl->tokens_path);
        return WHISPR_ERR_MODEL_LOAD;
    }
    impl->recognizer = rec;

    const char *punct_dir = (cfg != NULL && cfg->models_dir[0] != '\0')
                                ? cfg->models_dir
                                : WHISPR_DEFAULT_MODELS_DIR;
    impl->punct = whispr_punct_create(punct_dir);
    if (impl->punct == NULL) {
        FR_DEBUG("CT-Transformer 标点模型不可用，降级为不做标点恢复");
    }

    impl->inited = true;
    FR_DEBUG("FireRedASR-2 就绪（encoder=%s threads=4 punct=%s）",
             impl->encoder_path, impl->punct != NULL ? "on" : "off");
    (void)found_dir;
    return WHISPR_OK;
}

static bool fr_is_acronym(const char *w, size_t len)
{
    static const char *const kAcronyms[] = {
        "ai", "api", "llm", "cpu", "gpu", "ram", "sql", "ipc", "ui", "url",
        "http", "https", "json", "wav", "mp3", "sdk", "cli", "vad", "asr",
        "glm", "usa", "us", "uk", "un", "nato", "eu", "ok", "id", "it",
        NULL
    };
    if (len < 2 || len > 8) {
        return false;
    }
    for (size_t i = 0; kAcronyms[i] != NULL; i++) {
        if (strlen(kAcronyms[i]) == len && strncmp(w, kAcronyms[i], len) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * FireRedASR-2 zh_en tokens.txt 中的英文子词全为大写，因此模型直接解码出
 * 全大写英文（如 "WE SHOULD DO THAT."）。若整段处于全大写模式（含至少 4 个
 * 大写字母且 0 个小写字母），在标点恢复后将其规范化为自然句首大写 + 小写，
 * 并保留独立人称代词 "I"（含 I'm/I've/I'll/I'd）与常见缩略词。
 */
static void fr_normalize_allcaps_english(char *text)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }
    size_t upper = 0, lower = 0;
    for (size_t i = 0; text[i] != '\0'; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'A' && c <= 'Z') upper++;
        else if (c >= 'a' && c <= 'z') lower++;
    }
    if (upper < 4 || lower > 0) {
        return;
    }

    for (size_t i = 0; text[i] != '\0'; i++) {
        if (text[i] >= 'A' && text[i] <= 'Z') {
            text[i] = (char)(text[i] - 'A' + 'a');
        }
    }

    bool cap_next = true;
    size_t n = strlen(text);
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)text[i];
        if (c >= 'a' && c <= 'z') {
            size_t j = i;
            while (j < n && text[j] >= 'a' && text[j] <= 'z') {
                j++;
            }
            size_t wlen = j - i;
            bool prev_alpha = (i > 0 && ((text[i - 1] >= 'a' && text[i - 1] <= 'z')
                                         || (text[i - 1] >= 'A' && text[i - 1] <= 'Z')
                                         || text[i - 1] == '\''));
            bool next_is_apostrophe_suffix = (j < n && text[j] == '\''
                && (strncmp(text + j, "'m", 2) == 0 || strncmp(text + j, "'ve", 3) == 0
                    || strncmp(text + j, "'ll", 3) == 0 || strncmp(text + j, "'d", 2) == 0));
            bool next_word_boundary = (j >= n || !(text[j] >= 'a' && text[j] <= 'z'));

            if (!prev_alpha && wlen == 1 && text[i] == 'i'
                && (next_word_boundary && (text[j] != '\'' || next_is_apostrophe_suffix))) {
                text[i] = 'I';
            } else if (!prev_alpha && fr_is_acronym(text + i, wlen)
                       && (j >= n || text[j] != '\'')) {
                for (size_t k = i; k < j; k++) {
                    text[k] = (char)(text[k] - 'a' + 'A');
                }
            } else if (cap_next) {
                text[i] = (char)(text[i] - 'a' + 'A');
            }
            cap_next = false;
            i = j;
            continue;
        }
        if (c == '.' || c == '!' || c == '?') {
            cap_next = true;
        } else if (c == 0xE3 && i + 2 < n && (unsigned char)text[i + 1] == 0x80
                   && (unsigned char)text[i + 2] == 0x82) { /* 。 */
            cap_next = true;
            i += 3;
            continue;
        } else if (c == 0xEF && i + 2 < n && (unsigned char)text[i + 1] == 0xBC
                   && ((unsigned char)text[i + 2] == 0x9F || (unsigned char)text[i + 2] == 0x81)) { /* ？ ！ */
            cap_next = true;
            i += 3;
            continue;
        }
        i++;
    }
}

static whispr_error_t firered_transcribe(whispr_asr_engine_t *self,
                                         const float *samples, size_t n_samples,
                                         int sample_rate,
                                         whispr_asr_result_t *out)
{
    firered_impl_t *impl = (firered_impl_t *)self->impl;
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_asr_result_init(out);
    if (impl == NULL || !impl->inited || impl->recognizer == NULL) {
        return WHISPR_ERR_ENGINE;
    }
    if (samples == NULL || n_samples == 0) {
        return WHISPR_OK;
    }
    if (n_samples > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (sample_rate <= 0) {
        sample_rate = impl->sample_rate;
    }

    const SherpaOnnxOfflineStream *stream =
        SherpaOnnxCreateOfflineStream(impl->recognizer);
    if (stream == NULL) {
        return WHISPR_ERR_ENGINE;
    }

    SherpaOnnxAcceptWaveformOffline(stream, sample_rate, samples, (int32_t)n_samples);
    SherpaOnnxDecodeOfflineStream(impl->recognizer, stream);

    const SherpaOnnxOfflineRecognizerResult *res =
        SherpaOnnxGetOfflineStreamResult(stream);
    if (res == NULL) {
        SherpaOnnxDestroyOfflineStream(stream);
        return WHISPR_ERR_ENGINE;
    }

    char cleaned[WHISPR_ASR_TEXT_MAX];
    whispr_asr_clean_text(res->text, cleaned, sizeof(cleaned));
    char filtered[WHISPR_ASR_TEXT_MAX];
    size_t len = fr_filter_scripts(cleaned, filtered, sizeof(filtered));

    if (len > 0 && !fr_has_sentence_end(filtered)) {
        char with_punct[WHISPR_ASR_TEXT_MAX];
        if (whispr_punct_add(impl->punct, filtered, with_punct,
                             sizeof(with_punct)) == WHISPR_OK
            && with_punct[0] != '\0') {
            snprintf(filtered, sizeof(filtered), "%s", with_punct);
        }
    }
    fr_normalize_allcaps_english(filtered);
    len = strlen(filtered);

    if (len > 0) {
        char *copy = (char *)malloc(len + 1);
        if (copy == NULL) {
            SherpaOnnxDestroyOfflineRecognizerResult(res);
            SherpaOnnxDestroyOfflineStream(stream);
            return WHISPR_ERR_OOM;
        }
        memcpy(copy, filtered, len + 1);
        out->text = copy;
        out->len  = len;
    }
    if (res->lang != NULL) {
        snprintf(out->lang, sizeof(out->lang), "%s", res->lang);
    }
    out->ok = true;

    SherpaOnnxDestroyOfflineRecognizerResult(res);
    SherpaOnnxDestroyOfflineStream(stream);
    return WHISPR_OK;
}

static void firered_free_result(whispr_asr_engine_t *self,
                                whispr_asr_result_t *result)
{
    (void)self;
    if (result == NULL) {
        return;
    }
    free(result->text);
    whispr_asr_result_init(result);
}

static void firered_destroy(whispr_asr_engine_t *self)
{
    if (self == NULL) {
        return;
    }
    firered_impl_t *impl = (firered_impl_t *)self->impl;
    if (impl != NULL) {
        if (impl->punct != NULL) {
            whispr_punct_destroy(impl->punct);
            impl->punct = NULL;
        }
        if (impl->recognizer != NULL) {
            SherpaOnnxDestroyOfflineRecognizer(impl->recognizer);
            impl->recognizer = NULL;
        }
        free(impl);
        self->impl = NULL;
    }
    free(self);
}

whispr_asr_engine_t *whispr_engine_firered_create(void)
{
    whispr_asr_engine_t *engine = (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    firered_impl_t *impl = (firered_impl_t *)calloc(1, sizeof(*impl));
    if (impl == NULL) {
        free(engine);
        return NULL;
    }
    engine->name            = "firered";
    engine->sliding_window  = false;
    engine->word_timestamps = false;
    engine->init            = firered_init;
    engine->transcribe      = firered_transcribe;
    engine->free_result     = firered_free_result;
    engine->destroy         = firered_destroy;
    engine->impl            = impl;
    return engine;
}
