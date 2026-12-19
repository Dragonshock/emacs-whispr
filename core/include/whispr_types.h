/*
 * whispr_types.h -- emacs-whispr 核心层共享常量与基础数据结构
 *
 * 该头文件是 C 核心（音频采集 / VAD / ASR / 滑窗调度 / IPC）与 ObjC 平台层
 * 之间唯一的公共契约。保持纯 C11、无外部依赖、可被 ObjC / C++ 包含。
 *
 *   - 固定采样率 16 kHz 单声道：所有引擎（SenseVoice / whisper.cpp / Silero）
 *     都吃这个格式。任何硬件原生采样率（44.1/48 kHz）必须在消费线程里
 *     用状态化重采样器转换后再进入本层。
 *   - NDJSON 协议版本号随协议不兼容变更递增。
 */
#ifndef WHISPR_TYPES_H
#define WHISPR_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 版本与常量 ============================== */

/* 默认值仅作兜底：优先用 CMake 传来的 -D（见 target_compile_definitions），
 * 升级时只改 CMakeLists.txt 的 project(VERSION) 一处即可，不会与头文件冲突。 */
#ifndef WHISPR_VERSION
#define WHISPR_VERSION           "0.5.0"
#endif
#ifndef WHISPR_PROTO_VERSION
#define WHISPR_PROTO_VERSION     1     /* NDJSON 协议版本，握手时校验 */
#endif
#ifndef WHISPR_SAMPLE_RATE
#define WHISPR_SAMPLE_RATE       16000 /* 引擎统一输入采样率 (Hz) */
#endif
#define WHISPR_CHANNELS          1     /* 一律单声道 float32 */
#define WHISPR_SAMPLE_BYTES      ((int)sizeof(float))

#define WHISPR_DEFAULT_SOCKET    "~/.whispr/core.sock" /* 相对 $HOME，运行时展开 */
#define WHISPR_DEFAULT_MODELS_DIR "~/.whispr/models"
#define WHISPR_BUNDLE_ID         "com.emacs-whispr.whispercore"

/* 单次采集块：20 ms @16 kHz = 320 帧（VAD 与 ASR 都按块推进） */
#define WHISPR_FRAME_MS          20
#define WHISPR_FRAME_SAMPLES     ((WHISPR_SAMPLE_RATE * WHISPR_FRAME_MS) / 1000)

/* 容量上限（结构体内部定长缓冲，避免热路径分配） */
#define WHISPR_UID_MAX           256
#define WHISPR_NAME_MAX          256
#define WHISPR_PATH_MAX          1024
#define WHISPR_TEXT_MAX          1024  /* 单句/单段文本 */
#define WHISPR_WORD_MAX          128
#define WHISPR_HOTWORDS_MAX      256
#define WHISPR_ERRMSG_MAX        512

/* ============================== 权限状态 ============================== */

/* 与 macOS TCC / AVAuthorizationStatus 语义对齐，但保持平台无关 */
typedef enum {
    WHISPR_PERM_UNKNOWN = 0,        /* 尚未查询 */
    WHISPR_PERM_NOT_DETERMINED,     /* 尚未弹过权限框 */
    WHISPR_PERM_AUTHORIZED,         /* 已授权 */
    WHISPR_PERM_DENIED,             /* 用户拒绝（需去系统设置手动开启） */
    WHISPR_PERM_RESTRICTED,         /* 家长控制 / MDM 等策略限制 */
} whispr_perm_status_t;

const char *whispr_perm_status_str(whispr_perm_status_t s);

/* ============================== 音频设备 ============================== */

typedef enum {
    WHISPR_DEV_UNKNOWN = 0,
    WHISPR_DEV_INPUT,       /* 物理麦克风 */
    WHISPR_DEV_OUTPUT,      /* 扬声器 / 耳机 */
    WHISPR_DEV_SYSTEM_TAP,  /* Core Audio Process Tap 虚拟源 */
} whispr_device_kind_t;

typedef enum {
    WHISPR_TRANSPORT_UNKNOWN = 0,
    WHISPR_TRANSPORT_BUILT_IN,
    WHISPR_TRANSPORT_USB,
    WHISPR_TRANSPORT_BLUETOOTH,
    WHISPR_TRANSPORT_AGGREGATE,
    WHISPR_TRANSPORT_VIRTUAL,
} whispr_transport_t;

