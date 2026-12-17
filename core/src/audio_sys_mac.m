/*
 * audio_sys_mac.m -- macOS 平台层：TCC 权限探测、CoreAudio 设备/进程枚举、
 *                    Core Audio Process Tap 系统音频采集、设备热插拔监听
 *
 * ARC 由 CMakeLists.txt 的 -fobjc-arc 统一开启。
 *
 * 两个关键约定：
 *   1. 设备只能用 CoreAudio UID 标识。AudioDeviceID 是运行期整数，热插拔
 *      后必然重排；设备名可以重复（两副同名 AirPods），也不能当主键。
 *   2. 虚拟设备（BlackHole / Soundflower / 聚合设备）必须靠
 *      kAudioDevicePropertyTransportType 判断。名字和 UID 都是驱动随意起的，
 *      按 “BlackHole” 之类的白名单去猜，换一个虚拟驱动就失效。
 *
 * 系统音频（M2-A）：macOS 14.2 起的 Core Audio Process Tap，不需要任何
 * 虚拟声卡驱动。链路是
 *
 *   CATapDescription -> AudioHardwareCreateProcessTap（Tap 对象）
 *     -> AudioHardwareCreateAggregateDevice（私有聚合设备，tap 作为子 tap）
 *     -> AudioDeviceCreateIOProcIDWithBlock 之外的 C IOProc
 *     -> AudioDeviceStart
 *
 * 回调线程红线（与 audio_mic.c 同一套规矩）：
 *   sys_tap_ioproc() 是实时上下文，只允许调用 whispr_ringbuf_write()。
 *   不要在里面 malloc / 加锁 / printf / 发 ObjC 消息 / 重采样 —— 那些全部
 *   放在消费者侧（whispr_sys_audio_read_16k）。
 */
#import <AVFoundation/AVFoundation.h>
#import <AVFAudio/AVFAudio.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudio/AudioHardware.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>

#include <libproc.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio_capture.h"
#include "miniaudio.h"
#include "ringbuf.h"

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

whispr_perm_status_t whispr_mac_request_mic_permission(void)
{
    whispr_perm_status_t cur = whispr_mac_mic_permission();
    if (cur != WHISPR_PERM_NOT_DETERMINED) {
        return cur;
    }
    @autoreleasepool {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                                 completionHandler:^(BOOL granted) {
            (void)granted;
            dispatch_semaphore_signal(sem);
        }];
        dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_SEC);
        (void)dispatch_semaphore_wait(sem, timeout);
    }
    return whispr_mac_mic_permission();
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

/* ========================== 发声的 App 进程枚举 ========================== */

/* macOS 14.2 才有 kAudioHardwarePropertyProcessObjectList / Process 类对象 */
static bool ca_process_objects_available(void)
{
    if (@available(macOS 14.2, *)) {
        return true;
    }
    return false;
}

/* PID -> Process 对象的 AudioObjectID；进程没有 CoreAudio 客户端时返回 false */
static bool ca_translate_pid(pid_t pid, AudioObjectID *out_obj)
{
    if (out_obj == NULL) {
        return false;
    }
    *out_obj = kAudioObjectUnknown;
    if (pid <= 0) {
        return false;
    }

    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyTranslatePIDToProcessObject,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    pid_t       qualifier = pid;
    AudioObjectID obj     = kAudioObjectUnknown;
    UInt32      size      = (UInt32)sizeof(obj);
    OSStatus    st        = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr,
                                                      (UInt32)sizeof(qualifier), &qualifier,
                                                      &size, &obj);
    if (st != noErr || obj == kAudioObjectUnknown) {
        return false;
    }
    *out_obj = obj;
    return true;
}

/*
 * 进程可读名：Process 对象本身不实现 kAudioObjectPropertyName（查询会返回
 * kAudioHardwareUnknownPropertyError），所以从 libproc 取可执行文件名。
 * 不用 NSRunningApplication：那要把 AppKit 链进无 GUI 的守护进程。
 */
static void process_display_name(pid_t pid, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (pid <= 0) {
        return;
    }

    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(pid, path, (uint32_t)sizeof(path)) > 0) {
        const char *base = strrchr(path, '/');
        copy_utf8_truncated(dst, cap, base != NULL ? base + 1 : path);
        if (dst[0] != '\0') {
            return;
        }
    }

    char com[2 * MAXCOMLEN + 1];
    if (proc_name(pid, com, (uint32_t)sizeof(com)) > 0) {
        copy_utf8_truncated(dst, cap, com);
    }
}

/* 正在发声的排前面，其次按名称、PID —— 与“用户在 doctor 里最想先看到什么”一致 */
static int audio_process_cmp(const void *a, const void *b)
{
    const whispr_audio_process_t *pa = (const whispr_audio_process_t *)a;
    const whispr_audio_process_t *pb = (const whispr_audio_process_t *)b;

    if (pa->is_running_output != pb->is_running_output) {
        return pa->is_running_output ? -1 : 1;
    }
    int by_name = strcasecmp(pa->name, pb->name);
    if (by_name != 0) {
        return by_name;
    }
    return (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
}

int whispr_mac_list_audio_processes(whispr_audio_process_t *out, size_t max_count)
{
    if (out == NULL && max_count != 0) {
        return -WHISPR_ERR_INVALID_ARG;
    }
    if (!ca_process_objects_available()) {
        return -WHISPR_ERR_AUDIO_DEVICE;
    }

    @autoreleasepool {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyProcessObjectList,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr) {
            return -WHISPR_ERR_AUDIO_DEVICE;
        }
        size_t id_count = (size_t)size / sizeof(AudioObjectID);
        if (id_count == 0) {
            return 0;
        }

        AudioObjectID *ids = (AudioObjectID *)calloc(id_count, sizeof(AudioObjectID));
        if (ids == NULL) {
            return -WHISPR_ERR_OOM;
        }
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, ids) != noErr) {
            free(ids);
            return -WHISPR_ERR_AUDIO_DEVICE;
        }
        id_count = (size_t)size / sizeof(AudioObjectID);

        whispr_audio_process_t *tmp =
            (whispr_audio_process_t *)calloc(id_count, sizeof(whispr_audio_process_t));
        if (tmp == NULL) {
            free(ids);
            return -WHISPR_ERR_OOM;
        }

        size_t count = 0;
        for (size_t i = 0; i < id_count; i++) {
            pid_t pid = 0;
            if (!ca_get_data(ids[i], kAudioProcessPropertyPID, kAudioObjectPropertyScopeGlobal,
                             &pid, (UInt32)sizeof(pid))
                || pid <= 0) {
                continue;   /* 进程刚退出：Process 对象还在但 PID 已经没了 */
            }

            whispr_audio_process_t *p = &tmp[count];
            memset(p, 0, sizeof(*p));
            p->pid = (int32_t)pid;

            UInt32 running = 0;
            if (ca_get_data(ids[i], kAudioProcessPropertyIsRunningOutput,
                            kAudioObjectPropertyScopeGlobal, &running, (UInt32)sizeof(running))) {
                p->is_running_output = running != 0;
            }

            ca_copy_cfstring(ids[i], kAudioProcessPropertyBundleID,
                             kAudioObjectPropertyScopeGlobal, p->bundle_id, sizeof(p->bundle_id));
            process_display_name(pid, p->name, sizeof(p->name));
            if (p->name[0] == '\0') {
                if (p->bundle_id[0] != '\0') {
                    copy_utf8_truncated(p->name, sizeof(p->name), p->bundle_id);
                } else {
                    snprintf(p->name, sizeof(p->name), "pid %d", (int)pid);
                }
            }
            count++;
        }
        free(ids);

        if (count > 1) {
            qsort(tmp, count, sizeof(tmp[0]), audio_process_cmp);
        }

        if (out == NULL) {
            free(tmp);
            return (int)count;
        }
        size_t written = count < max_count ? count : max_count;
        if (written > 0) {
            memcpy(out, tmp, written * sizeof(whispr_audio_process_t));
        }
        free(tmp);
        return (int)written;
    }
}

/* ========================== 系统音频能力状态 ========================== */

whispr_error_t whispr_mac_sys_audio_caps(whispr_sys_audio_caps_t *out)
{
    if (out == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    if (ca_process_objects_available()) {
        out->supported  = true;
        out->permission = whispr_mac_sys_audio_permission();
    } else {
        out->supported  = false;
        out->permission = WHISPR_PERM_UNKNOWN;
    }
    return WHISPR_OK;
}

/* =========================== 设备热插拔监听 =========================== */

/*
 * AudioObjectAddPropertyListenerBlock 的 listener block 必须用**同一个 block
 * 指针**才能注销，所以把 block 存进字典（key = 令牌）。block 在 ARC 下由字典
 * 持有，注销时一起释放 —— 这是本文件里唯一需要显式管理生命周期的 ObjC 对象。
 *
 * 回调跑在自建的串行 dispatch 队列上（不能用 main queue：守护进程没有跑
 * runloop 的主线程），因此回调实现必须非阻塞。
 */
static pthread_mutex_t      g_devlistener_lock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t     g_devlistener_queue;
static NSMutableDictionary *g_devlisteners;
static uint64_t             g_devlistener_next_token = 1;
static _Atomic uint64_t     g_devices_generation;

static const AudioObjectPropertyAddress kDevicesPropertyAddress = {
    kAudioHardwarePropertyDevices,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain
};

/*
 * 队列身份标记：注销监听时要 dispatch_sync 排空在飞 block（quiesce），
 * 但如果注销恰好在监听队列线程上被调用（例如回调里自行注销），
 * dispatch_sync 到自己的队列会死锁 —— 用 queue-specific 标记识别这种情形。
 */
static const char kDevListenerQueueKey;

whispr_error_t whispr_mac_add_device_listener(whispr_devices_changed_fn fn,
                                              void *ctx,
                                              uint64_t *out_token)
{
    if (fn == NULL || out_token == NULL) {
        if (out_token != NULL) {
            *out_token = 0;
        }
        return WHISPR_ERR_INVALID_ARG;
    }
    *out_token = 0;

    @autoreleasepool {
        pthread_mutex_lock(&g_devlistener_lock);

        if (g_devlistener_queue == NULL) {
            g_devlistener_queue = dispatch_queue_create("com.emacs-whispr.devices",
                                                       DISPATCH_QUEUE_SERIAL);
            if (g_devlistener_queue == NULL) {
                pthread_mutex_unlock(&g_devlistener_lock);
                return WHISPR_ERR_INTERNAL;
            }
            /* 供 whispr_mac_remove_device_listener() 判断“我是否已在队列上” */
            dispatch_queue_set_specific(g_devlistener_queue, &kDevListenerQueueKey,
                                        (void *)&kDevListenerQueueKey, NULL);
        }
        if (g_devlisteners == nil) {
            g_devlisteners = [[NSMutableDictionary alloc] initWithCapacity:4];
            if (g_devlisteners == nil) {
                pthread_mutex_unlock(&g_devlistener_lock);
                return WHISPR_ERR_OOM;
            }
        }

        /* 只捕获 C 函数指针 + void*：block 里不碰任何 ObjC 状态 */
        AudioObjectPropertyListenerBlock block =
            ^(UInt32 in_number_addresses, const AudioObjectPropertyAddress *in_addresses) {
                (void)in_number_addresses;
                (void)in_addresses;
                atomic_fetch_add_explicit(&g_devices_generation, 1, memory_order_release);
                fn(ctx);
            };
        AudioObjectPropertyListenerBlock stored = [block copy];

        OSStatus st = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject,
                                                          &kDevicesPropertyAddress,
                                                          g_devlistener_queue,
                                                          stored);
        if (st != noErr) {
            pthread_mutex_unlock(&g_devlistener_lock);
            return WHISPR_ERR_INTERNAL;
        }

        uint64_t token = g_devlistener_next_token++;
        g_devlisteners[[NSNumber numberWithUnsignedLongLong:token]] = stored;

        pthread_mutex_unlock(&g_devlistener_lock);
        *out_token = token;
        return WHISPR_OK;
    }
}

