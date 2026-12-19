/*
 * diarizer.c -- CAM++ 声纹提取 + 在线余弦聚类 + *.vec 持久化
 *
 * 详细语义见 core/include/diarizer.h。所有 sherpa 对象严格成对释放：
 *   CreateStream -> ... -> DestroyEmbedding -> DestroyOnlineStream
 *   CreateSpeakerEmbeddingExtractor -> DestroySpeakerEmbeddingExtractor
 */
#include "diarizer.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "sherpa-onnx/c-api/c-api.h"

#define DIAR_DEFAULT_MODEL       "~/.whispr/models/speaker/campplus_zh_en.onnx"
#define DIAR_DEFAULT_VOICEPRINTS "~/.whispr/voiceprints"
#define DIAR_DIM_MAX             4096
#define DIAR_VEC_MAGIC           "WHSPVEC1"
#define DIAR_VEC_MAGIC_LEN       8
#define DIAR_VEC_HEADER_LEN      16
/*
 * 声纹阈值（3D-Speaker CAM++ / 16 kHz 中文会议实测标定）：
 *   - 建立新簇至少需要 3.0 s 连续语音（含 ASR 静音垫后实际更宽），
 *     避免 1 秒级应答/噪声/语气词把同一人碎成大量 spk 簇；
 *   - 会话簇余弦阈值 0.45：CAM++ 同人跨句常见 0.45~0.85，不同人通常
 *     < 0.35；比旧值 0.55 更不容易把同一人的长独白拆成两簇；
 *   - 短句只归入高置信簇（>= 0.40），否则沿用上一位说话人，绝不新建簇。
 */
#define DIAR_LONG_MIN_SEC        3.0
#define DIAR_SHORT_MARGIN_SEC    0.0
#define DIAR_PRINT_THRESHOLD     0.62
#define DIAR_CLUSTER_THRESHOLD   0.45
#define DIAR_SHORT_THRESHOLD     0.40
#define DIAR_NORM_EPS            1e-6
/* V5-2a：纯声纹比较要求每段至少 0.4 s（6400 样点），更短的片段 CAM++
 * 抽不出稳定嵌入，直接按参数非法拒绝。 */
#define DIAR_COMPARE_MIN_SEC     0.4

typedef struct {
    char   id[16];
    char   label[WHISPR_DIARIZER_LABEL_MAX];
    float *centroid;         /* dim 个 float，L2 归一化 */
    size_t count;
    bool   enrolled;
} cluster_t;

typedef struct {
    char   label[WHISPR_DIARIZER_LABEL_MAX];
    float *vec;              /* dim 个 float，L2 归一化 */
} voiceprint_t;

struct whispr_diarizer {
    const SherpaOnnxSpeakerEmbeddingExtractor *extractor;
    int    dim;
    char   model_path[WHISPR_PATH_MAX];
    char   voiceprints_dir[WHISPR_PATH_MAX];

    pthread_mutex_t lock;
    bool            lock_inited;

    cluster_t clusters[WHISPR_DIARIZER_MAX_SPEAKERS];
    size_t    cluster_count;
    unsigned  next_spk;
    char      last_speaker[WHISPR_DIARIZER_LABEL_MAX];

    voiceprint_t *prints;
    size_t        print_count;
    size_t        print_cap;

    float        *emb_scratch; /* dim floats，identify 复用 */
    /* V5-2a：纯比较的第二个嵌入缓冲（与 emb_scratch 同尺寸）。
     * 独立于会话状态，避免 compare 与 identify 争用同一块 scratch。 */
    float        *emb_scratch_b;
    unsigned long tmp_counter;
};

/* ============================== 工具 ============================== */

static bool normalize_vec(float *v, int dim)
{
    if (v == NULL || dim <= 0) {
        return false;
    }
    double sum = 0.0;
    for (int i = 0; i < dim; i++) {
        sum += (double)v[i] * (double)v[i];
    }
    double norm = sqrt(sum);
    if (!(norm > DIAR_NORM_EPS)) {
        return false;
    }
    float inv = (float)(1.0 / norm);
    for (int i = 0; i < dim; i++) {
        v[i] *= inv;
    }
    return true;
}

static double cosine_dot(const float *a, const float *b, int dim)
{
    if (a == NULL || b == NULL || dim <= 0) {
        return -1.0;
    }
    double sum = 0.0;
    for (int i = 0; i < dim; i++) {
        sum += (double)a[i] * (double)b[i];
    }
    if (sum > 1.0) {
        sum = 1.0;
    } else if (sum < -1.0) {
        sum = -1.0;
    }
    return sum;
}