/*
 * 设备描述。uid 是 CoreAudio 的 kAudioDevicePropertyDeviceUID ——
 * 热插拔后整数索引会重排，只有 UID 稳定，必须以此标识与持久化设备选择。
 */
typedef struct {
    char               uid[WHISPR_UID_MAX];      /* CoreAudio 设备 UID（持久标识） */
    char               name[WHISPR_NAME_MAX];    /* 人类可读名称 */
    whispr_device_kind_t kind;
    whispr_transport_t   transport;
    uint32_t           sample_rate;              /* 原生采样率，0 表示未知 */
    uint32_t           channels;                 /* 原生通道数 */
    bool               is_default;               /* 是否为系统默认设备 */
    bool               is_alive;                 /* 当前是否仍连接 */
    /* 是否为虚拟设备（BlackHole / Soundflower / 聚合设备等）。判定只依据
     * kAudioDevicePropertyTransportType（virtual / aggregate / auto-aggregate），
     * 不靠设备名或 UID 字符串猜测 —— 虚拟驱动可以起任意名字。 */
    bool               is_virtual;
} whispr_device_t;

/* 枚举 -> 协议字符串（IPC 的 JSON 字段与 doctor 输出共用） */
const char *whispr_device_kind_str(whispr_device_kind_t k);
const char *whispr_transport_str(whispr_transport_t t);

/* ========================== 发声的 App 进程 ========================== */

/*
 * 一个连着 CoreAudio 的 App 进程（kAudioHardwarePropertyProcessObjectList，
 * macOS 14.2+）。
 *
 * pid 用于按 App 定向内录（CATapDescription 的进程白名单 / 排除名单），
 * bundle_id 用于跨重启稳定识别同一个 App（pid 每次启动都会变）。
 * is_running_output 表示当前是否真的在往输出设备送音频 —— 只有它为 true
 * 的进程才值得给用户列成「正在发声」。
 */
typedef struct {
    int32_t pid;                            /* 进程号，恒 > 0 */
    char    name[WHISPR_NAME_MAX];           /* 可读名称（App 名 / 可执行文件名） */
    char    bundle_id[WHISPR_UID_MAX];       /* bundle id；非 bundle 进程为空串 */
    bool    is_running_output;               /* 当前是否有活跃输出流 */
} whispr_audio_process_t;

/* ============================== 词 / 段结构 ============================== */

typedef enum {
    WHISPR_SPEAKER_UNKNOWN = 0,
    WHISPR_SPEAKER_ME,        /* 本机麦克风（[我]） */
    WHISPR_SPEAKER_SYSTEM,    /* 系统音频（[对方]） */
} whispr_speaker_t;

/* 词级时间戳，用于 Emacs 端按词定位原声回放 */
typedef struct {
    char     text[64];      /* UTF-8，不含前导空格 */
    int64_t  start_ms;      /* 相对会话起点的毫秒偏移 */
    int64_t  end_ms;
    float    confidence;    /* 0.0 ~ 1.0，引擎不支持时填 1.0f */
} whispr_word_t;

/*
 * 一个转写段（通常对应一句话）。partial 事件里 is_final=false，
 * final 事件里 is_final=true —— 段定稿后其文本与说话人标签冻结，
 * 不再随续写改写，避免 Emacs buffer 中已提交文字闪烁。
 */
typedef struct {
    uint64_t          seq;                       /* 单调递增事件序号 */
    uint64_t          id;                        /* 段 id（final 后稳定） */
    int64_t           start_ms;
    int64_t           end_ms;
    whispr_speaker_t  speaker;
    bool              is_final;
    char              text[WHISPR_TEXT_MAX];     /* UTF-8 正文，已带标点/规范化 */
    whispr_word_t     words[WHISPR_WORD_MAX];
    size_t            word_count;
} whispr_segment_t;

/* ============================== 配置结构 ============================== */

typedef enum {
    WHISPR_ENGINE_SENSEVOICE = 0,   /* 默认：sherpa-onnx SenseVoice-Small INT8 */
    WHISPR_ENGINE_WHISPER,          /* 可选：whisper.cpp large-v3-turbo */
    WHISPR_ENGINE_FIRERED,          /* 推荐：FireRedASR-2 INT8 + CT-Transformer 标点 */
    WHISPR_ENGINE_APPLE,            /* V4：Apple SpeechAnalyzer（ANE，0 MB ONNX 模型） */
    WHISPR_ENGINE_QWEN3,            /* V5：Qwen3-ASR-0.6B-INT8（原生热词 + 中英标点） */
} whispr_engine_t;

