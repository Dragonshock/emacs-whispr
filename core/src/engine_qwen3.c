/*
 * engine_qwen3.c -- 第 5 引擎 Qwen3-ASR-0.6B-INT8（sherpa-onnx C API）ASR 后端
 *
 * 走 asr_engine_t 虚表，上层只看到 init / transcribe / free_result / destroy。
 * 依赖零新增动态库：直接用 libsherpa-onnx-c-api.dylib 里已编译的
 * SherpaOnnxOfflineQwen3ASRModelConfig（conv_frontend + encoder + decoder +
 * tokenizer 四件套，原生支持逗号分隔 hotwords 与中英标点）。
 *
 * 模型目录（自动发现，优先级从上到下）：
 *   $WHISPR_QWEN3_DIR
 *   <models_dir>/qwen3-asr-0.6b-int8/
 *   <models_dir>/sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25/   （官方包原名）
 * 必须全部存在且可读：
 *   conv_frontend.onnx
 *   encoder.int8.onnx        （回退 encoder.onnx）
 *   decoder.int8.onnx        （回退 decoder.onnx）
 *   tokenizer/{vocab.json,merges.txt,tokenizer_config.json}
 *
 * 热词（V5-3a）：
 *   Whisper 式自然句 prompt 在这里不适用 —— Qwen3-ASR 只吃 ASCII 逗号分隔
 *   词表。whispr_qwen3_format_hotwords() 把配置里的任意分隔符（换行 / 中文
 *   逗号「，」/ 顿号「、」/ ASCII 逗号）归一化成 "HTML5,CSS,Claude,npm"
 *   形式、去重去空白，并**在 UTF-8 字符边界安全截断到
 *   WHISPR_QWEN3_HOTWORDS_MAX（256）字节**：绝不留半个多字节字符，也绝不
 *   让热词 Token 挤占 max_total_len = 512 里给音频占位的那部分预算。
 *
 * 生命周期非常严格：SherpaOnnx* 的每个 Create/Get 都有对应的 Destroy，
 * 结果与 stream 一一配对销毁 —— ASan 下反复转写不允许有一处泄漏。
 */
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "asr_engine.h"
#include "sherpa-onnx/c-api/c-api.h"

/* Qwen3-ASR 的推理参数（见 V5 蓝图 2.4 节，全部集中在这里便于实测微调） */
#define QWEN3_MAX_TOTAL_LEN   512
#define QWEN3_MAX_NEW_TOKENS  256
#define QWEN3_NUM_THREADS     4

/* 模型四件套的绝对路径（全部由 qwen3_probe_dir() 一次性填满） */
typedef struct {
    char conv_path[WHISPR_PATH_MAX];
    char encoder_path[WHISPR_PATH_MAX];
    char decoder_path[WHISPR_PATH_MAX];
    char tokenizer_dir[WHISPR_PATH_MAX];
} qwen3_paths_t;

typedef struct {
    const SherpaOnnxOfflineRecognizer *recognizer;
    bool  inited;
    qwen3_paths_t paths;

    /*
     * 归一化后的热词表（ASCII 逗号分隔，<= 256 字节）。
     * 这是一个**稳定缓冲**：SherpaOnnxOfflineRecognizerSetConfig() 与
     * SherpaOnnxOfflineStreamSetOption() 拿到的指针在引擎生命周期内不变，
     * 即使底层实现不拷贝字符串也不会悬垂。
     */
    char hotwords_csv[WHISPR_QWEN3_HOTWORDS_MAX + 1];
} qwen3_impl_t;

#define QWEN3_DEBUG(...)                                                        \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-asr: " __VA_ARGS__);                        \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/* ============================== 热词归一化 ============================== */

/*
 * 严格校验 s[0..remaining) 开头的 UTF-8 序列。
 *   - 合法：返回该序列字节数（1..4）；
 *   - 残缺 / 非法：返回 0（调用方必须立即停止，绝不把那几个字节输出）。
 * 首字节范围 + 每个 0x80..0xBF 续字节都要查，并拒绝 overlong /
 * UTF-16 surrogate / > U+10FFFF 三种“形似合法”的非法序列。
 */
