/*
 * test_v2_diarizer.c -- V2-4 CAM++ 声纹识别 / 在线聚类 / 改名 / 持久化单测
 *
 * 加载真实 ~/.whispr/models/speaker/campplus_zh_en.onnx，使用临时
 * voiceprints_dir（结束清理，避免污染宿主 ~/.whispr/voiceprints）：
 *   1. 对真实会议录音 ~/.whispr/audio/20261215_102114.wav 抽片段验证：
 *      同一人重复片段归入同一簇、计数递增；
 *   2. 短于 0.8s 的极短片段绝不新建簇（空会话下 list 仍为 0）；
 *   3. rename（按 id / 改名后的 label）生效且后续 identify 返回新 label；
 *   4. enroll 落盘（路径/权限/内容）后，销毁旧实例，新建实例从目录加载
 *      注册声纹并对同一片段直接输出注册人名；
 *   5. 非法文件名（../evil、a/b、a\\b、控制字符）被安全拒绝且不产生越界文件；
 *   6. 扫过整段 408s 会议录音的分段样本，稳定提取声纹且簇数有界，ASan 零泄漏。
 *
 * 模型或真实录音缺失时打印 skip，保持离线 CI 友好。
 */
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "diarizer.h"
#include "miniaudio.h"
#include "whispr_types.h"

static int g_failures = 0;
static int g_checks   = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

#define CHECK_EQ_INT(actual, expected)                                         \
    do {                                                                       \
        g_checks++;                                                            \
        long long _a = (long long)(actual);                                    \
        long long _e = (long long)(expected);                                  \
        if (_a != _e) {                                                        \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %lld != %lld (%s)\n",                 \
                    __FILE__, __LINE__, _a, _e, #actual);                      \
        }                                                                      \
    } while (0)

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void default_model_path(char *out, size_t cap)
{
    const char *env = getenv("WHISPR_MODELS_DIR");
    const char *base = (env != NULL && env[0] != '\0') ? env : "~/.whispr/models";
    char raw[WHISPR_PATH_MAX];
    snprintf(raw, sizeof(raw), "%s/speaker/campplus_zh_en.onnx", base);
    if (whispr_expand_path(raw, out, cap) != WHISPR_OK) {
        out[0] = '\0';
    }
}

static void default_audio_path(char *out, size_t cap)
{
    if (whispr_expand_path("~/.whispr/audio/20261215_102114.wav", out, cap)
        != WHISPR_OK) {
        out[0] = '\0';
    }
}

/* 解码真实 WAV 的 [offset_sec, offset_sec + len_sec) 为 16k mono f32 */
static float *decode_wav_slice(const char *wav, double offset_sec, double len_sec,
                               size_t *out_n)
{
    ma_decoder_config dcfg = ma_decoder_config_init(ma_format_f32, WHISPR_CHANNELS,
                                                    WHISPR_SAMPLE_RATE);
    dcfg.resampling.algorithm = ma_resample_algorithm_linear;
    dcfg.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;

    ma_decoder dec;
    if (ma_decoder_init_file(wav, &dcfg, &dec) != MA_SUCCESS) {
        return NULL;
    }
    ma_uint64 skip  = (ma_uint64)(offset_sec * WHISPR_SAMPLE_RATE);
    ma_uint64 total = (ma_uint64)(len_sec * WHISPR_SAMPLE_RATE);
    if (ma_decoder_seek_to_pcm_frame(&dec, skip) != MA_SUCCESS) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    float *buf = (float *)malloc((size_t)total * sizeof(float));
    if (buf == NULL) {
        ma_decoder_uninit(&dec);
        return NULL;
    }
    ma_uint64 got = 0;
    (void)ma_decoder_read_pcm_frames(&dec, buf, total, &got);
    ma_decoder_uninit(&dec);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    *out_n = (size_t)got;
    return buf;
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir != NULL) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0
                    || strcmp(ent->d_name, "..") == 0) {
                    continue;
                }
                char child[WHISPR_PATH_MAX];
                snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
                remove_tree(child);
            }
            closedir(dir);
        }
        (void)rmdir(path);
    } else {
        (void)unlink(path);
    }
}