/* 引擎总数（main.c 的单槽位缓存槽数；新增引擎时同步 +1）。 */
#define WHISPR_ENGINE_COUNT 5

typedef enum {
    WHISPR_LANG_AUTO = 0,           /* 自动检测（中英混说） */
    WHISPR_LANG_ZH,
    WHISPR_LANG_EN,
} whispr_lang_t;

typedef enum {
    WHISPR_RUN_STDIO = 0,           /* --stdio：终端直跑的自动化测试模式 */
    WHISPR_RUN_SOCKET,              /* 默认：Unix Domain Socket 守护进程 */
} whispr_run_mode_t;

/* ============================== V4 会议场景 ============================== */

/*
 * 会议场景（IPC start 的 "meeting_mode"）。它决定的是**采集链路拓扑**，
 * 而不仅是 DSP 开关：
 *   dictation 单麦听写：只跑 100 Hz 高通防喷麦，增益恒 1.0x（键盘/呼吸声
 *             不能被放大），不碰 system_audio 语义；
 *   offline   线下圆桌远场：单麦直录，强制不拉系统内录 / 不建聚合设备，
 *             Stage-A 预增益 + Stage-B 句级均衡默认开启；
 *   online    线上会议：麦克风（+ 可选系统内录）双轨，默认关闭远场增强。
 */
typedef enum {
    WHISPR_MEETING_DICTATION = 0,   /* 默认：听写 / 零问候快速录入 */
    WHISPR_MEETING_OFFLINE,         /* 线下圆桌会议（远场） */
    WHISPR_MEETING_ONLINE,          /* 线上远程会议（可能带系统内录） */
} whispr_meeting_mode_t;

const char *whispr_meeting_mode_str(whispr_meeting_mode_t m);

/*
 * 远场增强开关（IPC 的 "farfield_agc"）。
 * AUTO 的语义：只有 meeting_mode == offline 时才真正启用 Stage-A 预增益与
 * Stage-B 句级均衡；dictation / online 一律视为 OFF（仅保留 100 Hz 高通）。
 * 用户在任意模式下都可以显式 ON / OFF 覆盖。
 */
typedef enum {
    WHISPR_FARFIELD_AUTO = 0,       /* 默认：按会议场景自动推导 */
    WHISPR_FARFIELD_ON,             /* 强制开启 */
    WHISPR_FARFIELD_OFF,            /* 强制关闭 */
} whispr_farfield_setting_t;

const char *whispr_farfield_setting_str(whispr_farfield_setting_t f);

/*
 * 系统麦克风模式（对应 AVCaptureDevice activeMicrophoneMode /
 * preferredMicrophoneMode，macOS 12+）。
 * 远场会议里用户误在控制中心开「语音突显」会被系统波束成形抹掉 1.5 米外
 * 同事的人声，所以核心层要能读到它并告警。
 */
typedef enum {
    WHISPR_MIC_MODE_UNKNOWN = 0,    /* 查询失败 / 系统不支持 */
    WHISPR_MIC_MODE_STANDARD,       /* 标准 */
    WHISPR_MIC_MODE_WIDE_SPECTRUM,  /* 宽谱（远场会议推荐） */
    WHISPR_MIC_MODE_VOICE_ISOLATION, /* 语音突显（近讲波束成形，远场禁用） */
} whispr_mic_mode_t;

const char *whispr_mic_mode_str(whispr_mic_mode_t m);

/* VAD / 滑窗参数（首版默认值，M1 起可实测微调） */
typedef struct {
    float   vad_threshold;          /* 语音概率阈值，Silero 默认 0.5 */
    int     vad_min_silence_ms;     /* 判定一句结束所需静音时长 */
    int     vad_min_speech_ms;      /* 忽略过短噪声 */
    int     vad_max_speech_ms;      /* 强制断句上限，防长句无限增长 */
    int     window_ms;              /* 滑窗长度（SenseVoice 建议 1.25 s 级） */
    bool    keep_tail_words;        /* Local Agreement：尾部保留若干词防截断 */
} whispr_vad_config_t;