static size_t q3_utf8_seq_valid(const char *s, size_t remaining)
{
    if (remaining == 0) {
        return 0;
    }
    const unsigned char c0 = (unsigned char)s[0];
    size_t n = 0;
    if (c0 < 0x80) {
        n = 1;
    } else if (c0 >= 0xC2 && c0 <= 0xDF) {
        n = 2;
    } else if (c0 >= 0xE0 && c0 <= 0xEF) {
        n = 3;
    } else if (c0 >= 0xF0 && c0 <= 0xF4) {
        n = 4;
    } else {
        return 0;               /* 非法首字节（含孤立续字节 / 0xC0/0xC1/0xF5+） */
    }
    if (n > remaining) {
        return 0;               /* 尾部残缺序列 */
    }
    for (size_t k = 1; k < n; k++) {
        if (((unsigned char)s[k] & 0xC0) != 0x80) {
            return 0;           /* 续字节不合法 */
        }
    }
    if (n == 3) {
        const unsigned char c1 = (unsigned char)s[1];
        if ((c0 == 0xE0 && c1 < 0xA0) || (c0 == 0xED && c1 >= 0xA0)) {
            return 0;           /* overlong / UTF-16 surrogate */
        }
    } else if (n == 4) {
        const unsigned char c1 = (unsigned char)s[1];
        if ((c0 == 0xF0 && c1 < 0x90) || (c0 == 0xF4 && c1 >= 0x90)) {
            return 0;           /* overlong / > U+10FFFF */
        }
    }
    return n;
}

/* s[0..len) 中最长的完整合法 UTF-8 前缀字节数（遇非法/残缺立即停止） */
static size_t q3_utf8_safe_len(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        size_t n = q3_utf8_seq_valid(s + i, len - i);
        if (n == 0) {
            break;
        }
        i += n;
    }
    return i;
}

/* s 处是否是分隔符？返回分隔符字节长度（0 = 不是） */
static size_t q3_sep_len(const char *s)
{
    unsigned char c0 = (unsigned char)s[0];
    if (c0 == '\0') {
        return 0;
    }
    if (c0 == ',' || c0 == '\n' || c0 == '\r' || c0 == '\t' || c0 == ';') {
        return 1;
    }
    if (c0 == 0xEF && (unsigned char)s[1] == 0xBC
        && (unsigned char)s[2] == 0x8C) {
        return 3;               /* ，U+FF0C 全角逗号 */
    }
    if (c0 == 0xE3 && (unsigned char)s[1] == 0x80
        && (unsigned char)s[2] == 0x81) {
        return 3;               /* 、U+3001 顿号 */
    }
    if (c0 == 0xEF && (unsigned char)s[1] == 0xBC
        && (unsigned char)s[2] == 0x9B) {
        return 3;               /* ；U+FF1B 全角分号 */
    }
    return 0;
}

/* 已写出的 csv 里是否已经有这个词条（逐条 memcmp，词表 <= 256 字节，足够快） */
static bool q3_csv_has_token(const char *csv, size_t csv_len,
                             const char *tok, size_t tok_len)
{
    size_t i = 0;
    while (i < csv_len) {
        size_t j = i;
        while (j < csv_len && csv[j] != ',') {
            j++;
        }
        if (j - i == tok_len && memcmp(csv + i, tok, tok_len) == 0) {
            return true;
        }
        i = j + 1;
    }
    return false;
}

