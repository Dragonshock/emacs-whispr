/*
 * audio_capture.h -- 音频采集与 macOS 平台能力探测的 C ABI
 *
 * 该头文件是纯 C11：ObjC 侧（audio_sys_mac.m）实现，C 侧（main.c / 未来的
 * 采集线程）按普通 C 函数调用。所有 **探测** 函数都可以在没有 GUI 会话、
 * 没有 TCC 授权的干净进程里安全调用 —— 只查询状态，绝不主动弹权限框。
 *
 * 本头文件分四块：
 *   1. TCC 权限探测（麦克风 / 系统音频）
 *   2. CoreAudio 输入设备枚举
 *   3. 正在使用 CoreAudio 的 App 进程枚举（macOS 14.2+，供按 PID 定向内录）
 *   4. Core Audio Process Tap 系统音频采集（macOS 14.2+，免 BlackHole）
 *      与 kAudioHardwarePropertyDevices 热插拔监听
 *
 * 采集部分的线程约束（红线）：
 *   - 硬件 IOProc 回调是**实时上下文**，只允许把 PCM 写进预分配的无锁 SPSC
 *     环形缓冲。绝不在回调里 malloc / 加锁 / printf / 发 ObjC 消息 / 重采样。
 *   - 重采样与下混（原生 48/44.1 kHz 多声道 -> 16 kHz mono float32）在消费者
 *     侧用状态化重采样器完成，跨块连续维护滤波器状态。
 */
#ifndef WHISPR_AUDIO_CAPTURE_H
#define WHISPR_AUDIO_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "whispr_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 麦克风 TCC 授权状态。
 *
 * 对应 AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio：
 *   authorized     -> WHISPR_PERM_AUTHORIZED
 *   denied         -> WHISPR_PERM_DENIED      （需去「系统设置 > 隐私与安全性 > 麦克风」手动开）
 *   restricted     -> WHISPR_PERM_RESTRICTED  （家长控制 / MDM）
 *   notDetermined  -> WHISPR_PERM_NOT_DETERMINED（还没弹过权限框）
 *
 * 注意：本函数不会触发权限弹窗（那是 requestAccessForMediaType:），
 * M1 真正开录时才会请求授权。
 */
whispr_perm_status_t whispr_mac_mic_permission(void);

/*
 * 若麦克风权限为 NOT_DETERMINED，调用 AVCaptureDevice requestAccessForMediaType:
 * 触发系统授权弹窗并等待用户选择（最多 30 秒），返回最新授权状态。
 */
whispr_perm_status_t whispr_mac_request_mic_permission(void);

/*
 * 系统音频（内录）授权状态。
 *
 * 系统内录的两条实现路径 —— ScreenCaptureKit 音频流与 CoreAudio Process Tap
 * （CATapDescription）—— 都由 TCC 的「屏幕与系统音频录制」服务授权，
 * 查询入口只有 CGPreflightScreenCaptureAccess()：
 *   true  -> WHISPR_PERM_AUTHORIZED
 *   false -> 无法区分「从未询问」与「已拒绝」，统一报 NOT_DETERMINED，
 *            等真正开始内录时再按实际错误收敛为 DENIED。
 * 在没有该 API 的系统上返回 WHISPR_PERM_UNKNOWN。
 */
whispr_perm_status_t whispr_mac_sys_audio_permission(void);

/*
 * 枚举 CoreAudio 输入设备（只会有输入声道的设备，输出设备被过滤掉）。
 *
 * out        : 输出数组；传 NULL 且 max_count 为 0 时只查询总数。
 * max_count  : out 能容纳的元素个数。
 *
 * 返回 >=0 时表示实际写入 out 的设备数（out == NULL 时表示设备总数）；
 * 返回负数表示失败（-whispr_error_t，例如 -WHISPR_ERR_AUDIO_DEVICE）。
 *
 * 每个元素的字段来源：
 *   uid         kAudioDevicePropertyDeviceUID（热插拔后唯一稳定的标识）
 *   name        kAudioObjectPropertyName
 *   channels    kAudioDevicePropertyStreamConfiguration (input scope) 求和
 *   sample_rate kAudioDevicePropertyNominalSampleRate
 *   transport   kAudioDevicePropertyTransportType
 *   is_default  是否 kAudioHardwarePropertyDefaultInputDevice
 *   is_alive    kAudioDevicePropertyDeviceIsAlive
 *   is_virtual  transport 为 virtual / aggregate / auto-aggregate
 *
 * 默认设备（如果有）会被排到数组第 0 位。
 */
