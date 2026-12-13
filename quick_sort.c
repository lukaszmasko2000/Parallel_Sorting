#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "quick_sort.h"

#include <stddef.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#define TRUE 1
#define INSERTION_SORT_THRESHOLD 32
#define MIN_PARALLEL_ELEMENTS 4096

typedef struct {
    float   *left;
    float   *right;
    int     thread_budget;
    int     depth_limit;
} QuickSortTask;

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
    if (*last < *left) swap_float(last, left);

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

static int compute_depth_limit(size_t count)
{
    int depth_limit = 0;
    while (count > 1) {
        depth_limit += 2;
        count >>= 1;
    }
    return depth_limit;
}

static void quick_sort_recursive(float *left, float *right, int depth_limit)
{
    while ((size_t)(right - left) > INSERTION_SORT_THRESHOLD) {
        if (depth_limit == 0) {
            heap_sort_range(left, right);
            return;
        }
        depth_limit--;

        float *split = partition_hoare(left, right);

        if ((split - left) < (right - split)) {
            quick_sort_recursive(left, split, depth_limit);
            left = split;
        } else {
            quick_sort_recursive(split, right, depth_limit);
            right = split;
        }
    }
    insertion_sort_range(left, right);
}

static void quick_sort_parallel_internal(
    float *left,
    float *right,
    int thread_budget,
    int depth_limit);

#ifdef _WIN32
static DWORD WINAPI quick_sort_worker(LPVOID raw_task)
{
    QuickSortTask *task = (QuickSortTask *)raw_task;
    quick_sort_parallel_internal(
        task->left, task->right, task->thread_budget, task->depth_limit);
    return 0;
}
#else
static void *quick_sort_worker(void *raw_task)
{
    QuickSortTask *task = (QuickSortTask *)raw_task;
    quick_sort_parallel_internal(
        task->left, task->right, task->thread_budget, task->depth_limit);
    return NULL;
}
#endif

static void quick_sort_parallel_internal(
    float *left,
    float *right,
    int thread_budget,
    int depth_limit)
{
    size_t count = (size_t)(right - left);
    if (count <= INSERTION_SORT_THRESHOLD) {
        insertion_sort_range(left, right);
        return;
    }

    if (depth_limit == 0) {
        heap_sort_range(left, right);
        return;
    }

    if (thread_budget <= 1 || count < MIN_PARALLEL_ELEMENTS) {
        quick_sort_recursive(left, right, depth_limit);
        return;
    }

    depth_limit--;
    float *split = partition_hoare(left, right);

    size_t left_count = (size_t)(split - left);
    int left_threads = (int)(((double)left_count / (double)count) * (double)thread_budget + 0.5);
    if (left_threads < 1) left_threads = 1;
    if (left_threads >= thread_budget) left_threads = thread_budget - 1;
    int right_threads = thread_budget - left_threads;

    QuickSortTask left_task = {
        .left = left,
        .right = split,
        .thread_budget = left_threads,
        .depth_limit = depth_limit
    };

#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, quick_sort_worker, &left_task, 0, NULL);
    if (thread != NULL) {
        quick_sort_parallel_internal(split, right, right_threads, depth_limit);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        return;
    }
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, quick_sort_worker, &left_task) == 0) {
        quick_sort_parallel_internal(split, right, right_threads, depth_limit);
        pthread_join(thread, NULL);
        return;
    }
#endif

    quick_sort_recursive(left, split, depth_limit);
    quick_sort_recursive(split, right, depth_limit);
}

void sequential_quick_sort(float *array, size_t count)
{
    if (array == NULL || count < 2) return;
    quick_sort_recursive(array, array + count, compute_depth_limit(count));
}

void parallel_quick_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL || count < 2) return;
    if (thread_count <= 1 || count < MIN_PARALLEL_ELEMENTS) {
        sequential_quick_sort(array, count);
        return;
    }
    quick_sort_parallel_internal(
        array, array + count, thread_count, compute_depth_limit(count));
}