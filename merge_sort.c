#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "merge_sort.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE thread_handle_t;
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_t thread_handle_t;
#endif

#define INSERTION_SORT_THRESHOLD 32
#define MIN_PARALLEL_MERGE 4096

typedef struct {
    float  *chunk_start;
    float  *buffer_start;
    size_t  element_count;
} SortTask;

typedef struct {
    const float *a_left;
    const float *a_right;
    const float *b_left;
    const float *b_right;
    float       *out;
    float       *dest;
    int          thread_budget;
} MergeTask;

int get_hardware_thread_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    return (sysinfo.dwNumberOfProcessors > 0) ? (int)sysinfo.dwNumberOfProcessors : 4;
#else
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    return (cores > 0) ? (int)cores : 4;
#endif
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
        size_t remaining = (size_t)(a_right - a_left);
        memcpy(out, a_left, remaining * sizeof(float));
        out += remaining;
    }

    if (b_left < b_right) {
        size_t remaining = (size_t)(b_right - b_left);
        memcpy(out, b_left, remaining * sizeof(float));
    }
}

static void merge_ranges(float *left, float *mid, float *right, float *buffer)
{
    merge_to_buffer(left, mid, mid, right, buffer);
    memcpy(left, buffer, (size_t)(right - left) * sizeof(float));
}

static void merge_sort_recursive(float *left, float *right, float *buffer)
{
    size_t count = (size_t)(right - left);
    if (count <= INSERTION_SORT_THRESHOLD) {
        insertion_sort_range(left, right);
        return;
    }

    float *mid = left + count / 2;
    merge_sort_recursive(left, mid, buffer);
    merge_sort_recursive(mid, right, buffer);
    merge_ranges(left, mid, right, buffer);
}