int whispr_mac_list_input_devices(whispr_device_t *out, size_t max_count);

/* ============================ 发声的 App 进程 ============================ */

/*
 * 枚举当前连着 CoreAudio 的 App 进程（kAudioHardwarePropertyProcessObjectList）。
 *
 * out       : 输出数组；传 NULL 且 max_count 为 0 时只查询总数。
 * max_count : out 能容纳的元素个数。
 *
 * 返回 >=0 表示实际写入 out 的进程数（out == NULL 时表示总数）；
 * 返回负数表示失败（-whispr_error_t）：
 *   -WHISPR_ERR_INVALID_ARG    out == NULL 但 max_count != 0
 *   -WHISPR_ERR_AUDIO_DEVICE   系统不支持（macOS < 14.2）或 CoreAudio 查询失败
 *   -WHISPR_ERR_OOM            内存不足
 *
 * 数组已排序：正在发声（is_running_output）的进程排在前面，其次按名称、PID。
 * name 取可执行文件名（libproc），bundle_id 取 CoreAudio 的
 * kAudioProcessPropertyBundleID（非 bundle 进程为空串）。
 */
int whispr_mac_list_audio_processes(whispr_audio_process_t *out, size_t max_count);

/* ========================== 系统音频能力状态 ========================== */

/*
 * 系统音频（内录）能力与授权状态。供 hello / list_devices / doctor 展示，
 * 不打开任何音频对象、不弹权限框。
 *
 *   supported   ：运行期是否支持 Core Audio Process Tap（macOS 14.2+）
 *   permission  ：TCC「屏幕与系统音频录制」探测结果（仅作参考：macOS 15+
 *                 系统音频捕获与屏幕录制权限可能解耦，preflight 为假不代表
 *                 一定不能捕获，真正的判据是 AudioHardwareCreateProcessTap
 *                 是否成功）
 */
typedef struct {
    bool                 supported;
    whispr_perm_status_t permission;
} whispr_sys_audio_caps_t;

/* 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG；不支持的系统上 supported=false */
whispr_error_t whispr_mac_sys_audio_caps(whispr_sys_audio_caps_t *out);

/* ========================== 设备热插拔监听 ========================== */

/*
 * 设备列表变更回调。由 CoreAudio 的 dispatch 队列线程调用（**不是**事件
 * 循环线程），因此实现里只能做非阻塞动作 —— 例如
 * whispr_ipc_post_json()（线程安全队列 + self-pipe 唤醒），
 * 绝不能在这里打印/加锁等待/重启音频流。
 */
typedef void (*whispr_devices_changed_fn)(void *ctx);

/*
 * 注册 kAudioHardwarePropertyDevices 监听。
 *
 * 成功时 *out_token 是可用于注销的非 0 令牌；失败返回
 * WHISPR_ERR_INVALID_ARG / WHISPR_ERR_INTERNAL 且 *out_token = 0。
 * 可注册多个监听者（令牌各自独立）。
 */
whispr_error_t whispr_mac_add_device_listener(whispr_devices_changed_fn fn,
                                              void *ctx,
                                              uint64_t *out_token);

/*
 * 注销监听；令牌无效或已注销时静默返回（幂等）。
 *
 * 调用返回后保证该监听的任何在飞/排队回调都已经执行完毕（内部
 * dispatch_sync 排空监听队列），所以调用方可以紧接着释放 ctx 指向的
 * 对象。在回调内部注销自己时不会同步等待（避免自死锁）。
 */
void whispr_mac_remove_device_listener(uint64_t token);

/* 设备列表变更代际计数（单调递增，原子读）。供轮询式调用方使用。 */
uint64_t whispr_mac_device_change_generation(void);

/* ====================== 系统音频采集（Process Tap） ====================== */