void whispr_mac_remove_device_listener(uint64_t token)
{
    if (token == 0) {
        return;
    }

    dispatch_queue_t drain_queue = NULL;

    @autoreleasepool {
        pthread_mutex_lock(&g_devlistener_lock);

        NSNumber *key = [NSNumber numberWithUnsignedLongLong:token];
        AudioObjectPropertyListenerBlock stored = g_devlisteners[key];
        if (stored != nil) {
            (void)AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject,
                                                         &kDevicesPropertyAddress,
                                                         g_devlistener_queue,
                                                         stored);
            [g_devlisteners removeObjectForKey:key];
            /* HAL 只是不再投递新事件；已经投递到串行队列上的 block
             * 仍可能正在执行或排队。把队列带出去，在锁外排空。 */
            drain_queue = g_devlistener_queue;
        }
        /* 全部注销后把字典也放掉，避免进程生命周期里挂着一个空容器 */
        if (g_devlisteners != nil && g_devlisteners.count == 0) {
            g_devlisteners = nil;
        }

        pthread_mutex_unlock(&g_devlistener_lock);
    }

    /*
     * quiesce：串行队列上排一个空 block 并同步等待。前面已经投递的监听
     * 回调会先跑完，dispatch_sync 返回后保证没有在飞回调还持有调用方的
     * ctx（调用方因此可以安全释放 ctx 指向的对象）。
     *
     * 锁已在上面释放：回调实现不加 g_devlistener_lock，这里不会与它互锁。
     * 若当前线程就是监听队列（回调里注销自己），同步等待会死锁，跳过。
     */
    if (drain_queue != NULL
        && dispatch_get_specific(&kDevListenerQueueKey) == NULL) {
        dispatch_sync(drain_queue, ^{ /* 排空在飞回调 */ });
    }
}

uint64_t whispr_mac_device_change_generation(void)
{
    return atomic_load_explicit(&g_devices_generation, memory_order_acquire);
}

/* ====================== 系统音频采集（Process Tap） ====================== */

/* 默认缓冲 2 秒（原生采样率下）——会议场景下消费线程偶尔被 ASR 拖慢几百毫秒
 * 也不会溢出；48 kHz 双声道约 1 MB。 */
#define SYS_TAP_DEFAULT_SECONDS     2u

/* Tap 的原生输出声道数上限：Process Tap 是立体声下混，超过 2 声道说明拿到
 * 的不是我们要求的格式，直接报错比静默乱混更安全。 */
#define SYS_TAP_MAX_CHANNELS        8u

/* 消费者单次调用可以要求的最大输出帧数（16 kHz）：8192 帧 = 512 ms */
#define SYS_TAP_READ_FRAMES_MAX     8192u

/* 重采样器输出可能比请求多出几帧（比率取整 + 内部相位），余量缓存在这里。
 * 必须 >= SYS_TAP_READ_FRAMES_MAX 之外可能溢出的量，给足即可。 */
#define SYS_TAP_PENDING_MAX         1024u

struct whispr_sys_audio {
    whispr_sys_audio_config_t cfg;

    /* 硬件回调 -> 消费者：原生交错 float32 采样点（不是帧）。
     * start() 在 AudioDeviceStart() 之前分配，回调里只写不读。 */
    whispr_ringbuf_t *ring;

    uint32_t native_rate;   /* 原生采样率（通常 48000） */
    uint32_t channels;      /* 原生声道数（通常 2） */

    /* CoreAudio 对象：销毁顺序固定 tap <- agg <- proc（见 sys_audio_release） */
    AudioObjectID        tap_id;
    AudioObjectID        agg_id;
    AudioDeviceIOProcID  proc_id;
    bool                 device_started;

    /* 消费者侧重采样（状态化，跨调用连续维护滤波器状态） */
    ma_resampler resampler;
    bool         resampler_ready;

    /* 消费者侧预分配暂存区（热路径零分配） */
    float *raw;             /* 原生交错采样点 */
    size_t raw_samples;
    float *mono;            /* 原生采样率、单声道 */
    size_t mono_frames;
    float *out;             /* 重采样后的 16 kHz 帧 */
    size_t out_frames;
    float  pending[SYS_TAP_PENDING_MAX];
    size_t pending_frames;

    whispr_perm_status_t permission;
    char                 detail[WHISPR_ERRMSG_MAX];
    _Atomic bool         running;
};

/*
 * Process Tap 的两个入口包一层 @available。部署目标仍是 14.0（12.3–14.1 回退
 * ScreenCaptureKit 属于后续里程碑），所以必须显式把 14.2 才有的符号关在
 * @available 里，否则 -Wunguarded-availability-new 会报未受保护的可用性。
 */
static OSStatus sys_tap_create(CATapDescription *desc, AudioObjectID *out_tap)
{
    if (@available(macOS 14.2, *)) {
        return AudioHardwareCreateProcessTap(desc, out_tap);
    }
    return (OSStatus)kAudioHardwareUnsupportedOperationError;
}

static void sys_tap_destroy(AudioObjectID tap)
{
    if (@available(macOS 14.2, *)) {
        (void)AudioHardwareDestroyProcessTap(tap);
    }
}

/* 非 RT 路径的 detail 记录（start 的各种失败分支） */
static void sys_audio_detail(whispr_sys_audio_t *sa, const char *fmt, ...)
{
    if (sa == NULL || fmt == NULL) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(sa->detail, sizeof(sa->detail), fmt, ap);
    va_end(ap);
}

/* 4 字符 OSStatus -> 可读文本，便于用户在 stderr/JSON 里搜索 */
static void sys_audio_status_str(OSStatus st, char *dst, size_t cap)
{
    if (cap < 16) {
        if (cap > 0) {
            dst[0] = '\0';
        }
        return;
    }
    unsigned int v = (unsigned int)st;
    char c0 = (char)((v >> 24) & 0xFF);
    char c1 = (char)((v >> 16) & 0xFF);
    char c2 = (char)((v >> 8) & 0xFF);
    char c3 = (char)(v & 0xFF);
    bool printable = c0 > 0x20 && c0 < 0x7F && c1 > 0x20 && c1 < 0x7F
                  && c2 > 0x20 && c2 < 0x7F && c3 > 0x20 && c3 < 0x7F;
    if (printable) {
        snprintf(dst, cap, "%d ('%c%c%c%c')", (int)st, c0, c1, c2, c3);
    } else {
        snprintf(dst, cap, "%d", (int)st);
    }
}

/*
 * 硬件 IOProc。**实时上下文**，只允许下面这些操作：
 *   - 读几个只在 start() 里写过一次、之后不再改变的结构体字段
 *   - whispr_ringbuf_writable() / whispr_ringbuf_write()（原子 + memcpy）
 * 禁止：malloc / free / 锁 / printf / ObjC 消息 / 重采样 / 事件推送 / 系统调用。
 */
static OSStatus sys_tap_ioproc(AudioObjectID device,
                               const AudioTimeStamp *now,
                               const AudioBufferList *input,
                               const AudioTimeStamp *input_time,
                               AudioBufferList *output,
                               const AudioTimeStamp *output_time,
                               void *ctx)
{
    (void)device;
    (void)now;
    (void)input_time;
    (void)output;
    (void)output_time;

    whispr_sys_audio_t *sa = (whispr_sys_audio_t *)ctx;
    if (sa == NULL) {
        return noErr;   /* 只剩静态只读访问，不可能是空指针 */
    }
    whispr_ringbuf_t *rb = sa->ring;
    if (rb == NULL || input == NULL || input->mNumberBuffers == 0) {
        return noErr;
    }

    const AudioBuffer *buf = &input->mBuffers[0];
    if (buf->mData == NULL) {
        return noErr;
    }

    size_t samples = (size_t)buf->mDataByteSize / sizeof(float);
    size_t ch      = (size_t)sa->channels;
    if (ch > 1) {
        /* 保持“环形缓冲里的采样点数永远是声道数的整数倍”这一不变量：
         * 否则写满时截断到奇数会让后续帧左右声道错位（隐性串音）。 */
        samples -= samples % ch;
        size_t free_samples = whispr_ringbuf_writable(rb);
        if (free_samples < samples) {
            samples = free_samples - (free_samples % ch);
        }
    }
    if (samples != 0) {
        (void)whispr_ringbuf_write(rb, (const float *)buf->mData, samples);
    }
    return noErr;
}

/*
 * 释放全部采集资源。顺序是硬性约定（Apple 要求先停 IO 再拆聚合设备）：
 *   1. AudioDeviceStop
 *   2. AudioDeviceDestroyIOProcID
 *   3. AudioHardwareDestroyAggregateDevice
 *   4. AudioHardwareDestroyProcessTap
 * 然后才是我们自己的重采样器 / 缓冲。任何字段为空都会跳过，可重复调用，
 * 也可在 start() 的任意失败分支上调用（幂等回滚）。
 */
static void sys_audio_release(whispr_sys_audio_t *sa)
{
    if (sa == NULL) {
        return;
    }

    if (sa->proc_id != NULL) {
        if (sa->device_started && sa->agg_id != kAudioObjectUnknown) {
            (void)AudioDeviceStop(sa->agg_id, sa->proc_id);
        }
        sa->device_started = false;
        if (sa->agg_id != kAudioObjectUnknown) {
            (void)AudioDeviceDestroyIOProcID(sa->agg_id, sa->proc_id);
        }
        sa->proc_id = NULL;
    }
    if (sa->agg_id != kAudioObjectUnknown) {
        (void)AudioHardwareDestroyAggregateDevice(sa->agg_id);
        sa->agg_id = kAudioObjectUnknown;
    }
    if (sa->tap_id != kAudioObjectUnknown) {
        sys_tap_destroy(sa->tap_id);
        sa->tap_id = kAudioObjectUnknown;
    }

    if (sa->resampler_ready) {
        (void)ma_resampler_uninit(&sa->resampler, NULL);
        sa->resampler_ready = false;
    }
    free(sa->raw);
    sa->raw          = NULL;
    sa->raw_samples  = 0;
    free(sa->mono);
    sa->mono         = NULL;
    sa->mono_frames  = 0;
    free(sa->out);
    sa->out          = NULL;
    sa->out_frames   = 0;
    sa->pending_frames = 0;

    whispr_ringbuf_destroy(sa->ring);
    sa->ring = NULL;

    atomic_store_explicit(&sa->running, false, memory_order_release);
}