static const float *lower_bound_float(const float *left, const float *right, float target)
{
    while (left < right) {
        const float *mid = left + (right - left) / 2;
        if (*mid < target) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return left;
}

static const float *upper_bound_float(const float *left, const float *right, float target)
{
    while (left < right) {
        const float *mid = left + (right - left) / 2;
        if (*mid <= target) {
            left = mid + 1;
        } else {
            right = mid;
        }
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
static DWORD WINAPI sub_merge_worker(LPVOID raw_task)
{
    MergeTask *task = (MergeTask *)raw_task;
    parallel_merge_to_buffer(
        task->a_left,
        task->a_right,
        task->b_left,
        task->b_right,
        task->out,
        task->thread_budget);
    return 0;
}
#else
static void *sub_merge_worker(void *raw_task)
{
    MergeTask *task = (MergeTask *)raw_task;
    parallel_merge_to_buffer(
        task->a_left,
        task->a_right,
        task->b_left,
        task->b_right,
        task->out,
        task->thread_budget);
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

    if (n1 == 0 || n2 == 0 || thread_budget <= 1 || (n1 + n2) < MIN_PARALLEL_MERGE) {
        merge_to_buffer(a_left, a_right, b_left, b_right, out);
        return;
    }

    const float *a_mid = NULL;
    const float *b_mid = NULL;

    // Dzielimy wiekszy przedzial na pol i szukamy punktu podzialu w mniejszym
    if (n1 >= n2) {
        a_mid = a_left + n1 / 2;
        b_mid = lower_bound_float(b_left, b_right, *a_mid);
    } else {
        b_mid = b_left + n2 / 2;
        a_mid = upper_bound_float(a_left, a_right, *b_mid);
    }

    size_t left_merged_count = (size_t)(a_mid - a_left) + (size_t)(b_mid - b_left);
    int left_threads = thread_budget / 2;
    int right_threads = thread_budget - left_threads;

    MergeTask left_task = {
        .a_left = a_left,
        .a_right = a_mid,
        .b_left = b_left,
        .b_right = b_mid,
        .out = out,
        .dest = NULL,
        .thread_budget = left_threads
    };

#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, sub_merge_worker, &left_task, 0, NULL);
    if (thread != NULL) {
        parallel_merge_to_buffer(
            a_mid, a_right, b_mid, b_right, out + left_merged_count, right_threads);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        return;
    }
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, sub_merge_worker, &left_task) == 0) {
        parallel_merge_to_buffer(
            a_mid, a_right, b_mid, b_right, out + left_merged_count, right_threads);
        pthread_join(thread, NULL);
        return;
    }
#endif

    // Awaryjnie jednowatkowo, jesli system nie przydzieli kolejnego watku
    merge_to_buffer(a_left, a_mid, b_left, b_mid, out);
    merge_to_buffer(a_mid, a_right, b_mid, b_right, out + left_merged_count);
}

#ifdef _WIN32
static DWORD WINAPI pair_merge_worker(LPVOID raw_task)
#else
static void *pair_merge_worker(void *raw_task)
#endif
{
    MergeTask *task = (MergeTask *)raw_task;
    parallel_merge_to_buffer(
        task->a_left,
        task->a_right,
        task->b_left,
        task->b_right,
        task->out,
        task->thread_budget);

    size_t total_count = (size_t)(task->a_right - task->a_left) +
                         (size_t)(task->b_right - task->b_left);
    memcpy(task->dest, task->out, total_count * sizeof(float));

#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static void execute_merge_level(MergeTask *level_tasks, int pair_count)
{
    if (pair_count == 1) {
        pair_merge_worker(&level_tasks[0]);
        return;
    }

    int spawned_count = pair_count - 1;
    thread_handle_t *handles = malloc((size_t)spawned_count * sizeof(thread_handle_t));
    if (handles == NULL) {
        for (int i = 0; i < pair_count; i++) {
            pair_merge_worker(&level_tasks[i]);
        }
        return;
    }

    int created = 0;
    while (created < spawned_count) {
#ifdef _WIN32
        handles[created] = CreateThread(
            NULL, 0, pair_merge_worker, &level_tasks[created], 0, NULL);
        if (handles[created] == NULL) {
            break;
        }
#else
        if (pthread_create(
                &handles[created], NULL, pair_merge_worker, &level_tasks[created]) != 0) {
            break;
        }
#endif
        created++;
    }

    // Nieutworzone zadania oraz ostatnia pare wykonujemy w biezacym watku
    for (int i = created; i < pair_count; i++) {
        pair_merge_worker(&level_tasks[i]);
    }

    for (int i = 0; i < created; i++) {
#ifdef _WIN32
        WaitForSingleObject(handles[i], INFINITE);
        CloseHandle(handles[i]);
#else
        pthread_join(handles[i], NULL);
#endif
    }

    free(handles);
}

static void assign_sort_task(
    float *array,
    float *buffer,
    size_t count,
    int thread_count,
    SortTask *tasks)
{
    size_t base_size = count / (size_t)thread_count;
    size_t remainder = count % (size_t)thread_count;
    size_t offset = 0;

    SortTask *current = tasks;
    const SortTask *end = tasks + thread_count;

    while (current < end) {
        size_t chunk_len = (current == end - 1) ? (base_size + remainder) : base_size;
        current->chunk_start = array + offset;
        current->buffer_start = buffer + offset;
        current->element_count = chunk_len;

        offset += chunk_len;
        current++;
    }
}

#ifdef _WIN32
static DWORD WINAPI sort_chunk_worker(LPVOID raw_task)
{
    SortTask *task = (SortTask *)raw_task;
    merge_sort_recursive(
        task->chunk_start,
        task->chunk_start + task->element_count,
        task->buffer_start);
    return 0;
}
#else
static void *sort_chunk_worker(void *raw_task)
{
    SortTask *task = (SortTask *)raw_task;
    merge_sort_recursive(
        task->chunk_start,
        task->chunk_start + task->element_count,
        task->buffer_start);
    return NULL;
}
#endif

static int run_worker_threads(SortTask *tasks, int thread_count)
{
    int worker_count = thread_count - 1;
    thread_handle_t *handles = malloc((size_t)worker_count * sizeof(thread_handle_t));
    if (handles == NULL) {
        perror("Blad alokacji uchwytow watkow");
        return -1;
    }

    const thread_handle_t *end_handle = handles + worker_count;
    thread_handle_t *current_handle = handles;
    SortTask *current_task = tasks + 1;

    while (current_handle < end_handle) {
#ifdef _WIN32
        *current_handle = CreateThread(NULL, 0, sort_chunk_worker, current_task, 0, NULL);
        if (*current_handle == NULL) {
            thread_handle_t *cleanup = handles;
            while (cleanup < current_handle) {
                WaitForSingleObject(*cleanup, INFINITE);
                CloseHandle(*cleanup++);
            }
            free(handles);
            return -1;
        }
#else
        if (pthread_create(current_handle, NULL, sort_chunk_worker, current_task) != 0) {
            thread_handle_t *cleanup = handles;
            while (cleanup < current_handle) {
                pthread_join(*cleanup++, NULL);
            }
            free(handles);
            return -1;
        }
#endif
        current_handle++;
        current_task++;
    }

    sort_chunk_worker(&tasks[0]);

    current_handle = handles;
    while (current_handle < end_handle) {
#ifdef _WIN32
        WaitForSingleObject(*current_handle, INFINITE);
        CloseHandle(*current_handle);
#else
        pthread_join(*current_handle, NULL);
#endif
        current_handle++;
    }

    free(handles);
    return 0;
}

int sequential_merge_sort(float *array, size_t count)
{
    if (array == NULL) {
        return -1;
    }
    if (count <= 1) {
        return 0;
    }

    float *buffer = malloc(count * sizeof(float));
    if (buffer == NULL) {
        perror("Blad alokacji bufora");
        return -1;
    }

    merge_sort_recursive(array, array + count, buffer);
    free(buffer);
    return 0;
}

int parallel_merge_sort(float *array, size_t count, int thread_count)
{
    if (array == NULL) {
        return -1;
    }
    if (count <= 1) {
        return 0;
    }
    if (thread_count <= 1 || count < MIN_PARALLEL_MERGE) {
        return sequential_merge_sort(array, count);
    }

    size_t max_useful = count / MIN_PARALLEL_MERGE;
    if ((size_t)thread_count > max_useful) {
        thread_count = (max_useful > 1) ? (int)max_useful : 1;
    }
    if (thread_count <= 1) {
        return sequential_merge_sort(array, count);
    }

    float *buffer = malloc(count * sizeof(float));
    SortTask *tasks = malloc((size_t)thread_count * sizeof(SortTask));
    MergeTask *level_tasks = malloc((size_t)(thread_count / 2 + 1) * sizeof(MergeTask));

    if (buffer == NULL || tasks == NULL || level_tasks == NULL) {
        perror("Blad alokacji pamieci dla sortowania rownoleglego");
        free(buffer);
        free(tasks);
        free(level_tasks);
        return -1;
    }

    assign_sort_task(array, buffer, count, thread_count, tasks);

    if (run_worker_threads(tasks, thread_count) != 0) {
        free(level_tasks);
        free(tasks);
        free(buffer);
        return sequential_merge_sort(array, count);
    }

    for (int step = 1; step < thread_count; step *= 2) {
        int pair_count = 0;
        for (int i = 0; i + step < thread_count; i += step * 2) {
            pair_count++;
        }

        int base_budget = thread_count / pair_count;
        int rem_budget = thread_count % pair_count;
        int pair_idx = 0;

        for (int i = 0; i + step < thread_count; i += step * 2) {
            SortTask *left_task = tasks + i;
            SortTask *right_task = tasks + i + step;

            float *left = left_task->chunk_start;
            float *mid = right_task->chunk_start;
            float *right = mid + right_task->element_count;

            level_tasks[pair_idx].a_left = left;
            level_tasks[pair_idx].a_right = mid;
            level_tasks[pair_idx].b_left = mid;
            level_tasks[pair_idx].b_right = right;
            level_tasks[pair_idx].out = buffer + (left - array);
            level_tasks[pair_idx].dest = left;
            level_tasks[pair_idx].thread_budget =
                base_budget + (pair_idx < rem_budget ? 1 : 0);

            left_task->element_count += right_task->element_count;
            pair_idx++;
        }

        execute_merge_level(level_tasks, pair_count);
    }

    free(level_tasks);
    free(tasks);
    free(buffer);
    return 0;
}

bool is_sorted(const float *array, size_t count)
{
    if (array == NULL || count < 2) {
        return true;
    }

    const float *current = array + 1;
    const float *end = array + count;

    while (current < end) {
        if (*(current - 1) > *current) {
            return false;
        }
        current++;
    }
    return true;
}