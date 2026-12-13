#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "heap_sort.h"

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

#define MIN_PARALLEL_HEAP 4096
#define TRUE 1

typedef struct {
    float  *chunk_start;
    size_t  element_count;
} HeapChunkTask;

typedef struct {
    const float *a_left;
    const float *a_right;
    const float *b_left;
    const float *b_right;
    float       *out;
    float       *dest;
    int          thread_budget;
} HeapMergeTask;

static inline void swap_float(float *a, float *b)
{
    float tmp = *a;
    *a = *b;
    *b = tmp;
}

static void sift_down(float *base, float *root, float *end)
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

void sequential_heap_sort(float *array, size_t count)
{
    if (array == NULL || count < 2) return;

    // Budowa kopca maksymalnego (Floyd's heapify O(n))
    float *end = array + count;
    float *node = array + count / 2;
    while (node > array) {
        node--;
        sift_down(array, node, end);
    }

    // Zdejmowanie maksimum i naprawa kopca O(n log n)
    while (end - 1 > array) {
        end--;
        swap_float(array, end);
        sift_down(array, array, end);
    }
}

static void merge_to_buffer(
    const float *a_left,
    const float *a_right,
    const float *b_left,
    const float *b_right,
    float *out)
{
    while (a_left < a_right && b_left < b_right) {
        *out++ = (*a_left <= *b_left) ? *a_left++ : *b_left++;
    }

    if (a_left < a_right) {
        size_t rem = (size_t)(a_right - a_left);
        memcpy(out, a_left, rem * sizeof(float));
        out += rem;
    }
    if (b_left < b_right) {
        size_t rem = (size_t)(b_right - b_left);
        memcpy(out, b_left, rem * sizeof(float));
    }
}

static const float *lower_bound_float(
    const float *left,
    const float *right,
    float target)
{
    while (left < right) {
        const float *mid = left + (right - left) / 2;
        if (*mid < target) left = mid + 1;
        else               right = mid;
    }
    return left;
}

static const float *upper_bound_float(
    const float *left,
    const float *right,
    float target)
{
    while (left < right) {
        const float *mid = left + (right - left) / 2;
        if (*mid <= target) left = mid + 1;
        else                right = mid;
    }
    return left;
}

static void parallel_merge_to_buffer(
    const float *a_left,
    const float *a_right,
    const float *b_left,
    const float *b_right,
    float *out,
    int thread_budget);

#ifdef _WIN32
static DWORD WINAPI heap_sub_merge_worker(LPVOID raw_task)
{
    HeapMergeTask *task = (HeapMergeTask *)raw_task;
    parallel_merge_to_buffer(
        task->a_left, task->a_right, task->b_left, task->b_right,
        task->out, task->thread_budget);
    return 0;
}
#else
static void *heap_sub_merge_worker(void *raw_task)
{
    HeapMergeTask *task = (HeapMergeTask *)raw_task;
    parallel_merge_to_buffer(
        task->a_left, task->a_right, task->b_left, task->b_right,
        task->out, task->thread_budget);
    return NULL;
}
#endif