size_t whispr_qwen3_format_hotwords(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (in == NULL) {
        return 0;
    }

    /* 硬上限：即便调用方给了一个更大的缓冲，也绝不超过 256 字节 */
    size_t limit = cap - 1;                 /* 预留 '\0' */
    if (limit > WHISPR_QWEN3_HOTWORDS_MAX) {
        limit = WHISPR_QWEN3_HOTWORDS_MAX;
    }

    size_t o = 0;
    size_t i = 0;
    while (in[i] != '\0') {
        /* 1) 跳过前导分隔符 */
        size_t sep = q3_sep_len(in + i);
        if (sep > 0) {
            i += sep;
            continue;
        }

        /* 2) 取一个词条：到下一个分隔符（或串尾）为止 */
        size_t begin = i;
        while (in[i] != '\0' && q3_sep_len(in + i) == 0) {
            i++;
        }
        size_t end = i;

        /* 3) 去首尾 ASCII 空白（词条内部的空格保留，如 "Claude Code"） */
        while (begin < end && (in[begin] == ' ' || in[begin] == '\t')) {
            begin++;
        }
        while (end > begin && (in[end - 1] == ' ' || in[end - 1] == '\t')) {
            end--;
        }
        size_t tok_len = end - begin;

        /* 3.5) 严格 UTF-8 体检：只保留完整合法码点组成的前缀。
         *      遇到残缺尾字节（如孤立 0xE4）或非法续字节，立即在该边界
         *      截断并丢弃该词条剩余部分 —— 绝不把残缺字节送给 Sherpa。 */
        const size_t safe_len = q3_utf8_safe_len(in + begin, tok_len);
        if (safe_len == 0) {
            continue;           /* 整条词条非法：安全丢弃 */
        }
        if (safe_len < tok_len) {
            QWEN3_DEBUG("热词含非法 UTF-8 字节，已截断到 %zu/%zu 字节",
                        safe_len, tok_len);
            tok_len = safe_len;
        }

        /* 4) 去重（与已写出的词条逐字节比较） */
        if (q3_csv_has_token(out, o, in + begin, tok_len)) {
            continue;
        }

        /* 5) 追加（写不下就在词条边界安全丢弃；一个词条都写不下时
         *    才在 UTF-8 字符边界截断该词条本身） */
        const size_t need = tok_len + (o > 0 ? 1 : 0);
        if (o + need > limit) {
            if (o == 0) {
                size_t cut = 0;
                while (cut < tok_len) {
                    size_t cl = q3_utf8_seq_valid(in + begin + cut,
                                                 tok_len - cut);
                    if (cl == 0 || cut + cl > limit) {
                        break;
                    }
                    cut += cl;
                }
                if (cut > 0) {
                    memcpy(out, in + begin, cut);
                    o = cut;
                }
            }
            break;              /* 预算耗尽：后面的词条一律丢弃 */
        }
        if (o > 0) {
            out[o++] = ',';
        }
        memcpy(out + o, in + begin, tok_len);
        o += tok_len;
    }

    out[o] = '\0';
    return o;
}

/* ============================== 模型目录发现 ============================== */

#define Q3_SNPRINTF(dst, ...)                                                   \
    do {                                                                        \
        int _n = snprintf((dst), sizeof(dst), __VA_ARGS__);                     \
        if (_n < 0 || (size_t)_n >= sizeof(dst)) {                              \
            (dst)[0] = '\0';                                                    \
            return false;                                                       \
        }                                                                       \
    } while (0)

/* <dir>/<rel> 写进 out 并检查可读（严格 snprintf 返回值防截断） */
static bool q3_join_readable(const char *dir, const char *rel,
                             char *out, size_t cap)
{
    int n = snprintf(out, cap, "%s/%s", dir, rel);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return access(out, R_OK) == 0;
}

/* 目录里四件套是否齐全、可读；齐全才把路径写进 p（避免半初始化） */
static bool qwen3_probe_dir(const char *dir, qwen3_paths_t *p)
{
    qwen3_paths_t tmp;
    memset(&tmp, 0, sizeof(tmp));

    if (!q3_join_readable(dir, "conv_frontend.onnx", tmp.conv_path,
                          sizeof(tmp.conv_path))) {
        return false;
    }
    /* encoder：优先 INT8，官方也提供非量化版本时回退 */
    if (!q3_join_readable(dir, "encoder.int8.onnx", tmp.encoder_path,
                          sizeof(tmp.encoder_path))
        && !q3_join_readable(dir, "encoder.onnx", tmp.encoder_path,
                             sizeof(tmp.encoder_path))) {
        return false;
    }
    /* decoder：同上 */
    if (!q3_join_readable(dir, "decoder.int8.onnx", tmp.decoder_path,
                          sizeof(tmp.decoder_path))
        && !q3_join_readable(dir, "decoder.onnx", tmp.decoder_path,
                             sizeof(tmp.decoder_path))) {
        return false;
    }

    /* tokenizer 是目录：qwen3_asr.tokenizer 传目录，内部自己找 vocab.json 等 */
    Q3_SNPRINTF(tmp.tokenizer_dir, "%s/tokenizer", dir);
    {
        char probe[WHISPR_PATH_MAX];
        if (!q3_join_readable(tmp.tokenizer_dir, "vocab.json", probe,
                              sizeof(probe))
            || !q3_join_readable(tmp.tokenizer_dir, "merges.txt", probe,
                                 sizeof(probe))
            || !q3_join_readable(tmp.tokenizer_dir, "tokenizer_config.json",
                                 probe, sizeof(probe))) {
            return false;
        }
    }

    if (p != NULL) {
        *p = tmp;
    }
    return true;
}