whispr_sys_audio_t *whispr_sys_audio_create(const whispr_sys_audio_config_t *cfg)
{
    whispr_sys_audio_t *sa = (whispr_sys_audio_t *)calloc(1, sizeof(*sa));
    if (sa == NULL) {
        return NULL;
    }

    if (cfg != NULL) {
        sa->cfg = *cfg;
    } else {
        memset(&sa->cfg, 0, sizeof(sa->cfg));
    }
    if (sa->cfg.target_pid < 0) {
        sa->cfg.target_pid = 0;
    }

    sa->tap_id    = kAudioObjectUnknown;
    sa->agg_id    = kAudioObjectUnknown;
    sa->permission = WHISPR_PERM_UNKNOWN;
    atomic_init(&sa->running, false);
    return sa;
}

/*
 * 从聚合设备（Tap 的宿主）读取真实输入格式。理论上 kAudioTapPropertyFormat
 * 也能拿到同样的信息，但 IOProc 收到的是聚合设备 input scope 的格式，
 * 必须按它来配置环形缓冲，否则读写会错位。
 */
static bool sys_audio_query_format(AudioObjectID agg_id, AudioObjectID tap_id,
                                  AudioStreamBasicDescription *out_fmt)
{
    memset(out_fmt, 0, sizeof(*out_fmt));

    if (agg_id != kAudioObjectUnknown) {
        AudioObjectPropertyAddress addr = {
            kAudioDevicePropertyStreamFormat,
            kAudioObjectPropertyScopeInput,
            kAudioObjectPropertyElementMain
        };
        UInt32 size = (UInt32)sizeof(*out_fmt);
        if (AudioObjectGetPropertyData(agg_id, &addr, 0, NULL, &size, out_fmt) == noErr
            && out_fmt->mSampleRate > 0.0 && out_fmt->mChannelsPerFrame > 0) {
            return true;
        }
    }

    memset(out_fmt, 0, sizeof(*out_fmt));
    if (tap_id != kAudioObjectUnknown) {
        AudioObjectPropertyAddress addr = {
            kAudioTapPropertyFormat,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        UInt32 size = (UInt32)sizeof(*out_fmt);
        if (AudioObjectGetPropertyData(tap_id, &addr, 0, NULL, &size, out_fmt) == noErr
            && out_fmt->mSampleRate > 0.0 && out_fmt->mChannelsPerFrame > 0) {
            return true;
        }
    }
    return false;
}

whispr_error_t whispr_sys_audio_start(whispr_sys_audio_t *sa)
{
    if (sa == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&sa->running, memory_order_acquire)) {
        return WHISPR_OK;   /* 幂等 */
    }

    sa->detail[0] = '\0';

    if (!ca_process_objects_available()) {
        sys_audio_detail(sa, "系统音频内录需要 macOS 14.2+（Core Audio Process Tap）");
        return WHISPR_ERR_AUDIO_DEVICE;
    }

    /* 显式权限检查：TCC 状态先记下来，失败时用它决定错误码的含义 */
    sa->permission = whispr_mac_sys_audio_permission();
    if (sa->permission == WHISPR_PERM_DENIED || sa->permission == WHISPR_PERM_RESTRICTED) {
        sys_audio_detail(sa,
                         "系统音频捕获被拒绝：请到「系统设置 > 隐私与安全性 > "
                         "屏幕与系统音频录制」勾选 WhisperCore 后重试");
        return WHISPR_ERR_PERM_SYSTEM;
    }
    if (sa->cfg.require_permission && sa->permission != WHISPR_PERM_AUTHORIZED) {
        sys_audio_detail(sa,
                         "系统音频捕获尚未授权：请到「系统设置 > 隐私与安全性 > "
                         "屏幕与系统音频录制」勾选 WhisperCore 后重试");
        return WHISPR_ERR_PERM_SYSTEM;
    }

    /* 目标 PID 必须在创建任何 CoreAudio 对象之前解析掉：失败路径最简单，
     * 也避免“Tap 建好了才发现目标不存在”这种半成品状态。 */
    AudioObjectID target_obj = kAudioObjectUnknown;
    if (sa->cfg.target_pid > 0
        && !ca_translate_pid((pid_t)sa->cfg.target_pid, &target_obj)) {
        sys_audio_detail(sa,
                         "找不到 PID %d 对应的 CoreAudio 进程对象"
                         "（该 App 可能没有音频活动或已退出）",
                         sa->cfg.target_pid);
        return WHISPR_ERR_NOT_FOUND;
    }

    /* 自激防护：把自己排除掉。否则一旦本进程也播放声音（提示音/回放），
     * 就会被自己录进来形成正反馈。 */
    NSMutableArray<NSNumber *> *excluded = [NSMutableArray arrayWithCapacity:2];
    AudioObjectID self_obj = kAudioObjectUnknown;
    if (ca_translate_pid(getpid(), &self_obj)) {
        [excluded addObject:[NSNumber numberWithUnsignedInt:self_obj]];
    }
    if (sa->cfg.exclude_pid > 0 && sa->cfg.exclude_pid != getpid()) {
        AudioObjectID other = kAudioObjectUnknown;
        if (ca_translate_pid((pid_t)sa->cfg.exclude_pid, &other) && other != self_obj) {
            [excluded addObject:[NSNumber numberWithUnsignedInt:other]];
        }
    }

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));

    @autoreleasepool {
        CATapDescription *desc = nil;
        if (target_obj != kAudioObjectUnknown) {
            /* 定向捕获单个 App：白名单里只有它 */
            desc = [[CATapDescription alloc]
                       initStereoMixdownOfProcesses:@[ [NSNumber numberWithUnsignedInt:target_obj] ]];
        } else {
            /* 全系统立体声下混，排除自身 */
            desc = [[CATapDescription alloc]
                       initStereoGlobalTapButExcludeProcesses:excluded];
        }
        if (desc == nil) {
            sys_audio_detail(sa, "无法创建 CATapDescription（内存不足？）");
            sys_audio_release(sa);
            return WHISPR_ERR_OOM;
        }

        NSUUID *tap_uuid = [NSUUID UUID];
        desc.name         = @"emacs-whispr system tap";
        desc.UUID         = tap_uuid;
        desc.privateTap   = YES;             /* 只本进程可见，不污染系统设备列表 */
        desc.muteBehavior = CATapUnmuted;    /* 抓取的同时照常从扬声器出声 */

        AudioObjectID tap = kAudioObjectUnknown;
        OSStatus st = sys_tap_create(desc, &tap);
        if (st != noErr || tap == kAudioObjectUnknown) {
            char status[32];
            sys_audio_status_str(st, status, sizeof(status));
            if (sa->permission != WHISPR_PERM_AUTHORIZED) {
                sys_audio_detail(sa,
                                 "系统音频捕获未授权（macOS 拒绝创建 Process Tap，CoreAudio 错误 %s）："
                                 "请到「系统设置 > 隐私与安全性 > 屏幕与系统音频录制」勾选 WhisperCore",
                                 status);
                sys_audio_release(sa);
                return WHISPR_ERR_PERM_SYSTEM;
            }
            sys_audio_detail(sa, "AudioHardwareCreateProcessTap 失败：CoreAudio 错误 %s", status);
            sys_audio_release(sa);
            return WHISPR_ERR_AUDIO_DEVICE;
        }
        sa->tap_id = tap;

        NSDictionary *sub_tap = @{
            @(kAudioSubTapUIDKey): tap_uuid.UUIDString,
            @(kAudioSubTapDriftCompensationKey): @0,
        };
        NSMutableDictionary *agg_desc = [@{
            @(kAudioAggregateDeviceUIDKey):
                [NSString stringWithFormat:@"com.emacs-whispr.systap.%@", tap_uuid.UUIDString],
            @(kAudioAggregateDeviceNameKey): @"WhisperCore System Tap",
            @(kAudioAggregateDeviceIsPrivateKey): @1,      /* 私有：只属于本进程，退出即消失 */
            @(kAudioAggregateDeviceIsStackedKey): @0,
            @(kAudioAggregateDeviceTapAutoStartKey): @1,   /* 等到第一个 tap 真的出声再启动 */
            @(kAudioAggregateDeviceTapListKey): @[ sub_tap ],
        } mutableCopy];
        if (agg_desc == nil) {
            sys_audio_detail(sa, "无法构造 Aggregate Device 描述（内存不足？）");
            sys_audio_release(sa);
            return WHISPR_ERR_OOM;
        }

        AudioObjectID agg = kAudioObjectUnknown;
        st = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)agg_desc, &agg);
        if (st != noErr || agg == kAudioObjectUnknown) {
            char status[32];
            sys_audio_status_str(st, status, sizeof(status));
            sys_audio_detail(sa, "AudioHardwareCreateAggregateDevice 失败：CoreAudio 错误 %s", status);
            sys_audio_release(sa);
            return WHISPR_ERR_AUDIO_DEVICE;
        }
        sa->agg_id = agg;

        if (!sys_audio_query_format(agg, tap, &fmt)) {
            sys_audio_detail(sa, "无法读取 Tap 聚合设备的输入格式");
            sys_audio_release(sa);
            return WHISPR_ERR_AUDIO_DEVICE;
        }
    }

    /* 只接受交错的 float32 PCM：非交错（mNumberBuffers > 1）或多平面格式
     * 我们不会拼帧，强行处理只会得到错位的噪声。 */
    bool is_float  = (fmt.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    bool is_packed = (fmt.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0;
    if (fmt.mFormatID != kAudioFormatLinearPCM || !is_float || !is_packed
        || fmt.mBitsPerChannel != 32) {
        sys_audio_detail(sa,
                         "Tap 输出不是交错 float32 PCM（formatID=0x%08x flags=0x%08x bits=%u）",
                         (unsigned)fmt.mFormatID, (unsigned)fmt.mFormatFlags,
                         (unsigned)fmt.mBitsPerChannel);
        sys_audio_release(sa);
        return WHISPR_ERR_AUDIO_DEVICE;
    }
    if (fmt.mChannelsPerFrame == 0 || fmt.mChannelsPerFrame > SYS_TAP_MAX_CHANNELS
        || fmt.mSampleRate < 8000.0 || fmt.mSampleRate > 384000.0) {
        sys_audio_detail(sa, "Tap 输出格式超出预期（%.0f Hz / %u 声道）",
                         fmt.mSampleRate, (unsigned)fmt.mChannelsPerFrame);
        sys_audio_release(sa);
        return WHISPR_ERR_AUDIO_DEVICE;
    }

    sa->native_rate = (uint32_t)llround(fmt.mSampleRate);
    sa->channels    = fmt.mChannelsPerFrame;

    /* ---- 预分配缓冲：全部在 AudioDeviceStart 之前完成，回调里零分配 ---- */
    size_t ring_frames = sa->cfg.ring_capacity > 0
                             ? sa->cfg.ring_capacity
                             : (size_t)sa->native_rate * SYS_TAP_DEFAULT_SECONDS;
    if (ring_frames < 1024) {
        ring_frames = 1024;
    }
    sa->ring = whispr_ringbuf_create(ring_frames * sa->channels);
    if (sa->ring == NULL) {
        sys_audio_detail(sa, "环形缓冲分配失败（%zu 帧 x %u 声道）",
                         ring_frames, (unsigned)sa->channels);
        sys_audio_release(sa);
        return WHISPR_ERR_OOM;
    }

    /* 一次最多读多少原生帧：把 8192 帧（16 kHz）换算回原生采样率，再留 2 帧余量 */
    size_t native_max = SYS_TAP_READ_FRAMES_MAX * (size_t)sa->native_rate
                        / (size_t)WHISPR_SAMPLE_RATE + 2;
    if (native_max > ring_frames) {
        native_max = ring_frames;
    }

    sa->raw_samples = native_max * sa->channels;
    sa->raw  = (float *)calloc(sa->raw_samples, sizeof(float));
    sa->mono_frames = native_max;
    sa->mono = (float *)calloc(sa->mono_frames, sizeof(float));
    sa->out_frames  = SYS_TAP_READ_FRAMES_MAX + SYS_TAP_PENDING_MAX;
    sa->out  = (float *)calloc(sa->out_frames, sizeof(float));
    if (sa->raw == NULL || sa->mono == NULL || sa->out == NULL) {
        sys_audio_detail(sa, "重采样暂存区分配失败");
        sys_audio_release(sa);
        return WHISPR_ERR_OOM;
    }

    /* 原生采样率恰好 16 kHz 时不用重采样器（避免空转与额外延迟） */
    if (sa->native_rate != WHISPR_SAMPLE_RATE) {
        ma_resampler_config rcfg = ma_resampler_config_init(ma_format_f32, 1,
                                                            sa->native_rate,
                                                            WHISPR_SAMPLE_RATE,
                                                            ma_resample_algorithm_linear);
        /* 下采样必须先抗混叠：把低通阶数拉满，阻止 8 kHz 以上的能量折回语音带
         * （那是 ASR 幻觉的主要来源之一）。滤波器状态跨调用连续维护。 */
        rcfg.linear.lpfOrder = MA_MAX_FILTER_ORDER;
        if (ma_resampler_init(&rcfg, NULL, &sa->resampler) != MA_SUCCESS) {
            sys_audio_detail(sa, "重采样器初始化失败（%u Hz -> %d Hz）",
                             (unsigned)sa->native_rate, WHISPR_SAMPLE_RATE);
            sys_audio_release(sa);
            return WHISPR_ERR_INTERNAL;
        }
        sa->resampler_ready = true;
    }

    AudioDeviceIOProcID proc = NULL;
    OSStatus st = AudioDeviceCreateIOProcID(sa->agg_id, sys_tap_ioproc, sa, &proc);
    if (st != noErr || proc == NULL) {
        char status[32];
        sys_audio_status_str(st, status, sizeof(status));
        sys_audio_detail(sa, "AudioDeviceCreateIOProcID 失败：CoreAudio 错误 %s", status);
        sys_audio_release(sa);
        return WHISPR_ERR_AUDIO_DEVICE;
    }
    sa->proc_id = proc;

    st = AudioDeviceStart(sa->agg_id, sa->proc_id);
    if (st != noErr) {
        char status[32];
        sys_audio_status_str(st, status, sizeof(status));
        sys_audio_detail(sa, "AudioDeviceStart 失败：CoreAudio 错误 %s", status);
        sys_audio_release(sa);
        return WHISPR_ERR_AUDIO_DEVICE;
    }
    sa->device_started = true;

    atomic_store_explicit(&sa->running, true, memory_order_release);
    return WHISPR_OK;
}

void whispr_sys_audio_stop(whispr_sys_audio_t *sa)
{
    sys_audio_release(sa);
}

void whispr_sys_audio_destroy(whispr_sys_audio_t *sa)
{
    if (sa == NULL) {
        return;
    }
    sys_audio_release(sa);
    free(sa);
}

size_t whispr_sys_audio_read_16k(whispr_sys_audio_t *sa, float *dst, size_t max_frames)
{
    if (sa == NULL || dst == NULL || max_frames == 0) {
        return 0;
    }
    if (!atomic_load_explicit(&sa->running, memory_order_acquire)) {
        return 0;
    }
    if (max_frames > SYS_TAP_READ_FRAMES_MAX) {
        max_frames = SYS_TAP_READ_FRAMES_MAX;
    }

    size_t written = 0;

    /* 1) 先把上一次没搬完的重采样结果交付掉 */
    if (sa->pending_frames > 0) {
        size_t n = sa->pending_frames < max_frames ? sa->pending_frames : max_frames;
        memcpy(dst, sa->pending, n * sizeof(float));
        if (n < sa->pending_frames) {
            memmove(sa->pending, sa->pending + n,
                    (sa->pending_frames - n) * sizeof(float));
        }
        sa->pending_frames -= n;
        written = n;
        if (written == max_frames) {
            return written;
        }
    }

    size_t ch = (size_t)sa->channels;
    if (ch == 0 || sa->ring == NULL || sa->raw == NULL) {
        return written;
    }

    /* 2) 算出产出剩余帧所需的原生帧数，然后一次性读出来 */
    size_t need_out = max_frames - written;
    size_t native_frames = need_out * (size_t)sa->native_rate / (size_t)WHISPR_SAMPLE_RATE + 2;
    size_t native_cap = sa->raw_samples / ch;
    if (native_frames > native_cap) {
        native_frames = native_cap;
    }
    size_t native_samples = native_frames * ch;

    size_t got = whispr_ringbuf_read(sa->ring, sa->raw, native_samples);
    size_t frames_native = got / ch;
    if (frames_native == 0) {
        return written;
    }

    /* 3) 下混：单声道直拷，多声道取平均（Tap 是立体声下混，取平均不会削电平） */
    if (ch == 1) {
        memcpy(sa->mono, sa->raw, frames_native * sizeof(float));
    } else {
        float inv = 1.0f / (float)ch;
        for (size_t f = 0; f < frames_native; f++) {
            const float *src = sa->raw + f * ch;
            float sum = 0.0f;
            for (size_t c = 0; c < ch; c++) {
                sum += src[c];
            }
            sa->mono[f] = sum * inv;
        }
    }

    /* 4) 状态化重采样到 16 kHz（原生已是 16 kHz 时直接拷贝） */
    size_t produced = 0;
    if (!sa->resampler_ready) {
        produced = frames_native < need_out ? frames_native : need_out;
        memcpy(dst + written, sa->mono, produced * sizeof(float));
    } else {
        /* ma_resampler 的 pFrameCountOut 是**入参容量 + 出参实际产量**：
         * 初始必须写成 out 缓冲的真实容量，否则它会认为无处可写而不产出任何帧。
         */
        ma_uint64 in_frames  = (ma_uint64)frames_native;
        ma_uint64 out_frames = (ma_uint64)sa->out_frames;
        if (ma_resampler_process_pcm_frames(&sa->resampler, sa->mono, &in_frames,
                                            sa->out, &out_frames) != MA_SUCCESS) {
            return written;
        }
        produced = (size_t)out_frames;
        size_t take = produced < need_out ? produced : need_out;
        if (take > 0) {
            memcpy(dst + written, sa->out, take * sizeof(float));
        }
        if (produced > take) {
            size_t extra = produced - take;
            if (extra > SYS_TAP_PENDING_MAX) {
                extra = SYS_TAP_PENDING_MAX;   /* 理论上到不了这里 */
            }
            memcpy(sa->pending, sa->out + take, extra * sizeof(float));
            sa->pending_frames = extra;
        }
        produced = take;
    }

    return written + produced;
}

bool whispr_sys_audio_running(const whispr_sys_audio_t *sa)
{
    if (sa == NULL) {
        return false;
    }
    return atomic_load_explicit(&((whispr_sys_audio_t *)sa)->running, memory_order_acquire);
}

uint32_t whispr_sys_audio_native_rate(const whispr_sys_audio_t *sa)
{
    return sa != NULL ? sa->native_rate : 0;
}

uint32_t whispr_sys_audio_native_channels(const whispr_sys_audio_t *sa)
{
    return sa != NULL ? sa->channels : 0;
}

uint64_t whispr_sys_audio_overflow_samples(const whispr_sys_audio_t *sa)
{
    if (sa == NULL || sa->ring == NULL) {
        return 0;
    }
    return whispr_ringbuf_overflow(sa->ring);
}

const char *whispr_sys_audio_detail(const whispr_sys_audio_t *sa)
{
    return sa != NULL ? sa->detail : "";
}

/* ==========================================================================
 * V4：macOS 27.3 平台能力底座
 *
 *   1. AVCaptureDevice 麦克风模式（标准 / 宽谱 / 语音突显）
 *   2. IOKit AppleClamshellState 合盖查询
 *   3. 输入设备传输类型（按 UID，区分内置麦与外接麦）
 *   4. IOPMAssertion + NSProcessInfo Activity 防休眠 / 防 App Nap 守护句柄
 *   5. 可选 AVAudioEngine + VoiceProcessingIO 采集（macOS 27.0+ 实时安全回调）
 *
 * 本段全部导出函数都包裹 @autoreleasepool，且 IOKit / CoreFoundation 对象
 * 严格成对释放（IOObjectRelease / CFRelease / CFBridgingRelease），
 * 在 ASan 下零泄漏。
 * ========================================================================== */

/* ------------------------------ 麦克风模式 ------------------------------ */

static whispr_mic_mode_t map_mic_mode(AVCaptureMicrophoneMode mode)
{
    switch (mode) {
    case AVCaptureMicrophoneModeStandard:       return WHISPR_MIC_MODE_STANDARD;
    case AVCaptureMicrophoneModeWideSpectrum:   return WHISPR_MIC_MODE_WIDE_SPECTRUM;
    case AVCaptureMicrophoneModeVoiceIsolation: return WHISPR_MIC_MODE_VOICE_ISOLATION;
    }
    return WHISPR_MIC_MODE_UNKNOWN;
}

whispr_mic_mode_t whispr_mac_active_mic_mode(void)
{
    @autoreleasepool {
        /* 类属性，不依赖任何捕捉会话，也不需要 TCC 授权 */
        return map_mic_mode([AVCaptureDevice activeMicrophoneMode]);
    }
}

whispr_mic_mode_t whispr_mac_preferred_mic_mode(void)
{
    @autoreleasepool {
        return map_mic_mode([AVCaptureDevice preferredMicrophoneMode]);
    }
}

/* -------------------------------- 合盖状态 -------------------------------- */

bool whispr_mac_clamshell_state(bool *out_closed)
{
    @autoreleasepool {
        /*
         * 用 IOServiceGetMatchingService 按类名找 IOPMrootDomain，而不是写死
         * IORegistryEntryFromPath 路径：root domain 在 Intel 机上是
         * "IOService:/IOResources/IOPMrootDomain"，Apple Silicon 上却是
         * "IOService:/AppleARMPE/IOPMrootDomain"，写死路径在 M 系列上会
         * 直接查不到（返回 MACH_PORT_NULL）。按类名匹配两边都命中。
         */
        io_service_t root = IOServiceGetMatchingService(kIOMainPortDefault,
                                                        IOServiceMatching("IOPMrootDomain"));
        if (root == MACH_PORT_NULL) {
            return false;
        }

        bool found = false;
        CFTypeRef value = IORegistryEntryCreateCFProperty(root, CFSTR("AppleClamshellState"),
                                                          kCFAllocatorDefault, 0);
        if (value != NULL) {
            if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
                if (out_closed != NULL) {
                    *out_closed = CFBooleanGetValue((CFBooleanRef)value) ? true : false;
                }
                found = true;
            } else if (CFGetTypeID(value) == CFNumberGetTypeID()) {
                /* 某些机型/虚拟机会把它存成 CFNumber(0/1) */
                int32_t n = 0;
                if (CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &n)) {
                    if (out_closed != NULL) {
                        *out_closed = (n != 0);
                    }
                    found = true;
                }
            }
            CFRelease(value);       /* 与 IORegistryEntryCreateCFProperty 成对 */
        }
        IOObjectRelease(root);       /* 与 IORegistryEntryFromPath 成对 */
        return found;
    }
}