static void parallel_merge_to_buffer(
    const float *a_left,
    const float *a_right,
    const float *b_left,
    const float *b_right,
    float *out,
    int thread_budget)
{
    size_t n1 = (size_t)(a_right - a_left);
    size_t n2 = (size_t)(b_right - b_left);

    if (n1 == 0 || n2 == 0 || thread_budget <= 1 || (n1 + n2) < MIN_PARALLEL_HEAP) {
        merge_to_buffer(a_left, a_right, b_left, b_right, out);
        return;
    }

    const float *a_mid = NULL;
    const float *b_mid = NULL;
    if (n1 >= n2) {
        a_mid = a_left + n1 / 2;
        b_mid = lower_bound_float(b_left, b_right, *a_mid);
    } else {
        b_mid = b_left + n2 / 2;
        a_mid = upper_bound_float(a_left, a_right, *b_mid);
    }

    size_t left_count = (size_t)(a_mid - a_left) + (size_t)(b_mid - b_left);
    int left_threads = thread_budget / 2;
    int right_threads = thread_budget - left_threads;

    HeapMergeTask left_task = {
        .a_left = a_left,
        .a_right = a_mid,
        .b_left = b_left,
        .b_right = b_mid,
        .out = out,
        .dest = NULL,
        .thread_budget = left_threads
    };

#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, heap_sub_merge_worker, &left_task, 0, NULL);
    if (thread != NULL) {
        parallel_merge_to_buffer(
            a_mid, a_right, b_mid, b_right, out + left_count, right_threads);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        return;
    }
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, heap_sub_merge_worker, &left_task) == 0) {
        parallel_merge_to_buffer(
            a_mid, a_right, b_mid, b_right, out + left_count, right_threads);
        pthread_join(thread, NULL);
        return;
    }
#endif

    merge_to_buffer(a_left, a_mid, b_left, b_mid, out);
    merge_to_buffer(a_mid, a_right, b_mid, b_right, out + left_count);
}

