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

/*
 * sherpa-onnx 的 EncodeHotwords 会把 `#` / `:` 解析成权重或属性并调用
 * std::stof，遇到用户热词表里的 `# 注释`、空行或 `GLM 5.4` 等内容会直接
 * 抛出 C++ std::invalid_argument 导致 SIGABRT 闪退。
 *
 * 这里先读入模型 tokens.txt 构建合法 token 表，把用户 hotwords.txt 去注释、
 * 拆词并映射为 tokens.txt 中存在的 token 序列后写入 0600 临时文件；若最终
 * 无有效热词行则回退 greedy_search。
 */
typedef struct {
    char **items;
    size_t count;
    size_t cap;
} token_set_t;

static int cmp_str_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void token_set_free(token_set_t *ts)
{
    if (ts == NULL) {
        return;
    }
    for (size_t i = 0; i < ts->count; i++) {
        free(ts->items[i]);
    }
    free(ts->items);
    ts->items = NULL;
    ts->count = 0;
    ts->cap   = 0;
}

static bool token_set_load(token_set_t *ts, const char *tokens_path)
{
    memset(ts, 0, sizeof(*ts));
    FILE *fp = fopen(tokens_path, "r");
    if (fp == NULL) {
        return false;
    }
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *sp = line;
        while (*sp == ' ' || *sp == '\t') {
            sp++;
        }
        char *end = sp;
        while (*end != '\0' && *end != ' ' && *end != '\t'
               && *end != '\r' && *end != '\n') {
            end++;
        }
        if (end == sp) {
            continue;
        }
        *end = '\0';
        if (ts->count == ts->cap) {
            size_t ncap = ts->cap == 0 ? 1024 : ts->cap * 2;
            char **narr = (char **)realloc(ts->items, ncap * sizeof(char *));
            if (narr == NULL) {
                fclose(fp);
                token_set_free(ts);
                return false;
            }
            ts->items = narr;
            ts->cap   = ncap;
        }
        char *copy = strdup(sp);
        if (copy == NULL) {
            fclose(fp);
            token_set_free(ts);
            return false;
        }
        ts->items[ts->count++] = copy;
    }
    fclose(fp);
    if (ts->count > 1) {
        qsort(ts->items, ts->count, sizeof(char *), cmp_str_ptr);
    }
    return ts->count > 0;
}

static bool token_set_has(const token_set_t *ts, const char *tok)
{
    if (ts == NULL || ts->count == 0 || tok == NULL || tok[0] == '\0') {
        return false;
    }
    const char *key = tok;
    return bsearch(&key, ts->items, ts->count, sizeof(char *), cmp_str_ptr) != NULL;
}

static size_t utf8_char_len(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c == 0) return 0;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && s[1] != '\0') return 2;
    if ((c & 0xF0) == 0xE0 && s[1] != '\0' && s[2] != '\0') return 3;
    if ((c & 0xF8) == 0xF0 && s[1] != '\0' && s[2] != '\0' && s[3] != '\0') return 4;
    return 1;
}

/* 把单个热词编码成空格分隔的合法 tokens.txt 符号；全部符号都存在才返回 true */
static bool encode_phrase_tokens(const token_set_t *ts, const char *phrase,
                                 char *out, size_t cap)
{
    out[0] = '\0';
    size_t o = 0;
    size_t n = strlen(phrase);
    size_t i = 0;
    while (i < n) {
        while (i < n && (phrase[i] == ' ' || phrase[i] == '\t')) {
            i++;
        }
        if (i >= n) {
            break;
        }
        /* 拒绝任何会触发 EncodeHotwords 解析异常的字符 */
        if (phrase[i] == '#' || phrase[i] == ':') {
            return false;
        }
        unsigned char c = (unsigned char)phrase[i];
        if (c < 0x80) {
            /* 英文/数字连续片段：优先整词，其次带 ▁ 整词，再退回单字符 */
            size_t j = i;
            while (j < n && (unsigned char)phrase[j] < 0x80
                   && phrase[j] != ' ' && phrase[j] != '\t') {
                if (phrase[j] == '#' || phrase[j] == ':') {
                    return false;
                }
                j++;
            }
            size_t wlen = j - i;
            char cand[160];
            bool matched = false;
            if (wlen < 120) {
                snprintf(cand, sizeof(cand), "\xE2\x96\x81%.*s", (int)wlen, phrase + i);
                if (token_set_has(ts, cand)) {
                    matched = true;
                } else {
                    snprintf(cand, sizeof(cand), "%.*s", (int)wlen, phrase + i);
                    if (token_set_has(ts, cand)) {
                        matched = true;
                    }
                }
            }
            if (matched) {
                size_t clen = strlen(cand);
                if (o + clen + 2 >= cap) return false;
                if (o > 0) out[o++] = ' ';
                memcpy(out + o, cand, clen);
                o += clen;
                i = j;
                continue;
            }
            /* 逐字符匹配大写字母等 */
            for (size_t k = i; k < j; k++) {
                char ch = phrase[k];
                if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                char single[2] = {ch, '\0'};
                char spm[8];
                snprintf(spm, sizeof(spm), "\xE2\x96\x81%c", ch);
                const char *use = token_set_has(ts, spm) ? spm
                                : (token_set_has(ts, single) ? single : NULL);
                if (use == NULL) {
                    return false;
                }
                size_t ulen = strlen(use);
                if (o + ulen + 2 >= cap) return false;
                if (o > 0) out[o++] = ' ';
                memcpy(out + o, use, ulen);
                o += ulen;
            }
            i = j;
        } else {
            size_t clen = utf8_char_len(phrase + i);
            if (clen == 0 || clen > 4) return false;
            char ch_tok[8];
            char spm_tok[12];
            memcpy(ch_tok, phrase + i, clen);
            ch_tok[clen] = '\0';
            snprintf(spm_tok, sizeof(spm_tok), "\xE2\x96\x81%s", ch_tok);
            const char *use = token_set_has(ts, spm_tok) ? spm_tok
                            : (token_set_has(ts, ch_tok) ? ch_tok : NULL);
            if (use == NULL) {
                return false;
            }
            size_t ulen = strlen(use);
            if (o + ulen + 2 >= cap) return false;
            if (o > 0) out[o++] = ' ';
            memcpy(out + o, use, ulen);
            o += ulen;
            i += clen;
        }
    }
    out[o] = '\0';
    return o > 0;
}