/* ---------------------------- 输入设备传输类型 ---------------------------- */

/* 按 CoreAudio UID 查设备 ID；优先返回带输入声道的那个同名设备 */
static AudioDeviceID device_by_uid(const char *uid)
{
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr
        || size == 0) {
        return kAudioObjectUnknown;
    }
    size_t count = (size_t)size / sizeof(AudioDeviceID);
    AudioDeviceID *ids = (AudioDeviceID *)calloc(count, sizeof(AudioDeviceID));
    if (ids == NULL) {
        return kAudioObjectUnknown;
    }
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, ids) != noErr) {
        free(ids);
        return kAudioObjectUnknown;
    }
    count = (size_t)size / sizeof(AudioDeviceID);

    AudioDeviceID fallback = kAudioObjectUnknown;
    for (size_t i = 0; i < count; i++) {
        char buf[WHISPR_UID_MAX];
        ca_copy_cfstring(ids[i], kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal,
                         buf, sizeof(buf));
        if (buf[0] == '\0' || strcmp(buf, uid) != 0) {
            continue;
        }
        if (device_input_channels(ids[i]) > 0) {
            fallback = ids[i];
            break;      /* 有输入声道的直接命中，不再继续找 */
        }
        if (fallback == kAudioObjectUnknown) {
            fallback = ids[i];
        }
    }
    free(ids);
    return fallback;
}

