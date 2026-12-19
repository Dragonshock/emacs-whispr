/*
 * engine_sensevoice.c -- SenseVoice-Small（sherpa-onnx C API）ASR 后端
 *
 * 走 asr_engine_t 虚表，上层只看到 init / transcribe / free_result / destroy。
 *
 * 模型配置（~/.whispr/models/sense-voice/）：
 *   model.int8.onnx  SenseVoice-Small INT8
 *   tokens.txt       词表
 *   language         "auto"（中英混说）/ "zh" / "en"
 *   use_itn          1（逆文本规范化：把"二零二五"写成"2025"）
 *
 * 生命周期非常严格：每个 SherpaOnnx* 的 Create/Get 都有对应的 Destroy，
 * 结果与 stream 一一配对销毁 —— ASan 下跑几百次转写不允许有一处泄漏。
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asr_engine.h"
#include "sherpa-onnx/c-api/c-api.h"

typedef struct {
    const SherpaOnnxOfflineRecognizer *recognizer;
    bool  inited;
    int   num_threads;
    int   sample_rate;
    char  model_path[WHISPR_PATH_MAX];
    char  tokens_path[WHISPR_PATH_MAX];
    char  language[8];       /* "auto" / "zh" / "en"，必须活到 recognizer 销毁 */
} sensevoice_impl_t;

#define SV_DEBUG(...)                                                           \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-asr: " __VA_ARGS__);                        \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/* ============================== 文本清洗 ============================== */

static bool is_space_byte(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * SenseVoice 的原始输出里可能夹着特殊 token，例如
 *   <|zh|><|NEUTRAL|><|Speech|><|woitn|>今天天气不错
 * sherpa-onnx 一般已经剥掉了，但我们不依赖这一点：任何 <| ... |> 都清掉。
 * 另外 ▁（U+2581，BPE 的词边界）替换成空格，便于下游按词切分。
 */
size_t whispr_asr_clean_text(const char *in, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return 0;
    }
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }

    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; ) {
        /* <| ... |> 整体丢弃（找不到 '|>' 就退化成丢弃 '<'） */
        if (in[i] == '<' && in[i + 1] == '|') {
            const char *close = strstr(in + i + 2, "|>");
            if (close != NULL) {
                i = (size_t)(close - in) + 2;
                continue;
            }
            i += 1;             /* 残缺标签只吃掉 '<' */
            continue;
        }
        /* FireRedASR-2 会把句首特殊 token 原样带出（例如 "< sil >"），
         * 归一化内部空白后丢弃已知纯 ASCII 特殊 token，避免纯静音断句落成
         * "< sil >。" 这类正文，也不误删普通文本里的 "< b" / "<3"。 */
        if (in[i] == '<') {
            size_t j = i + 1;
            char token[24];
            size_t to = 0;
            bool ascii_token = true;
            while (j < i + 24 && in[j] != '\0') {
                unsigned char c = (unsigned char)in[j];
                if (c == '>') {
                    break;
                }
                if (c == ' ' || c == '\t') {
                    j++;
                    continue;
                }
                if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                      || (c >= '0' && c <= '9') || c == '_')) {
                    ascii_token = false;
                    break;
                }
                if (to + 1 >= sizeof(token)) {
                    ascii_token = false;
                    break;
                }
                token[to++] = (char)(c >= 'A' && c <= 'Z'
                                         ? c - 'A' + 'a' : c);
                j++;
            }
            if (ascii_token && to > 0 && in[j] == '>') {
                token[to] = '\0';
                static const char *const kSpecial[] = {
                    "sil", "unk", "blank", "pad", "sos", "eos",
                    "unk_lang", "predict_lid", "not_predict_lid",
                    "zh", "en", "zh_en", "yue", NULL,
                };
                bool special = false;
                for (size_t k = 0; kSpecial[k] != NULL; k++) {
                    if (strcmp(token, kSpecial[k]) == 0) {
                        special = true;
                        break;
                    }
                }
                if (special) {
                    i = j + 1;
                    continue;
                }
            }
        }
        /* ▁ (e2 96 81) -> 空格 */
        if ((unsigned char)in[i] == 0xE2 && (unsigned char)in[i + 1] == 0x96
            && (unsigned char)in[i + 2] == 0x81) {
            i += 3;
            if (o > 0 && o + 1 < cap && out[o - 1] != ' ') {
                out[o++] = ' ';
            }
            continue;
        }
        if (is_space_byte(in[i])) {
            /* 折叠连续空白，且不要前导空格 */
            if (o > 0 && out[o - 1] != ' ' && o + 1 < cap) {
                out[o++] = ' ';
            }
            i++;
            continue;
        }
        if (o + 1 >= cap) {
            break;              /* 截断保护 */
        }
        out[o++] = in[i++];
    }

    /* 去掉尾部空格 */
    while (o > 0 && out[o - 1] == ' ') {
        o--;
    }
    out[o] = '\0';
    return o;
}

