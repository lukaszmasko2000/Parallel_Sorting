#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "bucket_sort.h"
#include "counting_sort.h"
#include "heap_sort.h"
#include "merge_sort.h"
#include "quick_sort.h"
#include "radix_sort.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef DWORD child_pid_t;
typedef DWORD exit_code_t;
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
typedef pid_t child_pid_t;
typedef int exit_code_t;
#endif

#define ALGO_COUNT 6
#define BIN_CACHE_MAGIC 0x314E4942544C4655ULL /* "UFLTBIN1" */
#define IO_CHUNK_FLOATS (64ULL * 1024ULL * 1024ULL)

typedef struct {
    uint64_t magic;
    uint64_t count;
} FloatBinHeader;

typedef enum {
    ALGO_MERGE,
    ALGO_QUICK,
    ALGO_RADIX,
    ALGO_BUCKET,
    ALGO_COUNTING,
    ALGO_HEAP
} SortAlgorithm;

typedef struct {
    const char      *algo_name;
    child_pid_t      pid;
    exit_code_t      exit_code;
    int              done;
    int              finish_rank;
    double           elapsed_sec;
#ifdef _WIN32
    HANDLE           hProcess;
    HANDLE           hThread;
#endif
} SortProcessSlot;

static const char *ALL_ALGO_NAMES[ALGO_COUNT] = {
    "merge", "quick", "radix", "bucket", "counting", "heap"
};

#ifdef _WIN32
static double get_monotonic_seconds(void)
{
    static LARGE_INTEGER frequency = {0};
    if (frequency.QuadPart == 0) {
        QueryPerformanceFrequency(&frequency);
    }

    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
}
#else
static double get_monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
#endif

static child_pid_t current_pid(void)
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return getpid();
#endif
}

static int get_self_exe_path(const char *argv0, char *buf, size_t buf_size)
{
#ifdef _WIN32
    (void)argv0;
    DWORD len = GetModuleFileNameA(NULL, buf, (DWORD)buf_size);
    if (len == 0 || (size_t)len >= buf_size) {
        fprintf(stderr, "Blad GetModuleFileNameA.\n");
        return -1;
    }
    return 0;
#else
    ssize_t len = readlink("/proc/self/exe", buf, buf_size - 1);
    if (len > 0) {
        buf[len] = '\0';
        return 0;
    }
    if (argv0 != NULL && strlen(argv0) < buf_size) {
        strcpy(buf, argv0);
        return 0;
    }
    return -1;
#endif
}

static int parse_algorithm(const char *arg, SortAlgorithm *out_algo)
{
    if (strcmp(arg, "merge") == 0)    { *out_algo = ALGO_MERGE;    return 0; }
    if (strcmp(arg, "quick") == 0)    { *out_algo = ALGO_QUICK;    return 0; }
    if (strcmp(arg, "radix") == 0)    { *out_algo = ALGO_RADIX;    return 0; }
    if (strcmp(arg, "bucket") == 0)   { *out_algo = ALGO_BUCKET;   return 0; }
    if (strcmp(arg, "counting") == 0) { *out_algo = ALGO_COUNTING; return 0; }
    if (strcmp(arg, "heap") == 0)     { *out_algo = ALGO_HEAP;     return 0; }
    return -1;
}

static long long get_file_size_bytes(FILE *file)
{
#ifdef _WIN32
    if (_fseeki64(file, 0, SEEK_END) != 0) return -1;
    long long size = _ftelli64(file);
    _fseeki64(file, 0, SEEK_SET);
    return size;
#else
    if (fseeko(file, 0, SEEK_END) != 0) return -1;
    off_t size = ftello(file);
    fseeko(file, 0, SEEK_SET);
    return (long long)size;
#endif
}

static int has_bin_extension(const char *filepath)
{
    size_t len = strlen(filepath);
    if (len < 4) return 0;
    const char *ext = filepath + len - 4;
    return (tolower((unsigned char)ext[0]) == '.' &&
            tolower((unsigned char)ext[1]) == 'b' &&
            tolower((unsigned char)ext[2]) == 'i' &&
            tolower((unsigned char)ext[3]) == 'n');
}

