#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "counting_sort.h"

#include <stddef.h>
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

#define MAX_DIRECT_MATRIX_BYTES (64ULL * 1024ULL * 1024ULL)
#define COUNTING_PASS_BITS 8
#define COUNTING_PASS_BUCKETS (1 << COUNTING_PASS_BITS)
#define COUNTING_PASS_MASK (COUNTING_PASS_BUCKETS - 1)
#define MIN_PARALLEL_COUNTING 16384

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
    uint32_t            *local_mins;
    uint32_t            *local_maxs;
    uint32_t            min_key;
    uint32_t            max_key;
    int                 use_direct_counting;
    size_t              *all_direct_counts;
    size_t              *direct_starts;
    size_t              (*pass_hists)[COUNTING_PASS_BUCKETS];
    size_t              (*pass_offsets)[COUNTING_PASS_BUCKETS];
    ThreadBarrier       barrier;
} CountingContext;

typedef struct {
    CountingContext     *ctx;
    int                 tid;
    size_t              start;
    size_t              end;
} CountingWorkerArg;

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

static void counting_worker_execute(CountingWorkerArg *arg)
{
    CountingContext *ctx = arg->ctx;
    int tid = arg->tid;
    size_t start = arg->start;
    size_t end = arg->end;

    // 1. Konwersja IEEE-754 float -> klucze uint32_t oraz lokalne min/max
    uint32_t lmin = UINT32_MAX;
    uint32_t lmax = 0;
    const float *arr_ptr = ctx->array + start;
    const float *arr_end = ctx->array + end;
    uint32_t *buf_ptr = ctx->buf_a + start;

    while (arr_ptr < arr_end) {
        uint32_t key = float_to_sortable_u32(*arr_ptr++);
        *buf_ptr++ = key;
        if (key < lmin) lmin = key;
        if (key > lmax) lmax = key;
    }
    *(ctx->local_mins + tid) = lmin;
    *(ctx->local_maxs + tid) = lmax;

    barrier_wait(&ctx->barrier);

    if (tid == 0) {
        uint32_t gmin = *ctx->local_mins;
        uint32_t gmax = *ctx->local_maxs;
        const uint32_t *min_ptr = ctx->local_mins + 1;
        const uint32_t *min_end = ctx->local_mins + ctx->thread_count;
        const uint32_t *max_ptr = ctx->local_maxs + 1;

        while (min_ptr < min_end) {
            if (*min_ptr < gmin) gmin = *min_ptr;
            if (*max_ptr > gmax) gmax = *max_ptr;
            min_ptr++;
            max_ptr++;
        }
        ctx->min_key = gmin;
        ctx->max_key = gmax;

        uint64_t range = (uint64_t)gmax - (uint64_t)gmin + 1ULL;
        uint64_t max_slots = MAX_DIRECT_MATRIX_BYTES / ((uint64_t)ctx->thread_count * sizeof(size_t));

        if (range <= max_slots && range <= (uint64_t)ctx->count) {
            size_t total_cells = (size_t)ctx->thread_count * (size_t)range;
            ctx->all_direct_counts = calloc(total_cells, sizeof(size_t));
            ctx->direct_starts = malloc((size_t)range * sizeof(size_t));
            if (ctx->all_direct_counts != NULL && ctx->direct_starts != NULL) {
                ctx->use_direct_counting = 1;
            } else {
                free(ctx->all_direct_counts);
                free(ctx->direct_starts);
                ctx->direct_starts = NULL;
                ctx->all_direct_counts = NULL;
                ctx->use_direct_counting = 0;
            }
        }
    }

    barrier_wait(&ctx->barrier);
    if (ctx->min_key == ctx->max_key) return;

    // Sciezka A: Bezposredni jednoprzebiegowy Counting Sort O(n + k) bez atomikow
    if (ctx->use_direct_counting) {
        uint32_t min_k = ctx->min_key;
        size_t range = (size_t)((uint64_t)ctx->max_key - (uint64_t)min_k + 1ULL);
        size_t *my_counts = ctx->all_direct_counts + (size_t)tid * range;

        const uint32_t *key_ptr = ctx->buf_a + start;
        const uint32_t *key_end = ctx->buf_a + end;
        while (key_ptr < key_end) (*(my_counts + (*key_ptr++ - min_k)))++;

        barrier_wait(&ctx->barrier);

        if (tid == 0) {
            size_t running = 0;
            size_t *start_ptr = ctx->direct_starts;
            const size_t *start_end = ctx->direct_starts + range;
            size_t s = 0;

            while (start_ptr < start_end) {
                *start_ptr++ = running;
                const size_t *col_ptr = ctx->all_direct_counts + s;
                const size_t *col_end = col_ptr + (size_t)ctx->thread_count * range;
                while (col_ptr < col_end) {
                    running += *col_ptr;
                    col_ptr += range;
                }
                s++;
            }
        }

        barrier_wait(&ctx->barrier);

        size_t k_base = range / (size_t)ctx->thread_count;
        size_t k_rem = range % (size_t)ctx->thread_count;
        size_t k_start = (size_t)tid * k_base + ((size_t)tid < k_rem ? (size_t)tid : k_rem);
        size_t k_end = k_start + k_base + ((size_t)tid < k_rem ? 1 : 0);

        size_t s = k_start;
        while (s < k_end) {
            size_t out_pos = *(ctx->direct_starts + s);
            size_t next_pos = (s + 1 < range) ? *(ctx->direct_starts + s + 1) : ctx->count;
            if (next_pos > out_pos) {
                float val = sortable_u32_to_float(min_k + (uint32_t)s);
                float *out_ptr = ctx->array + out_pos;
                const float *out_end = ctx->array + next_pos;
                while (out_ptr < out_end) *out_ptr++ = val;
            }
            s++;
        }
        return;
    }

    // Sciezka B: Wieloprzebiegowy Counting Sort po 8-bitowych podkluczach (L1-friendly)
    uint32_t *src = ctx->buf_a;
    uint32_t *dst = ctx->buf_b;
    size_t *my_hist = *(ctx->pass_hists + tid);
    size_t *my_offset = *(ctx->pass_offsets + tid);

    int pass = 0;
    while (pass < 4) {
        int shift = pass * COUNTING_PASS_BITS;
        memset(my_hist, 0, COUNTING_PASS_BUCKETS * sizeof(size_t));

        const uint32_t *src_ptr = src + start;
        const uint32_t *src_end = src + end;
        while (src_ptr < src_end) (*(my_hist + ((*src_ptr++ >> shift) & COUNTING_PASS_MASK)))++;

        barrier_wait(&ctx->barrier);

        if (tid == 0) {
            size_t running = 0;
            int b = 0;
            while (b < COUNTING_PASS_BUCKETS) {
                size_t (*off_row)[COUNTING_PASS_BUCKETS] = ctx->pass_offsets;
                size_t (*hist_row)[COUNTING_PASS_BUCKETS] = ctx->pass_hists;
                const size_t (*hist_end)[COUNTING_PASS_BUCKETS] = ctx->pass_hists + ctx->thread_count;

                while (hist_row < hist_end) {
                    (*off_row)[b] = running;
                    running += (*hist_row)[b];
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
                size_t *slot = my_offset + ((val >> shift) & COUNTING_PASS_MASK);
                *(out + (*slot)++) = sortable_u32_to_float(val);
            }
            return;
        }

        src_ptr = src + start;
        while (src_ptr < src_end) {
            uint32_t val = *src_ptr++;
            size_t *slot = my_offset + ((val >> shift) & COUNTING_PASS_MASK);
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
static DWORD WINAPI counting_worker_entry(LPVOID raw_arg)
{
    CountingWorkerArg *arg = (CountingWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return 0;
    counting_worker_execute(arg);
    return 0;
}
#else
static void *counting_worker_entry(void *raw_arg)
{
    CountingWorkerArg *arg = (CountingWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return NULL;
    counting_worker_execute(arg);
    return NULL;
}
#endif

int sequential_counting_sort(float *array, size_t count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;

    uint32_t *buf_a = malloc(count * sizeof(uint32_t));
    if (buf_a == NULL) {
        perror("Blad alokacji bufora dla Counting Sort");
        return -1;
    }

    uint32_t gmin = UINT32_MAX;
    uint32_t gmax = 0;
    const float *arr_ptr = array;
    const float *arr_end = array + count;
    uint32_t *buf_ptr = buf_a;

    while (arr_ptr < arr_end) {
        uint32_t k = float_to_sortable_u32(*arr_ptr++);
        *buf_ptr++ = k;
        if (k < gmin) gmin = k;
        if (k > gmax) gmax = k;
    }

    if (gmin == gmax) {
        free(buf_a);
        return 0;
    }

    uint64_t range = (uint64_t)gmax - (uint64_t)gmin + 1ULL;
    if (range <= MAX_DIRECT_MATRIX_BYTES / sizeof(size_t) && range <= (uint64_t)count) {
        size_t *counts = calloc((size_t)range, sizeof(size_t));
        if (counts != NULL) {
            const uint32_t *key_ptr = buf_a;
            const uint32_t *key_end = buf_a + count;
            while (key_ptr < key_end) (*(counts + (*key_ptr++ - gmin)))++;

            float *out_ptr = array;
            const size_t *cnt_ptr = counts;
            const size_t *cnt_end = counts + (size_t)range;
            uint32_t cur_key = gmin;

            while (cnt_ptr < cnt_end) {
                size_t freq = *cnt_ptr++;
                if (freq > 0) {
                    float val = sortable_u32_to_float(cur_key);
                    const float *fill_end = out_ptr + freq;
                    while (out_ptr < fill_end) *out_ptr++ = val;
                }
                cur_key++;
            }
            free(counts);
            free(buf_a);
            return 0;
        }
    }

    uint32_t *buf_b = malloc(count * sizeof(uint32_t));
    if (buf_b == NULL) {
        perror("Blad alokacji bufora pomocniczego dla Counting Sort");
        free(buf_a);
        return -1;
    }

    uint32_t *src = buf_a;
    uint32_t *dst = buf_b;
    int pass = 0;
    while (pass < 4) {
        int shift = pass * COUNTING_PASS_BITS;
        size_t hist[COUNTING_PASS_BUCKETS] = {0};
        size_t offsets[COUNTING_PASS_BUCKETS] = {0};

        const uint32_t *src_ptr = src;
        const uint32_t *src_end = src + count;
        while (src_ptr < src_end) (*(hist + ((*src_ptr++ >> shift) & COUNTING_PASS_MASK)))++;

        size_t total = 0;
        const size_t *h_ptr = hist;
        const size_t *h_end = hist + COUNTING_PASS_BUCKETS;
        size_t *o_ptr = offsets;
        while (h_ptr < h_end) {
            *o_ptr++ = total;
            total += *h_ptr++;
        }

        if (pass == 3) {
            src_ptr = src;
            while (src_ptr < src_end) {
                uint32_t val = *src_ptr++;
                size_t *slot = offsets + ((val >> shift) & COUNTING_PASS_MASK);
                *(array + (*slot)++) = sortable_u32_to_float(val);
            }
            break;
        }

        src_ptr = src;
        while (src_ptr < src_end) {
            uint32_t val = *src_ptr++;
            size_t *slot = offsets + ((val >> shift) & COUNTING_PASS_MASK);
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

int parallel_counting_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;
    if (thread_count <= 1 || count < MIN_PARALLEL_COUNTING)
        return sequential_counting_sort(array, count);

    size_t max_useful = count / 4096;
    if ((size_t)thread_count > max_useful) {
        thread_count = (max_useful > 1) ? (int)max_useful : 1;
    }
    if (thread_count <= 1) return sequential_counting_sort(array, count);

    uint32_t *buf_a = malloc(count * sizeof(uint32_t));
    uint32_t *buf_b = malloc(count * sizeof(uint32_t));
    uint32_t *local_mins = malloc((size_t)thread_count * sizeof(uint32_t));
    uint32_t *local_maxs = malloc((size_t)thread_count * sizeof(uint32_t));
    size_t (*pass_hists)[COUNTING_PASS_BUCKETS] =
        calloc((size_t)thread_count, sizeof(*pass_hists));
    size_t (*pass_offsets)[COUNTING_PASS_BUCKETS] =
        calloc((size_t)thread_count, sizeof(*pass_offsets));
    CountingWorkerArg *args = malloc((size_t)thread_count * sizeof(CountingWorkerArg));
    thread_handle_t *handles = malloc((size_t)(thread_count - 1) * sizeof(thread_handle_t));

    if (!buf_a || !buf_b || !local_mins || !local_maxs ||
        !pass_hists || !pass_offsets || !args || !handles) {
        perror("Blad alokacji pamieci dla rownoleglego Counting Sorta");
        free(buf_a);
        free(buf_b);
        free(local_mins);
        free(local_maxs);
        free(pass_hists);
        free(pass_offsets);
        free(args);
        free(handles);
        return -1;
    }

    CountingContext ctx = {
        .array = array,
        .buf_a = buf_a,
        .buf_b = buf_b,
        .count = count,
        .thread_count = thread_count,
        .local_mins = local_mins,
        .local_maxs = local_maxs,
        .use_direct_counting = 0,
        .all_direct_counts = NULL,
        .direct_starts = NULL,
        .pass_hists = pass_hists,
        .pass_offsets = pass_offsets
    };

    if (barrier_init(&ctx.barrier, thread_count) != 0) {
        free(handles);
        free(args);
        free(pass_offsets);
        free(pass_hists);
        free(local_maxs);
        free(local_mins);
        free(buf_b);
        free(buf_a);
        return -1;
    }

    size_t base = count / (size_t)thread_count;
    size_t rem = count % (size_t)thread_count;
    size_t offset = 0;

    CountingWorkerArg *arg_ptr = args;
    const CountingWorkerArg *arg_end = args + thread_count;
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
    CountingWorkerArg *worker_arg = args + 1;
    while (worker_arg < arg_end) {
#ifdef _WIN32
        *handle_ptr = CreateThread(NULL, 0, counting_worker_entry, worker_arg, 0, NULL);
        if (*handle_ptr == NULL) break;
#else
        if (pthread_create(handle_ptr, NULL, counting_worker_entry, worker_arg) != 0) break;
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
        free(pass_offsets);
        free(pass_hists);
        free(local_maxs);
        free(local_mins);
        free(buf_b);
        free(buf_a);
        return sequential_counting_sort(array, count);
    }

    barrier_set_start(&ctx.barrier, 1);
    counting_worker_execute(args);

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
    free(ctx.all_direct_counts);
    free(ctx.direct_starts);
    free(handles);
    free(args);
    free(pass_offsets);
    free(pass_hists);
    free(local_maxs);
    free(local_mins);
    free(buf_b);
    free(buf_a);
    return 0;
}