/* 严格校验用于文件名/显示名的用户输入 */
static bool valid_user_name(const char *s, size_t max_bytes)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    size_t len = strlen(s);
    if (len == 0 || len >= max_bytes) {
        return false;
    }
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) {
        return false;
    }
    if (strstr(s, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '/' || c == '\\') {
            return false;
        }
        if (c < 0x20 || c == 0x7f) {
            return false;
        }
    }
    return true;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        src = "";
    }
    snprintf(dst, cap, "%s", src);
}

static bool mkdir_p_0700(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }

    size_t len = strlen(path);
    if (len >= WHISPR_PATH_MAX) {
        return false;
    }
    char tmp[WHISPR_PATH_MAX];
    memcpy(tmp, path, len + 1);
    /* 去掉尾部斜杠（根目录除外） */
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }

    for (size_t i = 1; i < len; i++) {
        if (tmp[i] != '/') {
            continue;
        }
        tmp[i] = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
            return false;
        }
        tmp[i] = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ============================== 持久化声纹 ============================== */

static void prints_clear_locked(whispr_diarizer_t *d)
{
    for (size_t i = 0; i < d->print_count; i++) {
        free(d->prints[i].vec);
    }
    free(d->prints);
    d->prints      = NULL;
    d->print_count = 0;
    d->print_cap   = 0;
}

static bool print_upsert_locked(whispr_diarizer_t *d, const char *label,
                                const float *vec)
{
    for (size_t i = 0; i < d->print_count; i++) {
        if (strcmp(d->prints[i].label, label) == 0) {
            memcpy(d->prints[i].vec, vec, (size_t)d->dim * sizeof(float));
            return true;
        }
    }
    if (d->print_count == d->print_cap) {
        size_t cap = d->print_cap == 0 ? 4 : d->print_cap * 2;
        voiceprint_t *grown = (voiceprint_t *)realloc(
            d->prints, cap * sizeof(voiceprint_t));
        if (grown == NULL) {
            return false;
        }
        memset(grown + d->print_cap, 0,
               (cap - d->print_cap) * sizeof(voiceprint_t));
        d->prints    = grown;
        d->print_cap = cap;
    }
    float *copy = (float *)malloc((size_t)d->dim * sizeof(float));
    if (copy == NULL) {
        return false;
    }
    memcpy(copy, vec, (size_t)d->dim * sizeof(float));
    snprintf(d->prints[d->print_count].label,
             sizeof(d->prints[d->print_count].label), "%s", label);
    d->prints[d->print_count].vec = copy;
    d->print_count++;
    return true;
}

static uint32_t rd_u32_le(const unsigned char *p)
{
    return (uint32_t)p[0]
           | ((uint32_t)p[1] << 8)
           | ((uint32_t)p[2] << 16)
           | ((uint32_t)p[3] << 24);
}

static void wr_u32_le(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)((v >> 16) & 0xFFu);
    p[3] = (unsigned char)((v >> 24) & 0xFFu);
}

/* 读取单个 .vec；损坏/不匹配静默跳过（不阻断会话） */
static bool load_one_print(whispr_diarizer_t *d, const char *path,
                           const char *filename)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    unsigned char header[DIAR_VEC_HEADER_LEN];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)
        || memcmp(header, DIAR_VEC_MAGIC, DIAR_VEC_MAGIC_LEN) != 0) {
        fclose(f);
        return false;
    }
    uint32_t dim       = rd_u32_le(header + 8);
    uint32_t label_len = rd_u32_le(header + 12);
    if (dim != (uint32_t)d->dim || dim == 0 || dim > DIAR_DIM_MAX
        || label_len == 0 || label_len >= WHISPR_DIARIZER_LABEL_MAX) {
        fclose(f);
        return false;
    }
    char label[WHISPR_DIARIZER_LABEL_MAX];
    if (fread(label, 1, label_len, f) != label_len) {
        fclose(f);
        return false;
    }
    label[label_len] = '\0';
    if (!valid_user_name(label, sizeof(label))) {
        /* 兼容只含安全文件名的旧文件：退回文件名（去掉 .vec） */
        char base[WHISPR_DIARIZER_LABEL_MAX];
        copy_str(base, sizeof(base), filename);
        char *dot = strrchr(base, '.');
        if (dot != NULL) {
            *dot = '\0';
        }
        if (!valid_user_name(base, sizeof(base))) {
            fclose(f);
            return false;
        }
        copy_str(label, sizeof(label), base);
    }

    size_t nfloats = (size_t)d->dim;
    float *vec = (float *)malloc(nfloats * sizeof(float));
    if (vec == NULL) {
        fclose(f);
        return false;
    }
    if (fread(vec, sizeof(float), nfloats, f) != nfloats) {
        free(vec);
        fclose(f);
        return false;
    }
    /* 文件尾部不应有额外数据（防止损坏/截断拼接） */
    int extra = fgetc(f);
    fclose(f);
    if (extra != EOF || !normalize_vec(vec, d->dim)) {
        free(vec);
        return false;
    }
    bool ok = print_upsert_locked(d, label, vec);
    free(vec);
    return ok;
}