typedef struct whispr_sys_audio whispr_sys_audio_t;

typedef struct {
    /* 0 = 捕获整个系统（排除自身，防止自激）；>0 = 只捕获该 PID 的 App 音频。
     * 目标 PID 没有 CoreAudio 进程对象时 start 返回 WHISPR_ERR_NOT_FOUND。 */
    int    target_pid;
    /* 额外要排除的 PID（例如正在播放提示音的自身 helper）；<=0 表示不额外排除。
     * 自身进程总是被排除。 */
    int    exclude_pid;
    /* 环形缓冲容量（原生采样率下的**帧**数，2 的幂向上取整）。
     * 0 = 默认 2 秒（48 kHz 双声道约 1 MB）。 */
    size_t ring_capacity;
    /* true = TCC 未授权时直接返回 WHISPR_ERR_PERM_SYSTEM（不尝试创建 Tap）。
     * 默认 false：以 AudioHardwareCreateProcessTap 的实际结果为准，
     * 成功则捕获，失败再按权限状态收敛成清晰的错误码。 */
    bool   require_permission;
} whispr_sys_audio_config_t;

/*
 * 创建采集器（此时不创建 Tap / Aggregate Device，也不分配音频缓冲）。
 * cfg 为 NULL 时使用默认配置（全局捕获、排除自身、2 秒缓冲）。
 * 返回 NULL 表示参数非法或内存不足。
 */
whispr_sys_audio_t *whispr_sys_audio_create(const whispr_sys_audio_config_t *cfg);

/*
 * 启动系统音频采集。内部顺序：
 *   macOS 版本检查 -> 权限检查 -> 解析目标 PID -> CATapDescription ->
 *   AudioHardwareCreateProcessTap -> 私有 Aggregate Device
 *     (kAudioAggregateDeviceIsPrivateKey / TapListKey / TapAutoStartKey) ->
 *   AudioDeviceCreateIOProcID -> AudioDeviceStart
 * 任何一步失败都会**完整回收**已创建的对象（Tap / Aggregate / IOProc /
 * 缓冲），detail 里留下可读原因。
 *
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_AUDIO_DEVICE（不支持
 * 或格式不对或 CoreAudio 报错）/ WHISPR_ERR_NOT_FOUND（目标 PID 无音频对象）/
 * WHISPR_ERR_PERM_SYSTEM（未授权）/ WHISPR_ERR_OOM。重复调用是幂等的。
 */
whispr_error_t whispr_sys_audio_start(whispr_sys_audio_t *sa);

/*
 * 停止并释放全部 CoreAudio 对象，顺序固定为：
 *   AudioDeviceStop -> AudioDeviceDestroyIOProcID ->
 *   AudioHardwareDestroyAggregateDevice -> AudioHardwareDestroyProcessTap
 * 之后释放重采样器 / 环形缓冲。可重复调用。
 *
 * 线程约束：stop / destroy 不能在 whispr_sys_audio_read_16k() 正在执行时
 * 并发调用（与 audio_mic 的 pause_and_sync 同理：先把消费者挡在 read 外面再停）。
 * 实现里不复用半死的 CoreAudio 对象：重新 start 会从 Tap 开始全量重建。
 */
void whispr_sys_audio_stop(whispr_sys_audio_t *sa);

/* 停止并释放结构体本身。NULL 安全。 */
void whispr_sys_audio_destroy(whispr_sys_audio_t *sa);

/*
 * 消费者侧读取：把 Tap 原生格式（交错 float32，通常 48 kHz 双声道）下混成
 * 单声道并用状态化重采样器（miniaudio ma_resampler，含抗混叠低通）连续转换
 * 成 16 kHz float32，写入 dst（最多 max_frames 帧）。
 *
 * 返回实际写入的帧数。只能在**一个**消费者线程里调用；未运行时返回 0。
 * 单次最多交付 8192 帧（512 ms），超出部分内部缓存到下一次调用。
 */
size_t whispr_sys_audio_read_16k(whispr_sys_audio_t *sa, float *dst, size_t max_frames);

bool     whispr_sys_audio_running(const whispr_sys_audio_t *sa);
uint32_t whispr_sys_audio_native_rate(const whispr_sys_audio_t *sa);
uint32_t whispr_sys_audio_native_channels(const whispr_sys_audio_t *sa);

