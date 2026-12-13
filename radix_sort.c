#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "radix_sort.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE thread_handle_t;
#else
#include <pthread.h>
typedef pthread_t thread_handle_t;
#endif

#define RADIX_BITS 8
#define RADIX_BUCKETS (1 << RADIX_BITS)
#define RADIX_MASK (RADIX_BUCKETS - 1)
#define MIN_PARALLEL_RADIX 16384

typedef struct {
    int                 count;
    int                 waiting;
    int                 start_state;
    size_t              generation;
#ifdef _WIN32
    CRITICAL_SECTION    lock;
    CONDITION_VARIABLE  cond;
#else
    pthread_mutex_t     lock;
    pthread_cond_t      cond;
#endif
} ThreadBarrier;

typedef struct {
    float               *array;
    uint32_t            *buf_a;
    uint32_t            *buf_b;
    size_t              count;
    int                 thread_count;
    size_t              (*all_hists)[RADIX_BUCKETS];
    size_t              (*all_offsets)[RADIX_BUCKETS];
    ThreadBarrier       barrier;
} RadixContext;

typedef struct {
    RadixContext        *ctx;
    int                 tid;
    size_t              start;
    size_t              end;
} RadixWorkerArg;

static inline uint32_t float_to_sortable_u32(float value)
{
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(uint32_t));
    uint32_t mask = (bits & 0x80000000u) ? 0xFFFFFFFFu : 0x80000000u;
    return bits ^ mask;
}

static inline float sortable_u32_to_float(uint32_t bits)
{
    uint32_t mask = (bits & 0x80000000u) ? 0x80000000u : 0xFFFFFFFFu;
    bits ^= mask;
    float value = 0.0f;
    memcpy(&value, &bits, sizeof(float));
    return value;
}

static int barrier_init(ThreadBarrier *b, int count)
{
    b->count = count;
    b->waiting = 0;
    b->start_state = 0;
    b->generation = 0;
#ifdef _WIN32
    InitializeCriticalSection(&b->lock);
    InitializeConditionVariable(&b->cond);
    return 0;
#else
    if (pthread_mutex_init(&b->lock, NULL) != 0) return -1;
    if (pthread_cond_init(&b->cond, NULL) != 0) {
        pthread_mutex_destroy(&b->lock);
        return -1;
    }
    return 0;
#endif
}

static void barrier_destroy(ThreadBarrier *b)
{
#ifdef _WIN32
    DeleteCriticalSection(&b->lock);
#else
    pthread_mutex_destroy(&b->lock);
    pthread_cond_destroy(&b->cond);
#endif
}

static int barrier_wait_start(ThreadBarrier *b)
{
#ifdef _WIN32
    EnterCriticalSection(&b->lock);
    while (b->start_state == 0)
        SleepConditionVariableCS(&b->cond, &b->lock, INFINITE);
    int state = b->start_state;
    LeaveCriticalSection(&b->lock);
    return state;
#else
    pthread_mutex_lock(&b->lock);
    while (b->start_state == 0)
        pthread_cond_wait(&b->cond, &b->lock);
    int state = b->start_state;
    pthread_mutex_unlock(&b->lock);
    return state;
#endif
}

static void barrier_set_start(ThreadBarrier *b, int state)
{
#ifdef _WIN32
    EnterCriticalSection(&b->lock);
    b->start_state = state;
    WakeAllConditionVariable(&b->cond);
    LeaveCriticalSection(&b->lock);
#else
    pthread_mutex_lock(&b->lock);
    b->start_state = state;
    pthread_cond_broadcast(&b->cond);
    pthread_mutex_unlock(&b->lock);
#endif
}

static void barrier_wait(ThreadBarrier *b)
{
#ifdef _WIN32
    EnterCriticalSection(&b->lock);
    size_t gen = b->generation;
    if (++b->waiting == b->count) {
        b->waiting = 0;
        b->generation++;
        WakeAllConditionVariable(&b->cond);
    } else {
        while (gen == b->generation)
            SleepConditionVariableCS(&b->cond, &b->lock, INFINITE);
    }
    LeaveCriticalSection(&b->lock);
#else
    pthread_mutex_lock(&b->lock);
    size_t gen = b->generation;
    if (++b->waiting == b->count) {
        b->waiting = 0;
        b->generation++;
        pthread_cond_broadcast(&b->cond);
    } else {
        while (gen == b->generation)
            pthread_cond_wait(&b->cond, &b->lock);
    }
    pthread_mutex_unlock(&b->lock);
#endif
}