/* 依优先级尝试候选目录；成功返回 true 并填满 p */
static bool qwen3_find_model_dir(const char *models_dir, qwen3_paths_t *p)
{
    char cand[WHISPR_PATH_MAX];

    /* 1) 显式覆写 */
    const char *env = getenv("WHISPR_QWEN3_DIR");
    if (env != NULL && env[0] != '\0'
        && whispr_expand_path(env, cand, sizeof(cand)) == WHISPR_OK) {
        if (qwen3_probe_dir(cand, p)) {
            return true;
        }
        QWEN3_DEBUG("WHISPR_QWEN3_DIR=%s 下的 Qwen3 模型不完整", cand);
    }

    /* 2)/3) 模型根目录下的默认名 / 官方包原名 */
    char base[WHISPR_PATH_MAX];
    const char *src = (models_dir != NULL && models_dir[0] != '\0')
                          ? models_dir
                          : WHISPR_DEFAULT_MODELS_DIR;
    if (whispr_expand_path(src, base, sizeof(base)) != WHISPR_OK) {
        return false;
    }

    static const char *const kSubDirs[] = {
        "qwen3-asr-0.6b-int8",
        "sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25",
        NULL,
    };
    for (size_t i = 0; kSubDirs[i] != NULL; i++) {
        int n = snprintf(cand, sizeof(cand), "%s/%s", base, kSubDirs[i]);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            continue;           /* 超长候选直接跳过，不影响后续候选 */
        }
        if (qwen3_probe_dir(cand, p)) {
            return true;
        }
    }
    return false;
}

bool whispr_engine_qwen3_available(const char *models_dir)
{
    return qwen3_find_model_dir(models_dir, NULL);
}

/* ============================== 配置填充 ============================== */

/*
 * 零初始化 rcfg 后只填 qwen3_asr 家族。
 *
 * 反复用同一套字符串指针（impl->paths / impl->hotwords_csv）重建配置，
 * 既给 SherpaOnnxCreateOfflineRecognizer() 也给
 * SherpaOnnxOfflineRecognizerSetConfig()，指针在引擎生命周期内稳定。
 */
static void qwen3_fill_config(const qwen3_impl_t *impl,
                              SherpaOnnxOfflineRecognizerConfig *rcfg)
{
    memset(rcfg, 0, sizeof(*rcfg));

    rcfg->feat_config.sample_rate = WHISPR_SAMPLE_RATE;
    rcfg->feat_config.feature_dim = 80;

    rcfg->model_config.qwen3_asr.conv_frontend = impl->paths.conv_path;
    rcfg->model_config.qwen3_asr.encoder       = impl->paths.encoder_path;
    rcfg->model_config.qwen3_asr.decoder       = impl->paths.decoder_path;
    rcfg->model_config.qwen3_asr.tokenizer     = impl->paths.tokenizer_dir;
    rcfg->model_config.qwen3_asr.max_total_len = QWEN3_MAX_TOTAL_LEN;
    rcfg->model_config.qwen3_asr.max_new_tokens = QWEN3_MAX_NEW_TOKENS;
    rcfg->model_config.qwen3_asr.temperature   = 0.0f;   /* 贪心确定性解码 */
    rcfg->model_config.qwen3_asr.top_p         = 0.8f;
    rcfg->model_config.qwen3_asr.seed          = 42;
    rcfg->model_config.qwen3_asr.hotwords      = impl->hotwords_csv[0] != '\0'
                                                     ? impl->hotwords_csv
                                                     : NULL;

    rcfg->model_config.num_threads = QWEN3_NUM_THREADS;
    rcfg->model_config.provider    = "cpu";
    rcfg->model_config.debug       = 0;

    rcfg->decoding_method = "greedy_search";
}