whispr_transport_t whispr_mac_input_device_transport(const char *uid)
{
    @autoreleasepool {
        AudioDeviceID dev = kAudioObjectUnknown;
        if (uid == NULL || uid[0] == '\0') {
            dev = default_input_device();
        } else {
            dev = device_by_uid(uid);
        }
        if (dev == kAudioObjectUnknown) {
            return WHISPR_TRANSPORT_UNKNOWN;
        }

        UInt32 transport = kAudioDeviceTransportTypeUnknown;
        if (!ca_get_data(dev, kAudioDevicePropertyTransportType,
                         kAudioObjectPropertyScopeGlobal, &transport, (UInt32)sizeof(transport))) {
            return WHISPR_TRANSPORT_UNKNOWN;
        }
        return map_transport(transport);
    }
}

/* ---------------------- 防休眠 / 防 App Nap 守护句柄 ---------------------- */

/*
 * 句柄同时持有 IOPMAssertion ID 与 NSProcessInfo Activity。
 *
 * NSProcessInfoActivity 是 ObjC 对象，而 ARC 不允许 C 结构体里放强引用
 * 对象指针，所以用 void* + CFBridgingRetain/CFBridgingRelease 手动管理一次
 * +1 所有权 —— 这是本结构体唯一的 ObjC 生命周期，release 时严格配对。
 *
 * 幂等释放靠一个受互斥锁保护的活跃链表：release 只在链表里找到该指针时
 * 才真正执行，重复释放（或释放一个已释放的旧地址）会静默忽略，绝不会
 * 二次 IOPMAssertionRelease 或二次 endActivity。
 */
struct whispr_power_guard {
    IOPMAssertionID          assertion;
    bool                     assertion_valid;
    void                    *activity;      /* id<NSObject>，+1 持有 */
    struct whispr_power_guard *next;        /* 活跃链表（只在 acquire/release 里动） */
};

static pthread_mutex_t        g_power_guard_lock = PTHREAD_MUTEX_INITIALIZER;
static whispr_power_guard_t  *g_power_guards;

whispr_power_guard_t *whispr_mac_power_guard_acquire(const char *reason)
{
    const char *why = (reason != NULL && reason[0] != '\0')
                          ? reason
                          : "emacs-whispr active audio recording";

    whispr_power_guard_t *g = (whispr_power_guard_t *)calloc(1, sizeof(*g));
    if (g == NULL) {
        return NULL;
    }
    g->assertion = 0;

    @autoreleasepool {
        NSString *ns_reason = [NSString stringWithUTF8String:why];
        if (ns_reason == nil) {
            free(g);
            return NULL;
        }

        IOPMAssertionID assertion_id = 0;
        IOReturn st = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep,
                                                  kIOPMAssertionLevelOn,
                                                  (__bridge CFStringRef)ns_reason,
                                                  &assertion_id);
        if (st == kIOReturnSuccess) {
            g->assertion       = assertion_id;
            g->assertion_valid = true;
        }

        /*
         * NSActivityUserInitiated 已经内含 NSActivityIdleSystemSleepDisabled；
         * 再加 LatencyCritical 让调度器别在 ASR 推理时把我们压到低 QoS 核上。
         */
        id<NSObject> activity =
            [[NSProcessInfo processInfo]
                beginActivityWithOptions:(NSActivityUserInitiated | NSActivityLatencyCritical)
                                  reason:ns_reason];
        if (activity != nil) {
            g->activity = (void *)CFBridgingRetain(activity);   /* +1，release 时平衡 */
        }

        if (!g->assertion_valid && g->activity == NULL) {
            /* 两条路都失败：仍然返回句柄会让调用方误以为受保护，直接失败 */
            free(g);
            return NULL;
        }
    }

    pthread_mutex_lock(&g_power_guard_lock);
    g->next        = g_power_guards;
    g_power_guards = g;
    pthread_mutex_unlock(&g_power_guard_lock);
    return g;
}

void whispr_mac_power_guard_release(whispr_power_guard_t *g)
{
    if (g == NULL) {
        return;
    }

    /* 先从活跃链表摘下来：只有摘成功的那一次才真正释放 */
    bool found = false;
    pthread_mutex_lock(&g_power_guard_lock);
    for (whispr_power_guard_t **pp = &g_power_guards; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == g) {
            *pp   = g->next;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_power_guard_lock);
    if (!found) {
        return;         /* 已释放过 / 非本模块分配：幂等忽略 */
    }

    @autoreleasepool {
        if (g->assertion_valid) {
            (void)IOPMAssertionRelease(g->assertion);
            g->assertion_valid = false;
            g->assertion       = 0;
        }
        if (g->activity != NULL) {
            id<NSObject> activity = (__bridge id<NSObject>)g->activity;
            [[NSProcessInfo processInfo] endActivity:activity];
            CFBridgingRelease(g->activity);     /* 平衡 acquire 时的 CFBridgingRetain */
            g->activity = NULL;
        }
        g->next = NULL;
        free(g);
    }
}

bool whispr_mac_power_guard_holds_assertion(const whispr_power_guard_t *g)
{
    return g != NULL && g->assertion_valid;
}

/* ------------------------ 实时安全 SinkNode 能力 ------------------------ */

bool whispr_mac_has_realtime_safe_sink_node(void)
{
    @autoreleasepool {
        if (@available(macOS 27.0, *)) {
            /* 只查实例响应，不真的创建节点（创建需要音频设备与 TCC） */
            return [AVAudioSinkNode instancesRespondToSelector:
                        @selector(initWithRealtimeSafeReceiverBlock:)] ? true : false;
        }
    }
    return false;
}

/* ================= AVAudioEngine + VoiceProcessingIO 采集 ================= */

#define VP_MIC_DEFAULT_SECONDS   2u      /* ringbuf 预分配 2 秒原生音频 */
#define VP_MIC_READ_FRAMES_MAX   8192u   /* 单次交付上限（512 ms @16 kHz） */
#define VP_MIC_PENDING_MAX       1024u   /* 重采样余量缓存 */
#define VP_MIC_SCRATCH_FRAMES    8192u   /* 非交错输入的交错暂存帧数 */

struct whispr_vp_mic {
    void             *engine;       /* AVAudioEngine *（CFBridgingRetain 持有） */
    void             *sink;         /* AVAudioSinkNode *（CFBridgingRetain 持有） */

    whispr_ringbuf_t *ring;         /* RT 回调 -> 消费者，原生交错 float32 */

    uint32_t          native_rate;
    uint32_t          channels;

    ma_resampler      resampler;    /* 消费者侧状态化重采样 */
    bool              resampler_ready;

    float            *raw;          /* 原生交错采样点 */
    size_t            raw_samples;
    float            *mono;         /* 原生采样率、单声道 */
    size_t            mono_frames;
    float            *out;          /* 重采样后的 16 kHz 帧 */
    size_t            out_frames;
    float             pending[VP_MIC_PENDING_MAX];
    size_t            pending_frames;

    float            *scratch;      /* RT 回调交错暂存（预分配，零热路径分配） */
    size_t            scratch_samples;

    char              detail[WHISPR_ERRMSG_MAX];
    _Atomic bool      running;
};

/*
 * 实时回调的纯 C 主体。
 *
 * **实时上下文**：只允许 memcpy（经 whispr_ringbuf_write）与对上面那几个
 * 只在 start() 里写一次的只读字段取值。禁止 malloc / 锁 / printf /
 * ObjC 消息 / 重采样 —— 那些统统在 whispr_vp_mic_read_16k 里做。
 */
