/*
 * miniaudio_impl.c -- miniaudio 的唯一实现单元（single implementation unit）
 *
 * miniaudio 是单头文件库：只有在本 TU 里定义 MINIAUDIO_IMPLEMENTATION
 * 才会真正生成代码，其它 TU 只包含声明。M1 的 audio_mic.c 直接使用这里的
 * ma_device / ma_resampler，无需再定义实现宏。
 *
 * 采集回调红线（阶段一即生效）：硬件回调线程内只允许把 PCM 拷贝进
 * 预分配的无锁 SPSC 环形缓冲区，禁止分配内存、加锁、重采样、写日志。
 */
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING      /* 不需要 mp3/flac 编解码 */
#define MA_NO_GENERATION    /* 不需要噪声/波形生成器 */
#include "miniaudio.h"
