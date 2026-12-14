/*
 * audio_sys_mac.m -- macOS 平台层：TCC 权限探测与 CoreAudio 设备枚举
 *
 * 本文件只做“查询”，不做采集、不弹权限框、不启动音频设备。ARC 由
 * CMakeLists.txt 的 -fobjc-arc 统一开启。
 *
 * 两个关键约定：
 *   1. 设备只能用 CoreAudio UID 标识。AudioDeviceID 是运行期整数，热插拔
 *      后必然重排；设备名可以重复（两副同名 AirPods），也不能当主键。
 *   2. 虚拟设备（BlackHole / Soundflower / 聚合设备）必须靠
 *      kAudioDevicePropertyTransportType 判断。名字和 UID 都是驱动随意起的，
 *      按 “BlackHole” 之类的白名单去猜，换一个虚拟驱动就失效。
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudio/AudioHardware.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_capture.h"

/* ============================== CoreAudio 小工具 ============================== */

static bool ca_get_data(AudioObjectID obj, AudioObjectPropertySelector sel,
                        AudioObjectPropertyScope scope, void *out, UInt32 size)
{
    AudioObjectPropertyAddress addr = {
        sel, scope, kAudioObjectPropertyElementMain
    };
    UInt32 io_size = size;
    OSStatus st = AudioObjectGetPropertyData(obj, &addr, 0, NULL, &io_size, out);
    return st == noErr && io_size == size;
}

/*
 * 把 UTF-8 字符串截断到 dst 容量，且不切断多字节字符 ——
 * 截在字符中间会产生非法 UTF-8，交给 yyjson 序列化后 Emacs 的
 * json-parse-string 会直接报错。
 */
static void copy_utf8_truncated(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        /* 往前退到 UTF-8 起始字节（0b10xxxxxx 是续字节） */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 读一个 CFString 属性并转成 UTF-8；失败时 dst 为空串 */
static void ca_copy_cfstring(AudioObjectID obj, AudioObjectPropertySelector sel,
                             AudioObjectPropertyScope scope, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    dst[0] = '\0';

    CFStringRef cf = NULL;
    if (!ca_get_data(obj, sel, scope, &cf, (UInt32)sizeof(cf)) || cf == NULL) {
        return;
    }
    /* CFBridgingRelease 接管所有权并在作用域结束时释放 */
    NSString *ns = CFBridgingRelease(cf);
    if (![ns isKindOfClass:[NSString class]]) {
        return;
    }
    const char *utf8 = ns.UTF8String;
    if (utf8 == NULL) {
        return;
    }
    copy_utf8_truncated(dst, cap, utf8);
}

/* 输入声道数：kAudioDevicePropertyStreamConfiguration 里各 buffer 的通道求和 */
static uint32_t device_input_channels(AudioObjectID dev)
{
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        kAudioObjectPropertyScopeInput,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) != noErr || size == 0) {
        return 0;
    }

    AudioBufferList *list = (AudioBufferList *)calloc(1, size);
    if (list == NULL) {
        return 0;
    }

    uint32_t channels = 0;
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, list) == noErr) {
        for (UInt32 i = 0; i < list->mNumberBuffers; i++) {
            channels += list->mBuffers[i].mNumberChannels;
        }
    }
    free(list);
    return channels;
}

static AudioDeviceID default_input_device(void)
{
    AudioDeviceID dev = kAudioObjectUnknown;
    if (!ca_get_data(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice,
                     kAudioObjectPropertyScopeGlobal, &dev, (UInt32)sizeof(dev))) {
        return kAudioObjectUnknown;
    }
    return dev;
}

static whispr_transport_t map_transport(UInt32 transport)
{
    switch (transport) {
    case kAudioDeviceTransportTypeBuiltIn:   return WHISPR_TRANSPORT_BUILT_IN;
    case kAudioDeviceTransportTypeUSB:       return WHISPR_TRANSPORT_USB;
    case kAudioDeviceTransportTypeBluetooth:
    case kAudioDeviceTransportTypeBluetoothLE:
                                             return WHISPR_TRANSPORT_BLUETOOTH;
    case kAudioDeviceTransportTypeAggregate:
    case kAudioDeviceTransportTypeAutoAggregate:
                                             return WHISPR_TRANSPORT_AGGREGATE;
    case kAudioDeviceTransportTypeVirtual:   return WHISPR_TRANSPORT_VIRTUAL;
    /* PCI / Thunderbolt / HDMI / DisplayPort 等外接有线声卡统一视为 USB 类
     * 外设：whispr_transport_t 只需要区分“内置 / 外接 / 无线 / 虚拟”。 */
    case kAudioDeviceTransportTypePCI:
    case kAudioDeviceTransportTypeFireWire:
    case kAudioDeviceTransportTypeThunderbolt:
    case kAudioDeviceTransportTypeHDMI:
    case kAudioDeviceTransportTypeDisplayPort:
                                             return WHISPR_TRANSPORT_USB;
    default:                                 return WHISPR_TRANSPORT_UNKNOWN;
    }
}

/* 只有这几种 transport 才代表“不存在的硬件” */
static bool transport_is_virtual(UInt32 transport)
{
    return transport == kAudioDeviceTransportTypeVirtual
        || transport == kAudioDeviceTransportTypeAggregate
        || transport == kAudioDeviceTransportTypeAutoAggregate;
}

/*
 * 填充单个设备；返回 false 表示它不是输入设备（没有输入声道），应当跳过。
 */
