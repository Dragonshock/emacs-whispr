/*
 * audio_capture.h -- 音频采集与 macOS 平台能力探测的 C ABI
 *
 * 该头文件是纯 C11：ObjC 侧（audio_sys_mac.m）实现，C 侧（main.c / 未来的
 * 采集线程）按普通 C 函数调用。所有函数都可以在没有 GUI 会话、没有 TCC
 * 授权的干净进程里安全调用 —— 只查询状态，绝不主动弹权限框。
 */
#ifndef WHISPR_AUDIO_CAPTURE_H
#define WHISPR_AUDIO_CAPTURE_H

#include <stddef.h>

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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_AUDIO_CAPTURE_H */