static bool cd_has_label(const whispr_diarizer_t *d, const char *label,
                         whispr_diarizer_speaker_t *out, size_t max,
                         size_t *count)
{
    whispr_diarizer_speaker_t items[WHISPR_DIARIZER_MAX_SPEAKERS];
    size_t n = whispr_diarizer_list(d, items, WHISPR_DIARIZER_MAX_SPEAKERS);
    if (count != NULL) {
        *count = n;
    }
    for (size_t i = 0; i < n; i++) {
        if (strcmp(items[i].label, label) == 0) {
            if (out != NULL) {
                *out = items[i];
            }
            (void)max;
            return true;
        }
    }
    return false;
}

int main(void)
{
    char model[WHISPR_PATH_MAX];
    default_model_path(model, sizeof(model));
    if (model[0] == '\0' || access(model, R_OK) != 0) {
        printf("skip: 声纹模型 %s 不可用\n", model[0] ? model : "(path error)");
        return 0;
    }
    char wav[WHISPR_PATH_MAX];
    default_audio_path(wav, sizeof(wav));
    if (wav[0] == '\0' || access(wav, R_OK) != 0) {
        printf("skip: 真实会议录音 %s 不可用\n", wav[0] ? wav : "(path error)");
        return 0;
    }

    const char *tmp_base = getenv("TMPDIR");
    if (tmp_base == NULL || tmp_base[0] == '\0') {
        tmp_base = "/tmp";
    }
    char vp_dir[WHISPR_PATH_MAX];
    snprintf(vp_dir, sizeof(vp_dir), "%s/whispr-diar-vp-%ld-XXXXXX",
             tmp_base, (long)getpid());
    if (mkdtemp(vp_dir) == NULL) {
        fprintf(stderr, "FAIL mkdtemp %s: %s\n", vp_dir, strerror(errno));
        return 1;
    }

    whispr_diarizer_t *d = whispr_diarizer_create(NULL, vp_dir);
    CHECK(d != NULL);
    if (d == NULL) {
        remove_tree(vp_dir);
        return 1;
    }

    printf(" [1] CAM++ 聚类 / 短句不建簇 / rename\n");
    /* 抓取一段真实语音（约 3s，跨会议前段） */
    const double seg_off = 150.0;
    const double seg_len = 3.0;
    size_t seg_n = 0;
    float *seg = decode_wav_slice(wav, seg_off, seg_len, &seg_n);
    CHECK(seg != NULL && seg_n > 0);
    if (seg == NULL) {
        whispr_diarizer_destroy(d);
        remove_tree(vp_dir);
        return 1;
    }

    /* 先验证短句（0.4s）：空会话绝不新建簇 */
    size_t short_n = (size_t)(0.4 * WHISPR_SAMPLE_RATE);
    if (short_n > seg_n) {
        short_n = seg_n;
    }
    char label_short[WHISPR_DIARIZER_LABEL_MAX];
    whispr_diarizer_speaker_t items[WHISPR_DIARIZER_MAX_SPEAKERS];
    whispr_error_t rc = whispr_diarizer_identify(
        d, seg, short_n, WHISPR_SAMPLE_RATE, false,
        label_short, sizeof(label_short));
    CHECK_EQ_INT(rc, WHISPR_OK);
    CHECK(label_short[0] != '\0');
    CHECK_EQ_INT(whispr_diarizer_list(d, items, WHISPR_DIARIZER_MAX_SPEAKERS), 0);

    /* 长片段两次：同一人必须归入同一簇且计数递增 */
    char label1[WHISPR_DIARIZER_LABEL_MAX];
    char label2[WHISPR_DIARIZER_LABEL_MAX];
    CHECK_EQ_INT(whispr_diarizer_identify(d, seg, seg_n, WHISPR_SAMPLE_RATE,
                                          false, label1, sizeof(label1)),
                 WHISPR_OK);
    CHECK(label1[0] != '\0');
    size_t n_items = 0;
    whispr_diarizer_speaker_t spk = {0};
    CHECK(cd_has_label(d, label1, &spk, 1, &n_items));
    CHECK_EQ_INT(n_items, 1);
    CHECK_EQ_INT(spk.count, 1);

    CHECK_EQ_INT(whispr_diarizer_identify(d, seg, seg_n, WHISPR_SAMPLE_RATE,
                                          false, label2, sizeof(label2)),
                 WHISPR_OK);
    CHECK(strcmp(label1, label2) == 0);
    CHECK(cd_has_label(d, label1, &spk, 1, NULL));
    CHECK_EQ_INT(spk.count, 2);

    /* 极短片段（<0.8s）绝不新建簇：仍指回上一位说话人 */
    char label_s2[WHISPR_DIARIZER_LABEL_MAX];
    CHECK_EQ_INT(whispr_diarizer_identify(d, seg, short_n, WHISPR_SAMPLE_RATE,
                                          false, label_s2, sizeof(label_s2)),
                 WHISPR_OK);
    CHECK(strcmp(label_s2, label1) == 0);
    CHECK_EQ_INT(whispr_diarizer_list(d, items, WHISPR_DIARIZER_MAX_SPEAKERS), 1);

    /* rename：按 id 改成中文名，再按改名后的 label 改成另一个名字 */
    char rename_a[WHISPR_DIARIZER_LABEL_MAX];
    snprintf(rename_a, sizeof(rename_a), "张总");
    CHECK_EQ_INT(whispr_diarizer_rename(d, label1, rename_a), WHISPR_OK);
    char label_r[WHISPR_DIARIZER_LABEL_MAX];
    CHECK_EQ_INT(whispr_diarizer_identify(d, seg, seg_n, WHISPR_SAMPLE_RATE,
                                          false, label_r, sizeof(label_r)),
                 WHISPR_OK);
    CHECK(strcmp(label_r, rename_a) == 0);
    CHECK(cd_has_label(d, rename_a, &spk, 1, NULL));
    CHECK(strcmp(spk.id, label1) == 0);    /* id 稳定不变 */

    char rename_b[WHISPR_DIARIZER_LABEL_MAX];
    snprintf(rename_b, sizeof(rename_b), "李总");
    CHECK_EQ_INT(whispr_diarizer_rename(d, rename_a, rename_b), WHISPR_OK);
    CHECK_EQ_INT(whispr_diarizer_rename(d, label1, rename_a), WHISPR_OK);

    printf(" [2] enroll 持久化 / 非法文件名拒绝 / 跨实例识别\n");
    char saved_path[WHISPR_PATH_MAX];
    CHECK_EQ_INT(whispr_diarizer_enroll(d, label1, rename_a,
                                        saved_path, sizeof(saved_path)),
                 WHISPR_OK);
    CHECK(saved_path[0] != '\0');
    struct stat st;
    CHECK(stat(saved_path, &st) == 0 && S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);
    CHECK(cd_has_label(d, rename_a, &spk, 1, NULL));
    CHECK(spk.enrolled == true);

    /* 非法文件名必须安全拒绝，且不在目录外/目录内产生文件 */
    const char *bad_names[] = {
        "../evil", "a/b", "a\\b", "..", "bad\nname", "bad\tname", "",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    };
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
        char bad_path[WHISPR_PATH_MAX];
        bad_path[0] = '\0';
        whispr_error_t brc = whispr_diarizer_enroll(d, label1, bad_names[i],
                                                    bad_path, sizeof(bad_path));
        CHECK(brc == WHISPR_ERR_INVALID_ARG);
        CHECK(bad_path[0] == '\0');
    }
    char evil_z[WHISPR_PATH_MAX];
    snprintf(evil_z, sizeof(evil_z), "%s/../evil.vec", vp_dir);
    CHECK(access(evil_z, F_OK) != 0);

    /* 新实例：从 voiceprints_dir 自动加载，同一片段直接命中注册人名 */
    whispr_diarizer_destroy(d);
    d = NULL;
    whispr_diarizer_t *d2 = whispr_diarizer_create(model, vp_dir);
    CHECK(d2 != NULL);
    if (d2 != NULL) {
        char label_new[WHISPR_DIARIZER_LABEL_MAX];
        CHECK_EQ_INT(whispr_diarizer_identify(d2, seg, seg_n, WHISPR_SAMPLE_RATE,
                                              false, label_new,
                                              sizeof(label_new)),
                     WHISPR_OK);
        CHECK(strcmp(label_new, rename_a) == 0);
        whispr_diarizer_speaker_t lspk = {0};
        size_t lcount = 0;
        CHECK(cd_has_label(d2, rename_a, &lspk, 1, &lcount));
        CHECK(lcount >= 1);
        CHECK(lspk.enrolled == true);
        CHECK(lspk.count >= 1);

        /* reset_session 必须清空临时簇并重载注册声纹 */
        CHECK_EQ_INT(whispr_diarizer_reset_session(d2), WHISPR_OK);
        CHECK_EQ_INT(whispr_diarizer_list(d2, items,
                                          WHISPR_DIARIZER_MAX_SPEAKERS),
                     0);
        CHECK_EQ_INT(whispr_diarizer_identify(d2, seg, seg_n, WHISPR_SAMPLE_RATE,
                                              false, label_new,
                                              sizeof(label_new)),
                     WHISPR_OK);
        CHECK(strcmp(label_new, rename_a) == 0);
        whispr_diarizer_destroy(d2);
    }
    d = NULL;

    printf(" [3] 整段会议录音分段扫过（408s，稳定提取且零泄漏）\n");
    whispr_diarizer_t *d3 = whispr_diarizer_create(model, vp_dir);
    CHECK(d3 != NULL);
    if (d3 != NULL) {
        double t0 = now_seconds();
        int chunks = 0;
        int bad_rc = 0;
        int empty_label = 0;
        /* 每 8 秒抽 4 秒，覆盖 0..408s 全部时间轴（约 51 个样本） */
        for (double off = 0.0; off + 4.0 < 408.5; off += 8.0) {
            size_t cn = 0;
            float *chunk = decode_wav_slice(wav, off, 4.0, &cn);
            if (chunk == NULL || cn == 0) {
                free(chunk);
                continue;
            }
            char clabel[WHISPR_DIARIZER_LABEL_MAX];
            whispr_error_t crc = whispr_diarizer_identify(
                d3, chunk, cn, WHISPR_SAMPLE_RATE, false,
                clabel, sizeof(clabel));
            if (crc != WHISPR_OK) {
                bad_rc++;
            }
            if (clabel[0] == '\0') {
                empty_label++;
            }
            free(chunk);
            chunks++;
        }
        double elapsed = now_seconds() - t0;
        size_t total_clusters = whispr_diarizer_list(
            d3, items, WHISPR_DIARIZER_MAX_SPEAKERS);
        printf("  chunks=%d clusters=%zu elapsed=%.2fs\n",
               chunks, total_clusters, elapsed);
        CHECK(chunks >= 40);
        CHECK_EQ_INT(bad_rc, 0);
        CHECK_EQ_INT(empty_label, 0);
        /* 真实多人会议录音必须能分出不止一个说话人簇，且绝不超过上限 */
        CHECK(total_clusters >= 2);
        CHECK(total_clusters <= WHISPR_DIARIZER_MAX_SPEAKERS);
        whispr_diarizer_destroy(d3);
    }

    free(seg);
    remove_tree(vp_dir);

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d/%d checks\n", g_failures, g_checks);
        return 1;
    }
    fprintf(stderr, "OK: %d checks passed\n", g_checks);
    return 0;
}