static bool fill_device(AudioDeviceID dev, AudioDeviceID default_dev, whispr_device_t *d)
{
    memset(d, 0, sizeof(*d));

    uint32_t channels = device_input_channels(dev);
    if (channels == 0) {
        return false;
    }

    d->kind     = WHISPR_DEV_INPUT;
    d->channels = channels;

    ca_copy_cfstring(dev, kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal,
                     d->name, sizeof(d->name));
    ca_copy_cfstring(dev, kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal,
                     d->uid, sizeof(d->uid));

    /* UID 理论上一定有；万一驱动没给，用 AudioDeviceID 兜底保证字段非空，
     * 但这个值不稳定，只能用于本次会话显示。 */
    if (d->uid[0] == '\0') {
        snprintf(d->uid, sizeof(d->uid), "unknown-device-%u", (unsigned)dev);
    }
    if (d->name[0] == '\0') {
        copy_utf8_truncated(d->name, sizeof(d->name), d->uid);
    }

    UInt32 transport = kAudioDeviceTransportTypeUnknown;
    if (ca_get_data(dev, kAudioDevicePropertyTransportType,
                    kAudioObjectPropertyScopeGlobal, &transport, (UInt32)sizeof(transport))) {
        d->transport  = map_transport(transport);
        d->is_virtual = transport_is_virtual(transport);
    } else {
        d->transport  = WHISPR_TRANSPORT_UNKNOWN;
        d->is_virtual = false;
    }

    Float64 sample_rate = 0.0;
    if (ca_get_data(dev, kAudioDevicePropertyNominalSampleRate,
                    kAudioObjectPropertyScopeGlobal, &sample_rate, (UInt32)sizeof(sample_rate))
        && sample_rate > 0.0 && sample_rate < 4294967295.0) {
        d->sample_rate = (uint32_t)llround(sample_rate);
    }

    UInt32 alive = 1;
    if (ca_get_data(dev, kAudioDevicePropertyDeviceIsAlive,
                    kAudioObjectPropertyScopeGlobal, &alive, (UInt32)sizeof(alive))) {
        d->is_alive = alive != 0;
    } else {
        d->is_alive = true;   /* 能出现在设备列表里就默认还活着 */
    }

    d->is_default = (dev == default_dev);
    return true;
}

/* ============================== 公开接口 ============================== */

whispr_perm_status_t whispr_mac_mic_permission(void)
{
    @autoreleasepool {
        switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
        case AVAuthorizationStatusAuthorized:    return WHISPR_PERM_AUTHORIZED;
        case AVAuthorizationStatusDenied:        return WHISPR_PERM_DENIED;
        case AVAuthorizationStatusRestricted:    return WHISPR_PERM_RESTRICTED;
        case AVAuthorizationStatusNotDetermined: return WHISPR_PERM_NOT_DETERMINED;
        }
    }
    return WHISPR_PERM_UNKNOWN;
}

whispr_perm_status_t whispr_mac_sys_audio_permission(void)
{
    @autoreleasepool {
        if (@available(macOS 10.15, *)) {
            if (CGPreflightScreenCaptureAccess()) {
                return WHISPR_PERM_AUTHORIZED;
            }
            /* 反之为“还没有该项授权”。CGPreflight 无法区分首次询问与用户
             * 已拒绝，这里保守报 NOT_DETERMINED；真正开内录（M2）拿到
             * SCK / CATap 的具体错误后再收敛成 DENIED。 */
            return WHISPR_PERM_NOT_DETERMINED;
        }
    }
    return WHISPR_PERM_UNKNOWN;
}

int whispr_mac_list_input_devices(whispr_device_t *out, size_t max_count)
{
    if (out == NULL && max_count != 0) {
        return -WHISPR_ERR_INVALID_ARG;
    }

    @autoreleasepool {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDevices,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr) {
            return -WHISPR_ERR_AUDIO_DEVICE;
        }
        if (size == 0) {
            return 0;
        }

        size_t id_count = (size_t)size / sizeof(AudioDeviceID);
        AudioDeviceID *ids = (AudioDeviceID *)calloc(id_count, sizeof(AudioDeviceID));
        if (ids == NULL) {
            return -WHISPR_ERR_OOM;
        }
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, ids) != noErr) {
            free(ids);
            return -WHISPR_ERR_AUDIO_DEVICE;
        }
        id_count = (size_t)size / sizeof(AudioDeviceID);

        AudioDeviceID default_dev = default_input_device();

        /* 全部输入设备先收集到临时数组，便于把默认设备移到最前面，
         * 也避免 out 的实际容量小于设备总数时写入越界。 */
        whispr_device_t *tmp = (whispr_device_t *)calloc(id_count ? id_count : 1,
                                                         sizeof(whispr_device_t));
        if (tmp == NULL) {
            free(ids);
            return -WHISPR_ERR_OOM;
        }

        size_t count = 0;
        for (size_t i = 0; i < id_count; i++) {
            if (fill_device(ids[i], default_dev, &tmp[count])) {
                count++;
            }
        }
        free(ids);

        /* 把默认输入设备挪到第 0 位：调用方（CLI / Emacs doctor）通常先看第一项 */
        for (size_t i = 0; i < count; i++) {
            if (tmp[i].is_default) {
                if (i != 0) {
                    whispr_device_t saved = tmp[0];
                    tmp[0] = tmp[i];
                    tmp[i] = saved;
                }
                break;
            }
        }

        if (out == NULL) {
            free(tmp);
            return (int)count;
        }

        size_t written = count < max_count ? count : max_count;
        if (written > 0) {
            memcpy(out, tmp, written * sizeof(whispr_device_t));
        }
        free(tmp);
        return (int)written;
    }
}