static bool prepare_sanitized_hotwords_file(const char *src_path,
                                            const char *tokens_path,
                                            char *out_tmp_path,
                                            size_t out_cap)
{
    out_tmp_path[0] = '\0';
    token_set_t ts;
    if (!token_set_load(&ts, tokens_path)) {
        return false;
    }

    FILE *in = fopen(src_path, "r");
    if (in == NULL) {
        token_set_free(&ts);
        return false;
    }

    char tmpl[] = "/tmp/whispr_hw_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        fclose(in);
        token_set_free(&ts);
        return false;
    }
    fchmod(fd, 0600);
    FILE *out = fdopen(fd, "w");
    if (out == NULL) {
        close(fd);
        unlink(tmpl);
        fclose(in);
        token_set_free(&ts);
        return false;
    }

    size_t valid_lines = 0;
    char line[1024];
    while (fgets(line, sizeof(line), in) != NULL) {
        /* 剥离 # 注释 */
        char *hash = strchr(line, '#');
        if (hash != NULL) {
            *hash = '\0';
        }
        /* 把逗号/顿号/分号/换行替换成 \n 再逐词编码 */
        size_t len = strlen(line);
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)line[i];
            if (c == ',' || c == ';' || c == '\r' || c == '\n') {
                line[i] = '\n';
            } else if (c == 0xE3 && i + 2 < len
                       && (unsigned char)line[i + 1] == 0x80
                       && (unsigned char)line[i + 2] == 0x81) {
                line[i] = '\n';
                line[i + 1] = ' ';
                line[i + 2] = ' ';
                i += 2;
            }
        }
        char *cursor = line;
        char *tok_sep = NULL;
        while ((tok_sep = strsep(&cursor, "\n")) != NULL) {
            while (*tok_sep == ' ' || *tok_sep == '\t') tok_sep++;
            size_t tlen = strlen(tok_sep);
            while (tlen > 0 && (tok_sep[tlen - 1] == ' ' || tok_sep[tlen - 1] == '\t')) {
                tok_sep[--tlen] = '\0';
            }
            if (tlen == 0) {
                continue;
            }
            char encoded[1024];
            if (encode_phrase_tokens(&ts, tok_sep, encoded, sizeof(encoded))) {
                fprintf(out, "%s\n", encoded);
                valid_lines++;
            }
        }
    }

    fclose(out);
    fclose(in);
    token_set_free(&ts);

    if (valid_lines == 0) {
        unlink(tmpl);
        return false;
    }
    snprintf(out_tmp_path, out_cap, "%s", tmpl);
    return true;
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
    char sanitized_hw[WHISPR_PATH_MAX];
    sanitized_hw[0] = '\0';
    if (cfg != NULL && cfg->hotwords_file[0] != '\0') {
        if (whispr_expand_path(cfg->hotwords_file, a->hotwords_file,
                               sizeof(a->hotwords_file)) == WHISPR_OK) {
            struct stat hw_st;
            if (stat(a->hotwords_file, &hw_st) == 0
                && S_ISREG(hw_st.st_mode)
                && access(a->hotwords_file, R_OK) == 0) {
                use_hotwords = prepare_sanitized_hotwords_file(
                    a->hotwords_file, a->tokens_path,
                    sanitized_hw, sizeof(sanitized_hw));
            } else {
                a->hotwords_file[0] = '\0';
            }
        } else {
            a->hotwords_file[0] = '\0';
        }
        /* 热词文件缺失/不可读/无有效词条时安全回退 greedy_search，绝不阻断或崩溃。 */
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
        rc.hotwords_file    = sanitized_hw;
        rc.hotwords_score   = 1.5f;
    } else {
        rc.decoding_method  = "greedy_search";
        rc.max_active_paths = 4;
    }

    a->recognizer = SherpaOnnxCreateOnlineRecognizer(&rc);
    if (sanitized_hw[0] != '\0') {
        unlink(sanitized_hw);
    }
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