/* ============================== 生命周期 ============================== */

static whispr_error_t sensevoice_init(whispr_asr_engine_t *self,
                                      const whispr_config_t *cfg)
{
    sensevoice_impl_t *impl = (sensevoice_impl_t *)self->impl;
    if (impl == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (impl->inited) {
        return WHISPR_OK;
    }
    if (cfg == NULL || cfg->asr_model_path[0] == '\0'
        || cfg->asr_tokens_path[0] == '\0') {
        return WHISPR_ERR_INVALID_ARG;
    }

    if (whispr_expand_path(cfg->asr_model_path, impl->model_path,
                           sizeof(impl->model_path)) != WHISPR_OK
        || whispr_expand_path(cfg->asr_tokens_path, impl->tokens_path,
                              sizeof(impl->tokens_path)) != WHISPR_OK) {
        return WHISPR_ERR_INVALID_ARG;
    }

    switch (cfg->lang) {
    case WHISPR_LANG_ZH: snprintf(impl->language, sizeof(impl->language), "zh"); break;
    case WHISPR_LANG_EN: snprintf(impl->language, sizeof(impl->language), "en"); break;
    case WHISPR_LANG_AUTO:
    default:             snprintf(impl->language, sizeof(impl->language), "auto"); break;
    }

    impl->num_threads = 2;
    impl->sample_rate = WHISPR_SAMPLE_RATE;

    SherpaOnnxOfflineRecognizerConfig rc;
    memset(&rc, 0, sizeof(rc));
    rc.feat_config.sample_rate = WHISPR_SAMPLE_RATE;
    rc.feat_config.feature_dim = 80;

    rc.model_config.sense_voice.model    = impl->model_path;
    rc.model_config.sense_voice.language = impl->language;
    rc.model_config.sense_voice.use_itn  = 1;

    rc.model_config.tokens        = impl->tokens_path;
    rc.model_config.num_threads   = impl->num_threads;
    rc.model_config.provider      = "cpu";
    rc.model_config.debug         = 0;
    rc.model_config.model_type    = "sense_voice";

    rc.decoding_method  = "greedy_search";
    rc.max_active_paths = 4;

    const SherpaOnnxOfflineRecognizer *rec = SherpaOnnxCreateOfflineRecognizer(&rc);
    if (rec == NULL) {
        SV_DEBUG("创建 SenseVoice recognizer 失败（model=%s tokens=%s）",
                 impl->model_path, impl->tokens_path);
        return WHISPR_ERR_MODEL_LOAD;
    }

    impl->recognizer = rec;
    impl->inited     = true;
    SV_DEBUG("SenseVoice 就绪（language=%s threads=%d）",
             impl->language, impl->num_threads);
    return WHISPR_OK;
}

static whispr_error_t sensevoice_transcribe(whispr_asr_engine_t *self,
                                            const float *samples, size_t n_samples,
                                            int sample_rate,
                                            whispr_asr_result_t *out)
{
    sensevoice_impl_t *impl = (sensevoice_impl_t *)self->impl;
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_asr_result_init(out);
    if (impl == NULL || !impl->inited || impl->recognizer == NULL) {
        return WHISPR_ERR_ENGINE;
    }
    if (samples == NULL || n_samples == 0) {
        return WHISPR_OK;       /* 空音频 = 空结果，不是错误 */
    }
    if (n_samples > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (sample_rate <= 0) {
        sample_rate = impl->sample_rate;
    }

    const SherpaOnnxOfflineStream *stream = SherpaOnnxCreateOfflineStream(impl->recognizer);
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
    if (res->lang != NULL) {
        snprintf(out->lang, sizeof(out->lang), "%s", res->lang);
    }
    out->ok = true;

    /* 顺序：结果 -> stream。两者都是 sherpa 堆对象，必须都还回去。 */
    SherpaOnnxDestroyOfflineRecognizerResult(res);
    SherpaOnnxDestroyOfflineStream(stream);
    return WHISPR_OK;
}

static void sensevoice_free_result(whispr_asr_engine_t *self,
                                   whispr_asr_result_t *result)
{
    (void)self;
    if (result == NULL) {
        return;
    }
    free(result->text);
    whispr_asr_result_init(result);
}

static void sensevoice_destroy(whispr_asr_engine_t *self)
{
    if (self == NULL) {
        return;
    }
    sensevoice_impl_t *impl = (sensevoice_impl_t *)self->impl;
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

whispr_asr_engine_t *whispr_engine_sensevoice_create(void)
{
    whispr_asr_engine_t *engine = (whispr_asr_engine_t *)calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    sensevoice_impl_t *impl = (sensevoice_impl_t *)calloc(1, sizeof(*impl));
    if (impl == NULL) {
        free(engine);
        return NULL;
    }
    engine->name            = "sensevoice";
    engine->sliding_window  = false;   /* 低延迟逐句解码：VAD 切句 + 0.9 s partial */
    engine->word_timestamps = false;   /* sherpa 的 SenseVoice 不给词级时间戳 */
    engine->init            = sensevoice_init;
    engine->transcribe  = sensevoice_transcribe;
    engine->free_result = sensevoice_free_result;
    engine->destroy     = sensevoice_destroy;
    engine->impl        = impl;
    return engine;
}

/* ============================== 公共小工具 ============================== */

void whispr_asr_result_init(whispr_asr_result_t *r)
{
    if (r == NULL) {
        return;
    }
    memset(r, 0, sizeof(*r));
    r->ok           = true;
    r->seg_start_ms = -1;   /* -1 = 引擎未提供时间戳 */
    r->seg_end_ms   = -1;
}

whispr_asr_engine_t *whispr_asr_engine_create(whispr_engine_t kind)
{
    switch (kind) {
    case WHISPR_ENGINE_SENSEVOICE:
        return whispr_engine_sensevoice_create();
    case WHISPR_ENGINE_WHISPER:
#if defined(WHISPR_HAS_WHISPER_CPP) && WHISPR_HAS_WHISPER_CPP
        return whispr_engine_whisper_create();
#else
        /* whisper.cpp 没拉下来（third_party/whisper.cpp 缺失）：显式返回 NULL，
         * 让上层报“引擎不可用”，而不是在链路上访问空指针。 */
        return NULL;
#endif
    case WHISPR_ENGINE_FIRERED:
        return whispr_engine_firered_create();
    case WHISPR_ENGINE_APPLE:
        /* V4：Apple SpeechAnalyzer（ANE）。WHISPR_HAS_APPLE_SPEECH=0 时
         * apple_init 会返回 MODEL_LOAD 并带可读原因，这里照样返回引擎对象
         * （而不是 NULL），让上层能拿到 whispr_engine_apple_last_error()。 */
        return whispr_engine_apple_create();
    case WHISPR_ENGINE_QWEN3:
        /* V5：第 5 引擎 Qwen3-ASR-0.6B-INT8（依赖 sherpa-onnx 已内置的
         * qwen3_asr 家族，模型缺失时 init 返回 MODEL_LOAD 并给可读提示）。 */
        return whispr_engine_qwen3_create();
    }
    return NULL;
}

void whispr_asr_engine_destroy(whispr_asr_engine_t **engine)
{
    if (engine == NULL || *engine == NULL) {
        return;
    }
    if ((*engine)->destroy != NULL) {
        (*engine)->destroy(*engine);
    }
    *engine = NULL;
}