/* 累计因写满被丢弃的原生采样点数（SPSC 溢出计数，正常应恒为 0） */
uint64_t whispr_sys_audio_overflow_samples(const whispr_sys_audio_t *sa);

/* 最近一次 start 失败的可读原因（成功时为空串）。 */
const char *whispr_sys_audio_detail(const whispr_sys_audio_t *sa);

/* =============== V4：macOS 27.3 平台能力底座（硬件健康） =============== */

/*
 * 系统当前生效的麦克风模式 / 用户偏好的麦克风模式
 * （AVCaptureDevice activeMicrophoneMode / preferredMicrophoneMode）。
 *
 * 远场会议最怕用户在控制中心误开「语音突显」：系统会在硬件层做近讲
 * 波束成形，1.5 米外同事的人声直接被抹掉，而界面仍显示录音正常。
 * 查询失败或系统 < 12.0 时返回 WHISPR_MIC_MODE_UNKNOWN，绝不崩溃。
 */
whispr_mic_mode_t whispr_mac_active_mic_mode(void);
whispr_mic_mode_t whispr_mac_preferred_mic_mode(void);

/*
 * 笔记本上盖开合状态（IOKit IOPMrootDomain 的 "AppleClamshellState"）。
 *
 * 存在该属性时写入 *out_closed 并返回 true；无盖台式机 / Mac mini /
 * 查询失败时返回 false 且不修改 *out_closed。不触发任何 TCC 授权，
 * 单次调用约 70 µs（实测 M2 Pro）。
 */
bool whispr_mac_clamshell_state(bool *out_closed);

/*
 * 按 CoreAudio UID 查询输入设备的物理传输类型（用于区分「内置麦」与
 * 「外接 USB / 蓝牙 / 显示器麦」：只有内置麦在合盖时会被硬件切断）。
 *
 * uid == NULL 或空串时查系统默认输入设备。设备不存在或查询失败返回
 * WHISPR_TRANSPORT_UNKNOWN。
 */
whispr_transport_t whispr_mac_input_device_transport(const char *uid);

/*
 * 防休眠 + 防 App Nap 守护句柄。
 *
 * acquire 同时获取 IOPMAssertion（kIOPMAssertionTypePreventUserIdleSystemSleep）
 * 与 NSProcessInfo 的 NSActivityUserInitiated | NSActivityLatencyCritical 活动；
 * 任一失败不影响另一个，仍返回可用句柄（失败细节见详情），分配失败返回 NULL。
 *
 * release 是 NULL 安全且**幂等**的：重复释放同一个句柄只会生效一次，
 * 绝不会二次释放 IOPMAssertion ID 或重复 endActivity（ASan 下零泄漏）。
 */
typedef struct whispr_power_guard whispr_power_guard_t;

whispr_power_guard_t *whispr_mac_power_guard_acquire(const char *reason);
void whispr_mac_power_guard_release(whispr_power_guard_t *g);

/* 守护句柄是否真的拿到了 IOPMAssertion（失败时为 false，可继续录音） */
bool whispr_mac_power_guard_holds_assertion(const whispr_power_guard_t *g);

/*
 * 当前系统是否支持 macOS 27.0+ 的
 * `-[AVAudioSinkNode initWithRealtimeSafeReceiverBlock:]`
 * （CA_REALTIME_API 实时安全回调）。旧系统返回 false，调用方据此决定
 * 走 voice_processing 后端还是退回 miniaudio AUHAL。
 */
bool whispr_mac_has_realtime_safe_sink_node(void);

/* ============ V4：可选 AVAudioEngine + VoiceProcessingIO 采集 ============ */

