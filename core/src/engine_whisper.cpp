/*
 * engine_whisper.cpp -- whisper.cpp（ggml / Metal GPU）ASR 后端
 *
 * 这是 M3 引入的第二套引擎，走与 SenseVoice 完全相同的 asr_engine_t 虚表：
 * 上层（streaming.c / main.c）不认识 whisper_* 任何符号，只看到
 * init / transcribe / free_result / destroy 加两个能力位
 * （sliding_window / word_timestamps）。
 *
 * 为什么是 C++：whisper.cpp 的公开 API 是 C 的（whisper.h 自带 extern "C"），
 * 但库本身是 C++；我们这里用 C++17 编译，虚表和生命周期管理仍是纯 C 风格
 * （无异常、无 STL 容器跨边界），保证 C 侧调用者零负担。
 *
 * ── 反幻觉参数（M3 的重点）──────────────────────────────────────────────
 *   temperature      = 0.0f   贪心、确定性解码；同一段音频反复解码必须给出同一结果，
 *                             否则 streaming.c 的 Local Agreement 永远对不齐
 *   temperature_inc  = 0.0f   禁用“失败就升温重试”的回退链。Whisper 的幻觉
 *                             很大一部分来自熵/对数概率门限不达标后升温重采样，
 *                             对实时听写（窗口只有几秒）几乎没有收益
 *   no_context       = true   不让上一轮文本当作本轮 prompt（长会话里这是
 *                             “句子越写越长 / 复读”的主要来源）
 *   entropy_thold    = 2.4f   OpenAI 的压缩比门限同款，超熵输出直接判垃圾
 *   logprob_thold    = -1.0f  平均对数概率过低 = 模型在瞎猜
 *   no_speech_thold  = 0.6f   静音概率高时不产出文字（窗口里大半是静音时）
 *   suppress_blank   = true   抑制空白/纯标点输出
 *   token_timestamps = true   词/字级时间戳（给 Emacs 侧做原声回跳）
 *
 * 热词：cfg->hotwords_text 会被组织成一句自然语言放进 initial_prompt
 * （Whisper 对“像正文的 prompt”最敏感，直接把词表逗号串塞进去效果很差），
 * 同时 carry_initial_prompt = true，保证每个解码窗口都带上它。
 *
 * GPU：whisper_context_params.use_gpu = true，配合 CMake 的 GGML_METAL=ON
 * 与 GGML_METAL_EMBED_LIBRARY=ON（着色器内嵌），WhisperCore.app 脱离构建
 * 目录后依旧走 Metal。Metal 不可用（例如未来的无 GPU 环境）时 ggml 自己
 * 退回 CPU，不会让 init 失败 —— 听写还能用，只是慢。
 */
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <unistd.h>

#include "asr_engine.h"
#include "whisper.h"

