#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "bucket_sort.h"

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

#define INSERTION_THRESHOLD 32
#define MIN_BUCKETS 64
#define MAX_BUCKETS 65536
#define MIN_PARALLEL_BUCKET 16384
#define TRUE 1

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
    float               *buffer;
    size_t              count;
    size_t              bucket_count;
    int                 thread_count;
    float               global_min;
    float               global_max;
    float               *local_mins;
    float               *local_maxs;
    size_t              *all_hists;
    size_t              *all_offsets;
    size_t              *bucket_starts;
    size_t              *bucket_ends;
    ThreadBarrier       barrier;
} BucketContext;

typedef struct {
    BucketContext       *ctx;
    int                 tid;
    size_t              elem_start;
    size_t              elem_end;
    size_t              bucket_start;
    size_t              bucket_end;
} BucketWorkerArg;

static inline void swap_float(float *a, float *b)
{
    float tmp = *a;
    *a = *b;
    *b = tmp;
}

static void insertion_sort_range(float *left, float *right)
{
    if (right - left <= 1) return;

    float *current = left + 1;
    while (current < right) {
        float key = *current;
        float *scan = current;
        while (scan > left && *(scan - 1) > key) {
            *scan = *(scan - 1);
            scan--;
        }
        *scan = key;
        current++;
    }
}

static void sift_down_range(float *base, float *root, float *end)
{
    size_t count = (size_t)(end - base);
    while (TRUE) {
        size_t left_idx = (size_t)(root - base) * 2 + 1;
        if (left_idx >= count) break;

        float *left = base + left_idx;
        float *largest = root;
        if (*left > *largest) largest = left;

        float *right = left + 1;
        if (right < end && *right > *largest) largest = right;
        if (largest == root) break;

        swap_float(root, largest);
        root = largest;
    }
}

static void heap_sort_range(float *left, float *right)
{
    size_t n = (size_t)(right - left);
    if (n < 2) return;

    float *end = right;
    float *node = left + n / 2;
    while (node > left) {
        node--;
        sift_down_range(left, node, end);
    }

    while (end - 1 > left) {
        end--;
        swap_float(left, end);
        sift_down_range(left, left, end);
    }
}

static float *partition_hoare(float *left, float *right)
{
    float *mid = left + (right - left) / 2;
    float *last = right - 1;

    if (*left < *mid) swap_float(left, mid);
    if (*last < *mid) swap_float(last, mid);
    if (*last < *left) swap_float(left, last);

    float pivot = *left;
    float *i = left;
    float *j = right - 1;

    while (TRUE) {
        while (*i < pivot) i++;
        while (*j > pivot) j--;
        if (i >= j) return j + 1;
        swap_float(i, j);
        i++;
        j--;
    }
}

static void intro_sort_range(float *left, float *right, int depth_limit)
{
    while ((size_t)(right - left) > INSERTION_THRESHOLD) {
        if (depth_limit == 0) {
            heap_sort_range(left, right);
            return;
        }
        depth_limit--;

        float *split = partition_hoare(left, right);
        if ((split - left) < (right - split)) {
            intro_sort_range(left, split, depth_limit);
            left = split;
        } else {
            intro_sort_range(split, right, depth_limit);
            right = split;
        }
    }
    insertion_sort_range(left, right);
}

static void sort_small_or_skewed_bucket(float *left, float *right)
{
    size_t n = (size_t)(right - left);
    if (n <= 1) return;

    if (n <= INSERTION_THRESHOLD) {
        insertion_sort_range(left, right);
        return;
    }

    int depth_limit = 0;
    size_t tmp = n;
    while (tmp > 1) {
        depth_limit += 2;
        tmp >>= 1;
    }
    intro_sort_range(left, right, depth_limit);
}

static size_t choose_bucket_count(size_t count)
{
    size_t k = count / 16;
    if (k < MIN_BUCKETS) return MIN_BUCKETS;
    if (k > MAX_BUCKETS) return MAX_BUCKETS;
    return k;
}