static void radix_worker_execute(RadixWorkerArg *arg)
{
    RadixContext *ctx = arg->ctx;
    int tid = arg->tid;
    size_t start = arg->start;
    size_t end = arg->end;

    const float *arr_ptr = ctx->array + start;
    const float *arr_end = ctx->array + end;
    uint32_t *buf_ptr = ctx->buf_a + start;

    while (arr_ptr < arr_end) *buf_ptr++ = float_to_sortable_u32(*arr_ptr++);

    barrier_wait(&ctx->barrier);

    uint32_t *src = ctx->buf_a;
    uint32_t *dst = ctx->buf_b;
    size_t *my_hist = *(ctx->all_hists + tid);
    size_t *my_offset = *(ctx->all_offsets + tid);

    int pass = 0;
    while (pass < 4) {
        int shift = pass * RADIX_BITS;
        memset(my_hist, 0, RADIX_BUCKETS * sizeof(size_t));

        const uint32_t *src_ptr = src + start;
        const uint32_t *src_end = src + end;
        while (src_ptr < src_end) {
            uint32_t bucket = (*src_ptr++ >> shift) & RADIX_MASK;
            (*(my_hist + bucket))++;
        }

        barrier_wait(&ctx->barrier);

        if (tid == 0) {
            size_t running_total = 0;
            int b = 0;
            while (b < RADIX_BUCKETS) {
                size_t (*off_row)[RADIX_BUCKETS] = ctx->all_offsets;
                size_t (*hist_row)[RADIX_BUCKETS] = ctx->all_hists;
                const size_t (*hist_end)[RADIX_BUCKETS] = ctx->all_hists + ctx->thread_count;

                while (hist_row < hist_end) {
                    (*off_row)[b] = running_total;
                    running_total += (*hist_row)[b];
                    off_row++;
                    hist_row++;
                }
                b++;
            }
        }
        barrier_wait(&ctx->barrier);

        if (pass == 3) {
            float *out = ctx->array;
            src_ptr = src + start;
            while (src_ptr < src_end) {
                uint32_t val = *src_ptr++;
                uint32_t bucket = (val >> shift) & RADIX_MASK;
                size_t *slot = my_offset + bucket;
                *(out + (*slot)++) = sortable_u32_to_float(val);
            }
            return;
        }

        src_ptr = src + start;
        while (src_ptr < src_end) {
            uint32_t val = *src_ptr++;
            uint32_t bucket = (val >> shift) & RADIX_MASK;
            size_t *slot = my_offset + bucket;
            *(dst + (*slot)++) = val;
        }

        barrier_wait(&ctx->barrier);

        uint32_t *tmp = src;
        src = dst;
        dst = tmp;
        pass++;
    }
}