static int is_cache_fresh(const char *src_path, const char *cache_path)
{
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA src_attr;
    WIN32_FILE_ATTRIBUTE_DATA cache_attr;
    if (!GetFileAttributesExA(src_path, GetFileExInfoStandard, &src_attr)) return 0;
    if (!GetFileAttributesExA(cache_path, GetFileExInfoStandard, &cache_attr)) return 0;
    if ((cache_attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return 0;
    return CompareFileTime(&cache_attr.ftLastWriteTime, &src_attr.ftLastWriteTime) >= 0;
#else
    struct stat src_st;
    struct stat cache_st;
    if (stat(src_path, &src_st) != 0) return 0;
    if (stat(cache_path, &cache_st) != 0) return 0;
    if (!S_ISREG(cache_st.st_mode)) return 0;
    if (cache_st.st_mtim.tv_sec != src_st.st_mtim.tv_sec) {
        return cache_st.st_mtim.tv_sec > src_st.st_mtim.tv_sec;
    }
    return cache_st.st_mtim.tv_nsec >= src_st.st_mtim.tv_nsec;
#endif
}

static float *read_floats_binary(const char *filepath, size_t *out_count)
{
    FILE *file = fopen(filepath, "rb");
    if (file == NULL) {
        return NULL;
    }

    long long raw_size = get_file_size_bytes(file);
    if (raw_size < (long long)sizeof(FloatBinHeader)) {
        fclose(file);
        return NULL;
    }

    FloatBinHeader hdr;
    if (fread(&hdr, sizeof(hdr), 1, file) != 1 || hdr.magic != BIN_CACHE_MAGIC) {
        fclose(file);
        return NULL;
    }

    uint64_t expected_bytes = sizeof(FloatBinHeader) + hdr.count * sizeof(float);
    if ((uint64_t)raw_size != expected_bytes || hdr.count > (uint64_t)SIZE_MAX / sizeof(float)) {
        fclose(file);
        return NULL;
    }

    size_t count = (size_t)hdr.count;
    size_t alloc_count = (count > 0) ? count : 1;
    float *data = malloc(alloc_count * sizeof(float));
    if (data == NULL) {
        fclose(file);
        return NULL;
    }

    size_t read_done = 0;
    while (read_done < count) {
        size_t chunk = count - read_done;
        if (chunk > (size_t)IO_CHUNK_FLOATS) {
            chunk = (size_t)IO_CHUNK_FLOATS;
        }
        size_t got = fread(data + read_done, sizeof(float), chunk, file);
        if (got != chunk) {
            free(data);
            fclose(file);
            return NULL;
        }
        read_done += got;
    }

    fclose(file);
    *out_count = count;
    return data;
}

static void write_floats_binary_atomic(
    const char *cache_path,
    const float *data,
    size_t count)
{
    size_t path_len = strlen(cache_path);
    char *tmp_path = malloc(path_len + 48);
    if (tmp_path == NULL) {
        return;
    }

    snprintf(tmp_path, path_len + 48, "%s.tmp.%lu",
             cache_path, (unsigned long)current_pid());

    FILE *file = fopen(tmp_path, "wb");
    if (file == NULL) {
        free(tmp_path);
        return;
    }

    FloatBinHeader hdr = {
        .magic = BIN_CACHE_MAGIC,
        .count = (uint64_t)count
    };

    if (fwrite(&hdr, sizeof(hdr), 1, file) != 1) {
        fclose(file);
        remove(tmp_path);
        free(tmp_path);
        return;
    }

    size_t written = 0;
    while (written < count) {
        size_t chunk = count - written;
        if (chunk > (size_t)IO_CHUNK_FLOATS) {
            chunk = (size_t)IO_CHUNK_FLOATS;
        }
        size_t put = fwrite(data + written, sizeof(float), chunk, file);
        if (put != chunk) {
            fclose(file);
            remove(tmp_path);
            free(tmp_path);
            return;
        }
        written += put;
    }

    if (fclose(file) != 0) {
        remove(tmp_path);
        free(tmp_path);
        return;
    }

#ifdef _WIN32
    if (!MoveFileExA(tmp_path, cache_path, MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp_path);
    }
#else
    if (rename(tmp_path, cache_path) != 0) {
        remove(tmp_path);
    }
#endif

    free(tmp_path);
}

static float *read_floats_from_txt(const char *filepath, size_t *out_count)
{
    FILE *file = fopen(filepath, "rb");
    if (file == NULL) {
        perror("Blad otwarcia pliku do odczytu");
        return NULL;
    }

    long long raw_size = get_file_size_bytes(file);
    if (raw_size < 0) {
        perror("Blad odczytu rozmiaru pliku");
        fclose(file);
        return NULL;
    }

    size_t file_size = (size_t)raw_size;
    char *text_buf = malloc(file_size + 1);
    if (text_buf == NULL) {
        perror("Blad alokacji bufora tekstowego");
        fclose(file);
        return NULL;
    }

    size_t bytes_read = fread(text_buf, 1, file_size, file);
    fclose(file);
    if (bytes_read != file_size) {
        fprintf(stderr, "Blad podczas odczytu pliku '%s'.\n", filepath);
        free(text_buf);
        return NULL;
    }
    text_buf[file_size] = '\0';

    size_t capacity = (file_size / 8 > 1024) ? (file_size / 8) : 1024;
    size_t count = 0;
    float *data = malloc(capacity * sizeof(float));
    if (data == NULL) {
        perror("Blad alokacji tablicy liczb");
        free(text_buf);
        return NULL;
    }

    char *ptr = text_buf;
    char *end_buf = text_buf + file_size;

    while (ptr < end_buf) {
        while (ptr < end_buf && isspace((unsigned char)*ptr)) ptr++;
        if (ptr >= end_buf) break;

        char *next = NULL;
        float value = strtof(ptr, &next);
        if (next == ptr) {
            fprintf(stderr, "Blad formatu danych w pliku '%s' na pozycji %zu.\n",
                    filepath, count + 1);
            free(data);
            free(text_buf);
            return NULL;
        }

        if (count == capacity) {
            capacity = capacity + capacity / 2;
            float *resized = realloc(data, capacity * sizeof(float));
            if (resized == NULL) {
                perror("Blad powiekszania tablicy (realloc)");
                free(data);
                free(text_buf);
                return NULL;
            }
            data = resized;
        }
        data[count++] = value;
        ptr = next;
    }

    free(text_buf);
    *out_count = count;
    return data;
}

static float *read_floats_fast(const char *filepath, size_t *out_count)
{
    if (has_bin_extension(filepath)) {
        float *bin_data = read_floats_binary(filepath, out_count);
        if (bin_data == NULL) {
            fprintf(stderr, "Blad odczytu pliku binarnego '%s'.\n", filepath);
        }
        return bin_data;
    }

    size_t path_len = strlen(filepath);
    char *cache_path = malloc(path_len + 5);
    if (cache_path != NULL) {
        snprintf(cache_path, path_len + 5, "%s.bin", filepath);
        if (is_cache_fresh(filepath, cache_path)) {
            float *cached = read_floats_binary(cache_path, out_count);
            if (cached != NULL) {
                free(cache_path);
                return cached;
            }
        }
    }

    float *data = read_floats_from_txt(filepath, out_count);
    if (data != NULL && cache_path != NULL) {
        write_floats_binary_atomic(cache_path, data, *out_count);
    }

    free(cache_path);
    return data;
}

static int write_floats_buffered(
    const char *filepath,
    const float *array,
    size_t count)
{
    FILE *file = fopen(filepath, "w");
    if (file == NULL) {
        perror("Blad otwarcia pliku do zapisu");
        return -1;
    }

    setvbuf(file, NULL, _IOFBF, 1024 * 1024);

    const float *current = array;
    const float *end = array + count;
    while (current < end) {
        if (fprintf(file, "%.6f\n", (double)*current++) < 0) {
            perror("Blad zapisu do pliku");
            fclose(file);
            return -1;
        }
    }

    if (fclose(file) != 0) {
        perror("Blad zamykania pliku po zapisie");
        return -1;
    }

    return 0;
}

#ifdef _WIN32
static void close_win_slots(SortProcessSlot *slots, int count)
{
    SortProcessSlot *ptr = slots;
    const SortProcessSlot *end = slots + count;
    while (ptr < end) {
        if (ptr->hThread != NULL) {
            CloseHandle(ptr->hThread);
            ptr->hThread = NULL;
        }
        if (ptr->hProcess != NULL) {
            CloseHandle(ptr->hProcess);
            ptr->hProcess = NULL;
        }
        ptr++;
    }
}
#endif

static int run_all_algorithms_as_processes(
    const char *argv0,
    const char *input_path,
    int thread_count)
{
    char exe_path[1024];
    if (get_self_exe_path(argv0, exe_path, sizeof(exe_path)) != 0) {
        return 1;
    }

    SortProcessSlot slots[ALGO_COUNT];
    SortProcessSlot *slot_ptr = slots;
    const SortProcessSlot *slot_end = slots + ALGO_COUNT;
    const char *const *name_ptr = ALL_ALGO_NAMES;

    while (slot_ptr < slot_end) {
        slot_ptr->algo_name = *name_ptr++;
        slot_ptr->pid = 0;
        slot_ptr->exit_code = 0;
        slot_ptr->done = 0;
        slot_ptr->finish_rank = 0;
        slot_ptr->elapsed_sec = 0.0;
#ifdef _WIN32
        slot_ptr->hProcess = NULL;
        slot_ptr->hThread = NULL;
#endif
        slot_ptr++;
    }

    double t_spawn = get_monotonic_seconds();

#ifdef _WIN32
    HANDLE active_handles[ALGO_COUNT];
    int active_slot_idx[ALGO_COUNT];
    int active_count = 0;

    slot_ptr = slots;
    while (slot_ptr < slot_end) {
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        char cmd[2048];

        ZeroMemory(&si, sizeof(si));
        si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));

        snprintf(cmd, sizeof(cmd), "\"%s\" %s \"%s\" %d --no-write",
                 exe_path, slot_ptr->algo_name, input_path, thread_count);

        if (!CreateProcessA(exe_path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            DWORD err = GetLastError();
            fprintf(stderr, "Blad CreateProcessA dla '%s': %lu\n",
                    slot_ptr->algo_name, err);
            close_win_slots(slots, (int)(slot_ptr - slots));
            return 1;
        }

        slot_ptr->pid = pi.dwProcessId;
        slot_ptr->hProcess = pi.hProcess;
        slot_ptr->hThread = pi.hThread;

        active_handles[active_count] = pi.hProcess;
        active_slot_idx[active_count] = (int)(slot_ptr - slots);
        active_count++;
        slot_ptr++;
    }

    int rank = 1;
    while (active_count > 0) {
        DWORD wait_res = WaitForMultipleObjects(
            (DWORD)active_count, active_handles, FALSE, INFINITE);
        if (wait_res >= WAIT_OBJECT_0 + (DWORD)active_count) {
            DWORD err = GetLastError();
            fprintf(stderr, "Blad WaitForMultipleObjects: %lu\n", err);
            close_win_slots(slots, ALGO_COUNT);
            return 1;
        }

        int hit = (int)(wait_res - WAIT_OBJECT_0);
        int idx = active_slot_idx[hit];
        SortProcessSlot *finished = slots + idx;

        finished->done = 1;
        finished->finish_rank = rank++;
        finished->elapsed_sec = get_monotonic_seconds() - t_spawn;
        if (!GetExitCodeProcess(finished->hProcess, &finished->exit_code)) {
            finished->exit_code = 1;
        }

        active_count--;
        active_handles[hit] = active_handles[active_count];
        active_slot_idx[hit] = active_slot_idx[active_count];
    }

    close_win_slots(slots, ALGO_COUNT);
#else
    char threads_str[32];
    snprintf(threads_str, sizeof(threads_str), "%d", thread_count);

    slot_ptr = slots;
    while (slot_ptr < slot_end) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("Blad fork");
            SortProcessSlot *cleanup = slots;
            while (cleanup < slot_ptr) {
                int st = 0;
                waitpid(cleanup->pid, &st, 0);
                cleanup++;
            }
            return 1;
        }
        if (pid == 0) {
            execl(exe_path, exe_path,
                  slot_ptr->algo_name, input_path, threads_str, "--no-write",
                  (char *)NULL);
            _exit(127);
        }
        slot_ptr->pid = pid;
        slot_ptr++;
    }

    int finished_count = 0;
    while (finished_count < ALGO_COUNT) {
        int status = 0;
        pid_t w = waitpid(-1, &status, 0);
        if (w < 0) {
            perror("Blad waitpid");
            return 1;
        }

        SortProcessSlot *cur = slots;
        while (cur < slot_end) {
            if (!cur->done && cur->pid == w) {
                cur->done = 1;
                cur->finish_rank = ++finished_count;
                cur->elapsed_sec = get_monotonic_seconds() - t_spawn;
                cur->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                break;
            }
            cur++;
        }
    }