namespace {

#define WHISPER_DEBUG(...)                                                      \
    do {                                                                        \
        if (getenv("WHISPR_DEBUG") != NULL) {                                   \
            fprintf(stderr, "whispr-asr: " __VA_ARGS__);                        \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

/* lang=zh 且用户没给热词时的默认引导：显著抑制简体跳繁体 */
static const char kZhSimplifiedPrompt[] =
    "以下是普通话与英文混合会议记录，请使用简体中文输出。";

/* 引擎内部状态。生命周期与 whispr_asr_engine_t 一一对应。 */
struct whisper_impl {
    whisper_context *ctx = nullptr;
    bool  inited         = false;
    bool  use_gpu        = true;
    int   n_threads      = 4;
    int   sample_rate    = WHISPR_SAMPLE_RATE;

    char model_path[WHISPR_PATH_MAX];
    char language[16];              /* "zh" / "en" / "auto" */
    /* initial_prompt / language 的存储必须活到 whisper_full() 返回：
     * whisper_full_params 里存的是裸指针。 */
    char initial_prompt[WHISPR_TEXT_MAX];

    /* V5-3b：滚动上文。
     * prev_tail 存“上一句有效定稿”末尾最多 120 字节的 UTF-8 安全后缀
     * （只在长度 >= 4 且非空时更新）；combined_prompt 是
     * initial_prompt + prev_tail 的拼接结果。
     * 两者都必须活到 whisper_full() 返回，且**绝不能**从多字节字符
     * 中间截起 —— 残缺 UTF-8 会被 tokenizer 当成乱码词，比不带上文更差。 */
    char prev_tail[160];
    char combined_prompt[WHISPR_TEXT_MAX + 160];
};

/* ============================== 小工具 ============================== */

bool path_readable(const char *path)
{
    return path != NULL && path[0] != '\0' && access(path, R_OK) == 0;
}

bool has_suffix(const char *s, const char *suffix)
{
    size_t ls = strlen(s);
    size_t lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

/*
 * 模型解析：优先级
 *   1) 环境变量 WHISPR_WHISPER_MODEL（离线 CI / 多模型切换用）
 *   2) cfg->whisper_model_path（默认 large-v3-turbo-q8_0）
 *   3) 同目录下已知文件名（turbo-q8_0 -> turbo -> small -> base -> tiny）
 *   4) 同目录下任意 ggml-*.bin（字典序第一个）
 *
 * 第 3/4 步是刻意的“确定性降级”：只下载了 ggml-tiny.bin 的机器（离线 CI）
 * 也能直接跑 Whisper 引擎，而不是报“模型加载失败”。顺序固定，不会随
 * 文件系统 readdir 顺序抖动。
 */
void resolve_model(const whispr_config_t *cfg, char *out, size_t cap)
{
    char configured[WHISPR_PATH_MAX];
    const char *env = getenv("WHISPR_WHISPER_MODEL");
    const char *raw = (env != NULL && env[0] != '\0') ? env : cfg->whisper_model_path;

    if (whispr_expand_path(raw, configured, sizeof(configured)) != WHISPR_OK) {
        configured[0] = '\0';
    }
    if (path_readable(configured)) {
        snprintf(out, cap, "%s", configured);
        return;
    }

    /* 拆出目录部分（保留结尾 '/'） */
    char dir[WHISPR_PATH_MAX];
    const char *slash = strrchr(configured, '/');
    if (slash != nullptr) {
        size_t n = (size_t)(slash - configured) + 1;
        if (n >= sizeof(dir)) {
            n = sizeof(dir) - 1;
        }
        memcpy(dir, configured, n);
        dir[n] = '\0';
    } else {
        snprintf(dir, sizeof(dir), "./");
    }

    static const char *const kKnown[] = {
        "ggml-large-v3-turbo-q8_0.bin",
        "ggml-large-v3-turbo.bin",
        "ggml-small.bin",
        "ggml-base.bin",
        "ggml-tiny.bin",
    };
    for (const char *name : kKnown) {
        char candidate[WHISPR_PATH_MAX];
        snprintf(candidate, sizeof(candidate), "%s%s", dir, name);
        if (path_readable(candidate)) {
            snprintf(out, cap, "%s", candidate);
            return;
        }
    }

    std::vector<std::string> found;
    if (DIR *d = opendir(dir)) {
        while (struct dirent *ent = readdir(d)) {
            if (ent->d_name[0] == '.' || !has_suffix(ent->d_name, ".bin")) {
                continue;
            }
            if (strncmp(ent->d_name, "ggml-", 5) != 0) {
                continue;
            }
            found.push_back(ent->d_name);
        }
        closedir(d);
    }
    if (!found.empty()) {
        std::sort(found.begin(), found.end());
        snprintf(out, cap, "%s%s", dir, found.front().c_str());
        return;
    }

    snprintf(out, cap, "%s", configured);   /* 交给 whisper 报错，日志里能看见路径 */
}

/* ============================== UTF-8 / 词单元 ============================== */

/* 返回 code point 的字节数（非法字节按 1 处理，绝不越界） */
size_t utf8_char_len(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

bool utf8_char_is_cjk(const char *s)
{
    const unsigned char c0 = (unsigned char)s[0];
    if (c0 < 0x80) {
        return false;           /* ASCII 一定不是 CJK */
    }
    const unsigned char c1 = (unsigned char)s[1];
    /* 中文标点 / 日文假名 / 注音：U+3000..U+3FFF（首字节 E3） */
    if (c0 == 0xE3) {
        return c1 >= 0x80;
    }
    /* CJK 统一表意文字及扩展：U+4000..U+9FFF（首字节 E4..E9） */
    if (c0 >= 0xE4 && c0 <= 0xE9) {
        return true;
    }
    /* 全角标点 U+FF00..U+FFEF（首字节 EF，次字节 BC/BD/BE） */
    if (c0 == 0xEF && (c1 == 0xBC || c1 == 0xBD)) {
        return true;
    }
    return false;
}

/*
 * 判断某个 token 的开头是否属于“新词单元”：
 *   - 以空白开头（BPE 的 " hello"）
 *   - 首字符是 CJK / 中文标点
 * 其它情况视为同一个英文/拉丁词的续行（"Whis" + "per"）。
 */
bool token_starts_new_unit(const char *text)
{
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    if (text[0] == ' ' || text[0] == '\t') {
        return true;
    }
    return utf8_char_is_cjk(text);
}

/* 把一个 token 的文本追加到当前词单元（去掉前导空格、截断保护） */
void append_token_text(char *dst, size_t cap, const char *text)
{
    if (dst == nullptr || cap == 0 || text == nullptr) {
        return;
    }
    while (*text == ' ' || *text == '\t') {
        text++;
    }
    size_t used = strlen(dst);
    for (size_t i = 0; text[i] != '\0'; ) {
        size_t n = utf8_char_len(text + i);
        if (used + n + 1 > cap) {
            break;          /* 只截断在字符边界上 */
        }
        memcpy(dst + used, text + i, n);
        used += n;
        i += n;
    }
    dst[used] = '\0';
}

/*
 * RFC 3629 严格 UTF-8 校验（比“首字节 + 续字节 10xxxxxx”严格得多）：
 *
 *   C2..DF      80..BF                     两字节（C0/C1 一律非法 = overlong）
 *   E0          A0..BF  80..BF             三字节；E0 后必须是 A0..BF，
 *                                          否则 E0 80 80 这种 overlong 会漏过
 *   E1..EC      ...                        常规三字节
 *   ED          80..9F  80..BF             三字节；ED 后必须 <= 9F，
 *                                          挡住 UTF-16 代理项 U+D800..DFFF
 *   EE..EF      ...                        常规三字节
 *   F0          90..BF  80..BF 80..BF      四字节；F0 后必须是 90..BF，
 *                                          否则 F0 80 80 80 这种 overlong 会漏过
 *   F1..F3      ...                        常规四字节
 *   F4          80..8F  80..BF 80..BF      四字节；F4 后必须 <= 8F，
 *                                          挡住 > U+10FFFF（F4 90 80 80）
 *
 * 其它首字节（80..C1 / F5..FF）全部非法。任何位置截断都判非法。
 *
 * **另外拒绝内嵌 NUL（0x00）**：本函数的契约是"这段 len 字节能不能安全地
 * 当成一条 C 字符串存下来（memcpy + 末尾补 '\0'）"。U+0000 在 UTF-8 里编码
 * 合法（0x00，或 overlong 的 C0 80），但它一旦落进 prompt 缓冲区就会被
 * strlen / whisper 的 tokenizer 提前截断，把后半句悄悄丢掉 —— 所以这里
 * 一律判非法（overlong 的 C0 80 也已被 C0/C1 规则挡住）。
 *
 * 只读、无分配、对任意 len 都不越界（先判 len 再读续字节）。
 */
bool utf8_valid_strict(const char *s, size_t len)
{
    if (s == nullptr) {
        return false;
    }
    size_t i = 0;
    while (i < len) {
        const unsigned char c0 = (unsigned char)s[i];
        if (c0 == 0x00) {
            return false;            /* 内嵌 NUL：存成 C 字符串会被提前截断 */
        }
        if (c0 < 0x80) {
            i += 1;
            continue;
        }
        size_t need = 0;
        unsigned char lo = 0x80;     /* 第二字节下界 */
        unsigned char hi = 0xBF;     /* 第二字节上界 */
        if (c0 >= 0xC2 && c0 <= 0xDF) {
            need = 2;
        } else if (c0 >= 0xE0 && c0 <= 0xEF) {
            need = 3;
            if (c0 == 0xE0) {
                lo = 0xA0;           /* 拒 3 字节 overlong */
            } else if (c0 == 0xED) {
                hi = 0x9F;           /* 拒 UTF-16 代理项 */
            }
        } else if (c0 >= 0xF0 && c0 <= 0xF4) {
            need = 4;
            if (c0 == 0xF0) {
                lo = 0x90;           /* 拒 4 字节 overlong */
            } else if (c0 == 0xF4) {
                hi = 0x8F;           /* 拒 > U+10FFFF */
            }
        } else {
            return false;            /* 孤立续字节 / C0,C1 / F5..FF */
        }
        if (i + need > len) {
            return false;            /* 尾部截断 */
        }
        const unsigned char c1 = (unsigned char)s[i + 1];
        if (c1 < lo || c1 > hi) {
            return false;
        }
        for (size_t k = 2; k < need; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += need;
    }
    return true;
}

/* `*_prev_tail` 的字节上限：只带上一句最后 120 字节，够覆盖一个术语 +
 * 半个句子的语气，又短到不会把整段上文喂回去（那会唤醒复读）。 */
static const size_t kPrevTailMaxBytes = 120;

/*
 * 把 in[0..in_len) 末尾（最多 max_bytes 字节，且不超过 cap-1）的完整 UTF-8
 * 后缀写进 out。
 *
 * **显式长度契约（V5-3b R3）**：调用方必须给出精确的 in_len，本函数内部
 * **绝不调 strlen** —— streaming.c 传下来的定稿文本是 (text, len) 对，
 * 而 text 未必以 '\0' 结尾（例如来自定长缓冲区的切片）。内部一旦 strlen
 * 就会读越界（ASan 会直接报 heap-buffer-overflow），或者读到后面残留的
 * 旧字节，把不属于这句的内容当成"上文"。
 *
 * 关键不变量：**结果永远从某个码点的起始字节开始**（绝不从 10xxxxxx 续字节
 * 截起）。实现从尾部向前以“码点”为单位回退：先把 i 前推到上一个码点起始字节，
 * 再看 n - i 是否仍在字节预算内；超预算就停在上一个边界。因此
 *   * 纯 ASCII 文本 = 简单尾部切片；
 *   * 中文 / emoji 文本会被宁可短一点也不能切半个字符；
 *   * max_bytes / cap 再小也不会越界或写出非法 UTF-8；
 *   * in_len 里含内嵌 '\0' 一律返回 0（存成 C 字符串会被提前截断）。
 * 返回写入字节数（不含 '\0'），out 恒 NUL 结尾。
 *
 * 单测通过文件末尾的 extern "C" 包装函数直接验收这个边界契约。
 */
size_t utf8_tail(const char *in, size_t in_len, char *out, size_t cap,
                 size_t max_bytes)
{
    if (out == nullptr || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (in == nullptr || in_len == 0 || max_bytes == 0) {
        return 0;
    }
    /* 内嵌 NUL 先挡掉：不读 in_len 之外、也不用 strlen 猜长度。 */
    if (memchr(in, '\0', in_len) != nullptr) {
        return 0;
    }
    const size_t n = in_len;
    const char *text = in;
    size_t limit = cap - 1;
    if (max_bytes < limit) {
        limit = max_bytes;
    }
    if (limit == 0) {
        return 0;
    }

    size_t start = n;
    while (start > 0) {
        size_t prev = start - 1;
        /* 回退到上一个码点的起始字节（UTF-8 续字节形如 10xxxxxx） */
        size_t back = 0;
        while (prev > 0 && ((unsigned char)text[prev] & 0xC0) == 0x80 && back < 3) {
            prev--;
            back++;
        }
        if (((unsigned char)text[prev] & 0xC0) == 0x80) {
            /* 非法 UTF-8（连续 > 3 个续字节）：不再往前，宁可从当前位置开始 */
            break;
        }
        if (n - prev > limit) {
            break;              /* 再往前加一个码点就超预算：停在上一个边界 */
        }
        start = prev;
    }

    const size_t len = n - start;
    if (len > 0) {
        memcpy(out, text + start, len);
    }
    out[len] = '\0';
    if (len == 0) {
        return 0;
    }

    /* 最后一道防线：输入本身可能以残缺/非法的多字节序列结尾（上游清洗不
     * 保证），那种尾巴写进 prompt 只会变成乱码 token。整段按 RFC 3629 严格
     * 校验一次（<= 120 字节，代价可忽略），任何非法/残缺一律退回空串 =
     * 这一句不带上文。 */
    if (!utf8_valid_strict(out, len)) {
        out[0] = '\0';
        return 0;
    }
    return len;
}

/* 把 src 按完整码点追加到 dst 末尾（dst 已经 NUL 结尾；绝不切半个码点）。
 * 用于 initial_prompt + prev_tail 的拼接。 */
static void append_utf8(char *dst, size_t cap, const char *src)
{
    if (dst == nullptr || cap == 0 || src == nullptr) {
        return;
    }
    size_t used = strlen(dst);
    for (size_t i = 0; src[i] != '\0'; ) {
        const size_t n = utf8_char_len(src + i);
        if (used + n + 1 > cap) {
            break;
        }
        memcpy(dst + used, src + i, n);
        used += n;
        i += n;
    }
    dst[used] = '\0';
}

/* ============================== initial_prompt ============================== */

/*
 * 把 cfg->hotwords_text 组织成一句自然语言。
 *
 * Whisper 的 initial_prompt 是“上一段正文”的语义，实测：
 *   "张三,Kubernetes,Emacs"          -> 几乎不起作用
 *   "以下是人名与技术术语：张三、Kubernetes、Emacs。" -> 明显改善
 * 所以这里按语言拼一句完整的话，并把逗号/分号统一成顿号（中文）或逗号。
 */
void build_initial_prompt(const whispr_config_t *cfg, char *out, size_t cap)
{
    out[0] = '\0';
    if (cfg == nullptr || cfg->hotwords_text[0] == '\0' || cap == 0) {
        return;
    }

    bool english = (cfg->lang == WHISPR_LANG_EN);
    char terms[WHISPR_TEXT_MAX];
    size_t o = 0;
    for (size_t i = 0; cfg->hotwords_text[i] != '\0' && o + 1 < sizeof(terms); i++) {
        char c = cfg->hotwords_text[i];
        if (c == ',' || c == ';' || c == '|' || c == '\n' || c == '\t') {
            /* 逗号分隔 -> 中文顿号 / 英文逗号 */
            const char *sep = english ? ", " : "、";
            for (const char *p = sep; *p != '\0' && o + 1 < sizeof(terms); p++) {
                terms[o++] = *p;
            }
            /* 跳过连续分隔符 */
            while (cfg->hotwords_text[i + 1] == ',' || cfg->hotwords_text[i + 1] == ';'
                   || cfg->hotwords_text[i + 1] == '|') {
                i++;
            }
            continue;
        }
        if (c == ' ' && (o == 0 || terms[o - 1] == ' ' || terms[o - 1] == '\xE3')) {
            continue;       /* 折叠多余空白/顿号后的空格 */
        }
        terms[o++] = c;
    }
    terms[o] = '\0';
    while (o > 0 && (terms[o - 1] == ' ' || terms[o - 1] == '\x81')) {
        terms[--o] = '\0';
    }
    if (o == 0) {
        return;
    }

    if (english) {
        snprintf(out, cap, "Glossary of names and technical terms: %s.", terms);
    } else {
        snprintf(out, cap, "以下是人名与技术术语：%s。", terms);
    }
}

/* ============================== 生命周期 ============================== */

whispr_error_t whisper_init(whispr_asr_engine_t *self, const whispr_config_t *cfg)
{
    whisper_impl *impl = static_cast<whisper_impl *>(self->impl);
    if (impl == nullptr || cfg == nullptr) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (impl->inited) {
        return WHISPR_OK;       /* 幂等：重复 init 直接返回 */
    }

    resolve_model(cfg, impl->model_path, sizeof(impl->model_path));
    if (!path_readable(impl->model_path)) {
        WHISPER_DEBUG("whisper 模型不存在：%s（先跑 bash scripts/fetch-models.sh --whisper）",
                      impl->model_path);
        return WHISPR_ERR_MODEL_LOAD;
    }

    switch (cfg->lang) {
    case WHISPR_LANG_ZH: snprintf(impl->language, sizeof(impl->language), "zh"); break;
    case WHISPR_LANG_EN: snprintf(impl->language, sizeof(impl->language), "en"); break;
    case WHISPR_LANG_AUTO:
    default:             impl->language[0] = '\0'; break;   /* 空串 = whisper 自动检测 */
    }

    build_initial_prompt(cfg, impl->initial_prompt, sizeof(impl->initial_prompt));
    if (strcmp(impl->language, "zh") == 0 && impl->initial_prompt[0] == '\0') {
        snprintf(impl->initial_prompt, sizeof(impl->initial_prompt), "%s",
                 kZhSimplifiedPrompt);
    }
    /* V5-3b：新会话从零开始滚上文，绝不把上一次会话的尾巴串进来。 */
    impl->prev_tail[0] = '\0';
    impl->combined_prompt[0] = '\0';

    impl->sample_rate = WHISPR_SAMPLE_RATE;
    impl->n_threads   = (int)std::max(1u, std::min(4u, std::thread::hardware_concurrency()));

    whisper_context_params cparams = whisper_context_default_params();
    cparams.use_gpu    = impl->use_gpu;   /* Metal（Apple Silicon 上由 ggml 自动选） */
    cparams.flash_attn = true;

    whisper_context *ctx = whisper_init_from_file_with_params(impl->model_path, cparams);
    if (ctx == nullptr) {
        WHISPER_DEBUG("whisper_init_from_file_with_params 失败：%s", impl->model_path);
        return WHISPR_ERR_MODEL_LOAD;
    }

    impl->ctx    = ctx;
    impl->inited = true;

    WHISPER_DEBUG("whisper 就绪（%s, lang=%s, gpu=%d, threads=%d, prompt=\"%s\"）",
                  impl->model_path,
                  impl->language[0] != '\0' ? impl->language : "auto",
                  (int)impl->use_gpu, impl->n_threads, impl->initial_prompt);
    if (getenv("WHISPR_DEBUG") != NULL) {
        fprintf(stderr, "whispr-asr: whisper system info: %s\n",
                whisper_print_system_info());
    }
    return WHISPR_OK;
}

/* ============================== 推理 ============================== */

/*
 * 把 whisper_full() 的结果整理成 out：
 *   - text：所有 segment 拼起来后交给 whispr_asr_clean_text 清洗
 *   - words[]：token 级时间戳按“新词单元”合并（中文按字，英文按词）
 *   - seg_start_ms / seg_end_ms：首段与末段的边界（相对传入音频起点）
 *
 * token 时间戳来自 whisper_token_data.t0/t1（单位：centisecond = 10 ms）。
 * 只在 print_special=false + token_timestamps=true 时可信；特殊 token
 * （形如 "[_BEG_]"）全部跳过。
 */
void collect_result(whisper_context *ctx, whispr_asr_result_t *out)
{
    const int n_seg = whisper_full_n_segments(ctx);
    if (n_seg <= 0) {
        return;
    }

    /* ---- 文本 ---- */
    std::string raw;
    raw.reserve(1024);
    for (int i = 0; i < n_seg; i++) {
        const char *seg = whisper_full_get_segment_text(ctx, i);
        if (seg != nullptr) {
            raw += seg;
        }
    }

    char cleaned[WHISPR_ASR_TEXT_MAX];
    size_t len = whispr_asr_clean_text(raw.c_str(), cleaned, sizeof(cleaned));

    /* ---- 时间戳与词 ---- */
    int64_t seg_start_ms = -1;
    int64_t seg_end_ms   = -1;
    size_t  n_words      = 0;
    bool    word_open    = false;   /* 当前 words[n_words-1] 还能继续追加 token */

    for (int i = 0; i < n_seg; i++) {
        const int64_t t0 = whisper_full_get_segment_t0(ctx, i) * 10;   /* cs -> ms */
        const int64_t t1 = whisper_full_get_segment_t1(ctx, i) * 10;
        if (t0 >= 0 && (seg_start_ms < 0 || t0 < seg_start_ms)) {
            seg_start_ms = t0;
        }
        if (t1 >= 0 && t1 > seg_end_ms) {
            seg_end_ms = t1;
        }

        const int n_tok = whisper_full_n_tokens(ctx, i);
        for (int j = 0; j < n_tok; j++) {
            const char *tok = whisper_full_get_token_text(ctx, i, j);
            if (tok == nullptr || tok[0] == '\0') {
                continue;
            }
            if (tok[0] == '[' && tok[1] == '_') {
                continue;       /* [_SOT_] / [_BEG_] / [_TT_...] 等特殊 token */
            }
            whisper_token_data td = whisper_full_get_token_data(ctx, i, j);
            int64_t tok_start = td.t0 * 10;
            int64_t tok_end   = td.t1 * 10;
            if (tok_start < 0 || tok_end < tok_start) {
                tok_start = tok_end = -1;   /* 没有时间戳就留 -1，下游自己按句边界兜底 */
            }

            bool new_unit = token_starts_new_unit(tok) || !word_open;
            if (new_unit) {
                if (n_words < WHISPR_WORD_MAX) {
                    whispr_word_t &w = out->words[n_words++];
                    memset(&w, 0, sizeof(w));
                    w.start_ms   = tok_start;
                    w.end_ms     = tok_end;
                    w.confidence = td.p > 0.0f ? td.p : 1.0f;
                    append_token_text(w.text, sizeof(w.text), tok);
                    word_open = true;
                }
            } else {
                whispr_word_t &w = out->words[n_words - 1];
                append_token_text(w.text, sizeof(w.text), tok);
                if (tok_end >= 0) {
                    w.end_ms = tok_end;
                }
                if (w.start_ms < 0) {
                    w.start_ms = tok_start;
                }
            }

            /* 中文标点结束当前单元：下一 token 一定是新词 */
            if (uint8_t(tok[strlen(tok) - 1]) >= 0x80) {
                word_open = false;
            }
        }
        word_open = false;      /* 段与段之间不合并 */
    }

    /* 丢掉清洗后为空的词（纯标点/纯空白） */
    size_t kept = 0;
    for (size_t k = 0; k < n_words; k++) {
        if (out->words[k].text[0] != '\0') {
            if (kept != k) {
                out->words[kept] = out->words[k];
            }
            kept++;
        }
    }
    out->word_count   = kept;
    out->seg_start_ms = seg_start_ms;
    out->seg_end_ms   = seg_end_ms;

    if (len > 0) {
        char *copy = static_cast<char *>(malloc(len + 1));
        if (copy != nullptr) {
            memcpy(copy, cleaned, len + 1);
            out->text = copy;
            out->len  = len;
        }
    }
    out->ok = true;
}

/*
 * 模型已加载时只更新“便宜”的部分：语种与热词 prompt。
 * whisper 的 language / initial_prompt 是每次 whisper_full() 的参数，
 * 不需要重载模型。
 */
whispr_error_t whisper_configure(whispr_asr_engine_t *self, const whispr_config_t *cfg)
{
    whisper_impl *impl = static_cast<whisper_impl *>(self->impl);
    if (impl == nullptr || cfg == nullptr) {
        return WHISPR_ERR_INVALID_ARG;
    }

    switch (cfg->lang) {
    case WHISPR_LANG_ZH: snprintf(impl->language, sizeof(impl->language), "zh"); break;
    case WHISPR_LANG_EN: snprintf(impl->language, sizeof(impl->language), "en"); break;
    case WHISPR_LANG_AUTO:
    default:             impl->language[0] = '\0'; break;
    }
    build_initial_prompt(cfg, impl->initial_prompt, sizeof(impl->initial_prompt));
    if (strcmp(impl->language, "zh") == 0 && impl->initial_prompt[0] == '\0') {
        snprintf(impl->initial_prompt, sizeof(impl->initial_prompt), "%s",
                 kZhSimplifiedPrompt);
    }
    /* V5-3b：会话切语种 / 换热词 = 上文语义断裂，必须清空滚动上文，
     * 否则上一场（可能是另一种语言）的尾巴会被当成 prompt 带进来。 */
    impl->prev_tail[0] = '\0';
    impl->combined_prompt[0] = '\0';
    return WHISPR_OK;
}

/*
 * V5-3b R1：滚动上文的**唯一**写入口。
 *
 * 严格由上层（streaming.c）在“FINAL 定稿且通过反幻觉清洗”之后调用：
 *   * transcribe() 自己绝不写 prev_tail（滑窗 partial 解码的文本既不完整也
 *     不稳定，拿它当下一句的 prompt 会把错字/半句传染给后续所有句子）；
 *   * text == NULL / len == 0（whispr_stream_reset 的“清空”约定）-> 清空；
 *   * len >= 4（真正完整的句子）-> 取末尾 <= 120 字节的 UTF-8 安全后缀；
 *   * 1..3 字节（单字噪声 / 纯标点）-> 保留原上文不动，不让噪声顶掉真上文。
 */
void whisper_on_final_text(whispr_asr_engine_t *self, const char *text, size_t len)
{
    if (self == nullptr) {
        return;
    }
    whisper_impl *impl = static_cast<whisper_impl *>(self->impl);
    if (impl == nullptr) {
        return;
    }
    if (text == nullptr || len == 0) {
        impl->prev_tail[0]       = '\0';
        impl->combined_prompt[0] = '\0';
        return;
    }
    if (len < 4) {
        return;
    }
    /* 显式长度：text 未必以 '\0' 结尾（streaming 传的是 (text, len) 对） */
    (void)utf8_tail(text, len, impl->prev_tail, sizeof(impl->prev_tail),
                    kPrevTailMaxBytes);
    WHISPER_DEBUG("滚动上文已更新（%zu 字节）：%s",
                  strlen(impl->prev_tail), impl->prev_tail);
}

whispr_error_t whisper_transcribe(whispr_asr_engine_t *self,
                                  const float *samples, size_t n_samples,
                                  int sample_rate, whispr_asr_result_t *out)
{
    whisper_impl *impl = static_cast<whisper_impl *>(self->impl);
    if (out == nullptr) {
        return WHISPR_ERR_INVALID_ARG;
    }
    whispr_asr_result_init(out);
    if (impl == nullptr || !impl->inited || impl->ctx == nullptr) {
        return WHISPR_ERR_ENGINE;
    }
    if (samples == nullptr || n_samples == 0) {
        return WHISPR_OK;       /* 空音频 = 空结果，不是错误 */
    }
    if (sample_rate <= 0) {
        sample_rate = impl->sample_rate;
    }
    /* whisper 固定吃 16 kHz；调用方（streaming.c）保证这一点，这里做最后一道
     * 防卫：采样率不符直接报错，绝不静默按 16k 解读 48k 音频。 */
    if (sample_rate != WHISPER_SAMPLE_RATE) {
        WHISPER_DEBUG("whisper 只支持 %d Hz，收到 %d Hz", WHISPER_SAMPLE_RATE, sample_rate);
        return WHISPR_ERR_INVALID_ARG;
    }

    /*
     * Whisper 的输入窗口至少要有 1 s（内部按 30 s 窗口右补零，但过短音频
     * 里的梅尔谱不足以定出任何 token，反而容易吐出 "Thank you."）。
     * 这里右补零到 1 s，比直接丢弃更友好（用户说的第一个字常常只有几百毫秒）。
     */
    std::vector<float> padded;
    const float *audio = samples;
    int n_samples_i = (int)std::min<size_t>(n_samples, (size_t)INT32_MAX);
    if (n_samples_i < WHISPER_SAMPLE_RATE) {
        padded.assign(static_cast<size_t>(WHISPER_SAMPLE_RATE), 0.0f);
        memcpy(padded.data(), samples, (size_t)n_samples_i * sizeof(float));
        audio       = padded.data();
        n_samples_i = WHISPER_SAMPLE_RATE;
    }

    whisper_full_params params = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    params.n_threads        = impl->n_threads;
    params.print_progress   = false;
    params.print_realtime   = false;
    params.print_timestamps = false;
    params.print_special    = false;
    params.translate        = false;
    params.no_context       = true;      /* 不用上一轮文本做 prompt（抗复读） */
    params.no_timestamps    = false;
    params.single_segment   = false;
    params.suppress_blank   = true;
    params.suppress_nst     = true;      /* 抑制非语音 token（"(music)" 之类） */
    params.temperature      = 0.0f;
    params.temperature_inc  = 0.0f;      /* 禁用升温回退链：幻觉的主要来源之一 */
    params.entropy_thold    = 2.4f;
    params.logprob_thold    = -1.0f;
    params.no_speech_thold  = 0.6f;
    params.max_initial_ts   = 1.0f;
    params.token_timestamps = true;
    params.carry_initial_prompt = true;
    params.language         = impl->language[0] != '\0' ? impl->language : nullptr;

    /*
     * V5-3b 滚动上文：initial_prompt（简体引导 + 热词）后面接上一句定稿的
     * 尾部（最多 120 字节、UTF-8 对齐），让跨句的术语/指代保持一致。
     *
     * 注意这里**不是**打开 no_context：no_context 仍为 true（Whisper 不会把
     * 自己上一轮的解码结果当上下文，那是长会话复读的主因）；我们只手工带
     * 一条**有界**的真实定稿尾巴。combined_prompt 是 impl 成员，指针活到
     * whisper_full() 返回，不存在悬垂。
     */
    if (impl->prev_tail[0] != '\0') {
        snprintf(impl->combined_prompt, sizeof(impl->combined_prompt), "%s",
                 impl->initial_prompt);
        if (impl->combined_prompt[0] != '\0') {
            append_utf8(impl->combined_prompt, sizeof(impl->combined_prompt), " ");
        }
        append_utf8(impl->combined_prompt, sizeof(impl->combined_prompt),
                    impl->prev_tail);
        params.initial_prompt = impl->combined_prompt;
    } else {
        impl->combined_prompt[0] = '\0';
        params.initial_prompt = impl->initial_prompt[0] != '\0' ? impl->initial_prompt
                                                                : nullptr;
    }
    params.detect_language  = false;

    /*
     * 动态缩减 audio_ctx：whisper 默认永远算满 30 s（1500 个 encoder token），
     * 但 8 s 短句其实只需要约 1/4 的编码量。按输入时长缩放并留 1 s + 64 token
     * 余量，钳制到 [256, 1500]，同时不超过模型自身允许的最大值。
     *
     * whisper.cpp 的约束：audio_ctx 必须 <= whisper_n_audio_ctx(ctx)（否则 return -5），
     * 0 表示用默认值。encoder 内部会按 2*audio_ctx 个 mel 帧做卷积再 stride 2，
     * 任意 [256, max] 的值都合法（cross-attn KV 另有 GGML_PAD 到 256）。
     */
    {
        const double audio_sec = (double)n_samples_i / (double)WHISPER_SAMPLE_RATE;
        int ctx = (int)((audio_sec + 1.0) / 30.0 * 1500.0) + 64;
        if (ctx < 256) {
            ctx = 256;
        }
        if (ctx > 1500) {
            ctx = 1500;
        }
        const int max_ctx = whisper_n_audio_ctx(impl->ctx);
        if (max_ctx > 0 && ctx > max_ctx) {
            ctx = max_ctx;
        }
        params.audio_ctx = ctx;
        WHISPER_DEBUG("whisper audio_ctx=%d（audio=%.2fs, max=%d）",
                      ctx, audio_sec, max_ctx);
    }

    int rc = whisper_full(impl->ctx, params, audio, n_samples_i);
    if (rc != 0) {
        WHISPER_DEBUG("whisper_full 失败 rc=%d（samples=%d）", rc, n_samples_i);
        return WHISPR_ERR_ENGINE;
    }

    collect_result(impl->ctx, out);

    /* 语种：显式指定时直接回报配置值，自动检测时问 whisper */
    if (impl->language[0] != '\0') {
        snprintf(out->lang, sizeof(out->lang), "%s", impl->language);
    } else {
        int lang_id = whisper_full_lang_id(impl->ctx);
        const char *lang = lang_id >= 0 ? whisper_lang_str(lang_id) : nullptr;
        if (lang != nullptr) {
            snprintf(out->lang, sizeof(out->lang), "%s", lang);
        }
    }
    return WHISPR_OK;
}

void whisper_free_result(whispr_asr_engine_t *self, whispr_asr_result_t *result)
{
    (void)self;
    if (result == nullptr) {
        return;
    }
    free(result->text);
    whispr_asr_result_init(result);
}

void whisper_destroy(whispr_asr_engine_t *self)
{
    if (self == nullptr) {
        return;
    }
    whisper_impl *impl = static_cast<whisper_impl *>(self->impl);
    if (impl != nullptr) {
        if (impl->ctx != nullptr) {
            whisper_free(impl->ctx);    /* 释放模型 + Metal 缓冲 */
            impl->ctx = nullptr;
        }
        impl->inited = false;
        delete impl;
        self->impl = nullptr;
    }
    free(self);
}

} /* namespace */

/* ============================== 测试辅助（纯 C ABI） ============================== */

/*
 * 单测（core/tests/test_v5_pipeline_accuracy.c）用的两枚探针：
 *
 *   1. whispr_whisper_utf8_tail：直接验收“末尾最多 max_bytes 字节的 UTF-8
 *      安全后缀”的边界契约 —— 中文 3 字节 / emoji 4 字节的内容**绝不**从
 *      多字节字符的续字节中间截起；
 *   2. whispr_whisper_prev_tail_len：读当前滚动上文的字节数，用来断言
 *      whisper_configure()（会话切语种 / 换热词）确实把 prev_tail 清空，
 *      不会把上一场会话的尾巴带进下一场。
 *
 * 两者都是纯 C 参数、零 malloc、只读（除 utf8_tail 写调用方缓冲区），
 * 不进入引擎虚表，也不影响 whisper 的正常编码路径。
 */
extern "C" size_t whispr_whisper_utf8_tail(const char *text, char *out,
                                           size_t cap, size_t max_bytes)
{
    /* C 字符串形态的便捷包装：只有这里允许 strlen（单测/诊断用）。 */
    return utf8_tail(text, text != nullptr ? strlen(text) : 0, out, cap,
                     max_bytes);
}

/*
 * 显式长度形态：单测用它验收"非 NUL 结尾的精确长度切片"与"内嵌 NUL 被拒绝"
 * 这两条 R3 契约（whisper_on_final_text 走的就是这条路径）。
 */
extern "C" size_t whispr_whisper_utf8_tail_n(const char *text, size_t in_len,
                                             char *out, size_t cap,
                                             size_t max_bytes)
{
    return utf8_tail(text, in_len, out, cap, max_bytes);
}

extern "C" size_t whispr_whisper_prev_tail_len(const whispr_asr_engine_t *engine)
{
    if (engine == nullptr || engine->impl == nullptr) {
        return 0;
    }
    const whisper_impl *impl = static_cast<const whisper_impl *>(engine->impl);
    return strlen(impl->prev_tail);
}

/* ============================== 工厂 ============================== */

whispr_asr_engine_t *whispr_engine_whisper_create(void)
{
    whispr_asr_engine_t *engine =
        static_cast<whispr_asr_engine_t *>(calloc(1, sizeof(whispr_asr_engine_t)));
    if (engine == nullptr) {
        return nullptr;
    }
    whisper_impl *impl = new (std::nothrow) whisper_impl();
    if (impl == nullptr) {
        free(engine);
        return nullptr;
    }
    engine->name            = "whisper";
    engine->sliding_window  = true;    /* streaming.c 用它切到 1.25 s 滑窗 + Local Agreement */
    engine->word_timestamps = true;
    engine->init            = whisper_init;
    engine->configure       = whisper_configure;
    engine->transcribe      = whisper_transcribe;
    /* V5-3b R1：只有 FINAL 定稿才滚动上文（partial 预览绝不参与） */
    engine->on_final_text   = whisper_on_final_text;
    engine->free_result     = whisper_free_result;
    engine->destroy         = whisper_destroy;
    engine->impl            = impl;
    return engine;
}