static void vp_mic_rt_push(whispr_vp_mic_t *vp, const AudioBufferList *abl, size_t frames)
{
    if (vp == NULL || abl == NULL || frames == 0) {
        return;
    }
    whispr_ringbuf_t *rb = vp->ring;
    if (rb == NULL) {
        return;
    }
    size_t ch = (size_t)vp->channels;
    if (ch == 0) {
        ch = 1;
    }

    if (abl->mNumberBuffers == 1) {
        /* 交错 float32：直接写环形缓冲（最常见路径） */
        const AudioBuffer *buf = &abl->mBuffers[0];
        if (buf->mData == NULL) {
            return;
        }
        size_t samples = (size_t)buf->mDataByteSize / sizeof(float);
        if (samples > frames * ch) {
            samples = frames * ch;
        }
        if (samples != 0) {
            (void)whispr_ringbuf_write(rb, (const float *)buf->mData, samples);
        }
        return;
    }

    /* 非交错（AVAudioEngine 默认的非交错 float32）：逐帧交错到预分配暂存区 */
    if (vp->scratch == NULL || ch == 0) {
        return;
    }
    size_t nframes = frames;
    if (nframes * ch > vp->scratch_samples) {
        nframes = vp->scratch_samples / ch;
    }
    if (nframes == 0) {
        return;
    }

    const UInt32 nbuf = abl->mNumberBuffers;
    for (size_t f = 0; f < nframes; f++) {
        for (size_t c = 0; c < ch; c++) {
            float v = 0.0f;
            if (c < (size_t)nbuf) {
                const AudioBuffer *b = &abl->mBuffers[c];
                if (b->mData != NULL && f < (size_t)b->mDataByteSize / sizeof(float)) {
                    v = ((const float *)b->mData)[f];
                }
            }
            vp->scratch[f * ch + c] = v;
        }
    }
    (void)whispr_ringbuf_write(rb, vp->scratch, nframes * ch);
}

/* 非 RT 路径的 detail 记录 */
static void vp_mic_detail(whispr_vp_mic_t *vp, const char *fmt, ...)
{
    if (vp == NULL || fmt == NULL) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(vp->detail, sizeof(vp->detail), fmt, ap);
    va_end(ap);
}

/* 释放引擎 / 缓冲。幂等，可在 start() 的任意失败分支上调用。 */
static void vp_mic_release(whispr_vp_mic_t *vp)
{
    if (vp == NULL) {
        return;
    }

    atomic_store_explicit(&vp->running, false, memory_order_release);

    if (vp->engine != NULL) {
        AVAudioEngine *engine = (__bridge AVAudioEngine *)vp->engine;
        if (vp->sink != NULL) {
            AVAudioSinkNode *sink = (__bridge AVAudioSinkNode *)vp->sink;
            [engine stop];
            [engine disconnectNodeOutput:engine.inputNode];
            [engine detachNode:sink];
            CFBridgingRelease(vp->sink);        /* 平衡 create 时的 retain */
            vp->sink = NULL;
        } else {
            [engine stop];
        }
        CFBridgingRelease(vp->engine);
        vp->engine = NULL;
    }

    if (vp->resampler_ready) {
        (void)ma_resampler_uninit(&vp->resampler, NULL);
        vp->resampler_ready = false;
    }

    free(vp->raw);
    vp->raw         = NULL;
    vp->raw_samples = 0;
    free(vp->mono);
    vp->mono        = NULL;
    vp->mono_frames = 0;
    free(vp->out);
    vp->out         = NULL;
    vp->out_frames  = 0;

    whispr_ringbuf_destroy(vp->ring);
    vp->ring = NULL;

    free(vp->scratch);
    vp->scratch         = NULL;
    vp->scratch_samples = 0;

    vp->pending_frames = 0;
    vp->native_rate    = 0;
    vp->channels       = 0;
}

whispr_vp_mic_t *whispr_vp_mic_create(void)
{
    whispr_vp_mic_t *vp = (whispr_vp_mic_t *)calloc(1, sizeof(*vp));
    if (vp == NULL) {
        return NULL;
    }
    atomic_init(&vp->running, false);
    return vp;
}

whispr_error_t whispr_vp_mic_start(whispr_vp_mic_t *vp)
{
    if (vp == NULL) {
        return WHISPR_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&vp->running, memory_order_acquire)) {
        return WHISPR_OK;           /* 幂等 */
    }

    vp->detail[0] = '\0';

    /* 显式权限预检：拒绝时不打开引擎（避免 AVFoundation 抛异常式失败） */
    whispr_perm_status_t perm = whispr_mac_mic_permission();
    if (perm == WHISPR_PERM_DENIED || perm == WHISPR_PERM_RESTRICTED) {
        vp_mic_detail(vp, "麦克风权限被拒绝：请在「系统设置 > 隐私与安全性 > 麦克风」中允许 WhisperCore");
        return WHISPR_ERR_PERM_MIC;
    }

    @autoreleasepool {
        AVAudioEngine *engine = [[AVAudioEngine alloc] init];
        if (engine == nil) {
            vp_mic_detail(vp, "AVAudioEngine 创建失败（内存不足？）");
            return WHISPR_ERR_OOM;
        }

        AVAudioInputNode *input = engine.inputNode;
        if (input == nil) {
            vp_mic_detail(vp, "AVAudioEngine 没有可用的 inputNode");
            return WHISPR_ERR_AUDIO_DEVICE;
        }

        /* 1) 打开 VoiceProcessingIO（AEC + 降噪），失败则明确报错不静默降级 */
        NSError *err = nil;
        if (![input setVoiceProcessingEnabled:YES error:&err]) {
            vp_mic_detail(vp, "setVoiceProcessingEnabled:YES 失败：%s",
                          err != nil ? err.localizedDescription.UTF8String : "未知错误");
            return WHISPR_ERR_AUDIO_DEVICE;
        }

        /*
         * 2) 绝不压低线上会议软件里对方的声音。
         *    enableAdvancedDucking = NO + DuckingLevelMin 是"几乎不压"的唯一组合；
         *    默认的 LevelDefault 在 macOS 上会把其它 App 音量压掉一大截。
         */
        AVAudioVoiceProcessingOtherAudioDuckingConfiguration duck;
        duck.enableAdvancedDucking = NO;
        duck.duckingLevel = AVAudioVoiceProcessingOtherAudioDuckingLevelMin;
        input.voiceProcessingOtherAudioDuckingConfiguration = duck;

        /* 3) 关掉系统 AGC：远场增益由 farfield_dsp 统一负责，双重增益会
         *    把底噪一起顶上去，30 秒静音就开始出幻觉。 */
        input.voiceProcessingAGCEnabled = NO;

        AVAudioFormat *fmt = [input outputFormatForBus:0];
        if (fmt == nil || fmt.sampleRate < 8000.0 || fmt.sampleRate > 384000.0
            || fmt.channelCount == 0 || fmt.channelCount > 8
            || fmt.commonFormat != AVAudioPCMFormatFloat32) {
            vp_mic_detail(vp, "inputNode 输出格式不受支持（%.0f Hz / %u 声道 / format=%ld）",
                          fmt != nil ? fmt.sampleRate : 0.0,
                          fmt != nil ? (unsigned)fmt.channelCount : 0u,
                          fmt != nil ? (long)fmt.commonFormat : -1L);
            return WHISPR_ERR_AUDIO_DEVICE;
        }

        const uint32_t native_rate = (uint32_t)llround(fmt.sampleRate);
        const uint32_t channels    = (uint32_t)fmt.channelCount;

        /* 4) 全部缓冲在 AudioEngineStart 之前分配好（RT 回调里零分配） */
        size_t ring_samples = (size_t)native_rate * VP_MIC_DEFAULT_SECONDS * channels;
        vp->ring = whispr_ringbuf_create(ring_samples);
        if (vp->ring == NULL) {
            vp_mic_detail(vp, "环形缓冲分配失败");
            vp_mic_release(vp);
            return WHISPR_ERR_OOM;
        }

        size_t native_max = VP_MIC_READ_FRAMES_MAX * (size_t)native_rate
                            / (size_t)WHISPR_SAMPLE_RATE + 2;

        vp->scratch_samples = VP_MIC_SCRATCH_FRAMES * (size_t)channels;
        vp->scratch = (float *)calloc(vp->scratch_samples, sizeof(float));
        vp->raw_samples = native_max * (size_t)channels;
        vp->raw  = (float *)calloc(vp->raw_samples, sizeof(float));
        vp->mono_frames = native_max;
        vp->mono = (float *)calloc(vp->mono_frames, sizeof(float));
        vp->out_frames = VP_MIC_READ_FRAMES_MAX + VP_MIC_PENDING_MAX;
        vp->out  = (float *)calloc(vp->out_frames, sizeof(float));
        if (vp->scratch == NULL || vp->raw == NULL || vp->mono == NULL || vp->out == NULL) {
            vp_mic_detail(vp, "采集暂存区分配失败");
            vp_mic_release(vp);
            return WHISPR_ERR_OOM;
        }

        vp->native_rate     = native_rate;
        vp->channels        = channels;
        vp->pending_frames  = 0;
        vp->resampler_ready = false;

        if (native_rate != (uint32_t)WHISPR_SAMPLE_RATE) {
            ma_resampler_config rcfg =
                ma_resampler_config_init(ma_format_f32, 1, native_rate,
                                         (ma_uint32)WHISPR_SAMPLE_RATE,
                                         ma_resample_algorithm_linear);
            /* 下采样必须抗混叠：低通阶数拉满，阻止 8 kHz 以上能量折回语音带 */
            rcfg.linear.lpfOrder = MA_MAX_FILTER_ORDER;
            if (ma_resampler_init(&rcfg, NULL, &vp->resampler) != MA_SUCCESS) {
                vp_mic_detail(vp, "重采样器初始化失败（%u Hz -> %d Hz）",
                              (unsigned)native_rate, WHISPR_SAMPLE_RATE);
                vp_mic_release(vp);
                return WHISPR_ERR_INTERNAL;
            }
            vp->resampler_ready = true;
        }

        /*
         * 5) SinkNode：macOS 27.0+ 用实时安全回调（CA_REALTIME_API 保证不会
         *    被 ObjC runtime 的锁/内存分配打乱时序），旧系统回退普通回调。
         *
         *    两个 block 都只捕获 vp 这个纯 C 指针，内部只调用 vp_mic_rt_push()。
         */
        AVAudioSinkNode *sink = nil;
        if (@available(macOS 27.0, *)) {
            sink = [[AVAudioSinkNode alloc] initWithRealtimeSafeReceiverBlock:
                ^OSStatus(const AudioTimeStamp *ts, AVAudioFrameCount frameCount,
                          const AudioBufferList *inputData) {
                    (void)ts;
                    vp_mic_rt_push(vp, inputData, (size_t)frameCount);
                    return noErr;
                }];
        } else {
            sink = [[AVAudioSinkNode alloc] initWithReceiverBlock:
                ^OSStatus(const AudioTimeStamp *ts, AVAudioFrameCount frameCount,
                          const AudioBufferList *inputData) {
                    (void)ts;
                    vp_mic_rt_push(vp, inputData, (size_t)frameCount);
                    return noErr;
                }];
        }
        if (sink == nil) {
            vp_mic_detail(vp, "AVAudioSinkNode 创建失败");
            vp_mic_release(vp);
            return WHISPR_ERR_AUDIO_DEVICE;
        }

        [engine attachNode:sink];
        [engine connect:input to:sink format:fmt];
        [engine prepare];

        err = nil;
        if (![engine startAndReturnError:&err]) {
            vp_mic_detail(vp, "AVAudioEngine start 失败：%s",
                          err != nil ? err.localizedDescription.UTF8String : "未知错误");
            [engine detachNode:sink];
            vp_mic_release(vp);
            return WHISPR_ERR_AUDIO_DEVICE;
        }

        vp->engine = (void *)CFBridgingRetain(engine);   /* +1，release 时平衡 */
        vp->sink   = (void *)CFBridgingRetain(sink);
    }

    atomic_store_explicit(&vp->running, true, memory_order_release);
    return WHISPR_OK;
}

