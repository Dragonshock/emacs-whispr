/*
 * call_app_match.h -- 「这个进程是不是会议/通话/音视频外放」的**纯**匹配逻辑
 *
 * 背景（V5-3b R2/R3）：main.c 的 session_detect_active_call_audio() 需要在
 * CoreAudio 的进程对象列表里认出「当前正在外放的会议/通话/音视频 App」，
 * 供 Emacs 的 `'auto` 场景决定线上双轨 / 线下远场单麦。
 *
 * 为什么单独抽成一个 header（而不是留在 main.c 里）：
 *   * main.c 是**入口 TU**，只被编进 whisper-core 可执行文件，不进
 *     libwhispr_core；而单测（core/tests/test_*.c）只链接 libwhispr_core。
 *     匹配表留在 main.c 里就**永远无法被单测覆盖**（R2 review 明确要求
 *     "Research/Knowledge 必须返回 false，Arc/Edge/Teams 命中"）。
 *   * 这里的逻辑是零依赖纯函数（只读两个 C 字符串），做成 static inline
 *     后 main.c 与单测各自内联一份，零新编译单元、零 CMake 改动、
 *     单一真相源（不存在"测试里复制一份匹配表"的假测试）。
 *
 * 匹配策略（R2 修复的关键点：**绝不做短词的裸子串匹配**）：
 *   1. bundle_id 走**前缀**匹配（大小写不敏感）：`us.zoom.xos` 能命中，
 *      `com.google.Chrome.helper` 也能命中其所属 App。bundle_id 是跨重启
 *      稳定的唯一标识，比可执行名可靠得多。
 *   2. 没有 bundle_id 的进程（CLI / 非 bundle 可执行文件）走可执行名的
 *      **大小写不敏感精确匹配**（strcasecmp），允许命中注册好的若干变体
 *      （"Microsoft Edge" / "MSTeams" / "Brave Browser" …）。
 *      → 这正是 R2 的缺陷所在：旧实现用 strcasestr 裸子串匹配 "arc"/"edge"/
 *        "teams"，会让「Research」「Knowledge」「Arcade」「Edge Cases」
 *        这类无关进程误命中，把 `'auto` 场景错误地拉进线上双轨模式。
 *   3. NULL / 空串一律 false，不崩、不读野指针。
 */
#ifndef WHISPR_CALL_APP_MATCH_H
#define WHISPR_CALL_APP_MATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>   /* strncasecmp / strcasecmp */

/*
 * 会议 / 通话 / 音视频 App 的 bundle_id 前缀表（大小写不敏感前缀匹配）。
 *
 * 刻意用前缀而不是精确值：同一个 App 的音频往往由 helper 进程输出
 * （`com.google.Chrome.helper`、`com.microsoft.teams2.helper`），
 * 而它们在 CoreAudio 里是独立进程。
 *
 * 浏览器也在列：腾讯会议 Web 版 / Google Meet / Zoom Web 都是浏览器在发声。
 */
static inline bool whispr_call_app_bundle_id_match(const char *bundle_id)
{
    if (bundle_id == NULL || bundle_id[0] == '\0') {
        return false;
    }
    static const char *const kBundlePrefixes[] = {
        "us.zoom.",                    /* Zoom（us.zoom.xos 等） */
        "com.tencent.meeting",         /* 腾讯会议 */
        "com.tencent.tencentmeeting",  /* 腾讯会议（部分版本） */
        "com.tencent.wemeet",          /* WeMeet */
        "com.tencent.voov",            /* VooV Meeting（国际版） */
        "com.tencent.xinwechat",       /* 微信 / WeChat */
        "com.electron.lark",           /* 飞书（国际） */
        "com.larksuite.",              /* 飞书 / Lark 全家桶 */
        "com.bytedance.feishu",        /* 飞书（国内） */
        "com.alibaba.dingtalkmac",     /* 钉钉 Mac */
        "com.alibaba.dingtalk",        /* 钉钉 */
        "com.microsoft.teams",         /* Teams（含 teams2） */
        "com.cisco.webex",             /* WebEx */
        "com.apple.facetime",          /* FaceTime */
        "com.tinyspeck.slackmacgap",   /* Slack */
        "com.hnc.discord",             /* Discord */
        "com.google.chrome",           /* Chrome（含 helper） */
        "com.apple.safari",            /* Safari */
        "org.mozilla.firefox",         /* Firefox（含 Developer Edition） */
        "company.thebrowser.browser",  /* Arc */
        "com.microsoft.edgemac",       /* Microsoft Edge */
        "com.brave.browser",           /* Brave */
        NULL,
    };
    for (size_t i = 0; kBundlePrefixes[i] != NULL; i++) {
        const char *prefix = kBundlePrefixes[i];
        if (strncasecmp(bundle_id, prefix, strlen(prefix)) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * 无 bundle_id 时的可执行名精确匹配表（大小写不敏感 **整串相等**）。
 *
 * 这里绝不能放宽成子串：`Arc` / `Edge` / `Teams` 这类短词一旦做子串匹配，
 * 会命中 Research / Knowledge / Arcade / Edge Cases / Teams Meeting Notes。
 * 需要覆盖的变体就显式列出来（"Microsoft Edge" / "MSTeams" / "ms-teams" …），
 * 宁可多写几条白名单，也不要一条模糊匹配。
 */
static inline bool whispr_call_app_name_match(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    static const char *const kNames[] = {
        /* 会议 / 通话 */
        "zoom", "zoom.us", "zoom workplace",
        "wemeet", "wemeetapp", "tencentmeeting", "\xE8\x85\xBE\xE8\xAE\xAF\xE4\xBC\x9A\xE8\xAE\xAE",
        "voov", "voovmeeting",
        "lark", "larkhelper", "feishu", "\xE9\xA3\x9E\xE4\xB9\xA6",
        "dingtalk", "dingding", "\xE9\x92\x89\xE9\x92\x89",
        "msteams", "ms-teams", "microsoft teams", "teams",
        "webex", "webexmeetings", "webexstart",
        "facetime",
        "slack", "discord",
        "wechat", "weixin", "\xE5\xBE\xAE\xE4\xBF\xA1",
        /* 浏览器（Web 版会议 / 音视频外放） */
        "arc",                                   /* Arc */
        "microsoft edge",                        /* Microsoft Edge */
        "google chrome", "chrome",
        "safari",
        "firefox",
        "brave browser", "brave",
        NULL,
    };
    for (size_t i = 0; kNames[i] != NULL; i++) {
        if (strcasecmp(name, kNames[i]) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * 单一判据：bundle_id 命中 **或** 可执行名精确命中。
 * NULL / 空串两个入参都是安全的（返回 false）。
 */
static inline bool whispr_call_app_match(const char *bundle_id, const char *name)
{
    return whispr_call_app_bundle_id_match(bundle_id)
           || whispr_call_app_name_match(name);
}

#endif /* WHISPR_CALL_APP_MATCH_H */