#ifdef _WIN32
static DWORD WINAPI heap_pair_merge_worker(LPVOID raw_task)
#else
static void *heap_pair_merge_worker(void *raw_task)
#endif
{
    HeapMergeTask *task = (HeapMergeTask *)raw_task;

    parallel_merge_to_buffer(
        task->a_left, task->a_right, task->b_left, task->b_right,
        task->out, task->thread_budget);

    size_t total = (size_t)(task->a_right - task->a_left) +
                   (size_t)(task->b_right - task->b_left);
    memcpy(task->dest, task->out, total * sizeof(float));

#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static void execute_heap_merge_level(HeapMergeTask *tasks, int pair_count)
{
    if (pair_count == 1) {
        heap_pair_merge_worker(tasks);
        return;
    }

    int spawned = pair_count - 1;
    thread_handle_t *handles = malloc((size_t)spawned * sizeof(thread_handle_t));
    if (handles == NULL) {
        HeapMergeTask *task_ptr = tasks;
        const HeapMergeTask *task_end = tasks + pair_count;
        while (task_ptr < task_end) heap_pair_merge_worker(task_ptr++);
        return;
    }

    thread_handle_t *handle_ptr = handles;
    HeapMergeTask *task_ptr = tasks;
    const HeapMergeTask *spawn_end = tasks + spawned;
    const HeapMergeTask *task_end = tasks + pair_count;

    while (task_ptr < spawn_end) {
#ifdef _WIN32
        *handle_ptr = CreateThread(
            NULL, 0, heap_pair_merge_worker, task_ptr, 0, NULL);
        if (*handle_ptr == NULL) break;
#else
        if (pthread_create(handle_ptr, NULL, heap_pair_merge_worker, task_ptr) != 0) break;
#endif
        handle_ptr++;
        task_ptr++;
    }

    while (task_ptr < task_end) heap_pair_merge_worker(task_ptr++);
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
    free(handles);
}

#ifdef _WIN32
static DWORD WINAPI heap_chunk_worker(LPVOID raw_task)
{
    HeapChunkTask *task = (HeapChunkTask *)raw_task;
    sequential_heap_sort(task->chunk_start, task->element_count);
    return 0;
}
#else
static void *heap_chunk_worker(void *raw_task)
{
    HeapChunkTask *task = (HeapChunkTask *)raw_task;
    sequential_heap_sort(task->chunk_start, task->element_count);
    return NULL;
}
#endif

int parallel_heap_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL) return -1;
    if (count <= 1) return 0;
    if (thread_count <= 1 || count < MIN_PARALLEL_HEAP) {
        sequential_heap_sort(array, count);
        return 0;
    }

    size_t max_useful = count / MIN_PARALLEL_HEAP;
    if ((size_t)thread_count > max_useful) {
        thread_count = (max_useful > 1) ? (int)max_useful : 1;
    }
    if (thread_count <= 1) {
        sequential_heap_sort(array, count);
        return 0;
    }

    float *buffer = malloc(count * sizeof(float));
    HeapChunkTask *tasks = malloc((size_t)thread_count * sizeof(HeapChunkTask));
    HeapMergeTask *level_tasks = malloc((size_t)(thread_count / 2 + 1) * sizeof(HeapMergeTask));
    thread_handle_t *handles = malloc((size_t)(thread_count - 1) * sizeof(thread_handle_t));

    if (!buffer || !tasks || !level_tasks || !handles) {
        perror("Blad alokacji pamieci dla rownoleglego Heap Sorta");
        free(handles);
        free(level_tasks);
        free(tasks);
        free(buffer);
        return -1;
    }

    size_t base = count / (size_t)thread_count;
    size_t rem = count % (size_t)thread_count;
    size_t offset = 0;

    HeapChunkTask *task_ptr = tasks;
    const HeapChunkTask *task_end = tasks + thread_count;
    while (task_ptr < task_end) {
        size_t len = (task_ptr == task_end - 1) ? (base + rem) : base;
        task_ptr->chunk_start = array + offset;
        task_ptr->element_count = len;
        offset += len;
        task_ptr++;
    }

    thread_handle_t *handle_ptr = handles;
    HeapChunkTask *worker_task = tasks + 1;

    while (worker_task < task_end) {
#ifdef _WIN32
        *handle_ptr = CreateThread(NULL, 0, heap_chunk_worker, worker_task, 0, NULL);
        if (*handle_ptr == NULL) break;
#else
        if (pthread_create(handle_ptr, NULL, heap_chunk_worker, worker_task) != 0) break;
#endif
        handle_ptr++;
        worker_task++;
    }

    int created = (int)(handle_ptr - handles);
    if (created < thread_count - 1) {
        thread_handle_t *cleanup = handles;
        while (cleanup < handle_ptr) {
#ifdef _WIN32
            WaitForSingleObject(*cleanup, INFINITE);
            CloseHandle(*cleanup);
#else
            pthread_join(*cleanup, NULL);
#endif
            cleanup++;
        }
        free(handles);
        free(level_tasks);
        free(tasks);
        free(buffer);
        sequential_heap_sort(array, count);
        return 0;
    }

    sequential_heap_sort(tasks->chunk_start, tasks->element_count);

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

    for (int step = 1; step < thread_count; step *= 2) {
        int pair_count = 0;
        const HeapChunkTask *scan_task = tasks;
        const HeapChunkTask *tasks_end = tasks + thread_count;
        while (scan_task + step < tasks_end) {
            pair_count++;
            scan_task += step * 2;
        }

        int base_budget = thread_count / pair_count;
        int rem_budget = thread_count % pair_count;
        int pair_idx = 0;

        HeapChunkTask *left_task = tasks;
        HeapMergeTask *merge_ptr = level_tasks;
        while (left_task + step < tasks_end) {
            HeapChunkTask *right_task = left_task + step;

            float *left = left_task->chunk_start;
            float *mid = right_task->chunk_start;
            float *right = mid + right_task->element_count;

            merge_ptr->a_left = left;
            merge_ptr->a_right = mid;
            merge_ptr->b_left = mid;
            merge_ptr->b_right = right;
            merge_ptr->out = buffer + (left - array);
            merge_ptr->dest = left;
            merge_ptr->thread_budget = base_budget + (pair_idx < rem_budget ? 1 : 0);

            left_task->element_count += right_task->element_count;
            pair_idx++;
            merge_ptr++;
            left_task += step * 2;
        }
        execute_heap_merge_level(level_tasks, pair_count);
    }

    free(handles);
    free(level_tasks);
    free(tasks);
    free(buffer);
    return 0;
}