void whispr_vp_mic_stop(whispr_vp_mic_t *vp)
{
    if (vp == NULL) {
        return;
    }
    @autoreleasepool {
        vp_mic_release(vp);
    }
}

void whispr_vp_mic_destroy(whispr_vp_mic_t *vp)
{
    if (vp == NULL) {
        return;
    }
    @autoreleasepool {
        vp_mic_release(vp);
    }
    free(vp);
}

size_t whispr_vp_mic_read_16k(whispr_vp_mic_t *vp, float *dst, size_t max_frames)
{
    if (vp == NULL || dst == NULL || max_frames == 0) {
        return 0;
    }
    if (!atomic_load_explicit(&vp->running, memory_order_acquire)) {
        return 0;
    }
    if (max_frames > VP_MIC_READ_FRAMES_MAX) {
        max_frames = VP_MIC_READ_FRAMES_MAX;
    }

    size_t written = 0;

    /* 1) 先把上次没搬完的重采样结果交付掉 */
    if (vp->pending_frames > 0) {
        size_t n = vp->pending_frames < max_frames ? vp->pending_frames : max_frames;
        memcpy(dst, vp->pending, n * sizeof(float));
        if (n < vp->pending_frames) {
            memmove(vp->pending, vp->pending + n,
                    (vp->pending_frames - n) * sizeof(float));
        }
        vp->pending_frames -= n;
        written = n;
        if (written == max_frames) {
            return written;
        }
    }

    size_t ch = (size_t)vp->channels;
    if (ch == 0 || vp->ring == NULL || vp->raw == NULL) {
        return written;
    }

    size_t need_out = max_frames - written;
    size_t native_frames = need_out * (size_t)vp->native_rate / (size_t)WHISPR_SAMPLE_RATE + 2;
    size_t native_cap = vp->raw_samples / ch;
    if (native_frames > native_cap) {
        native_frames = native_cap;
    }

    size_t got = whispr_ringbuf_read(vp->ring, vp->raw, native_frames * ch);
    size_t frames_native = got / ch;
    if (frames_native == 0) {
        return written;
    }

    /* 2) 下混（VoiceProcessingIO 输出通常是单声道，多声道时取平均不削电平） */
    if (ch == 1) {
        memcpy(vp->mono, vp->raw, frames_native * sizeof(float));
    } else {
        float inv = 1.0f / (float)ch;
        for (size_t f = 0; f < frames_native; f++) {
            const float *src = vp->raw + f * ch;
            float sum = 0.0f;
            for (size_t c = 0; c < ch; c++) {
                sum += src[c];
            }
            vp->mono[f] = sum * inv;
        }
    }

    /* 3) 重采样到 16 kHz（原生已是 16 kHz 时直接拷贝） */
    size_t produced = 0;
    if (!vp->resampler_ready) {
        produced = frames_native < need_out ? frames_native : need_out;
        memcpy(dst + written, vp->mono, produced * sizeof(float));
    } else {
        ma_uint64 in_frames  = (ma_uint64)frames_native;
        ma_uint64 out_frames = (ma_uint64)vp->out_frames;   /* 入参 = 容量，出参 = 产量 */
        if (ma_resampler_process_pcm_frames(&vp->resampler, vp->mono, &in_frames,
                                            vp->out, &out_frames) != MA_SUCCESS) {
            return written;
        }
        produced = (size_t)out_frames;
        size_t take = produced < need_out ? produced : need_out;
        if (take > 0) {
            memcpy(dst + written, vp->out, take * sizeof(float));
        }
        if (produced > take) {
            size_t extra = produced - take;
            if (extra > VP_MIC_PENDING_MAX) {
                extra = VP_MIC_PENDING_MAX;
            }
            memcpy(vp->pending, vp->out + take, extra * sizeof(float));
            vp->pending_frames = extra;
        }
        produced = take;
    }

    return written + produced;
}

uint32_t whispr_vp_mic_native_rate(const whispr_vp_mic_t *vp)
{
    return vp != NULL ? vp->native_rate : 0;
}

uint32_t whispr_vp_mic_native_channels(const whispr_vp_mic_t *vp)
{
    return vp != NULL ? vp->channels : 0;
}

bool whispr_vp_mic_running(const whispr_vp_mic_t *vp)
{
    if (vp == NULL) {
        return false;
    }
    return atomic_load_explicit(&((whispr_vp_mic_t *)vp)->running, memory_order_acquire);
}

uint64_t whispr_vp_mic_overflow_samples(const whispr_vp_mic_t *vp)
{
    if (vp == NULL || vp->ring == NULL) {
        return 0;
    }
    return whispr_ringbuf_overflow(vp->ring);
}

const char *whispr_vp_mic_detail(const whispr_vp_mic_t *vp)
{
    return vp != NULL ? vp->detail : "";
}

/* ==========================================================================
 * V4：硬件监控串行队列与边沿告警状态机
 *
 *   1. whispr_hw_warn_eval()  —— 纯 C 状态机（无平台依赖，CTest 可 100%
 *                                离线确定性验证全部边界）
 *   2. whispr_mac_hw_monitor_* —— 自建串行队列 com.emacs-whispr.hw_monitor，
 *                                500 ms dispatch_source_t 定时器（开流 +250 ms
 *                                首检）+ AVCaptureDevice 麦克风模式 KVO
 *
 * 为什么必须用独立串行队列：whisper-core 主线程驻留在纯 C kevent() 循环里，
 * 从不驱动 CFRunLoopGetMain()。任何依赖主 RunLoop 的 NSTimer / KVO 回调都
 * 永远不会被调度，所以监控全部跑在自己的 dispatch 队列上。
 * ========================================================================== */

static void hw_warn_fill(whispr_hw_warning_t *out, const char *code, bool active,
                         const char *severity, const char *msg)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->code, sizeof(out->code), "%s", code != NULL ? code : "");
    out->active   = active;
    out->severity = severity != NULL ? severity : "warn";
    out->msg      = msg != NULL ? msg : "";
}

bool whispr_hw_warn_eval(whispr_hw_warn_state_t *state,
                         const whispr_hw_warn_input_t *in,
                         whispr_hw_warning_t *out)
{
    if (state == NULL || in == NULL) {
        return false;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }

    /* ---- 1. 合盖内置麦硬件断麦（最高优先级）----
     * 只有「内置麦 + 合盖 + 全零 >= 300 ms」才成立。用户在合盖桌面模式下
     * 用外接 USB / Studio Display / 蓝牙麦且音频正常（zero < 300 ms）时
     * 这一支永远进不来，于是 0 误报。 */
    const bool cut_candidate = !in->paused_or_muted
                               && in->clamshell_closed
                               && in->transport == WHISPR_TRANSPORT_BUILT_IN
                               && in->zero_run_ms >= 300;

    if (cut_candidate) {
        if (!state->clamshell_mic_cut) {
            const bool upgraded = state->hardware_zero_stream;
            state->clamshell_mic_cut = true;
            /* 已经从 hardware_zero_stream 告警过的会话在这里平滑升级：
             * 清除低级别锁存，绝不双报 / 不重复风暴。 */
            state->hardware_zero_stream = false;
            hw_warn_fill(out, "clamshell_mic_cut", true, "error",
                         upgraded
                             ? "合盖后内置麦克风被硬件切断（已由全零断流升级为合盖断麦）："
                               "请开盖，或在合盖桌面模式下改用外接麦克风"
                             : "合盖后内置麦克风被硬件切断（Apple Silicon 霍尔传感器"
                               "在硬件层断开内置麦）：请开盖，或改用外接麦克风");
            return true;
        }
    } else if (!state->clamshell_mic_cut && !in->paused_or_muted
               && in->zero_run_ms >= 2000) {
        /* ---- 2. 物理麦克风全零断流 ---- */
        if (!state->hardware_zero_stream) {
            state->hardware_zero_stream = true;
            hw_warn_fill(out, "hardware_zero_stream", true, "warn",
                         "麦克风连续 2 秒只推送精确全零（设备句柄不报错，但物理流已断）");
            return true;
        }
    }

    /* ---- 3. 音频流恢复：连续 >= 200 ms 真实非零音频 ---- */
    if ((state->clamshell_mic_cut || state->hardware_zero_stream)
        && !in->paused_or_muted
        && in->valid_run_ms >= 200) {
        state->clamshell_mic_cut    = false;
        state->hardware_zero_stream = false;
        hw_warn_fill(out, "mic_stream_recovered", false, "info",
                     "麦克风音频流已恢复（连续 200 ms 真实非零信号）");
        return true;
    }

    /* ---- 4. 系统「语音突显」误开（仅会议模式）----
     * 听写模式（is_meeting == false）永不触发：近讲波束成形对贴麦听写是
     * 有益的，对 3~4 米外的同事才是灾难。 */
    const bool voice_isolation =
        in->is_meeting && in->mic_mode == WHISPR_MIC_MODE_VOICE_ISOLATION;
    if (voice_isolation && !state->voice_isolation) {
        state->voice_isolation = true;
        hw_warn_fill(out, "voice_isolation_active", true, "warn",
                     "系统麦克风模式为「语音突显」：近讲波束成形会抹掉 1.5 米外"
                     "同事的人声，请到控制中心切回「宽谱」或「标准」");
        return true;
    }
    if (!voice_isolation && state->voice_isolation) {
        state->voice_isolation = false;
        hw_warn_fill(out, "voice_isolation_active", false, "warn",
                     "系统麦克风模式已切回标准/宽谱");
        return true;
    }

    return false;
}

/* ---------------------------- 监控器实现 ---------------------------- */

