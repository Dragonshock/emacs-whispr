/*
 * ringbuf.h -- 无锁单生产者/单消费者（SPSC）环形缓冲区
 *
 * 这是音频层红线的第一道防线：miniaudio 的硬件回调线程（RT 上下文）只允许
 * 调用 whispr_ringbuf_write() 把 PCM 拷进来，除此之外什么都不做 ——
 * 不 malloc、不加锁、不 printf、不重采样、不推送事件。
 *
 * 实现要点（C11 <stdatomic.h>）：
 *
 *   - 容量永远是 2 的幂：索引 -> 槽位用 & mask，省掉除法。
 *   - head 只由生产者写、tail 只由消费者写，各自 relaxed/acquire 读对端；
 *     真正的同步语义靠 store(release) / load(acquire) 这一对：
 *       生产者：先 memcpy 数据，再 head.store(release)
 *       消费者：先 head.load(acquire)，再 memcpy 数据
 *     这样数据写入一定 happens-before 消费者看到索引推进。
 *   - 写满时**绝不阻塞**：尽量写满剩余空间，把丢掉的帧数累加到 overflow
 *     计数器（relaxed 原子加），由消费者线程择机读出来上报。
 *   - 索引是单调递增的 64 位计数（不取模），mask 只用于取槽位。
 *     因此 used = head - tail 天然可区分“空”与“满”，没有 capacity-1 陷阱。
 *
 * 线程约束：一个 buf 只允许一个生产者线程 + 一个消费者线程。
 * 多个生产者请各自开一个 buf，不要在写入侧共享。
 */
#ifndef WHISPR_RINGBUF_H
#define WHISPR_RINGBUF_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct whispr_ringbuf {
    float           *data;      /* capacity 个 float，只有生产者写、消费者读 */
    size_t           capacity;  /* 2 的幂 */
    size_t           mask;      /* capacity - 1 */
    _Atomic uint64_t head;      /* 生产者独占：已写入的总帧数（单调递增） */
    _Atomic uint64_t tail;      /* 消费者独占：已读取的总帧数（单调递增） */
    _Atomic uint64_t overflow;  /* 因写满被丢弃的帧数 */
} whispr_ringbuf_t;

/* 把 n 向上取整到 2 的幂；n <= 1 时返回 1 */
static inline size_t whispr_ringbuf_next_pow2(size_t n)
{
    size_t cap = 1;
    while (cap < n) {
        cap <<= 1;
    }
    return cap;
}

/*
 * 创建缓冲。min_capacity 是最小帧数，内部会向上取整到 2 的幂。
 * 返回 NULL 表示参数非法或内存不足。内存只在这里分配一次（热路径零分配）。
 */
static inline whispr_ringbuf_t *whispr_ringbuf_create(size_t min_capacity)
{
    if (min_capacity == 0) {
        min_capacity = 1;
    }
    size_t cap = whispr_ringbuf_next_pow2(min_capacity);

    whispr_ringbuf_t *rb = (whispr_ringbuf_t *)calloc(1, sizeof(*rb));
    if (rb == NULL) {
        return NULL;
    }
    /* calloc：避免消费者读到从未写过的槽位（NaN/垃圾值会把 VAD 拖崩） */
    rb->data = (float *)calloc(cap, sizeof(float));
    if (rb->data == NULL) {
        free(rb);
        return NULL;
    }
    rb->capacity = cap;
    rb->mask     = cap - 1;
    atomic_init(&rb->head, 0);
    atomic_init(&rb->tail, 0);
    atomic_init(&rb->overflow, 0);
    return rb;
}

static inline void whispr_ringbuf_destroy(whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return;
    }
    free(rb->data);
    free(rb);
}

/* 可读帧数（消费者调用） */
static inline size_t whispr_ringbuf_available(const whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    uint64_t head = atomic_load_explicit(&rb->head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&rb->tail, memory_order_relaxed);
    uint64_t used = head - tail;
    return used > rb->capacity ? rb->capacity : (size_t)used;
}