typedef struct {
    whispr_engine_t  engine;
    whispr_lang_t    lang;
    whispr_run_mode_t run_mode;

    char  socket_path[WHISPR_PATH_MAX];      /* Unix Domain Socket 路径 */
    char  models_dir[WHISPR_PATH_MAX];       /* 模型根目录 */
    char  vad_model_path[WHISPR_PATH_MAX];   /* silero_vad.onnx */
    char  asr_model_path[WHISPR_PATH_MAX];   /* SenseVoice model.int8.onnx */
    char  asr_tokens_path[WHISPR_PATH_MAX];  /* SenseVoice tokens.txt */
    /*
     * whisper.cpp 的 ggml 模型（M3）。默认指向高精度 large-v3-turbo-q8_0；
     * 文件不存在时引擎会在同目录里做确定性回退（ggml-tiny.bin 等），
     * 便于只下载了轻量模型的离线 CI。环境变量 WHISPR_WHISPER_MODEL 优先。
     */
    char  whisper_model_path[WHISPR_PATH_MAX];

    char  mic_uid[WHISPR_UID_MAX];           /* 指定麦克风；空 = 系统默认 */
    bool  system_audio;                      /* 是否开系统内录 */
    int   system_audio_pid;                  /* >0 时定向捕获单个 App */

    char  hotwords[WHISPR_HOTWORDS_MAX][64]; /* 热词 / 术语表 */
    size_t hotword_count;
    /*
     * 热词原文（start 请求里 "hotwords" 透传过来的整串，已归一化为
     * "词1,词2,词3" 形式）。whisper 引擎把它改成自然句后放进
     * initial_prompt（“以下是人名与技术术语：…”），SenseVoice 侧当前只做
     * 日志记录（CTC 没有 prompt 接口），后处理词表将统一从这里取。
     */
    char  hotwords_text[WHISPR_TEXT_MAX];
    /* 可选：sherpa-onnx 流式热词表文件路径。V3-1 起真流式预览引擎固定
     * greedy_search 并忽略本字段（保留字段以兼容既有请求/配置）。 */
    char  hotwords_file[WHISPR_PATH_MAX];

    char  save_audio_path[WHISPR_PATH_MAX];  /* 非空则同步写 16 kHz WAV */
    /* 是否启用 480 ms 真流式预览器（仅 firered 生效）；false 时立省 ~540 MB */
    bool  streaming_preview;
    int   level_hz;                          /* 音量电平推送频率上限（默认 10） */
    int   idle_exit_seconds;                 /* 空闲自动退出秒数，0 = 不退出 */

    /* ---- V4：会议场景与远场增强（默认值与 V3 行为逐字节等价）---- */
    whispr_meeting_mode_t      meeting_mode;   /* 默认 dictation */
    whispr_farfield_setting_t  farfield_agc;   /* 默认 auto（仅 offline 生效） */
    /* 可选 AVAudioEngine + VoiceProcessingIO 外放回声消除采集后端。
     * 默认 false：线下会议与戴耳机线上会议都走轻量 miniaudio AUHAL。 */
    bool                       voice_processing;

    whispr_vad_config_t vad;
} whispr_config_t;

/* ============================== 错误码 ============================== */

typedef enum {
    WHISPR_OK = 0,
    WHISPR_ERR_INVALID_ARG,
    WHISPR_ERR_NOT_FOUND,
    WHISPR_ERR_PERM_MIC,
    WHISPR_ERR_PERM_SYSTEM,
    WHISPR_ERR_AUDIO_DEVICE,
    WHISPR_ERR_AUDIO_OPEN,
    WHISPR_ERR_MODEL_LOAD,
    WHISPR_ERR_ENGINE,
    WHISPR_ERR_IPC,
    WHISPR_ERR_PROTOCOL,
    WHISPR_ERR_BUSY,
    WHISPR_ERR_OOM,
    WHISPR_ERR_INTERNAL,
} whispr_error_t;

const char *whispr_error_str(whispr_error_t e);

/* 把配置结构体填成一套可直接开跑的默认值（16 kHz / sensevoice / 默认模型路径） */
void whispr_config_defaults(whispr_config_t *cfg);

/*
 * 展开路径里前导的 "~"（只用 $HOME，不查 passwd，避免沙箱/launchd 下
 * 拿到与启动进程不一致的家目录）。其余内容原样拷贝。
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG（含未展开 ~ 或超出 cap）。
 */
whispr_error_t whispr_expand_path(const char *in, char *out, size_t cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_TYPES_H */