/* ============================== 生命周期 ============================== */

static whispr_error_t qwen3_init(whispr_asr_engine_t *self,
                                 const whispr_config_t *cfg)
{
    qwen3_impl_t *impl = (qwen3_impl_t *)self->impl;
    if (impl == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (impl->inited) {
        return WHISPR_OK;
    }
    if (cfg == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }

    if (!qwen3_find_model_dir(cfg->models_dir, &impl->paths)) {
        QWEN3_DEBUG("未找到 Qwen3-ASR 模型（需要 conv_frontend.onnx + "
                    "encoder(.int8).onnx + decoder(.int8).onnx + tokenizer/）");
        return WHISPR_ERR_MODEL_LOAD;
    }

    /* 热词在 init 前就归一化：配置里可能带着换行/中文逗号 */
    (void)whispr_qwen3_format_hotwords(cfg->hotwords_text, impl->hotwords_csv,
                                       sizeof(impl->hotwords_csv));

    SherpaOnnxOfflineRecognizerConfig rcfg;
    qwen3_fill_config(impl, &rcfg);

    const SherpaOnnxOfflineRecognizer *rec = SherpaOnnxCreateOfflineRecognizer(&rcfg);
    if (rec == NULL) {
        QWEN3_DEBUG("创建 Qwen3-ASR recognizer 失败（encoder=%s decoder=%s）",
                    impl->paths.encoder_path, impl->paths.decoder_path);
        return WHISPR_ERR_MODEL_LOAD;
    }

    impl->recognizer = rec;
    impl->inited     = true;
    QWEN3_DEBUG("Qwen3-ASR 就绪（threads=%d hotwords=%s）", QWEN3_NUM_THREADS,
                impl->hotwords_csv[0] != '\0' ? impl->hotwords_csv : "(none)");
    return WHISPR_OK;
}

static whispr_error_t qwen3_configure(whispr_asr_engine_t *self,
                                      const whispr_config_t *cfg)
{
    qwen3_impl_t *impl = (qwen3_impl_t *)self->impl;
    if (impl == NULL || cfg == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }

    char next[WHISPR_QWEN3_HOTWORDS_MAX + 1];
    (void)whispr_qwen3_format_hotwords(cfg->hotwords_text, next, sizeof(next));
    if (strcmp(next, impl->hotwords_csv) == 0) {
        return WHISPR_OK;       /* 热词没变：不做任何事（不碰 recognizer） */
    }
    /* 原地拷贝：hotwords_csv 的地址必须保持稳定（见 qwen3_impl_t 注释） */
    memcpy(impl->hotwords_csv, next, sizeof(impl->hotwords_csv));

    if (impl->inited && impl->recognizer != NULL) {
        SherpaOnnxOfflineRecognizerConfig rcfg;
        qwen3_fill_config(impl, &rcfg);
        SherpaOnnxOfflineRecognizerSetConfig(impl->recognizer, &rcfg);
        QWEN3_DEBUG("热词已热更新：%s",
                    impl->hotwords_csv[0] != '\0' ? impl->hotwords_csv
                                                  : "(none)");
    }
    return WHISPR_OK;
}

static whispr_error_t qwen3_transcribe(whispr_asr_engine_t *self,
                                       const float *samples, size_t n_samples,
                                       int sample_rate,
                                       whispr_asr_result_t *out)
{
    qwen3_impl_t *impl = (qwen3_impl_t *)self->impl;
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_asr_result_init(out);
    if (impl == NULL || !impl->inited || impl->recognizer == NULL) {
        return WHISPR_ERR_ENGINE;
    }
    /* 空音频 = 空结果（out->text 保持 NULL），不是错误 */
    if (samples == NULL || n_samples == 0) {
        return WHISPR_OK;
    }
    if (sample_rate != WHISPR_SAMPLE_RATE) {
        /* conv_frontend 吃的是固定 16 kHz 80 维 fbank，别送 44.1/48 kHz */
        return WHISPR_ERR_INVALID_ARG;
    }
    if (n_samples > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }

    const SherpaOnnxOfflineStream *stream =
        SherpaOnnxCreateOfflineStream(impl->recognizer);
    if (stream == NULL) {
        return WHISPR_ERR_ENGINE;
    }

    /* 每条 stream 上同步一次热词（与 recognizer 级别的配置双保险） */
    if (impl->hotwords_csv[0] != '\0') {
        SherpaOnnxOfflineStreamSetOption(stream, "hotwords",
                                         impl->hotwords_csv);
    }

    SherpaOnnxAcceptWaveformOffline(stream, sample_rate, samples,
                                    (int32_t)n_samples);
    SherpaOnnxDecodeOfflineStream(impl->recognizer, stream);

    const SherpaOnnxOfflineRecognizerResult *res =
        SherpaOnnxGetOfflineStreamResult(stream);
    if (res == NULL) {
        SherpaOnnxDestroyOfflineStream(stream);
        return WHISPR_ERR_ENGINE;
    }

    /* Qwen3-ASR 自带中英标点与大小写；这里仍过一遍统一清洗（特殊 token /
     * ▁ / 多余空白），与其它引擎保持同一份输出约定。 */
    char cleaned[WHISPR_ASR_TEXT_MAX];
    size_t len = whispr_asr_clean_text(res->text, cleaned, sizeof(cleaned));

    if (len > 0) {
        char *copy = (char *)malloc(len + 1);
        if (copy == NULL) {
            SherpaOnnxDestroyOfflineRecognizerResult(res);
            SherpaOnnxDestroyOfflineStream(stream);
            return WHISPR_ERR_OOM;
        }
        memcpy(copy, cleaned, len + 1);
        out->text = copy;
        out->len  = len;
    }
    if (res->lang != NULL && res->lang[0] != '\0') {
        snprintf(out->lang, sizeof(out->lang), "%s", res->lang);
    }
    out->ok = true;

    /* 成对释放：结果 -> stream（两者都是 sherpa 堆对象） */
    SherpaOnnxDestroyOfflineRecognizerResult(res);
    SherpaOnnxDestroyOfflineStream(stream);
    return WHISPR_OK;
}

static void qwen3_free_result(whispr_asr_engine_t *self,
                              whispr_asr_result_t *result)
{
    (void)self;
    if (result == NULL) {
        return;
    }
    free(result->text);
    whispr_asr_result_init(result);
}

static void qwen3_destroy(whispr_asr_engine_t *self)
{
    if (self == NULL) {
        return;
    }
    qwen3_impl_t *impl = (qwen3_impl_t *)self->impl;
    if (impl != NULL) {
        if (impl->recognizer != NULL) {
            SherpaOnnxDestroyOfflineRecognizer(impl->recognizer);
            impl->recognizer = NULL;
        }
        free(impl);
        self->impl = NULL;
    }
    free(self);
}

/* ============================== 工厂 ============================== */

whispr_asr_engine_t *whispr_engine_qwen3_create(void)
{
    whispr_asr_engine_t *engine = (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    qwen3_impl_t *impl = (qwen3_impl_t *)calloc(1, sizeof(*impl));
    if (impl == NULL) {
        free(engine);
        return NULL;
    }
    engine->name            = "qwen3";
    /* 逐句整段解码（VAD 切句后一次性转写），与 SenseVoice / FireRed 同类：
     * 不走 Whisper 的滑窗 + Local Agreement 调度。 */
    engine->sliding_window  = false;
    engine->word_timestamps = false;   /* 该模型不暴露词级时间戳 */
    engine->init            = qwen3_init;
    engine->transcribe      = qwen3_transcribe;
    engine->configure       = qwen3_configure;
    engine->free_result     = qwen3_free_result;
    engine->destroy         = qwen3_destroy;
    engine->impl            = impl;
    return engine;
}