static inline size_t compute_bucket_index(
    float value,
    double min_val,
    double inv_span,
    size_t max_idx)
{
    double pos = ((double)value - min_val) * inv_span;
    if (!(pos > 0.0)) return 0;
    size_t idx = (size_t)pos;
    return (idx > max_idx) ? max_idx : idx;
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

static void barrier_destroy(ThreadBarrier *b)
{
#ifdef _WIN32
    DeleteCriticalSection(&b->lock);
#else
    pthread_mutex_destroy(&b->lock);
    pthread_cond_destroy(&b->cond);
#endif
}

static void bucket_worker_execute(BucketWorkerArg *arg)
{
    BucketContext *ctx = arg->ctx;
    int tid = arg->tid;
    size_t start = arg->elem_start;
    size_t end = arg->elem_end;
    size_t k = ctx->bucket_count;

    // 1. Rownolegle wyznaczanie lokalnego min i max
    const float *arr_ptr = ctx->array + start;
    const float *arr_end = ctx->array + end;
    float lmin = *arr_ptr;
    float lmax = lmin;
    arr_ptr++;

    while (arr_ptr < arr_end) {
        float v = *arr_ptr++;
        if (v < lmin) lmin = v;
        if (v > lmax) lmax = v;
    }
    *(ctx->local_mins + tid) = lmin;
    *(ctx->local_maxs + tid) = lmax;

    barrier_wait(&ctx->barrier);

    if (tid == 0) {
        float gmin = *ctx->local_mins;
        float gmax = *ctx->local_maxs;
        const float *min_ptr = ctx->local_mins + 1;
        const float *min_end = ctx->local_mins + ctx->thread_count;
        const float *max_ptr = ctx->local_maxs + 1;

        while (min_ptr < min_end) {
            if (*min_ptr < gmin) gmin = *min_ptr;
            if (*max_ptr > gmax) gmax = *max_ptr;
            min_ptr++;
            max_ptr++;
        }
        ctx->global_min = gmin;
        ctx->global_max = gmax;
    }

    barrier_wait(&ctx->barrier);

    // Jesli wszystkie elementy sa identyczne, tablica jest posortowana
    if (ctx->global_min >= ctx->global_max) return;

    double min_val = (double)ctx->global_min;
    double span = (double)ctx->global_max - min_val;
    double inv_span = (double)(k - 1) / span;
    size_t max_idx = k - 1;

    size_t *my_hist = ctx->all_hists + (size_t)tid * k;
    size_t *my_offsets = ctx->all_offsets + (size_t)tid * k;
    memset(my_hist, 0, k * sizeof(size_t));

    // 2. Rownolegle histogramy kubelkow
    arr_ptr = ctx->array + start;
    while (arr_ptr < arr_end) {
        size_t b = compute_bucket_index(*arr_ptr++, min_val, inv_span, max_idx);
        (*(my_hist + b))++;
    }

    barrier_wait(&ctx->barrier);

    // 3. Prefix sum na kubelkach
    if (tid == 0) {
        size_t running = 0;
        size_t *b_start_ptr = ctx->bucket_starts;
        size_t *b_end_ptr = ctx->bucket_ends;
        const size_t *b_limit = ctx->bucket_starts + k;
        size_t b = 0;

        while (b_start_ptr < b_limit) {
            *b_start_ptr++ = running;
            size_t *off_ptr = ctx->all_offsets + b;
            const size_t *hist_ptr = ctx->all_hists + b;
            const size_t *hist_limit = hist_ptr + (size_t)ctx->thread_count * k;

            while (hist_ptr < hist_limit) {
                *off_ptr = running;
                running += *hist_ptr;
                off_ptr += k;
                hist_ptr += k;
            }
            *b_end_ptr++ = running;
            b++;
        }
    }

    barrier_wait(&ctx->barrier);

    // 4. Rownolegle rozrzucenie elementow do bufora
    arr_ptr = ctx->array + start;
    while (arr_ptr < arr_end) {
        float v = *arr_ptr++;
        size_t b = compute_bucket_index(v, min_val, inv_span, max_idx);
        size_t *slot = my_offsets + b;
        *(ctx->buffer + (*slot)++) = v;
    }

    barrier_wait(&ctx->barrier);

    // 5. Rownolegle sortowanie przypisanej puli kubelkow i zapis powrotny
    size_t b_from = arg->bucket_start;
    size_t b_to = arg->bucket_end;
    if (b_from < b_to) {
        const size_t *s_ptr = ctx->bucket_starts + b_from;
        const size_t *e_ptr = ctx->bucket_ends + b_from;
        const size_t *s_end = ctx->bucket_starts + b_to;

        while (s_ptr < s_end) {
            size_t s = *s_ptr++;
            size_t e = *e_ptr++;
            if (e - s > 1) {
                sort_small_or_skewed_bucket(ctx->buffer + s, ctx->buffer + e);
            }
        }

        size_t copy_start = *(ctx->bucket_starts + b_from);
        size_t copy_end = *(ctx->bucket_ends + b_to - 1);
        if (copy_end > copy_start) {
            memcpy(ctx->array + copy_start, ctx->buffer + copy_start, (copy_end - copy_start) * sizeof(float));
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI bucket_worker_entry(LPVOID raw_arg)
{
    BucketWorkerArg *arg = (BucketWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return 0;
    bucket_worker_execute(arg);
    return 0;
}
#else
static void *bucket_worker_entry(void *raw_arg)
{
    BucketWorkerArg *arg = (BucketWorkerArg *)raw_arg;
    if (barrier_wait_start(&arg->ctx->barrier) != 1) return NULL;
    bucket_worker_execute(arg);
    return NULL;
}
#endif

int sequential_bucket_sort(float *array, size_t count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;

    const float *arr_ptr = array;
    const float *arr_end = array + count;
    float min_val = *arr_ptr;
    float max_val = min_val;
    arr_ptr++;

    while (arr_ptr < arr_end) {
        float v = *arr_ptr++;
        if (v < min_val) min_val = v;
        if (v > max_val) max_val = v;
    }

    if (min_val >= max_val) return 0;

    size_t k = choose_bucket_count(count);
    float *buffer = malloc(count * sizeof(float));
    size_t *hist = calloc(k, sizeof(size_t));
    size_t *offsets = malloc(k * sizeof(size_t));
    size_t *starts = malloc(k * sizeof(size_t));

    if (!buffer || !hist || !offsets || !starts) {
        perror("Blad alokacji pamieci dla Bucket Sort");
        free(starts);
        free(offsets);
        free(hist);
        free(buffer);
        return -1;
    }

    double dmin = (double)min_val;
    double inv_span = (double)(k - 1) / ((double)max_val - dmin);
    size_t max_idx = k - 1;

    arr_ptr = array;
    while (arr_ptr < arr_end) {
        size_t b = compute_bucket_index(*arr_ptr++, dmin, inv_span, max_idx);
        (*(hist + b))++;
    }

    size_t running = 0;
    const size_t *h_ptr = hist;
    const size_t *h_end = hist + k;
    size_t *s_ptr = starts;
    size_t *o_ptr = offsets;
    while (h_ptr < h_end) {
        *s_ptr++ = running;
        *o_ptr++ = running;
        running += *h_ptr++;
    }

    arr_ptr = array;
    while (arr_ptr < arr_end) {
        float v = *arr_ptr++;
        size_t b = compute_bucket_index(v, dmin, inv_span, max_idx);
        size_t *slot = offsets + b;
        *(buffer + (*slot)++) = v;
    }

    const size_t *start_ptr = starts;
    const size_t *start_end = starts + k;
    const size_t *off_ptr = offsets;
    while (start_ptr < start_end) {
        size_t s = *start_ptr++;
        size_t e = *off_ptr++;
        if (e - s > 1) {
            sort_small_or_skewed_bucket(buffer + s, buffer + e);
        }
    }

    memcpy(array, buffer, count * sizeof(float));

    free(starts);
    free(offsets);
    free(hist);
    free(buffer);
    return 0;
}

int parallel_bucket_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;
    if (thread_count <= 1 || count < MIN_PARALLEL_BUCKET) {
        return sequential_bucket_sort(array, count);
    }

    size_t max_useful = count / 4096;
    if ((size_t)thread_count > max_useful) {
        thread_count = (max_useful > 1) ? (int)max_useful : 1;
    }
    if (thread_count <= 1) {
        return sequential_bucket_sort(array, count);
    }

    size_t k = choose_bucket_count(count);
    float *buffer = malloc(count * sizeof(float));
    float *local_mins = malloc((size_t)thread_count * sizeof(float));
    float *local_maxs = malloc((size_t)thread_count * sizeof(float));
    size_t *all_hists = calloc((size_t)thread_count * k, sizeof(size_t));
    size_t *all_offsets = malloc((size_t)thread_count * k * sizeof(size_t));
    size_t *bucket_starts = malloc(k * sizeof(size_t));
    size_t *bucket_ends = malloc(k * sizeof(size_t));
    BucketWorkerArg *args = malloc((size_t)thread_count * sizeof(BucketWorkerArg));
    thread_handle_t *handles = malloc((size_t)(thread_count - 1) * sizeof(thread_handle_t));

    if (!buffer || !local_mins || !local_maxs || !all_hists || !all_offsets ||
        !bucket_starts || !bucket_ends || !args || !handles) {
        perror("Blad alokacji pamieci dla rownoleglego Bucket Sorta");
        free(handles);
        free(args);
        free(bucket_ends);
        free(bucket_starts);
        free(all_offsets);
        free(all_hists);
        free(local_maxs);
        free(local_mins);
        free(buffer);
        return -1;
    }

    BucketContext ctx = {
        .array = array,
        .buffer = buffer,
        .count = count,
        .bucket_count = k,
        .thread_count = thread_count,
        .local_mins = local_mins,
        .local_maxs = local_maxs,
        .all_hists = all_hists,
        .all_offsets = all_offsets,
        .bucket_starts = bucket_starts,
        .bucket_ends = bucket_ends
    };

    if (barrier_init(&ctx.barrier, thread_count) != 0) {
        free(handles);
        free(args);
        free(bucket_ends);
        free(bucket_starts);
        free(all_offsets);
        free(all_hists);
        free(local_maxs);
        free(local_mins);
        free(buffer);
        return -1;
    }

    size_t elem_base = count / (size_t)thread_count;
    size_t elem_rem = count % (size_t)thread_count;
    size_t elem_off = 0;

    size_t b_base = k / (size_t)thread_count;
    size_t b_rem = k % (size_t)thread_count;
    size_t b_off = 0;

    BucketWorkerArg *arg_ptr = args;
    const BucketWorkerArg *arg_end = args + thread_count;
    int tid = 0;
    while (arg_ptr < arg_end) {
        size_t elen = elem_base + ((size_t)tid < elem_rem ? 1 : 0);
        size_t blen = b_base + ((size_t)tid < b_rem ? 1 : 0);

        arg_ptr->ctx = &ctx;
        arg_ptr->tid = tid;
        arg_ptr->elem_start = elem_off;
        arg_ptr->elem_end = elem_off + elen;
        arg_ptr->bucket_start = b_off;
        arg_ptr->bucket_end = b_off + blen;

        elem_off += elen;
        b_off += blen;
        arg_ptr++;
        tid++;
    }

    thread_handle_t *handle_ptr = handles;
    BucketWorkerArg *worker_arg = args + 1;
    while (worker_arg < arg_end) {
#ifdef _WIN32
        *handle_ptr = CreateThread(NULL, 0, bucket_worker_entry, worker_arg, 0, NULL);
        if (*handle_ptr == NULL) break;
#else
        if (pthread_create(handle_ptr, NULL, bucket_worker_entry, worker_arg) != 0) break;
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
        free(bucket_ends);
        free(bucket_starts);
        free(all_offsets);
        free(all_hists);
        free(local_maxs);
        free(local_mins);
        free(buffer);
        return sequential_bucket_sort(array, count);
    }

    barrier_set_start(&ctx.barrier, 1);
    bucket_worker_execute(args);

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
    free(bucket_ends);
    free(bucket_starts);
    free(all_offsets);
    free(all_hists);
    free(local_maxs);
    free(local_mins);
    free(buffer);
    return 0;
}