#ifdef _WIN32
static DWORD WINAPI radix_worker_entry(LPVOID raw_arg)
{
    RadixWorkerArg *arg = (RadixWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return 0;
    radix_worker_execute(arg);
    return 0;
}
#else
static void *radix_worker_entry(void *raw_arg)
{
    RadixWorkerArg *arg = (RadixWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return NULL;
    radix_worker_execute(arg);
    return NULL;
}
#endif

int sequential_radix_sort(float *array, size_t count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;

    uint32_t *buf_a = malloc(count * sizeof(uint32_t));
    uint32_t *buf_b = malloc(count * sizeof(uint32_t));

    if (buf_a == NULL || buf_b == NULL) {
        perror("Blad alokacji buforow dla Radix Sort");
        free(buf_a);
        free(buf_b);
        return -1;
    }

    const float *arr_ptr = array;
    const float *arr_end = array + count;
    uint32_t *buf_ptr = buf_a;
    while (arr_ptr < arr_end) *buf_ptr++ = float_to_sortable_u32(*arr_ptr++);

    uint32_t *src = buf_a;
    uint32_t *dst = buf_b;

    int pass = 0;
    while (pass < 4) {
        int shift = pass * RADIX_BITS;
        size_t hist[RADIX_BUCKETS] = {0};
        size_t offset[RADIX_BUCKETS] = {0};

        const uint32_t *src_ptr = src;
        const uint32_t *src_end = src + count;
        while (src_ptr < src_end) (*(hist + ((*src_ptr++ >> shift) & RADIX_MASK)))++;

        size_t total = 0;
        const size_t *h_ptr = hist;
        const size_t *h_end = hist + RADIX_BUCKETS;
        size_t *o_ptr = offset;
        while (h_ptr < h_end) {
            *o_ptr++ = total;
            total += *h_ptr++;
        }

        if (pass == 3) {
            src_ptr = src;
            while (src_ptr < src_end) {
                uint32_t val = *src_ptr++;
                size_t *slot = offset + ((val >> shift) & RADIX_MASK);
                *(array + (*slot)++) = sortable_u32_to_float(val);
            }
            break;
        }

        src_ptr = src;
        while (src_ptr < src_end) {
            uint32_t val = *src_ptr++;
            size_t *slot = offset + ((val >> shift) & RADIX_MASK);
            *(dst + (*slot)++) = val;
        }

        uint32_t *tmp = src;
        src = dst;
        dst = tmp;
        pass++;
    }

    free(buf_b);
    free(buf_a);
    return 0;
}

int parallel_radix_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;
    if (thread_count <= 1 || count < MIN_PARALLEL_RADIX)
        return sequential_radix_sort(array, count);

    size_t max_useful = count / 4096;
    if ((size_t)thread_count > max_useful) {
        thread_count = (max_useful > 1) ? (int)max_useful : 1;
    }
    if (thread_count <= 1) return sequential_radix_sort(array, count);

    uint32_t *buf_a = malloc(count * sizeof(uint32_t));
    uint32_t *buf_b = malloc(count * sizeof(uint32_t));
    size_t (*all_hists)[RADIX_BUCKETS] = calloc((size_t)thread_count, sizeof(*all_hists));
    size_t (*all_offsets)[RADIX_BUCKETS] = calloc((size_t)thread_count, sizeof(*all_offsets));
    RadixWorkerArg *args = malloc((size_t)thread_count * sizeof(RadixWorkerArg));
    thread_handle_t *handles = malloc((size_t)(thread_count - 1) * sizeof(thread_handle_t));

    if (!buf_a || !buf_b || !all_hists || !all_offsets || !args || !handles) {
        perror("Blad alokacji pamieci dla rownoleglego Radix Sorta");
        free(buf_a);
        free(buf_b);
        free(all_hists);
        free(all_offsets);
        free(args);
        free(handles);
        return -1;
    }

    RadixContext ctx = {
        .array = array,
        .buf_a = buf_a,
        .buf_b = buf_b,
        .count = count,
        .thread_count = thread_count,
        .all_hists = all_hists,
        .all_offsets = all_offsets
    };

    if (barrier_init(&ctx.barrier, thread_count) != 0) {
        free(buf_a);
        free(buf_b);
        free(all_hists);
        free(all_offsets);
        free(args);
        free(handles);
        return -1;
    }

    size_t base = count / (size_t)thread_count;
    size_t rem = count % (size_t)thread_count;
    size_t offset = 0;

    RadixWorkerArg *arg_ptr = args;
    const RadixWorkerArg *arg_end = args + thread_count;
    int tid = 0;

    while (arg_ptr < arg_end) {
        size_t len = base + ((size_t)tid < rem ? 1 : 0);
        arg_ptr->ctx = &ctx;
        arg_ptr->tid = tid;
        arg_ptr->start = offset;
        arg_ptr->end = offset + len;
        offset += len;
        arg_ptr++;
        tid++;
    }

    thread_handle_t *handle_ptr = handles;
    RadixWorkerArg *worker_arg = args + 1;
    while (worker_arg < arg_end) {
#ifdef _WIN32
        *handle_ptr = CreateThread(NULL, 0, radix_worker_entry, worker_arg, 0, NULL);
        if (*handle_ptr == NULL) break;
#else
        if (pthread_create(handle_ptr, NULL, radix_worker_entry, worker_arg) != 0) break;
#endif
        handle_ptr++;
        worker_arg++;
    }

    int created = (int)(handle_ptr - handles);
    if (created < thread_count - 1) {
        barrier_set_start(&ctx.barrier, -1);

        thread_handle_t *join_ptr = handles;
        while (join_ptr < handle_ptr) {
#ifdef _WIN32
            WaitForSingleObject(*join_ptr, INFINITE);
            CloseHandle(*join_ptr);
#else
            pthread_join(*join_ptr, NULL);
#endif
            join_ptr++;
        }

        barrier_destroy(&ctx.barrier);
        free(handles);
        free(args);
        free(all_offsets);
        free(all_hists);
        free(buf_b);
        free(buf_a);
        return sequential_radix_sort(array, count);
    }

    barrier_set_start(&ctx.barrier, 1);
    radix_worker_execute(args);

    thread_handle_t *join_ptr = handles;
    while (join_ptr < handle_ptr) {
#ifdef _WIN32
        WaitForSingleObject(*join_ptr, INFINITE);
        CloseHandle(*join_ptr);
#else
        pthread_join(*join_ptr, NULL);
#endif
        join_ptr++;
    }

    barrier_destroy(&ctx.barrier);
    free(handles);
    free(args);
    free(all_offsets);
    free(all_hists);
    free(buf_b);
    free(buf_a);
    return 0;
}