/*
 * 外放免提回声消除采集器（线上会议不戴耳机时按需创建）。
 *
 * 拓扑：AVAudioEngine.inputNode（setVoiceProcessingEnabled:YES）
 *        -> AVAudioSinkNode（macOS 27.0+ 实时安全回调）
 *        -> 无锁 SPSC ringbuf（纯 C）
 *        -> 消费线程下混 + ma_resampler 重采样到 16 kHz mono float32
 *
 * 硬性约束：
 *   - 强制 voiceProcessingOtherAudioDuckingConfiguration =
 *     { enableAdvancedDucking: NO, duckingLevel: ...LevelMin }，
 *     绝不压低线上会议里对方的声音；
 *   - 关闭 voiceProcessingAGCEnabled（避免与 farfield_dsp 双重增益）；
 *   - 实时回调块内零 ObjC 消息、零 malloc、零锁、零日志、零重采样。
 */
typedef struct whispr_vp_mic whispr_vp_mic_t;

/* 创建（此时不打开任何音频设备、不分配 ringbuf）；失败返回 NULL。 */
whispr_vp_mic_t *whispr_vp_mic_create(void);

/*
 * 启动：启用 VoiceProcessingIO、接入 SinkNode 并开始渲染。
 * 返回 WHISPR_OK / WHISPR_ERR_INVALID_ARG / WHISPR_ERR_AUDIO_DEVICE
 * （不支持或 AVFoundation 报错）/ WHISPR_ERR_PERM_MIC / WHISPR_ERR_OOM。
 * 重复调用幂等。失败原因见 whispr_vp_mic_detail()。
 */
whispr_error_t whispr_vp_mic_start(whispr_vp_mic_t *vp);

/* 停止并拆掉引擎（幂等）；不释放结构体本身。 */
void whispr_vp_mic_stop(whispr_vp_mic_t *vp);

/* 停止并释放结构体。NULL 安全。 */
void whispr_vp_mic_destroy(whispr_vp_mic_t *vp);

/*
 * 消费者侧读取：ringbuf 里的原生交错 float32 PCM -> 单声道 -> 16 kHz。
 * 返回实际写入 dst 的帧数（最多 max_frames；未启动时返回 0）。
 * 只能在单一消费者线程里调用。
 */
size_t whispr_vp_mic_read_16k(whispr_vp_mic_t *vp, float *dst, size_t max_frames);

uint32_t whispr_vp_mic_native_rate(const whispr_vp_mic_t *vp);
uint32_t whispr_vp_mic_native_channels(const whispr_vp_mic_t *vp);
bool     whispr_vp_mic_running(const whispr_vp_mic_t *vp);

/* 累计因写满被丢弃的原生采样点数（正常应恒为 0） */
uint64_t whispr_vp_mic_overflow_samples(const whispr_vp_mic_t *vp);

/* 最近一次 start 失败的可读原因（成功时为空串）。 */
const char *whispr_vp_mic_detail(const whispr_vp_mic_t *vp);

/* ============ V4：硬件健康监控边沿告警状态机（纯 C） ============ */

/*
 * 告警边沿状态机。为什么要把这一小块单独抽成纯 C：
 *
 *   合盖断麦 / 全零断流 / 语音突显 的全部边界条件都必须在 CI 里 100% 确定地
 *   重复验证，而不能靠“真合上一台笔记本”去碰运气。因此输入只是一份纯数据
 *   快照，输出是“本次调用是否产生一条边沿事件”，单一职责、无平台依赖。
 *
 * 四条边的优先级（从高到低）：
 *   1. clamshell_mic_cut  (error)  内置麦 + 合盖 + 全零 >= 300 ms
 *   2. hardware_zero_stream (warn) 全零 >= 2000 ms（未升级为合盖）
 *   3. mic_stream_recovered (info) 连续真实音频 >= 200 ms -> 清除上面两条
 *   4. voice_isolation_active (warn) 会议模式 + 系统「语音突显」
 *
 * 全部严格边沿触发：同一告警状态只报一次 active=true，恢复只报一次
 * active=false，绝不会每 500 ms 刷屏。pause / mute 期间断流类告警完全
 * 不参与判定（用户主动静音不是硬件故障）。
 */

#define WHISPR_HW_WARN_CODE_MAX 40