/* 兼容旧名字：可读帧数（消费者调用） */
static inline size_t whispr_ringbuf_readable(const whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    uint64_t head = atomic_load_explicit(&rb->head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&rb->tail, memory_order_relaxed);
    uint64_t used = head - tail;
    return used > rb->capacity ? rb->capacity : (size_t)used;
}

/* 可写帧数（生产者调用） */
static inline size_t whispr_ringbuf_writable(const whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    uint64_t head = atomic_load_explicit(&rb->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rb->tail, memory_order_acquire);
    uint64_t used = head - tail;
    return used >= rb->capacity ? 0 : (size_t)(rb->capacity - used);
}

/* 累计被丢弃（写满溢出）的帧数 */
static inline uint64_t whispr_ringbuf_overflow(const whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    return atomic_load_explicit(&rb->overflow, memory_order_relaxed);
}

static inline void whispr_ringbuf_reset_overflow(whispr_ringbuf_t *rb)
{
    if (rb != NULL) {
        atomic_store_explicit(&rb->overflow, 0, memory_order_relaxed);
    }
}

/*
 * 生产者：写入最多 n 帧，返回实际写入的帧数（< n 表示写满丢了 n - written 帧）。
 *
 * RT 安全：只有 memcpy + 原子操作，无分配、无锁、无系统调用。
 */
static inline size_t whispr_ringbuf_write(whispr_ringbuf_t *rb,
                                          const float *src, size_t n)
{
    if (rb == NULL || src == NULL || n == 0) {
        return 0;
    }

    uint64_t head = atomic_load_explicit(&rb->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rb->tail, memory_order_acquire);
    uint64_t used = head - tail;
    size_t   free_frames = used >= rb->capacity ? 0 : (size_t)(rb->capacity - used);
    size_t   to_write = n < free_frames ? n : free_frames;

    if (to_write < n) {
        /* 溢出计数：只记数，绝不阻塞回调线程 */
        atomic_fetch_add_explicit(&rb->overflow, (uint64_t)(n - to_write),
                                  memory_order_relaxed);
    }
    if (to_write == 0) {
        return 0;
    }

    size_t idx   = (size_t)(head & (uint64_t)rb->mask);
    size_t first = rb->capacity - idx;
    if (first > to_write) {
        first = to_write;
    }
    memcpy(rb->data + idx, src, first * sizeof(float));
    if (to_write > first) {
        memcpy(rb->data, src + first, (to_write - first) * sizeof(float));
    }

    atomic_store_explicit(&rb->head, head + (uint64_t)to_write, memory_order_release);
    return to_write;
}

/* 消费者：读取最多 n 帧，返回实际读取的帧数 */
static inline size_t whispr_ringbuf_read(whispr_ringbuf_t *rb, float *dst, size_t n)
{
    if (rb == NULL || dst == NULL || n == 0) {
        return 0;
    }

    uint64_t tail = atomic_load_explicit(&rb->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&rb->head, memory_order_acquire);
    uint64_t used = head - tail;
    size_t   to_read = (size_t)(used < (uint64_t)n ? used : (uint64_t)n);
    if (to_read == 0) {
        return 0;
    }

    size_t idx   = (size_t)(tail & (uint64_t)rb->mask);
    size_t first = rb->capacity - idx;
    if (first > to_read) {
        first = to_read;
    }
    memcpy(dst, rb->data + idx, first * sizeof(float));
    if (to_read > first) {
        memcpy(dst + first, rb->data, (to_read - first) * sizeof(float));
    }

    atomic_store_explicit(&rb->tail, tail + (uint64_t)to_read, memory_order_release);
    return to_read;
}

/*
 * 清空已缓冲数据（只在生产/消费都停下来时调用，例如重新开流）。
 * 直接把 tail 追到 head，等同于消费者读掉全部并丢弃。
 */
static inline void whispr_ringbuf_clear(whispr_ringbuf_t *rb)
{
    if (rb == NULL) {
        return;
    }
    uint64_t head = atomic_load_explicit(&rb->head, memory_order_acquire);
    atomic_store_explicit(&rb->tail, head, memory_order_release);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WHISPR_RINGBUF_H */