#endif

    child_pid_t parent_pid = current_pid();
    int any_error = 0;
    const SortProcessSlot *winner = NULL;

    printf("\n=== Wyscig procesow (PPID: %lu, plik: %s, watki/proces: %d) ===\n",
           (unsigned long)parent_pid, input_path, thread_count);
    printf("Miejsce\tPPID\tChild PID\tAlgorytm\tExit\tCzas (odczyt + sort)\n");

    int target_rank = 1;
    while (target_rank <= ALGO_COUNT) {
        const SortProcessSlot *scan = slots;
        while (scan < slot_end) {
            if (scan->finish_rank == target_rank) {
                printf("#%d\t%lu\t%lu\t\t%-10s\t%lu\t%.6f s\n",
                       scan->finish_rank,
                       (unsigned long)parent_pid,
                       (unsigned long)scan->pid,
                       scan->algo_name,
                       (unsigned long)scan->exit_code,
                       scan->elapsed_sec);

                if (scan->exit_code != 0) any_error = 1;
                else if (winner == NULL) winner = scan;

                break;
            }
            scan++;
        }
        target_rank++;
    }

    if (winner != NULL) {
        printf("Zwyciezca: %s (PID %lu) w %.6f s\n",
               winner->algo_name, (unsigned long)winner->pid, winner->elapsed_sec);
    }
    fflush(stdout);

    return any_error ? 1 : 0;
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 5) {
        fprintf(stderr,
                "Uzycie: %s <merge|quick|radix|bucket|counting|heap|all> <plik> [watki] [wyjscie|--no-write]\n",
                argv[0]);
        return 1;
    }

    const char *input_path = argv[2];
    int thread_count = (argc >= 4) ? atoi(argv[3]) : 4;
    if (thread_count < 1) {
        fprintf(stderr, "Blad: liczba watkow musi byc dodatnia.\n");
        return 1;
    }

    if (strcmp(argv[1], "all") == 0) {
        return run_all_algorithms_as_processes(argv[0], input_path, thread_count);
    }

    SortAlgorithm algo;
    if (parse_algorithm(argv[1], &algo) != 0) {
        fprintf(stderr,
                "Nieznany algorytm '%s'. Dostepne: merge, quick, radix, bucket, counting, heap, all\n",
                argv[1]);
        return 1;
    }

    const char *output_arg = (argc == 5) ? argv[4] : input_path;
    int skip_write = (strcmp(output_arg, "--no-write") == 0);

    size_t count = 0;
    float *numbers = read_floats_fast(input_path, &count);
    if (numbers == NULL) {
        return 1;
    }

    if (count == 0) {
        fprintf(stderr, "Plik '%s' jest pusty.\n", input_path);
        free(numbers);
        return 1;
    }

    int sort_status = 0;
    double t0 = get_monotonic_seconds();

    switch (algo) {
        case ALGO_MERGE:
            sort_status = parallel_merge_sort(numbers, count, thread_count);
            break;
        case ALGO_QUICK:
            parallel_quick_sort(numbers, count, thread_count);
            break;
        case ALGO_RADIX:
            sort_status = parallel_radix_sort(numbers, count, thread_count);
            break;
        case ALGO_BUCKET:
            sort_status = parallel_bucket_sort(numbers, count, thread_count);
            break;
        case ALGO_COUNTING:
            sort_status = parallel_counting_sort(numbers, count, thread_count);
            break;
        case ALGO_HEAP:
            sort_status = parallel_heap_sort(numbers, count, thread_count);
            break;
    }

    double elapsed = get_monotonic_seconds() - t0;

    if (sort_status != 0 || !is_sorted(numbers, count)) {
        fprintf(stderr, "Blad podczas sortowania danych (%s).\n", argv[1]);
        free(numbers);
        return 1;
    }

    if (!skip_write) {
        if (write_floats_buffered(output_arg, numbers, count) != 0) {
            free(numbers);
            return 1;
        }
    }

    printf("[%s | PID %lu] Posortowano %zu liczb z '%s' (watki: %d) w %.6f sec.\n",
           argv[1], (unsigned long)current_pid(), count, input_path, thread_count, elapsed);

    free(numbers);
    return 0;
}