struct whispr_hw_monitor {
    /* dispatch / ObjC 对象一律 CFBridgingRetain 手动持有一份 +1，stop 时配对释放 */
    void *queue;    /* dispatch_queue_t */
    void *timer;    /* dispatch_source_t */
    void *kvo;      /* WhisprHwKvo * */
    whispr_hw_monitor_config_t cfg;
    whispr_hw_warn_state_t     state;
    _Atomic bool meeting;
    _Atomic bool stopped;
};

static void hw_monitor_tick(struct whispr_hw_monitor *m);

/* 队列特定键：stop 在监控队列自身线程上被调用时用它避免 dispatch_sync 自死锁 */
static const char kHwMonitorQueueKey = 0;

@interface WhisprHwKvo : NSObject
{
  @public
    /* 保护 mon 字段本身：回调线程与 stop() 共享这把锁 */
    pthread_mutex_t lock;
}
@property (nonatomic, assign) struct whispr_hw_monitor *mon;
@end

@implementation WhisprHwKvo
- (instancetype)init
{
    self = [super init];
    if (self != nil) {
        pthread_mutex_init(&lock, NULL);
    }
    return self;
}

- (void)dealloc
{
    pthread_mutex_destroy(&lock);
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context
{
    (void)keyPath;
    (void)object;
    (void)change;
    (void)context;
    /* 整段持锁：stop() 在同一把锁里清 mon，因此这里读到的 m 一定还没被释放，
     * 且 dispatch_async 一定发生在 stop 的 dispatch_sync 排空之前。 */
    struct whispr_hw_monitor *m = NULL;
    pthread_mutex_lock(&self->lock);
    m = self.mon;
    if (m == NULL || atomic_load_explicit(&m->stopped, memory_order_acquire)) {
        pthread_mutex_unlock(&self->lock);
        return;
    }
    dispatch_queue_t q = (__bridge dispatch_queue_t)m->queue;
    if (q == NULL) {
        pthread_mutex_unlock(&self->lock);
        return;
    }
    /* KVO 可能在任意线程触发，一律把实际判定切回监控队列串行执行 */
    dispatch_async(q, ^{
        hw_monitor_tick(m);
    });
    pthread_mutex_unlock(&self->lock);
}
@end

static void hw_monitor_tick(struct whispr_hw_monitor *m)
{
    if (m == NULL || atomic_load_explicit(&m->stopped, memory_order_acquire)) {
        return;
    }
    @autoreleasepool {
        whispr_hw_warn_input_t in;
        memset(&in, 0, sizeof(in));

        bool closed = false;
        (void)whispr_mac_clamshell_state(&closed);   /* 无盖机型保持 false */
        in.clamshell_closed = closed;
        in.transport = (m->cfg.transport != NULL)
                           ? m->cfg.transport(m->cfg.ctx)
                           : WHISPR_TRANSPORT_UNKNOWN;
        in.zero_run_ms = (m->cfg.zero_run_ms != NULL)
                             ? m->cfg.zero_run_ms(m->cfg.ctx)
                             : 0;
        in.valid_run_ms = (m->cfg.valid_run_ms != NULL)
                              ? m->cfg.valid_run_ms(m->cfg.ctx)
                              : 0;
        in.paused_or_muted = (m->cfg.paused_or_muted != NULL)
                                 ? m->cfg.paused_or_muted(m->cfg.ctx)
                                 : false;
        in.mic_mode = whispr_mac_active_mic_mode();
        in.is_meeting = atomic_load_explicit(&m->meeting, memory_order_acquire);

        whispr_hw_warning_t w;
        if (whispr_hw_warn_eval(&m->state, &in, &w) && w.code[0] != '\0'
            && m->cfg.on_warning != NULL) {
            m->cfg.on_warning(m->cfg.ctx, &w);
        }
    }
}

whispr_hw_monitor_t *whispr_mac_hw_monitor_start(const whispr_hw_monitor_config_t *cfg)
{
    if (cfg == NULL || cfg->on_warning == NULL) {
        return NULL;
    }

    struct whispr_hw_monitor *m =
        (struct whispr_hw_monitor *)calloc(1, sizeof(*m));
    if (m == NULL) {
        return NULL;
    }
    m->cfg = *cfg;
    if (m->cfg.interval_ms <= 0) {
        m->cfg.interval_ms = 500;
    }
    if (m->cfg.first_check_ms <= 0) {
        m->cfg.first_check_ms = 250;
    }
    memset(&m->state, 0, sizeof(m->state));
    atomic_init(&m->stopped, false);
    atomic_init(&m->meeting, cfg->is_meeting);

    @autoreleasepool {
        dispatch_queue_t q = dispatch_queue_create("com.emacs-whispr.hw_monitor",
                                                    DISPATCH_QUEUE_SERIAL);
        if (q == NULL) {
            free(m);
            return NULL;
        }
        dispatch_queue_set_specific(q, &kHwMonitorQueueKey,
                                    (void *)&kHwMonitorQueueKey, NULL);
        m->queue = (void *)CFBridgingRetain(q);

        /* KVO：观察 AVCaptureDevice 的 activeMicrophoneMode。类级 KVO 不是
         * 所有系统都保证支持，注册失败时静默退化为 500 ms 轮询（照样能在
         * 1 s 内发现切换），绝不让一个可选优化把录音打断。 */
        WhisprHwKvo *obs = [[WhisprHwKvo alloc] init];
        pthread_mutex_lock(&obs->lock);
        obs.mon = m;
        pthread_mutex_unlock(&obs->lock);
        @try {
            [AVCaptureDevice addObserver:obs
                              forKeyPath:@"activeMicrophoneMode"
                                 options:NSKeyValueObservingOptionNew
                                 context:NULL];
            m->kvo = (void *)CFBridgingRetain(obs);
        } @catch (NSException *e) {
            fprintf(stderr,
                    "whisper-core: 麦克风模式 KVO 注册失败（%s），降级为 500ms 轮询\n",
                    e.reason != nil ? e.reason.UTF8String : "unknown");
        }

        dispatch_source_t timer =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        if (timer == NULL) {
            if (m->kvo != NULL) {
                WhisprHwKvo *failed = (__bridge WhisprHwKvo *)m->kvo;
                /* 必须先持锁清 mon 再 removeObserver：与 stop 同一套顺序 */
                pthread_mutex_lock(&failed->lock);
                failed.mon = NULL;
                pthread_mutex_unlock(&failed->lock);
                @try {
                    [AVCaptureDevice removeObserver:failed
                                         forKeyPath:@"activeMicrophoneMode"];
                } @catch (NSException *e) {
                    (void)e;   /* 注册本身失败 / 已被系统移除：静默忽略 */
                }
                CFBridgingRelease(m->kvo);
                m->kvo = NULL;
            }
            CFBridgingRelease(m->queue);
            m->queue = NULL;
            free(m);
            return NULL;
        }

        const uint64_t interval_ns = (uint64_t)m->cfg.interval_ms * NSEC_PER_MSEC;
        const uint64_t first_ns    = (uint64_t)m->cfg.first_check_ms * NSEC_PER_MSEC;
        dispatch_source_set_timer(timer,
                                  dispatch_time(DISPATCH_TIME_NOW, (int64_t)first_ns),
                                  interval_ns,
                                  50ull * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(timer, ^{
            hw_monitor_tick(m);
        });
        m->timer = (void *)CFBridgingRetain(timer);
        dispatch_resume(timer);
    }

    return m;
}

/* 释放监控器全部 +1 引用后 free。正常路径在 stop() 排空后直接调用；
 * 若 stop 发生在监控队列自身线程上，则推迟到队列末尾的块里调用。 */
static void hw_monitor_release(struct whispr_hw_monitor *m)
{
    if (m == NULL) {
        return;
    }
    @autoreleasepool {
        if (m->timer != NULL) {
            CFBridgingRelease(m->timer);
            m->timer = NULL;
        }
        if (m->kvo != NULL) {
            CFBridgingRelease(m->kvo);
            m->kvo = NULL;
        }
        if (m->queue != NULL) {
            CFBridgingRelease(m->queue);
            m->queue = NULL;
        }
    }
    free(m);
}

void whispr_mac_hw_monitor_stop(whispr_hw_monitor_t *m)
{
    if (m == NULL) {
        return;
    }
    /* 幂等：重复 stop（含 start 失败清理路径）只生效一次 */
    if (atomic_exchange_explicit(&m->stopped, true, memory_order_acq_rel)) {
        return;
    }

    @autoreleasepool {
        /* 1) 先注销 KVO：之后不会再有新回调被投递到监控队列。
         *    清 mon 必须与 observeValueForKeyPath: 的「读 mon + dispatch_async」
         *    互斥，否则这里 dispatch_sync 排空 / free 之后，一个还在飞的 KVO
         *    回调会解引用已释放的 m（TOCTOU UAF）。 */
        if (m->kvo != NULL) {
            WhisprHwKvo *obs = (__bridge WhisprHwKvo *)m->kvo;
            pthread_mutex_lock(&obs->lock);
            obs.mon = NULL;
            pthread_mutex_unlock(&obs->lock);
            @try {
                [AVCaptureDevice removeObserver:obs
                                     forKeyPath:@"activeMicrophoneMode"];
            } @catch (NSException *e) {
                (void)e;   /* 没注册成功 / 已被系统移除：静默忽略 */
            }
        }

        /* 2) 取消定时器（先取消，事件处理块不再产生新的在飞任务） */
        dispatch_queue_t q = (m->queue != NULL) ? (__bridge dispatch_queue_t)m->queue
                                                : NULL;
        if (m->timer != NULL) {
            dispatch_source_cancel((__bridge dispatch_source_t)m->timer);
        }

        /* 3) 排空在飞回调。若当前就在监控队列上（回调里触发 stop），
         *    同步等待自己必然死锁 —— 用 queue-specific 判定后把释放推迟。 */
        bool on_monitor_queue =
            (q != NULL
             && dispatch_get_specific(&kHwMonitorQueueKey) == (void *)&kHwMonitorQueueKey);
        if (q != NULL && !on_monitor_queue) {
            dispatch_sync(q, ^{
                /* 空块：只要返回，队列上已排队的 tick 就都执行完了 */
            });
        }

        if (on_monitor_queue) {
            /* 自己就在监控队列上：本函数返回后队列里可能还有排队的 tick / KVO
             * 块，它们虽然会因 stopped 直接返回，但仍要先看到 m 有效 —— 把释放
             * 推迟到队列末尾执行（dispatch_async 已持有 queue 引用）。 */
            dispatch_async(q, ^{
                hw_monitor_release(m);
            });
            return;
        }
    }
    hw_monitor_release(m);
}

void whispr_mac_hw_monitor_set_meeting(whispr_hw_monitor_t *m, bool is_meeting)
{
    if (m == NULL) {
        return;
    }
    atomic_store_explicit(&((struct whispr_hw_monitor *)m)->meeting, is_meeting,
                          memory_order_release);
}