typedef struct {
    bool               clamshell_closed;   /* IOKit AppleClamshellState */
    whispr_transport_t transport;          /* 当前采集设备传输类型 */
    uint64_t           zero_run_ms;         /* 连续原始全零毫秒数 */
    uint64_t           valid_run_ms;        /* 连续真实非零毫秒数 */
    whispr_mic_mode_t  mic_mode;           /* AVCaptureDevice activeMicrophoneMode */
    bool               is_meeting;          /* meeting_mode != dictation */
    bool               paused_or_muted;     /* 用户暂停或热静音 */
} whispr_hw_warn_input_t;

/* 已锁存的告警状态（跨 500 ms 轮询存活，由调用方持有） */
typedef struct {
    bool clamshell_mic_cut;
    bool hardware_zero_stream;
    bool voice_isolation;
} whispr_hw_warn_state_t;

typedef struct {
    char        code[WHISPR_HW_WARN_CODE_MAX];  /* "clamshell_mic_cut" 等 */
    bool        active;
    const char *severity;                       /* "error" / "warn" / "info" */
    const char *msg;                            /* 静态字符串，可直接序列化 */
} whispr_hw_warning_t;

/*
 * 推进一次状态机。
 * 返回 true 表示本次产生了一条边沿事件（out 已被填好），false 表示无变化。
 * 每次调用最多返回一条事件；同一轮内有多个边沿时按上述优先级排序，
 * 剩下的会在下一次调用时继续输出（500 ms 后），不会丢。
 * out 可为 NULL（只推进状态不取事件，用于不关心的场景）。
 */
bool whispr_hw_warn_eval(whispr_hw_warn_state_t *state,
                         const whispr_hw_warn_input_t *in,
                         whispr_hw_warning_t *out);

/* ---------------- 独立串行队列监控器（audio_sys_mac.m 实现） ---------------- */

typedef struct whispr_hw_monitor whispr_hw_monitor_t;

typedef uint64_t  (*whispr_hw_u64_fn)(void *ctx);
typedef whispr_transport_t (*whispr_hw_transport_fn)(void *ctx);
typedef bool      (*whispr_hw_bool_fn)(void *ctx);
typedef void      (*whispr_hw_warning_fn)(void *ctx, const whispr_hw_warning_t *w);

typedef struct {
    /* 快照读取回调（在 com.emacs-whispr.hw_monitor 串行队列上调用）：
     * 实现方必须只做原子读 —— 绝不阻塞、不加锁等待业务线程。 */
    whispr_hw_u64_fn       zero_run_ms;
    whispr_hw_u64_fn       valid_run_ms;
    whispr_hw_transport_fn transport;
    whispr_hw_bool_fn      paused_or_muted;
    whispr_hw_warning_fn   on_warning;
    void                  *ctx;
    bool                   is_meeting;      /* 会议模式才报 voice_isolation */
    int                    interval_ms;     /* 轮询间隔，0 = 500 */
    int                    first_check_ms;  /* 开流后首检延迟，0 = 250 */
} whispr_hw_monitor_config_t;

/*
 * 启动硬件监控：自建串行队列 `com.emacs-whispr.hw_monitor`，挂载
 * dispatch_source_t 定时器（默认 500 ms，开流 +250 ms 首检）与
 * AVCaptureDevice 麦克风模式 KVO。所有回调都在该队列上串行执行，
 * 绝不碰主线程 CFRunLoop（whisper-core 主线程驻留在 kevent 循环里）。
 *
 * 返回 NULL 表示创建失败（不影响录音，只是没有硬件告警）。
 */
whispr_hw_monitor_t *whispr_mac_hw_monitor_start(const whispr_hw_monitor_config_t *cfg);

/*
 * 停止并释放监控器：注销 KVO、取消定时器，并通过 dispatch_sync（带
 * dispatch_get_specific 防自死锁）排空在飞回调后才释放句柄。返回后保证
 * 不会再有任何回调进入调用方 ctx（通常就是即将销毁的 session）。
 *
 * NULL 安全；返回后指针失效，调用方必须自己置空，不得对同一指针重复 stop。
 */
void whispr_mac_hw_monitor_stop(whispr_hw_monitor_t *m);

/* 会中切换场景（听写 <-> 会议）时调整语音突显告警是否生效；线程安全。 */
void whispr_mac_hw_monitor_set_meeting(whispr_hw_monitor_t *m, bool is_meeting);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_AUDIO_CAPTURE_H */