static void load_prints_locked(whispr_diarizer_t *d)
{
    prints_clear_locked(d);
    DIR *dir = opendir(d->voiceprints_dir);
    if (dir == NULL) {
        return;     /* 目录不存在 = 尚无注册声纹，正常 */
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        if (len <= 4 || strcmp(name + len - 4, ".vec") != 0) {
            continue;
        }
        char path[WHISPR_PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", d->voiceprints_dir, name);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            continue;
        }
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        (void)load_one_print(d, path, name);
    }
    closedir(dir);
}

static bool write_all_fd(int fd, const void *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool persist_vector(whispr_diarizer_t *d, const char *save_name,
                           const float *vec, char *out_path, size_t out_cap)
{
    if (!mkdir_p_0700(d->voiceprints_dir)) {
        return false;
    }
    char final_path[WHISPR_PATH_MAX];
    int fn = snprintf(final_path, sizeof(final_path), "%s/%s.vec",
                      d->voiceprints_dir, save_name);
    if (fn <= 0 || (size_t)fn >= sizeof(final_path)) {
        return false;
    }

    char tmp_path[WHISPR_PATH_MAX];
    int tn = -1;
    for (int attempt = 0; attempt < 32; attempt++) {
        d->tmp_counter++;
        tn = snprintf(tmp_path, sizeof(tmp_path), "%s/.tmp-%ld-%lu.vec",
                      d->voiceprints_dir, (long)getpid(), d->tmp_counter);
        if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
            return false;
        }
        int probe = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (probe >= 0) {
            int fd = probe;
            bool ok = true;
            if (fchmod(fd, 0600) != 0) {
                ok = false;
            }
            unsigned char header[DIAR_VEC_HEADER_LEN];
            memset(header, 0, sizeof(header));
            memcpy(header, DIAR_VEC_MAGIC, DIAR_VEC_MAGIC_LEN);
            wr_u32_le(header + 8, (uint32_t)d->dim);
            uint32_t label_len = (uint32_t)strlen(save_name);
            wr_u32_le(header + 12, label_len);
            if (ok) {
                ok = write_all_fd(fd, header, sizeof(header))
                     && write_all_fd(fd, save_name, label_len)
                     && write_all_fd(fd, vec,
                                     (size_t)d->dim * sizeof(float));
            }
            if (ok && fsync(fd) != 0) {
                ok = false;
            }
            if (close(fd) != 0) {
                ok = false;
            }
            if (!ok) {
                (void)unlink(tmp_path);
                return false;
            }
            if (rename(tmp_path, final_path) != 0) {
                (void)unlink(tmp_path);
                return false;
            }
            /* 目录项变化也落盘，断电后不出现半注册状态 */
            int dfd = open(d->voiceprints_dir, O_RDONLY);
            if (dfd >= 0) {
                (void)fsync(dfd);
                (void)close(dfd);
            }
            if (out_path != NULL && out_cap > 0) {
                copy_str(out_path, out_cap, final_path);
            }
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    return false;
}

/* ============================== 簇管理 ============================== */

static int find_cluster_locked(const whispr_diarizer_t *d, const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return -1;
    }
    for (size_t i = 0; i < d->cluster_count; i++) {
        if (strcmp(d->clusters[i].id, key) == 0
            || strcmp(d->clusters[i].label, key) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool has_me_cluster_locked(const whispr_diarizer_t *d)
{
    for (size_t i = 0; i < d->cluster_count; i++) {
        if (strcmp(d->clusters[i].id, "me") == 0
            || strcmp(d->clusters[i].label, "me") == 0) {
            return true;
        }
    }
    return false;
}

static bool is_auto_spk_label(const char *s)
{
    if (s == NULL || strncmp(s, "spk", 3) != 0 || s[3] == '\0') {
        return false;
    }
    for (size_t i = 3; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

static void make_spk_id_locked(whispr_diarizer_t *d, char *out, size_t cap)
{
    for (;;) {
        unsigned n = d->next_spk++;
        if (n == 0) {
            continue;
        }
        char candidate[16];
        snprintf(candidate, sizeof(candidate), "spk%u", n);
        if (find_cluster_locked(d, candidate) < 0) {
            copy_str(out, cap, candidate);
            return;
        }
    }
}

static int create_cluster_locked(whispr_diarizer_t *d, const char *id,
                                 const char *label, const float *vec,
                                 bool enrolled)
{
    if (d->cluster_count >= WHISPR_DIARIZER_MAX_SPEAKERS) {
        return -1;
    }
    float *centroid = (float *)malloc((size_t)d->dim * sizeof(float));
    if (centroid == NULL) {
        return -1;
    }
    memcpy(centroid, vec, (size_t)d->dim * sizeof(float));
    (void)normalize_vec(centroid, d->dim);
    cluster_t *c = &d->clusters[d->cluster_count];
    memset(c, 0, sizeof(*c));
    copy_str(c->id, sizeof(c->id), id);
    copy_str(c->label, sizeof(c->label), label);
    c->centroid = centroid;
    c->count    = 1;
    c->enrolled = enrolled;
    return (int)d->cluster_count++;
}

static void update_centroid_locked(whispr_diarizer_t *d, int ci,
                                   const float *vec, bool ema)
{
    if (ci < 0 || (size_t)ci >= d->cluster_count || vec == NULL) {
        return;
    }
    cluster_t *c = &d->clusters[ci];
    if (!ema) {
        return;
    }
    for (int i = 0; i < d->dim; i++) {
        c->centroid[i] = 0.8f * c->centroid[i] + 0.2f * vec[i];
    }
    if (!normalize_vec(c->centroid, d->dim)) {
        memcpy(c->centroid, vec, (size_t)d->dim * sizeof(float));
    }
}

static void maybe_promote_me_locked(whispr_diarizer_t *d, int ci,
                                    bool mic_dominant_hint)
{
    if (!mic_dominant_hint || ci < 0 || (size_t)ci >= d->cluster_count) {
        return;
    }
    if (has_me_cluster_locked(d)) {
        return;
    }
    cluster_t *c = &d->clusters[ci];
    if (c->enrolled) {
        return;
    }
    if (!is_auto_spk_label(c->label)) {
        return;
    }
    copy_str(c->label, sizeof(c->label), "me");
}

static int best_cluster_locked(const whispr_diarizer_t *d, const float *vec,
                               double *out_cos)
{
    int best = -1;
    double best_cos = -1.0;
    for (size_t i = 0; i < d->cluster_count; i++) {
        double c = cosine_dot(d->clusters[i].centroid, vec, d->dim);
        if (c > best_cos) {
            best_cos = c;
            best = (int)i;
        }
    }
    if (out_cos != NULL) {
        *out_cos = best_cos;
    }
    return best;
}

static int best_print_locked(const whispr_diarizer_t *d, const float *vec,
                             double *out_cos)
{
    int best = -1;
    double best_cos = -1.0;
    for (size_t i = 0; i < d->print_count; i++) {
        double c = cosine_dot(d->prints[i].vec, vec, d->dim);
        if (c > best_cos) {
            best_cos = c;
            best = (int)i;
        }
    }
    if (out_cos != NULL) {
        *out_cos = best_cos;
    }
    return best;
}

/* ============================== 生命周期 ============================== */

static void destroy_clusters_locked(whispr_diarizer_t *d)
{
    for (size_t i = 0; i < d->cluster_count; i++) {
        free(d->clusters[i].centroid);
        d->clusters[i].centroid = NULL;
    }
    d->cluster_count = 0;
    d->next_spk      = 1;
    d->last_speaker[0] = '\0';
}

whispr_diarizer_t *whispr_diarizer_create(const char *model_path,
                                          const char *voiceprints_dir)
{
    const char *model_src = (model_path != NULL && model_path[0] != '\0')
                              ? model_path
                              : DIAR_DEFAULT_MODEL;
    const char *dir_src   = (voiceprints_dir != NULL && voiceprints_dir[0] != '\0')
                              ? voiceprints_dir
                              : DIAR_DEFAULT_VOICEPRINTS;

    char model_expanded[WHISPR_PATH_MAX];
    if (whispr_expand_path(model_src, model_expanded,
                           sizeof(model_expanded)) != WHISPR_OK) {
        return NULL;
    }
    if (access(model_expanded, R_OK) != 0) {
        return NULL;
    }

    char dir_expanded[WHISPR_PATH_MAX];
    if (whispr_expand_path(dir_src, dir_expanded,
                           sizeof(dir_expanded)) != WHISPR_OK) {
        return NULL;
    }

    SherpaOnnxSpeakerEmbeddingExtractorConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.model       = model_expanded;
    cfg.num_threads = 2;
    cfg.debug       = 0;
    cfg.provider    = "cpu";

    const SherpaOnnxSpeakerEmbeddingExtractor *ex =
        SherpaOnnxCreateSpeakerEmbeddingExtractor(&cfg);
    if (ex == NULL) {
        return NULL;
    }
    int dim = SherpaOnnxSpeakerEmbeddingExtractorDim(ex);
    if (dim <= 0 || dim > DIAR_DIM_MAX) {
        SherpaOnnxDestroySpeakerEmbeddingExtractor(ex);
        return NULL;
    }

    whispr_diarizer_t *d = (whispr_diarizer_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        SherpaOnnxDestroySpeakerEmbeddingExtractor(ex);
        return NULL;
    }
    d->extractor = ex;
    d->dim       = dim;
    copy_str(d->model_path, sizeof(d->model_path), model_expanded);
    copy_str(d->voiceprints_dir, sizeof(d->voiceprints_dir), dir_expanded);
    d->next_spk  = 1;
    if (pthread_mutex_init(&d->lock, NULL) != 0) {
        free(d);
        SherpaOnnxDestroySpeakerEmbeddingExtractor(ex);
        return NULL;
    }
    d->lock_inited = true;
    d->emb_scratch = (float *)calloc((size_t)dim, sizeof(float));
    if (d->emb_scratch == NULL) {
        pthread_mutex_destroy(&d->lock);
        free(d);
        SherpaOnnxDestroySpeakerEmbeddingExtractor(ex);
        return NULL;
    }
    d->emb_scratch_b = (float *)calloc((size_t)dim, sizeof(float));
    if (d->emb_scratch_b == NULL) {
        free(d->emb_scratch);
        pthread_mutex_destroy(&d->lock);
        free(d);
        SherpaOnnxDestroySpeakerEmbeddingExtractor(ex);
        return NULL;
    }

    pthread_mutex_lock(&d->lock);
    load_prints_locked(d);
    pthread_mutex_unlock(&d->lock);
    return d;
}

void whispr_diarizer_destroy(whispr_diarizer_t *d)
{
    if (d == NULL) {
        return;
    }
    if (d->lock_inited) {
        pthread_mutex_lock(&d->lock);
        destroy_clusters_locked(d);
        prints_clear_locked(d);
        pthread_mutex_unlock(&d->lock);
    }
    free(d->emb_scratch);
    free(d->emb_scratch_b);
    if (d->extractor != NULL) {
        SherpaOnnxDestroySpeakerEmbeddingExtractor(d->extractor);
        d->extractor = NULL;
    }
    if (d->lock_inited) {
        pthread_mutex_destroy(&d->lock);
        d->lock_inited = false;
    }
    free(d);
}

whispr_error_t whispr_diarizer_reset_session(whispr_diarizer_t *d)
{
    if (d == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&d->lock);
    destroy_clusters_locked(d);
    load_prints_locked(d);
    pthread_mutex_unlock(&d->lock);
    return WHISPR_OK;
}

/* ============================== 声纹提取 ============================== */

static whispr_error_t extract_embedding_locked(whispr_diarizer_t *d,
                                               const float *samples,
                                               size_t n_samples,
                                               int sample_rate,
                                               float *out_vec)
{
    if (d->extractor == NULL || samples == NULL || n_samples == 0
        || n_samples > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }

    const SherpaOnnxOnlineStream *stream =
        SherpaOnnxSpeakerEmbeddingExtractorCreateStream(d->extractor);
    if (stream == NULL) {
        return WHISPR_ERR_ENGINE;
    }

    SherpaOnnxOnlineStreamAcceptWaveform(stream, sample_rate, samples,
                                         (int32_t)n_samples);
    SherpaOnnxOnlineStreamInputFinished(stream);
    if (!SherpaOnnxSpeakerEmbeddingExtractorIsReady(d->extractor, stream)) {
        SherpaOnnxDestroyOnlineStream(stream);
        return WHISPR_ERR_ENGINE;
    }
    const float *emb =
        SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding(d->extractor, stream);
    if (emb == NULL) {
        SherpaOnnxDestroyOnlineStream(stream);
        return WHISPR_ERR_ENGINE;
    }
    memcpy(out_vec, emb, (size_t)d->dim * sizeof(float));
    SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding(emb);
    SherpaOnnxDestroyOnlineStream(stream);

    if (!normalize_vec(out_vec, d->dim)) {
        return WHISPR_ERR_ENGINE;
    }
    return WHISPR_OK;
}

static void write_out_label(char *out, size_t cap, const char *label)
{
    if (out != NULL && cap > 0) {
        copy_str(out, cap, label != NULL ? label : "");
    }
}

/* ============================== 识别聚类 ============================== */

whispr_error_t whispr_diarizer_identify(whispr_diarizer_t *d,
                                        const float *samples, size_t n_samples,
                                        int sample_rate, bool mic_dominant_hint,
                                        char *out_label, size_t out_cap)
{
    if (d == NULL || out_label == NULL || out_cap == 0 || samples == NULL
        || n_samples == 0 || sample_rate != WHISPR_SAMPLE_RATE) {
        if (out_label != NULL && out_cap > 0) {
            out_label[0] = '\0';
        }
        return WHISPR_ERR_INVALID_ARG;
    }
    out_label[0] = '\0';

    pthread_mutex_lock(&d->lock);

    const char *fallback = NULL;
    if (d->last_speaker[0] != '\0') {
        int ci = find_cluster_locked(d, d->last_speaker);
        fallback = ci >= 0 ? d->clusters[ci].label : d->last_speaker;
    } else {
        fallback = mic_dominant_hint ? "me" : "spk1";
    }

    double dur_sec = (double)n_samples / (double)sample_rate;

    whispr_error_t erc = extract_embedding_locked(d, samples, n_samples,
                                                   sample_rate, d->emb_scratch);
    if (erc != WHISPR_OK) {
        /* 短片段在特征提取器尚未 ready 时并非错误：按短句规则回退 */
        if (dur_sec < DIAR_LONG_MIN_SEC) {
            if (d->last_speaker[0] == '\0') {
                copy_str(d->last_speaker, sizeof(d->last_speaker), fallback);
            }
            write_out_label(out_label, out_cap, fallback);
            pthread_mutex_unlock(&d->lock);
            return WHISPR_OK;
        }
        write_out_label(out_label, out_cap, fallback);
        pthread_mutex_unlock(&d->lock);
        return WHISPR_OK;
    }

    const float *emb = d->emb_scratch;

    if (dur_sec >= DIAR_LONG_MIN_SEC) {
        /* 1) 先匹配持久化命名声纹（最高余弦 >= 0.62 直接命中注册人名） */
        double pcos = -1.0;
        int pi = best_print_locked(d, emb, &pcos);
        if (pi >= 0 && pcos >= DIAR_PRINT_THRESHOLD) {
            const char *name = d->prints[pi].label;
            int ci = find_cluster_locked(d, name);
            if (ci >= 0) {
                cluster_t *c = &d->clusters[ci];
                copy_str(c->label, sizeof(c->label), name);
                c->count++;
                c->enrolled = true;
                update_centroid_locked(d, ci, emb, true);
            } else if (d->cluster_count < WHISPR_DIARIZER_MAX_SPEAKERS) {
                char id[16];
                if (strcmp(name, "me") == 0) {
                    copy_str(id, sizeof(id), "me");
                } else {
                    make_spk_id_locked(d, id, sizeof(id));
                }
                ci = create_cluster_locked(d, id, name, emb, true);
            } else {
                /* 16 簇已满：把最相似的会话簇同步成该注册人名 */
                double bcos = -1.0;
                int bi = best_cluster_locked(d, emb, &bcos);
                if (bi >= 0) {
                    cluster_t *c = &d->clusters[bi];
                    copy_str(c->label, sizeof(c->label), name);
                    c->count++;
                    c->enrolled = true;
                    update_centroid_locked(d, bi, emb, true);
                }
            }
            copy_str(d->last_speaker, sizeof(d->last_speaker), name);
            write_out_label(out_label, out_cap, name);
            pthread_mutex_unlock(&d->lock);
            return WHISPR_OK;
        }

        /* 2) 比对当前会话簇 */
        double bcos = -1.0;
        int bi = best_cluster_locked(d, emb, &bcos);
        if (bi >= 0 && bcos >= DIAR_CLUSTER_THRESHOLD) {
            d->clusters[bi].count++;
            update_centroid_locked(d, bi, emb, true);
            maybe_promote_me_locked(d, bi, mic_dominant_hint);
            const char *label = d->clusters[bi].label;
            copy_str(d->last_speaker, sizeof(d->last_speaker), label);
            write_out_label(out_label, out_cap, label);
            pthread_mutex_unlock(&d->lock);
            return WHISPR_OK;
        }

        if (d->cluster_count < WHISPR_DIARIZER_MAX_SPEAKERS) {
            char id[16];
            if (mic_dominant_hint && !has_me_cluster_locked(d)) {
                copy_str(id, sizeof(id), "me");
                (void)create_cluster_locked(d, id, "me", emb, false);
            } else {
                make_spk_id_locked(d, id, sizeof(id));
                (void)create_cluster_locked(d, id, id, emb, false);
            }
            if (d->cluster_count > 0) {
                const char *label =
                    d->clusters[d->cluster_count - 1].label;
                copy_str(d->last_speaker, sizeof(d->last_speaker), label);
                write_out_label(out_label, out_cap, label);
            } else {
                write_out_label(out_label, out_cap, fallback);
            }
        } else {
            /* 满 16 簇：归入最佳簇（即便相似度低于建簇门限） */
            if (bi >= 0) {
                d->clusters[bi].count++;
                maybe_promote_me_locked(d, bi, mic_dominant_hint);
                const char *label = d->clusters[bi].label;
                copy_str(d->last_speaker, sizeof(d->last_speaker), label);
                write_out_label(out_label, out_cap, label);
            } else {
                write_out_label(out_label, out_cap, fallback);
            }
        }
        pthread_mutex_unlock(&d->lock);
        return WHISPR_OK;
    }

    /* ---- 短句（dur_sec < 3.0s）：绝不新建簇 ---- */
    double bcos = -1.0;
    int bi = best_cluster_locked(d, emb, &bcos);
    if (bi >= 0 && bcos >= DIAR_SHORT_THRESHOLD) {
        d->clusters[bi].count++;
        const char *label = d->clusters[bi].label;
        copy_str(d->last_speaker, sizeof(d->last_speaker), label);
        write_out_label(out_label, out_cap, label);
        pthread_mutex_unlock(&d->lock);
        return WHISPR_OK;
    }

    int ci = d->last_speaker[0] != '\0'
                 ? find_cluster_locked(d, d->last_speaker)
                 : -1;
    if (ci >= 0) {
        d->clusters[ci].count++;
        const char *label = d->clusters[ci].label;
        copy_str(d->last_speaker, sizeof(d->last_speaker), label);
        write_out_label(out_label, out_cap, label);
    } else {
        const char *fb = d->last_speaker[0] != '\0'
                             ? d->last_speaker
                             : (mic_dominant_hint ? "me" : "spk1");
        if (d->last_speaker[0] == '\0') {
            copy_str(d->last_speaker, sizeof(d->last_speaker), fb);
        }
        write_out_label(out_label, out_cap, fb);
    }
    pthread_mutex_unlock(&d->lock);
    return WHISPR_OK;
}

/* ============================== 改名 / 注册 / 列表 ============================== */

/*
 * 纯声纹比较（V5-2a）。不碰任何会话簇 / 计数 / last_speaker：只借用两次
 * extract_embedding_locked（它本身也只操作 extractor 与传入的 out_vec），
 * 结果写进专用的 emb_scratch / emb_scratch_b。
 */
whispr_error_t whispr_diarizer_compare_segments(whispr_diarizer_t *d,
                                                const float *seg_a, size_t n_a,
                                                const float *seg_b, size_t n_b,
                                                int sample_rate,
                                                float *out_cosine)
{
    if (out_cosine != NULL) {
        *out_cosine = 0.0f;
    }
    if (d == NULL || seg_a == NULL || seg_b == NULL || out_cosine == NULL
        || sample_rate != WHISPR_SAMPLE_RATE) {
        return WHISPR_ERR_INVALID_ARG;
    }
    const size_t min_samples =
        (size_t)(DIAR_COMPARE_MIN_SEC * (double)WHISPR_SAMPLE_RATE);
    if (n_a < min_samples || n_b < min_samples
        || n_a > (size_t)INT32_MAX || n_b > (size_t)INT32_MAX) {
        return WHISPR_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&d->lock);
    whispr_error_t erc = extract_embedding_locked(d, seg_a, n_a, sample_rate,
                                                  d->emb_scratch);
    if (erc == WHISPR_OK) {
        erc = extract_embedding_locked(d, seg_b, n_b, sample_rate,
                                       d->emb_scratch_b);
    }
    double cos = 0.0;
    if (erc == WHISPR_OK) {
        cos = cosine_dot(d->emb_scratch, d->emb_scratch_b, d->dim);
    }
    pthread_mutex_unlock(&d->lock);

    if (erc != WHISPR_OK) {
        return WHISPR_ERR_ENGINE;
    }
    if (cos > 1.0) {
        cos = 1.0;
    } else if (cos < -1.0) {
        cos = -1.0;
    }
    *out_cosine = (float)cos;
    return WHISPR_OK;
}

whispr_error_t whispr_diarizer_rename(whispr_diarizer_t *d,
                                      const char *old_label,
                                      const char *new_label)
{
    if (d == NULL || old_label == NULL || old_label[0] == '\0'
        || !valid_user_name(new_label, WHISPR_DIARIZER_LABEL_MAX)) {
        return WHISPR_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&d->lock);
    int ci = find_cluster_locked(d, old_label);
    if (ci < 0) {
        pthread_mutex_unlock(&d->lock);
        return WHISPR_ERR_NOT_FOUND;
    }
    cluster_t *c = &d->clusters[ci];
    char old_cluster_label[WHISPR_DIARIZER_LABEL_MAX];
    copy_str(old_cluster_label, sizeof(old_cluster_label), c->label);

    /* 若已有另一簇使用新名字，避免会话内出现重名混淆：拒绝 */
    for (size_t i = 0; i < d->cluster_count; i++) {
        if ((int)i == ci) {
            continue;
        }
        if (strcmp(d->clusters[i].label, new_label) == 0
            || strcmp(d->clusters[i].id, new_label) == 0) {
            pthread_mutex_unlock(&d->lock);
            return WHISPR_ERR_INVALID_ARG;
        }
    }

    copy_str(c->label, sizeof(c->label), new_label);
    if (d->last_speaker[0] == '\0'
        || strcmp(d->last_speaker, old_cluster_label) == 0
        || strcmp(d->last_speaker, old_label) == 0
        || strcmp(d->last_speaker, c->id) == 0) {
        copy_str(d->last_speaker, sizeof(d->last_speaker), new_label);
    }
    /* 如果该簇已注册过同名旧声纹，内存注册表标签同步改名（磁盘文件保留，
     * 不因改名发生隐式删除/覆盖）。 */
    for (size_t i = 0; i < d->print_count; i++) {
        if (strcmp(d->prints[i].label, old_cluster_label) == 0) {
            copy_str(d->prints[i].label, sizeof(d->prints[i].label),
                     new_label);
            break;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return WHISPR_OK;
}

whispr_error_t whispr_diarizer_enroll(whispr_diarizer_t *d,
                                      const char *speaker_label,
                                      const char *save_name,
                                      char *out_path, size_t out_cap)
{
    if (out_path != NULL && out_cap > 0) {
        out_path[0] = '\0';
    }
    if (d == NULL || speaker_label == NULL || speaker_label[0] == '\0'
        || !valid_user_name(save_name, WHISPR_DIARIZER_LABEL_MAX)) {
        return WHISPR_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&d->lock);
    int ci = find_cluster_locked(d, speaker_label);
    if (ci < 0) {
        pthread_mutex_unlock(&d->lock);
        return WHISPR_ERR_NOT_FOUND;
    }
    cluster_t *c = &d->clusters[ci];
    if (!persist_vector(d, save_name, c->centroid, out_path, out_cap)) {
        pthread_mutex_unlock(&d->lock);
        return WHISPR_ERR_INTERNAL;
    }
    char old_label[WHISPR_DIARIZER_LABEL_MAX];
    copy_str(old_label, sizeof(old_label), c->label);
    copy_str(c->label, sizeof(c->label), save_name);
    c->enrolled = true;
    if (d->last_speaker[0] == '\0'
        || strcmp(d->last_speaker, old_label) == 0
        || strcmp(d->last_speaker, c->id) == 0
        || strcmp(d->last_speaker, speaker_label) == 0) {
        copy_str(d->last_speaker, sizeof(d->last_speaker), save_name);
    }
    if (!print_upsert_locked(d, save_name, c->centroid)) {
        /* 文件已写入，内存注册表加载失败按 OOM 报错 */
        pthread_mutex_unlock(&d->lock);
        return WHISPR_ERR_OOM;
    }
    pthread_mutex_unlock(&d->lock);
    return WHISPR_OK;
}

size_t whispr_diarizer_list(const whispr_diarizer_t *d,
                            whispr_diarizer_speaker_t *out_items,
                            size_t max_items)
{
    if (d == NULL || out_items == NULL || max_items == 0) {
        return 0;
    }
    whispr_diarizer_t *mut = (whispr_diarizer_t *)d;
    pthread_mutex_lock(&mut->lock);
    size_t n = mut->cluster_count < max_items ? mut->cluster_count : max_items;
    for (size_t i = 0; i < n; i++) {
        memset(&out_items[i], 0, sizeof(out_items[i]));
        copy_str(out_items[i].id, sizeof(out_items[i].id),
                 mut->clusters[i].id);
        copy_str(out_items[i].label, sizeof(out_items[i].label),
                 mut->clusters[i].label);
        out_items[i].count    = mut->clusters[i].count;
        out_items[i].enrolled = mut->clusters[i].enrolled;
    }
    pthread_mutex_unlock(&mut->lock);
    return n;
}
