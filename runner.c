#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#else
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#endif

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#define HAS_X86_CPUID 1
#elif defined(_MSC_VER)
#include <intrin.h>
#define HAS_MSVC_CPUID 1
#endif
#endif

#define MAX_DATASET_FILES 64
#define ALGO_COUNT 6
#define MAX_THREAD_VARIANTS 6
#define FILES_PER_PAGE 24
#define MAX_REPEAT_RUNS 100
#define SLOW_RUN_THRESHOLD_SEC 5.0
#define SLOW_RUN_MAX_REPEATS 3

#define C_RESET "\033[0m"
#define C_BOLD "\033[1m"
#define C_DIM "\033[90m"
#define C_BLUE "\033[94m"
#define C_TEAL "\033[96m"
#define C_GREEN "\033[92m"
#define C_AMBER "\033[93m"
#define C_RED "\033[91m"
#define C_PURPLE "\033[95m"

typedef enum
{
    SORT_BY_FASTEST = 0,
    SORT_BY_SPEEDUP,
    SORT_BY_1T,
    SORT_BY_MAX_T,
    SORT_BY_NAME,
    SORT_BY_DEFAULT,
    SORT_MODE_COUNT
} SortMode;

typedef enum
{
    CHART_SCALE_LINEAR = 0,
    CHART_SCALE_LOG10
} ChartScale;

typedef struct
{
    char model[128];
    int logical_threads;
    int physical_cores;
    size_t l1d_bytes;
    size_t l2_bytes;
    size_t l2_total_bytes;
    size_t l3_bytes;
    bool is_hybrid;
} CpuInfo;

typedef struct
{
    char name[260];
    char path[512];
    double file_mb;
} DatasetEntry;

typedef struct
{
    char algo[16];
    double times[MAX_THREAD_VARIANTS];     /* Srednia arytmetyczna czasu [s] */
    double std_devs[MAX_THREAD_VARIANTS];  /* Odchylenie standardowe SD [s] */
    double min_times[MAX_THREAD_VARIANTS]; /* Najlepszy pojedynczy pomiar [s] */
    double medians[MAX_THREAD_VARIANTS];   /* Mediana czasu [s] */
    int actual_runs[MAX_THREAD_VARIANTS];  /* Liczba wykonanych prob */
    double max_t_time;
    int best_thread_idx;
    double best_time;
    double best_std_dev;
    double best_speedup;
    double best_efficiency_pct;
    double max_throughput_m;
    bool active;
} AlgoSummary;

typedef struct
{
    bool valid;
    DatasetEntry dataset;
    size_t elem_count;
    int requested_repeats;
    AlgoSummary rows[ALGO_COUNT];
    int threads[MAX_THREAD_VARIANTS];
    int n_threads;
} BenchmarkCache;

typedef struct
{
    BenchmarkCache items[MAX_DATASET_FILES];
    size_t count;
} BenchmarkHistory;

typedef struct
{
    const char *key;
    const char *title;
    const char *desc;
    const char *patterns[6];
    bool algo_mask[ALGO_COUNT];
    bool prefer_smallest;
    bool prefer_largest;
    bool race_mode;
    bool has_default_sort;
    SortMode default_sort;
} BenchmarkPreset;

static const BenchmarkPreset PRESETS[] = {
    {.key = "smoke",
     .title = "Szybki test (sanity check)",
     .desc = "Najmniejsze zbiory rand + neg, wszystkie 6 algorytmow",
     .patterns = {"01_rand_", "07_neg_", NULL},
     .algo_mask = {true, true, true, true, true, true},
     .prefer_smallest = true,
     .prefer_largest = false,
     .race_mode = false,
     .has_default_sort = false,
     .default_sort = SORT_BY_FASTEST},
    {.key = "comp",
     .title = "Algorytmy porownawcze O(n log n)",
     .desc = "merge, quick, heap na rand, sorted, nearly, rev",
     .patterns = {"01_rand_", "02_sorted_", "03_nearly_", "04_rev_", NULL},
     .algo_mask = {true, true, false, false, false, true},
     .prefer_smallest = false,
     .prefer_largest = false,
     .race_mode = false,
     .has_default_sort = false,
     .default_sort = SORT_BY_FASTEST},
    {.key = "linear",
     .title = "Algorytmy liniowe O(n)",
     .desc = "radix, bucket, counting na rand, dups, skew, neg",
     .patterns = {"01_rand_", "05_dups_", "06_skew_", "07_neg_", NULL},
     .algo_mask = {false, false, true, true, true, false},
     .prefer_smallest = false,
     .prefer_largest = false,
     .race_mode = false,
     .has_default_sort = false,
     .default_sort = SORT_BY_FASTEST},
    {.key = "edge",
     .title = "Przypadki brzegowe i degeneracje",
     .desc = "Wszystkie 6 algorytmow na sorted, rev, dups, skew",
     .patterns = {"02_sorted_", "04_rev_", "05_dups_", "06_skew_", NULL},
     .algo_mask = {true, true, true, true, true, true},
     .prefer_smallest = false,
     .prefer_largest = false,
     .race_mode = false,
     .has_default_sort = false,
     .default_sort = SORT_BY_FASTEST},
    {.key = "scale",
     .title = "Skalowanie rozmiaru N i watkow",
     .desc = "Wszystkie rozmiary 01_rand_*, sortowanie wg skalowania",
     .patterns = {"01_rand_", NULL},
     .algo_mask = {true, true, true, true, true, true},
     .prefer_smallest = false,
     .prefer_largest = false,
     .race_mode = false,
     .has_default_sort = true,
     .default_sort = SORT_BY_SPEEDUP},
    {.key = "race",
     .title = "Wyscig 6 procesow na maxT",
     .desc = "Najwiekszy 01_rand_* uruchomiony rownolegle w 6 procesach",
     .patterns = {"01_rand_", NULL},
     .algo_mask = {true, true, true, true, true, true},
     .prefer_smallest = false,
     .prefer_largest = true,
     .race_mode = true,
     .has_default_sort = false,
     .default_sort = SORT_BY_FASTEST}};

#define PRESET_COUNT (sizeof(PRESETS) / sizeof(PRESETS[0]))

static const char *sort_mode_label(SortMode mode)
{
    switch (mode)
    {
    case SORT_BY_FASTEST:
        return "Najszybszy";
    case SORT_BY_SPEEDUP:
        return "Skalowanie";
    case SORT_BY_1T:
        return "Czas 1T";
    case SORT_BY_MAX_T:
        return "Czas maxT";
    case SORT_BY_NAME:
        return "Alfabetycznie";
    case SORT_BY_DEFAULT:
        return "Domyslna";
    default:
        return "Najszybszy";
    }
}

static void init_terminal(void)
{
#ifdef _WIN32
    HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out != INVALID_HANDLE_VALUE)
    {
        DWORD mode = 0;
        if (GetConsoleMode(h_out, &mode))
        {
            SetConsoleMode(h_out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
    SetConsoleOutputCP(CP_UTF8);
#endif
}

static void clear_screen(void)
{
    printf("\033[2J\033[3J\033[H");
    fflush(stdout);
}

static bool directory_exists(const char *path)
{
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
#else
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
#endif
}

static int get_terminal_width(void)
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h_out, &csbi))
    {
        int cols = (int)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        if (cols > 0)
        {
            return cols;
        }
    }
    return 120;
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
    {
        return (int)ws.ws_col;
    }
    return 120;
#endif
}

static int detect_cpu_threads(void)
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

static void normalize_cpu_brand_string(char *str)
{
    char tmp[128];
    size_t j = 0;
    bool prev_space = true;

    for (size_t i = 0; str[i] != '\0' && j + 1 < sizeof(tmp); i++)
    {
        unsigned char ch = (unsigned char)str[i];
        if (ch == '\r' || ch == '\n' || ch == '\t')
        {
            ch = ' ';
        }
        if (isspace(ch))
        {
            if (!prev_space)
            {
                tmp[j++] = ' ';
                prev_space = true;
            }
        }
        else
        {
            tmp[j++] = (char)ch;
            prev_space = false;
        }
    }
    if (j > 0 && tmp[j - 1] == ' ')
    {
        j--;
    }
    tmp[j] = '\0';
    memcpy(str, tmp, j + 1);
}

static void detect_x86_cpuid_brand(char *out_buf, size_t out_size)
{
    if (out_size == 0)
        return;
    out_buf[0] = '\0';

#if defined(HAS_X86_CPUID)
    unsigned int max_ext = __get_cpuid_max(0x80000000U, NULL);
    if (max_ext >= 0x80000004U)
    {
        unsigned int regs[12];
        __get_cpuid(0x80000002U, &regs[0], &regs[1], &regs[2], &regs[3]);
        __get_cpuid(0x80000003U, &regs[4], &regs[5], &regs[6], &regs[7]);
        __get_cpuid(0x80000004U, &regs[8], &regs[9], &regs[10], &regs[11]);
        char raw[49];
        memcpy(raw, regs, 48);
        raw[48] = '\0';
        snprintf(out_buf, out_size, "%s", raw);
        normalize_cpu_brand_string(out_buf);
    }
#elif defined(HAS_MSVC_CPUID)
    int info[4] = {0};
    __cpuid(info, (int)0x80000000U);
    if ((unsigned int)info[0] >= 0x80000004U)
    {
        int regs[12];
        __cpuid(regs, (int)0x80000002U);
        __cpuid(regs + 4, (int)0x80000003U);
        __cpuid(regs + 8, (int)0x80000004U);
        char raw[49];
        memcpy(raw, regs, 48);
        raw[48] = '\0';
        snprintf(out_buf, out_size, "%s", raw);
        normalize_cpu_brand_string(out_buf);
    }
#else
    (void)out_buf;
    (void)out_size;
#endif
}

static void format_cache_size(size_t bytes, char *buf, size_t buf_size)
{
    if (bytes == 0)
    {
        snprintf(buf, buf_size, "n/d");
        return;
    }
    if (bytes >= 1024ULL * 1024ULL)
    {
        size_t mb_whole = bytes / (1024ULL * 1024ULL);
        size_t rem = bytes % (1024ULL * 1024ULL);
        if (rem == 0)
        {
            snprintf(buf, buf_size, "%zu MB", mb_whole);
        }
        else
        {
            double mb = (double)bytes / (1024.0 * 1024.0);
            snprintf(buf, buf_size, "%.2f MB", mb);
        }
    }
    else if (bytes >= 1024ULL)
    {
        snprintf(buf, buf_size, "%zu KB", bytes / (size_t)1024);
    }
    else
    {
        snprintf(buf, buf_size, "%zu B", bytes);
    }
}

#ifndef _WIN32
static size_t parse_sysfs_cache_bytes(const char *str)
{
    char *endp = NULL;
    unsigned long long val = strtoull(str, &endp, 10);
    if (endp == str || val == 0)
        return 0;

    while (*endp != '\0' && isspace((unsigned char)*endp))
        endp++;
    char unit = (char)toupper((unsigned char)*endp);
    if (unit == 'K')
        return (size_t)(val * 1024ULL);
    if (unit == 'M')
        return (size_t)(val * 1024ULL * 1024ULL);
    if (unit == 'G')
        return (size_t)(val * 1024ULL * 1024ULL * 1024ULL);
    return (size_t)val;
}

static bool read_small_text_file(const char *path, char *buf, size_t buf_size)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return false;
    size_t n = fread(buf, 1, buf_size - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || isspace((unsigned char)buf[n - 1])))
    {
        buf[--n] = '\0';
    }
    return (n > 0);
}

static bool string_seen_in_list(char seen[][64], int seen_count, const char *val)
{
    for (int i = 0; i < seen_count; i++)
    {
        if (strcmp(seen[i], val) == 0)
            return true;
    }
    return false;
}
#endif

static void detect_cpu_info(CpuInfo *info)
{
    memset(info, 0, sizeof(*info));
    info->logical_threads = detect_cpu_threads();

#ifdef _WIN32
    HKEY h_key = NULL;
    if (RegOpenKeyExA(
            HKEY_LOCAL_MACHINE,
            "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
            0,
            KEY_READ,
            &h_key) == ERROR_SUCCESS)
    {
        char reg_buf[128] = {0};
        DWORD reg_size = sizeof(reg_buf) - 1;
        DWORD reg_type = 0;
        if (RegQueryValueExA(
                h_key,
                "ProcessorNameString",
                NULL,
                &reg_type,
                (LPBYTE)reg_buf,
                &reg_size) == ERROR_SUCCESS &&
            (reg_type == REG_SZ || reg_type == REG_EXPAND_SZ))
        {
            reg_buf[sizeof(reg_buf) - 1] = '\0';
            snprintf(info->model, sizeof(info->model), "%s", reg_buf);
            normalize_cpu_brand_string(info->model);
        }
        RegCloseKey(h_key);
    }

    if (info->model[0] == '\0')
    {
        detect_x86_cpuid_brand(info->model, sizeof(info->model));
    }

    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, NULL, &len);
    if (len > 0)
    {
        unsigned char *buf = (unsigned char *)malloc(len);
        if (buf != NULL)
        {
            if (GetLogicalProcessorInformationEx(
                    RelationAll,
                    (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf,
                    &len))
            {
                size_t first_l2 = 0;
                DWORD offset = 0;
                while (offset < len)
                {
                    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX ptr =
                        (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + offset);
                    if (ptr->Size == 0)
                        break;

                    if (ptr->Relationship == RelationProcessorCore)
                    {
                        info->physical_cores++;
                    }
                    else if (ptr->Relationship == RelationCache)
                    {
                        CACHE_RELATIONSHIP *c = &ptr->Cache;
                        if (c->Type == CacheData || c->Type == CacheUnified)
                        {
                            if (c->Level == 1)
                            {
                                if ((size_t)c->CacheSize > info->l1d_bytes)
                                {
                                    info->l1d_bytes = (size_t)c->CacheSize;
                                }
                            }
                            else if (c->Level == 2)
                            {
                                if (first_l2 == 0)
                                {
                                    first_l2 = (size_t)c->CacheSize;
                                    info->l2_bytes = first_l2;
                                }
                                else if ((size_t)c->CacheSize != first_l2)
                                {
                                    info->is_hybrid = true;
                                }
                                info->l2_total_bytes += (size_t)c->CacheSize;
                            }
                            else if (c->Level == 3)
                            {
                                if ((size_t)c->CacheSize > info->l3_bytes)
                                {
                                    info->l3_bytes = (size_t)c->CacheSize;
                                }
                            }
                        }
                    }

                    offset += ptr->Size;
                }
            }
            free(buf);
        }
    }
#else
    FILE *cpuinfo = fopen("/proc/cpuinfo", "r");
    size_t cpuinfo_cache_fallback = 0;
    if (cpuinfo != NULL)
    {
        char line[512];
        while (fgets(line, sizeof(line), cpuinfo) != NULL)
        {
            if (info->model[0] == '\0' &&
                (strncmp(line, "model name", 10) == 0 ||
                 strncmp(line, "Model", 5) == 0 ||
                 strncmp(line, "Processor", 9) == 0 ||
                 strncmp(line, "Hardware", 8) == 0))
            {
                char *colon = strchr(line, ':');
                if (colon != NULL)
                {
                    snprintf(info->model, sizeof(info->model), "%s", colon + 1);
                    normalize_cpu_brand_string(info->model);
                }
            }
            else if (cpuinfo_cache_fallback == 0 && strncmp(line, "cache size", 10) == 0)
            {
                char *colon = strchr(line, ':');
                if (colon != NULL)
                {
                    cpuinfo_cache_fallback = parse_sysfs_cache_bytes(colon + 1);
                }
            }
        }
        fclose(cpuinfo);
    }

    if (info->model[0] == '\0')
    {
        char dt_buf[128];
        if (read_small_text_file("/sys/devices/soc0/machine", dt_buf, sizeof(dt_buf)) ||
            read_small_text_file("/proc/device-tree/model", dt_buf, sizeof(dt_buf)))
        {
            snprintf(info->model, sizeof(info->model), "%s", dt_buf);
            normalize_cpu_brand_string(info->model);
        }
    }

    if (info->model[0] == '\0')
    {
        detect_x86_cpuid_brand(info->model, sizeof(info->model));
    }

    /* Odczyt hierarchii cache L1d / L2 / L3 oraz rdzeni fizycznych z sysfs */
    char seen_cores[256][64];
    int seen_core_count = 0;
    char seen_l2_maps[256][64];
    int seen_l2_count = 0;
    char seen_l3_maps[64][64];
    int seen_l3_count = 0;

    int max_cpus = (info->logical_threads > 0 && info->logical_threads <= 512)
                       ? info->logical_threads
                       : 128;

    for (int cpu = 0; cpu < max_cpus; cpu++)
    {
        char path[256];
        char pkg_buf[32] = "0";
        char core_buf[32] = {0};

        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
        if (read_small_text_file(path, core_buf, sizeof(core_buf)))
        {
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
            read_small_text_file(path, pkg_buf, sizeof(pkg_buf));

            char key[64];
            snprintf(key, sizeof(key), "%s:%s", pkg_buf, core_buf);
            if (seen_core_count < 256 && !string_seen_in_list(seen_cores, seen_core_count, key))
            {
                snprintf(seen_cores[seen_core_count++], 64, "%s", key);
            }
        }

        for (int idx = 0; idx < 8; idx++)
        {
            char lvl_str[16], type_str[32], size_str[32], map_str[64];
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
            if (!read_small_text_file(path, lvl_str, sizeof(lvl_str)))
                break;

            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpu, idx);
            if (!read_small_text_file(path, type_str, sizeof(type_str)))
                continue;

            if (strcmp(type_str, "Data") != 0 && strcmp(type_str, "Unified") != 0)
            {
                continue;
            }

            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, idx);
            if (!read_small_text_file(path, size_str, sizeof(size_str)))
                continue;
            size_t sz = parse_sysfs_cache_bytes(size_str);
            if (sz == 0)
                continue;

            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, idx);
            if (!read_small_text_file(path, map_str, sizeof(map_str)))
            {
                snprintf(map_str, sizeof(map_str), "cpu%d", cpu);
            }

            int level = atoi(lvl_str);
            if (level == 1 && cpu == 0)
            {
                if (sz > info->l1d_bytes)
                    info->l1d_bytes = sz;
            }
            else if (level == 2)
            {
                if (cpu == 0)
                {
                    info->l2_bytes = sz;
                }
                else if (info->l2_bytes > 0 && sz != info->l2_bytes)
                {
                    info->is_hybrid = true;
                }
                if (seen_l2_count < 256 && !string_seen_in_list(seen_l2_maps, seen_l2_count, map_str))
                {
                    snprintf(seen_l2_maps[seen_l2_count++], 64, "%s", map_str);
                    info->l2_total_bytes += sz;
                }
            }
            else if (level == 3)
            {
                if (seen_l3_count < 64 && !string_seen_in_list(seen_l3_maps, seen_l3_count, map_str))
                {
                    snprintf(seen_l3_maps[seen_l3_count++], 64, "%s", map_str);
                    info->l3_bytes += sz;
                }
            }
        }
    }

    if (seen_core_count > 0)
    {
        info->physical_cores = seen_core_count;
    }
    if (info->l3_bytes == 0 && cpuinfo_cache_fallback > 0)
    {
        info->l3_bytes = cpuinfo_cache_fallback;
    }
#endif

    if (info->model[0] == '\0')
    {
        snprintf(info->model, sizeof(info->model), "Nieznany procesor (%dT)", info->logical_threads);
    }
}

static int build_thread_schedule(int hw_threads, int *out_threads, int max_slots)
{
    if (hw_threads <= 1 || max_slots <= 1)
    {
        out_threads[0] = 1;
        return 1;
    }

    int temp[32];
    int count = 0;

    for (int p = 1; p < hw_threads && count < 31; p *= 2)
    {
        temp[count++] = p;
    }
    temp[count++] = hw_threads;

    if (count > max_slots)
    {
        out_threads[0] = 1;
        int tail = max_slots - 1;
        for (int i = 0; i < tail; i++)
        {
            out_threads[1 + i] = temp[count - tail + i];
        }
        return max_slots;
    }

    for (int i = 0; i < count; i++)
    {
        out_threads[i] = temp[i];
    }
    return count;
}

static int cmp_doubles(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db)
        return -1;
    if (da > db)
        return 1;
    return 0;
}

static void compute_sample_stats(
    const double *samples,
    int count,
    double *out_mean,
    double *out_std_dev,
    double *out_min,
    double *out_median)
{
    if (count <= 0)
    {
        *out_mean = 0.0;
        *out_std_dev = 0.0;
        *out_min = 0.0;
        *out_median = 0.0;
        return;
    }

    double sum = 0.0;
    double sorted[MAX_REPEAT_RUNS];
    for (int i = 0; i < count; i++)
    {
        sum += samples[i];
        sorted[i] = samples[i];
    }
    qsort(sorted, (size_t)count, sizeof(double), cmp_doubles);

    double mean = sum / (double)count;
    double var_sum = 0.0;
    if (count > 1)
    {
        for (int i = 0; i < count; i++)
        {
            double diff = samples[i] - mean;
            var_sum += diff * diff;
        }
        var_sum /= (double)(count - 1);
    }

    *out_mean = mean;
    *out_std_dev = (count > 1) ? sqrt(var_sum) : 0.0;
    *out_min = sorted[0];
    *out_median = (count % 2 == 1)
                      ? sorted[count / 2]
                      : 0.5 * (sorted[count / 2 - 1] + sorted[count / 2]);
}

static int cmp_datasets(const void *a, const void *b)
{
    const char *sa = ((const DatasetEntry *)a)->name;
    const char *sb = ((const DatasetEntry *)b)->name;

    while (*sa != '\0' && *sb != '\0')
    {
        if (isdigit((unsigned char)*sa) && isdigit((unsigned char)*sb))
        {
            while (*sa == '0')
                sa++;
            while (*sb == '0')
                sb++;

            const char *da = sa;
            const char *db = sb;
            while (isdigit((unsigned char)*da))
                da++;
            while (isdigit((unsigned char)*db))
                db++;

            size_t len_a = (size_t)(da - sa);
            size_t len_b = (size_t)(db - sb);
            if (len_a != len_b)
            {
                return (len_a < len_b) ? -1 : 1;
            }
            int cmp = memcmp(sa, sb, len_a);
            if (cmp != 0)
            {
                return cmp;
            }
            sa = da;
            sb = db;
        }
        else
        {
            unsigned char ca = (unsigned char)tolower((unsigned char)*sa);
            unsigned char cb = (unsigned char)tolower((unsigned char)*sb);
            if (ca != cb)
            {
                return (ca < cb) ? -1 : 1;
            }
            sa++;
            sb++;
        }
    }

    if (*sa == '\0' && *sb == '\0')
        return 0;
    return (*sa == '\0') ? -1 : 1;
}

static int cmp_algo_by_fastest(const void *a, const void *b)
{
    const AlgoSummary *ra = (const AlgoSummary *)a;
    const AlgoSummary *rb = (const AlgoSummary *)b;
    if (!ra->active && !rb->active)
        return 0;
    if (!ra->active)
        return 1;
    if (!rb->active)
        return -1;
    if (ra->best_time < rb->best_time)
        return -1;
    if (ra->best_time > rb->best_time)
        return 1;
    return 0;
}

static int cmp_algo_by_speedup(const void *a, const void *b)
{
    const AlgoSummary *ra = (const AlgoSummary *)a;
    const AlgoSummary *rb = (const AlgoSummary *)b;
    if (!ra->active && !rb->active)
        return 0;
    if (!ra->active)
        return 1;
    if (!rb->active)
        return -1;
    if (ra->best_speedup > rb->best_speedup)
        return -1;
    if (ra->best_speedup < rb->best_speedup)
        return 1;
    return cmp_algo_by_fastest(a, b);
}

static int cmp_algo_by_1t(const void *a, const void *b)
{
    const AlgoSummary *ra = (const AlgoSummary *)a;
    const AlgoSummary *rb = (const AlgoSummary *)b;
    if (!ra->active && !rb->active)
        return 0;
    if (!ra->active)
        return 1;
    if (!rb->active)
        return -1;
    if (ra->times[0] < rb->times[0])
        return -1;
    if (ra->times[0] > rb->times[0])
        return 1;
    return 0;
}

static int cmp_algo_by_max_t(const void *a, const void *b)
{
    const AlgoSummary *ra = (const AlgoSummary *)a;
    const AlgoSummary *rb = (const AlgoSummary *)b;
    if (!ra->active && !rb->active)
        return 0;
    if (!ra->active)
        return 1;
    if (!rb->active)
        return -1;
    if (ra->max_t_time < rb->max_t_time)
        return -1;
    if (ra->max_t_time > rb->max_t_time)
        return 1;
    return 0;
}

static int cmp_algo_by_name(const void *a, const void *b)
{
    const AlgoSummary *ra = (const AlgoSummary *)a;
    const AlgoSummary *rb = (const AlgoSummary *)b;
    if (!ra->active && !rb->active)
        return 0;
    if (!ra->active)
        return 1;
    if (!rb->active)
        return -1;
    return strcmp(ra->algo, rb->algo);
}

static void sort_algo_rows(AlgoSummary rows[ALGO_COUNT], SortMode mode)
{
    switch (mode)
    {
    case SORT_BY_FASTEST:
        qsort(rows, ALGO_COUNT, sizeof(AlgoSummary), cmp_algo_by_fastest);
        break;
    case SORT_BY_SPEEDUP:
        qsort(rows, ALGO_COUNT, sizeof(AlgoSummary), cmp_algo_by_speedup);
        break;
    case SORT_BY_1T:
        qsort(rows, ALGO_COUNT, sizeof(AlgoSummary), cmp_algo_by_1t);
        break;
    case SORT_BY_MAX_T:
        qsort(rows, ALGO_COUNT, sizeof(AlgoSummary), cmp_algo_by_max_t);
        break;
    case SORT_BY_NAME:
        qsort(rows, ALGO_COUNT, sizeof(AlgoSummary), cmp_algo_by_name);
        break;
    case SORT_BY_DEFAULT:
    default:
        break;
    }
}

static bool starts_with_ci(const char *str, const char *prefix)
{
    while (*prefix != '\0')
    {
        if (*str == '\0')
            return false;
        if (tolower((unsigned char)*str) != tolower((unsigned char)*prefix))
            return false;
        str++;
        prefix++;
    }
    return true;
}

static bool contains_ci(const char *haystack, const char *needle)
{
    if (*needle == '\0')
        return true;
    for (const char *h = haystack; *h != '\0'; h++)
    {
        if (starts_with_ci(h, needle))
            return true;
    }
    return false;
}

static bool ends_with_ci(const char *str, const char *suffix)
{
    size_t s_len = strlen(str);
    size_t suf_len = strlen(suffix);
    if (s_len < suf_len)
        return false;
    const char *p = str + s_len - suf_len;
    for (size_t i = 0; i < suf_len; i++)
    {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i]))
            return false;
    }
    return true;
}

static bool is_supported_dataset_file(const char *name)
{
    if (ends_with_ci(name, ".txt"))
        return true;
    if (ends_with_ci(name, ".bin") && !ends_with_ci(name, ".txt.bin"))
        return true;
    return false;
}

static size_t scan_datasets(const char *dir_path, DatasetEntry *list, size_t max_items)
{
    size_t count = 0;

#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir_path);

    WIN32_FIND_DATAA fd;
    HANDLE h_find = FindFirstFileA(pattern, &fd);
    if (h_find == INVALID_HANDLE_VALUE)
    {
        return 0;
    }

    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            fd.cFileName[0] != '.' &&
            is_supported_dataset_file(fd.cFileName))
        {
            unsigned long long bytes =
                ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            snprintf(list[count].name, sizeof(list[count].name), "%s", fd.cFileName);
            snprintf(list[count].path, sizeof(list[count].path), "%s\\%s", dir_path, fd.cFileName);
            list[count].file_mb = (double)bytes / (1024.0 * 1024.0);
            count++;
        }
    } while (count < max_items && FindNextFileA(h_find, &fd));

    FindClose(h_find);
#else
    DIR *dir = opendir(dir_path);
    if (dir == NULL)
    {
        return 0;
    }

    struct dirent *ent = NULL;
    while (count < max_items && (ent = readdir(dir)) != NULL)
    {
        if (ent->d_name[0] == '.' || !is_supported_dataset_file(ent->d_name))
        {
            continue;
        }
        snprintf(list[count].name, sizeof(list[count].name), "%s", ent->d_name);
        snprintf(list[count].path, sizeof(list[count].path), "%s/%s", dir_path, ent->d_name);

        struct stat st;
        if (stat(list[count].path, &st) == 0)
        {
            list[count].file_mb = (double)st.st_size / (1024.0 * 1024.0);
        }
        else
        {
            list[count].file_mb = 0.0;
        }
        count++;
    }
    closedir(dir);
#endif

    if (count > 1)
    {
        qsort(list, count, sizeof(DatasetEntry), cmp_datasets);
    }
    return count;
}

static int parse_sorter_line(const char *line, size_t *out_count, double *out_sec)
{
    unsigned long long parsed_n = 0;
    double parsed_t = 0.0;

    int matched = sscanf(
        line,
        "[%*[^]]] Posortowano %llu liczb z '%*[^']' (watki: %*d) w %lf sec.",
        &parsed_n,
        &parsed_t);

    if (matched != 2)
    {
        return -1;
    }

    *out_count = (size_t)parsed_n;
    *out_sec = parsed_t;
    return 0;
}

#ifdef _WIN32
static int execute_isolated_sort(
    const char *exe_path,
    const char *algo,
    const char *input_path,
    int threads,
    size_t *out_count,
    double *out_sec)
{
    char cmd[1024];
    int n = snprintf(cmd, sizeof(cmd), "\"%s\" %s \"%s\" %d --no-write",
                     exe_path, algo, input_path, threads);
    if (n < 0 || (size_t)n >= sizeof(cmd))
    {
        return -1;
    }

    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE r_pipe = NULL;
    HANDLE w_pipe = NULL;
    if (!CreatePipe(&r_pipe, &w_pipe, &sa, 0))
    {
        return -1;
    }
    SetHandleInformation(r_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = w_pipe;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
    {
        CloseHandle(r_pipe);
        CloseHandle(w_pipe);
        return -1;
    }
    CloseHandle(w_pipe);

    char buf[1024] = {0};
    size_t total = 0;
    DWORD got = 0;
    while (total < sizeof(buf) - 1 &&
           ReadFile(r_pipe, buf + total, (DWORD)(sizeof(buf) - 1 - total), &got, NULL) &&
           got > 0)
    {
        total += (size_t)got;
    }
    buf[total] = '\0';
    CloseHandle(r_pipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (code != 0)
    {
        return -1;
    }
    return parse_sorter_line(buf, out_count, out_sec);
}

static bool run_process_race_view(
    const char *sorter_bin,
    const DatasetEntry *ds,
    int threads)
{
    printf("\n" C_TEAL "  Uruchamianie rownoleglego wyscigu 6 procesow dla '%s' (%dT/proces)...\n" C_RESET,
           ds->name, threads);
    fflush(stdout);

    char cmd[1024];
    int n = snprintf(cmd, sizeof(cmd), "\"%s\" all \"%s\" %d",
                     sorter_bin, ds->path, threads);
    if (n < 0 || (size_t)n >= sizeof(cmd))
    {
        return false;
    }

    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE r_pipe = NULL;
    HANDLE w_pipe = NULL;
    if (!CreatePipe(&r_pipe, &w_pipe, &sa, 0))
    {
        return false;
    }
    SetHandleInformation(r_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = w_pipe;
    si.hStdError = w_pipe;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
    {
        CloseHandle(r_pipe);
        CloseHandle(w_pipe);
        return false;
    }
    CloseHandle(w_pipe);

    char buf[512];
    DWORD got = 0;
    while (ReadFile(r_pipe, buf, sizeof(buf) - 1, &got, NULL) && got > 0)
    {
        fwrite(buf, 1, (size_t)got, stdout);
        fflush(stdout);
    }
    CloseHandle(r_pipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (code == 0);
}
#else
static int execute_isolated_sort(
    const char *exe_path,
    const char *algo,
    const char *input_path,
    int threads,
    size_t *out_count,
    double *out_sec)
{
    int pfd[2];
    if (pipe(pfd) != 0)
    {
        return -1;
    }

    char t_str[32];
    snprintf(t_str, sizeof(t_str), "%d", threads);

    pid_t pid = fork();
    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    if (pid == 0)
    {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);

        char *const args[] = {
            (char *)exe_path,
            (char *)algo,
            (char *)input_path,
            t_str,
            "--no-write",
            NULL};
        execvp(exe_path, args);
        _exit(127);
    }

    close(pfd[1]);

    char buf[1024] = {0};
    size_t total = 0;
    ssize_t got = 0;
    while (total < sizeof(buf) - 1 &&
           (got = read(pfd[0], buf + total, sizeof(buf) - 1 - total)) > 0)
    {
        total += (size_t)got;
    }
    buf[total] = '\0';
    close(pfd[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        return -1;
    }
    return parse_sorter_line(buf, out_count, out_sec);
}

static bool run_process_race_view(
    const char *sorter_bin,
    const DatasetEntry *ds,
    int threads)
{
    printf("\n" C_TEAL "  Uruchamianie rownoleglego wyscigu 6 procesow dla '%s' (%dT/proces)...\n" C_RESET,
           ds->name, threads);
    fflush(stdout);

    int pfd[2];
    if (pipe(pfd) != 0)
    {
        return false;
    }

    char t_str[32];
    snprintf(t_str, sizeof(t_str), "%d", threads);

    pid_t pid = fork();
    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }

    if (pid == 0)
    {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);

        char *const args[] = {
            (char *)sorter_bin,
            "all",
            (char *)ds->path,
            t_str,
            NULL};
        execvp(sorter_bin, args);
        _exit(127);
    }

    close(pfd[1]);

    char buf[512];
    ssize_t got = 0;
    while ((got = read(pfd[0], buf, sizeof(buf) - 1)) > 0)
    {
        fwrite(buf, 1, (size_t)got, stdout);
        fflush(stdout);
    }
    close(pfd[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status))
    {
        return false;
    }
    return (WEXITSTATUS(status) == 0);
}
#endif

static void print_json_escaped(FILE *f, const char *str)
{
    for (const char *p = str; *p != '\0'; p++)
    {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\')
        {
            fputc('\\', f);
            fputc((int)c, f);
        }
        else if (c >= 0x20)
        {
            fputc((int)c, f);
        }
    }
}

static bool export_history_csv(const BenchmarkHistory *hist, const char *filepath)
{
    FILE *f = fopen(filepath, "w");
    if (f == NULL)
    {
        return false;
    }

    fprintf(f, "dataset,elements,file_mb,algorithm,threads,runs_count,time_sec,std_dev_sec,min_time_sec,median_time_sec,throughput_mln_s,speedup,efficiency_pct,is_algo_best\n");

    for (size_t i = 0; i < hist->count; i++)
    {
        const BenchmarkCache *c = &hist->items[i];
        if (!c->valid)
            continue;

        for (int a = 0; a < ALGO_COUNT; a++)
        {
            const AlgoSummary *row = &c->rows[a];
            if (!row->active)
                continue;

            double t1 = row->times[0];
            for (int t = 0; t < c->n_threads; t++)
            {
                int p = c->threads[t];
                double tp = row->times[t];
                double thr = (tp > 0.0) ? ((double)c->elem_count / 1e6) / tp : 0.0;
                double speedup = (tp > 0.0) ? (t1 / tp) : 0.0;
                double eff = (p > 0) ? (speedup / (double)p) * 100.0 : 0.0;
                int is_best = (t == row->best_thread_idx) ? 1 : 0;

                fprintf(f, "\"%s\",%zu,%.2f,%s,%d,%d,%.6f,%.6f,%.6f,%.6f,%.4f,%.4f,%.2f,%d\n",
                        c->dataset.name,
                        c->elem_count,
                        c->dataset.file_mb,
                        row->algo,
                        p,
                        row->actual_runs[t],
                        tp,
                        row->std_devs[t],
                        row->min_times[t],
                        row->medians[t],
                        thr,
                        speedup,
                        eff,
                        is_best);
            }
        }
    }

    fclose(f);
    return true;
}

static bool export_history_json(const BenchmarkHistory *hist, const CpuInfo *cpu, const char *filepath)
{
    FILE *f = fopen(filepath, "w");
    if (f == NULL)
    {
        return false;
    }

    fprintf(f, "{\n");
    if (cpu != NULL)
    {
        fprintf(f, "  \"system\": {\n");
        fprintf(f, "    \"cpu_model\": \"");
        print_json_escaped(f, cpu->model);
        fprintf(f, "\",\n");
        fprintf(f, "    \"physical_cores\": %d,\n", cpu->physical_cores);
        fprintf(f, "    \"logical_threads\": %d,\n", cpu->logical_threads);
        fprintf(f, "    \"is_hybrid\": %s,\n", cpu->is_hybrid ? "true" : "false");
        fprintf(f, "    \"l1d_kb\": %zu,\n", cpu->l1d_bytes / (size_t)1024);
        fprintf(f, "    \"l2_kb\": %zu,\n", cpu->l2_bytes / (size_t)1024);
        fprintf(f, "    \"l2_total_kb\": %zu,\n", cpu->l2_total_bytes / (size_t)1024);
        fprintf(f, "    \"l3_kb\": %zu\n", cpu->l3_bytes / (size_t)1024);
        fprintf(f, "  },\n");
    }

    fprintf(f, "  \"benchmarks\": [\n");
    bool first_ds = true;

    for (size_t i = 0; i < hist->count; i++)
    {
        const BenchmarkCache *c = &hist->items[i];
        if (!c->valid)
            continue;

        if (!first_ds)
            fprintf(f, ",\n");
        first_ds = false;

        fprintf(f, "    {\n");
        fprintf(f, "      \"dataset\": \"");
        print_json_escaped(f, c->dataset.name);
        fprintf(f, "\",\n");
        fprintf(f, "      \"elements\": %zu,\n", c->elem_count);
        fprintf(f, "      \"file_mb\": %.2f,\n", c->dataset.file_mb);
        fprintf(f, "      \"requested_repeats\": %d,\n", c->requested_repeats);
        fprintf(f, "      \"results\": [\n");

        bool first_algo = true;
        for (int a = 0; a < ALGO_COUNT; a++)
        {
            const AlgoSummary *row = &c->rows[a];
            if (!row->active)
                continue;

            if (!first_algo)
                fprintf(f, ",\n");
            first_algo = false;

            fprintf(f, "        {\n");
            fprintf(f, "          \"algorithm\": \"%s\",\n", row->algo);
            fprintf(f, "          \"best_time_sec\": %.6f,\n", row->best_time);
            fprintf(f, "          \"best_std_dev_sec\": %.6f,\n", row->best_std_dev);
            fprintf(f, "          \"best_speedup\": %.4f,\n", row->best_speedup);
            fprintf(f, "          \"max_throughput_mln_s\": %.4f,\n", row->max_throughput_m);
            fprintf(f, "          \"runs\": [\n");

            double t1 = row->times[0];
            for (int t = 0; t < c->n_threads; t++)
            {
                int p = c->threads[t];
                double tp = row->times[t];
                double thr = (tp > 0.0) ? ((double)c->elem_count / 1e6) / tp : 0.0;
                double speedup = (tp > 0.0) ? (t1 / tp) : 0.0;
                double eff = (p > 0) ? (speedup / (double)p) * 100.0 : 0.0;

                fprintf(f,
                        "            { \"threads\": %d, \"runs_count\": %d, \"time_sec\": %.6f, \"std_dev_sec\": %.6f, \"min_time_sec\": %.6f, \"median_time_sec\": %.6f, \"throughput_mln_s\": %.4f, \"speedup\": %.4f, \"efficiency_pct\": %.2f }%s\n",
                        p,
                        row->actual_runs[t],
                        tp,
                        row->std_devs[t],
                        row->min_times[t],
                        row->medians[t],
                        thr,
                        speedup,
                        eff,
                        (t + 1 < c->n_threads) ? "," : "");
            }

            fprintf(f, "          ]\n");
            fprintf(f, "        }");
        }

        fprintf(f, "\n      ]\n");
        fprintf(f, "    }");
    }

    fprintf(f, "\n  ]\n}\n");
    fclose(f);
    return true;
}

static void repeat_utf8(const char *glyph, int count)
{
    for (int i = 0; i < count; i++)
    {
        printf("%s", glyph);
    }
}

static void print_bar_glyphs(double ratio, int width, const char *active_color)
{
    if (ratio < 0.0)
        ratio = 0.0;
    if (ratio > 1.0)
        ratio = 1.0;

    int filled = (int)(ratio * (double)width + 0.5);
    if (filled > width)
        filled = width;

    printf("%s", active_color);
    for (int b = 0; b < filled; b++)
    {
        printf("#");
    }
    printf(C_DIM);
    for (int b = filled; b < width; b++)
    {
        printf(".");
    }
    printf(C_RESET);
}

static void print_bar_precise(double ratio, int width, const char *active_color)
{
    static const char *blocks[8] = {
        "▏", "▎", "▍", "▌", "▋", "▊", "▉", "█"};
    if (ratio < 0.0)
        ratio = 0.0;
    if (ratio > 1.0)
        ratio = 1.0;

    int total_eighths = (int)(ratio * (double)(width * 8) + 0.5);
    if (total_eighths > width * 8)
    {
        total_eighths = width * 8;
    }

    int full_cells = total_eighths / 8;
    int rem_eighth = total_eighths % 8;
    int used_cells = full_cells + (rem_eighth > 0 ? 1 : 0);

    printf("%s", active_color);
    for (int i = 0; i < full_cells; i++)
    {
        printf("█");
    }
    if (rem_eighth > 0)
    {
        printf("%s", blocks[rem_eighth - 1]);
    }
    printf(C_DIM);
    for (int i = used_cells; i < width; i++)
    {
        printf("·");
    }
    printf(C_RESET);
}

static void print_main_rule(
    int algo_col_w,
    int n_threads,
    bool show_chart,
    int bar_width,
    const char *left,
    const char *mid,
    const char *right)
{
    printf("%s%s", C_BLUE, left);
    repeat_utf8("─", algo_col_w + 2);
    for (int t = 0; t < n_threads; t++)
    {
        printf("%s", mid);
        repeat_utf8("─", 12);
    }
    printf("%s", mid);
    repeat_utf8("─", 8);
    printf("%s", mid);
    repeat_utf8("─", 11);
    if (show_chart)
    {
        printf("%s", mid);
        repeat_utf8("─", bar_width + 2);
    }
    printf("%s%s\n", right, C_RESET);
}

static void render_benchmark_result(const BenchmarkCache *cache, SortMode sort_mode)
{
    if (!cache->valid)
    {
        return;
    }

    AlgoSummary display_rows[ALGO_COUNT];
    memcpy(display_rows, cache->rows, sizeof(display_rows));

    int active_count = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (display_rows[a].active)
        {
            active_count++;
        }
    }
    if (active_count == 0)
    {
        return;
    }

    if (active_count > 1)
    {
        sort_algo_rows(display_rows, sort_mode);
    }

    int leader_idx = -1;
    double global_max_tp = 0.0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (display_rows[a].active && display_rows[a].max_throughput_m > global_max_tp)
        {
            global_max_tp = display_rows[a].max_throughput_m;
            leader_idx = a;
        }
    }
    if (leader_idx < 0)
    {
        return;
    }

    int n_threads = cache->n_threads;
    int leader_t_idx = display_rows[leader_idx].best_thread_idx;
    double ram_mb = (double)(cache->elem_count * sizeof(float)) / (1024.0 * 1024.0);
    bool show_chart = (active_count > 1);

    int term_cols = get_terminal_width();
    int max_inner = (term_cols > 4) ? (term_cols - 2) : 118;
    int algo_col_w = 12;
    int bar_width = 0;

    if (show_chart)
    {
        int fixed_inner = (algo_col_w + 2) + n_threads * 13 + 9 + 12;
        bar_width = max_inner - (fixed_inner + 3);
        if (bar_width < 6)
            bar_width = 6;
        else if (bar_width > 30)
            bar_width = 30;
    }
    else
    {
        int base_inner = (algo_col_w + 2) + n_threads * 13 + 9 + 12;
        if (base_inner < 103)
        {
            algo_col_w += (103 - base_inner);
        }
    }

    int inner_width = (algo_col_w + 2) + n_threads * 13 + 9 + 12 +
                      (show_chart ? (bar_width + 3) : 0);

    char leader_time_str[16];
    double best_sec = display_rows[leader_idx].best_time;
    snprintf(leader_time_str, sizeof(leader_time_str),
             (best_sec >= 10.0) ? "%6.3fs" : "%6.4fs", best_sec);

    char mode_buf[24];
    if (cache->requested_repeats > 1)
    {
        snprintf(mode_buf, sizeof(mode_buf), "Avg(n<=%d)", cache->requested_repeats);
    }
    else if (active_count == 1)
    {
        snprintf(mode_buf, sizeof(mode_buf), "Pojedynczy");
    }
    else
    {
        snprintf(mode_buf, sizeof(mode_buf), "%s", sort_mode_label(sort_mode));
    }

    printf("%s┌", C_BLUE);
    repeat_utf8("─", inner_width);
    printf("┐%s\n", C_RESET);

    if (inner_width >= 109)
    {
        printf(C_BLUE "│" C_RESET " Zbior: " C_BOLD "%-14.14s" C_RESET
                      " | N: " C_BOLD "%10zu" C_RESET
                      " | RAM: %6.2f MB"
                      " | Tryb: " C_AMBER "%-13.13s" C_RESET
                      " | Lider: " C_GREEN C_BOLD "%-8.8s (%2dT) %7s" C_RESET,
               cache->dataset.name,
               cache->elem_count,
               ram_mb,
               mode_buf,
               display_rows[leader_idx].algo,
               cache->threads[leader_t_idx],
               leader_time_str);
        if (inner_width > 109)
        {
            repeat_utf8(" ", inner_width - 109);
        }
    }
    else
    {
        printf(C_BLUE "│" C_RESET " Zbior:" C_BOLD "%-14.14s" C_RESET
                      " | N:" C_BOLD "%10zu" C_RESET
                      " | RAM:%6.2fMB"
                      " | Tryb:" C_AMBER "%-12.12s" C_RESET
                      " | Lider:" C_GREEN C_BOLD "%-8.8s(%2dT)%7s" C_RESET,
               cache->dataset.name,
               cache->elem_count,
               ram_mb,
               mode_buf,
               display_rows[leader_idx].algo,
               cache->threads[leader_t_idx],
               leader_time_str);
        if (inner_width > 100)
        {
            repeat_utf8(" ", inner_width - 100);
        }
    }
    printf(C_BLUE "│\n" C_RESET);

    print_main_rule(algo_col_w, n_threads, show_chart, bar_width, "├", "┬", "┤");

    printf(C_BLUE "│" C_RESET " %-*s ",
           algo_col_w,
           (active_count > 1 && sort_mode != SORT_BY_DEFAULT) ? "#  Algorytm" : "Algorytm");

    for (int t = 0; t < n_threads; t++)
    {
        char col_lbl[16];
        snprintf(col_lbl, sizeof(col_lbl), "%dT [s]", cache->threads[t]);
        printf(C_BLUE "│" C_RESET " %10s ", col_lbl);
    }
    printf(C_BLUE "│" C_RESET " Skal.  " C_BLUE "│" C_RESET " Max mln/s ");
    if (show_chart)
    {
        printf(C_BLUE "│" C_RESET " %-*s ", bar_width, "Wykres");
    }
    printf(C_BLUE "│\n" C_RESET);

    print_main_rule(algo_col_w, n_threads, show_chart, bar_width, "├", "┼", "┤");

    int rank = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (!display_rows[a].active)
            continue;
        rank++;

        bool is_leader = (a == leader_idx);
        const char *name_style = is_leader ? (C_GREEN C_BOLD) : C_RESET;

        char name_cell[32];
        if (active_count > 1 && sort_mode != SORT_BY_DEFAULT)
        {
            snprintf(name_cell, sizeof(name_cell), "#%d %s", rank, display_rows[a].algo);
        }
        else
        {
            snprintf(name_cell, sizeof(name_cell), "%s", display_rows[a].algo);
        }
        printf(C_BLUE "│" C_RESET " %s%-*.*s" C_RESET " ",
               name_style, algo_col_w, algo_col_w, name_cell);

        for (int t = 0; t < n_threads; t++)
        {
            const char *cell_style = C_RESET;
            if (is_leader && t == leader_t_idx)
            {
                cell_style = C_GREEN C_BOLD;
            }
            else if (t == display_rows[a].best_thread_idx)
            {
                cell_style = C_GREEN;
            }
            printf(C_BLUE "│" C_RESET " %s%10.6f" C_RESET " ",
                   cell_style, display_rows[a].times[t]);
        }

        printf(C_BLUE "│" C_RESET " " C_AMBER "%5.2fx" C_RESET " " C_BLUE "│" C_RESET " %s%9.2f" C_RESET " ",
               display_rows[a].best_speedup,
               is_leader ? (C_GREEN C_BOLD) : C_RESET,
               display_rows[a].max_throughput_m);

        if (show_chart)
        {
            double ratio = (global_max_tp > 0.0)
                               ? (display_rows[a].max_throughput_m / global_max_tp)
                               : 0.0;
            printf(C_BLUE "│" C_RESET " ");
            print_bar_glyphs(ratio, bar_width, is_leader ? C_GREEN : C_TEAL);
            printf(" ");
        }

        printf(C_BLUE "│\n" C_RESET);
    }

    print_main_rule(algo_col_w, n_threads, show_chart, bar_width, "└", "┴", "┘");
}

static void print_detail_table_rule(const char *left, const char *mid, const char *right)
{
    printf("  %s%s", C_BLUE, left);
    repeat_utf8("─", 14);
    printf("%s", mid);
    repeat_utf8("─", 9);
    printf("%s", mid);
    repeat_utf8("─", 12);
    printf("%s", mid);
    repeat_utf8("─", 14);
    printf("%s", mid);
    repeat_utf8("─", 11);
    printf("%s", mid);
    repeat_utf8("─", 12);
    printf("%s", mid);
    repeat_utf8("─", 23);
    printf("%s%s\n", right, C_RESET);
}

static void print_chart_box_rule(int bar_width, const char *left, const char *mid, const char *right)
{
    printf("  %s%s", C_BLUE, left);
    repeat_utf8("─", 20);
    printf("%s", mid);
    repeat_utf8("─", bar_width + 2);
    printf("%s", mid);
    repeat_utf8("─", 26);
    printf("%s%s\n", right, C_RESET);
}

static double algo_memory_multiplier(const char *algo)
{
    if (strcmp(algo, "quick") == 0)
        return 1.0;
    if (strcmp(algo, "radix") == 0 || strcmp(algo, "counting") == 0)
        return 3.0;
    return 2.0;
}

static const char *classify_cache_fit(size_t elem_count, double aux_mult, const CpuInfo *cpu)
{
    double working_bytes = (double)(elem_count * sizeof(float)) * aux_mult;
    size_t l2 = (cpu != NULL && cpu->l2_bytes > 0) ? cpu->l2_bytes : (512ULL * 1024ULL);
    size_t l3 = (cpu != NULL && cpu->l3_bytes > 0) ? cpu->l3_bytes : (12ULL * 1024ULL * 1024ULL);

    if (working_bytes <= (double)l2 * 0.90)
        return "Cache L2 (na rdzen)";
    if (working_bytes <= (double)l3 * 0.90)
        return "Cache L3 (wspoldzielony)";
    return "Pamiec RAM (poza cache)";
}

static void render_detailed_stats(
    const BenchmarkHistory *hist,
    size_t item_idx,
    SortMode sort_mode,
    ChartScale chart_scale,
    const CpuInfo *cpu)
{
    if (hist->count == 0 || item_idx >= hist->count || !hist->items[item_idx].valid)
    {
        printf(C_RED "  Brak zapisanych statystyk do wyswietlenia.\n" C_RESET);
        return;
    }

    const BenchmarkCache *c = &hist->items[item_idx];
    AlgoSummary rows[ALGO_COUNT];
    memcpy(rows, c->rows, sizeof(rows));

    int active_count = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (rows[a].active)
            active_count++;
    }
    if (active_count == 0)
        return;

    if (active_count > 1)
    {
        sort_algo_rows(rows, sort_mode);
    }

    double best_overall_time = 1e30;
    double worst_overall_time = 0.0;
    int leader_idx = -1;
    double best_speedup_val = 0.0;
    int best_speedup_idx = -1;

    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (!rows[a].active)
            continue;
        if (rows[a].best_time < best_overall_time)
        {
            best_overall_time = rows[a].best_time;
            leader_idx = a;
        }
        if (rows[a].best_speedup > best_speedup_val)
        {
            best_speedup_val = rows[a].best_speedup;
            best_speedup_idx = a;
        }
        for (int t = 0; t < c->n_threads; t++)
        {
            if (rows[a].times[t] > worst_overall_time)
            {
                worst_overall_time = rows[a].times[t];
            }
        }
    }
    if (leader_idx < 0)
        return;

    const int table_inner = 101;
    double ram_mb = (double)(c->elem_count * sizeof(float)) / (1024.0 * 1024.0);

    char hdr_line1[512];
    char hdr_line2[512];
    snprintf(hdr_line1, sizeof(hdr_line1),
             "  SZCZEGOLOWE STATYSTYKI TESTU [%zu/%zu]: %-20.20s | Proby: %d | Sort: %s",
             item_idx + 1, hist->count, c->dataset.name, c->requested_repeats, sort_mode_label(sort_mode));
    snprintf(hdr_line2, sizeof(hdr_line2),
             "  Elementy (N): %-12zu | Rozmiar float[]: %7.2f MB | Plik:     %7.2f MB",
             c->elem_count, ram_mb, c->dataset.file_mb);

    printf("  %s╔", C_TEAL);
    repeat_utf8("═", table_inner);
    printf("╗%s\n", C_RESET);
    printf("  " C_TEAL "║" C_RESET C_BOLD "%-*.*s" C_RESET C_TEAL "║\n" C_RESET,
           table_inner, table_inner, hdr_line1);
    printf("  " C_TEAL "║" C_RESET "%-*.*s" C_TEAL "║\n" C_RESET,
           table_inner, table_inner, hdr_line2);
    printf("  %s╚", C_TEAL);
    repeat_utf8("═", table_inner);
    printf("╝%s\n", C_RESET);

    printf("\n" C_BOLD "  1. Tabela pomiarow srednich i efektywnosci rownoleglej (Speedup S = T1/Tp, Efektywnosc E = S/p):\n" C_RESET);
    print_detail_table_rule("┌", "┬", "┐");

    printf("  " C_BLUE "│" C_RESET " %-12s " C_BLUE "│" C_RESET " %-7s " C_BLUE "│" C_RESET " %-10s " C_BLUE "│" C_RESET " %-12s " C_BLUE "│" C_RESET " %-9s " C_BLUE "│" C_RESET " %-10s " C_BLUE "│" C_RESET " %-21s " C_BLUE "│\n" C_RESET,
           "Algorytm", "Watki", "Srednia[s]", "Przep. mln/s",
           "Skal. [x]", "Efekt. [%]",
           (c->requested_repeats > 1) ? "Odchylenie SD (n)" : "Strata do lidera");

    print_detail_table_rule("├", "┼", "┤");

    int rank = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (!rows[a].active)
            continue;
        rank++;
        double t1 = rows[a].times[0];

        for (int t = 0; t < c->n_threads; t++)
        {
            int p = c->threads[t];
            double tp = rows[a].times[t];
            double thr = (tp > 0.0) ? ((double)c->elem_count / 1e6) / tp : 0.0;
            double speedup = (tp > 0.0) ? (t1 / tp) : 0.0;
            double eff = (p > 0) ? (speedup / (double)p) * 100.0 : 0.0;
            double diff_s = tp - best_overall_time;
            double diff_pct = (best_overall_time > 0.0) ? (diff_s / best_overall_time) * 100.0 : 0.0;

            bool is_algo_best = (t == rows[a].best_thread_idx);
            bool is_global_best = (a == leader_idx && is_algo_best);

            const char *row_col = is_global_best ? (C_GREEN C_BOLD) : (is_algo_best ? C_GREEN : C_RESET);
            const char *eff_col = (eff >= 70.0) ? C_GREEN : ((eff >= 40.0) ? C_AMBER : C_RED);

            char algo_lbl[24];
            if (t == 0)
            {
                if (active_count > 1 && sort_mode != SORT_BY_DEFAULT)
                {
                    snprintf(algo_lbl, sizeof(algo_lbl), "#%d %s", rank, rows[a].algo);
                }
                else
                {
                    snprintf(algo_lbl, sizeof(algo_lbl), "%s", rows[a].algo);
                }
            }
            else
            {
                algo_lbl[0] = '\0';
            }

            char thread_buf[16];
            char time_buf[16];
            char thr_buf[16];
            char skal_buf[16];
            char eff_buf[16];
            char extra_buf[32];

            snprintf(thread_buf, sizeof(thread_buf), "%dT", p);
            snprintf(time_buf, sizeof(time_buf), "%.6f", tp);
            snprintf(thr_buf, sizeof(thr_buf), "%.2f", thr);
            snprintf(skal_buf, sizeof(skal_buf), "%.2fx", speedup);
            snprintf(eff_buf, sizeof(eff_buf), "%.1f%%", eff);

            if (rows[a].actual_runs[t] > 1)
            {
                snprintf(extra_buf, sizeof(extra_buf), "+/-%.5fs (n=%d)",
                         rows[a].std_devs[t], rows[a].actual_runs[t]);
            }
            else if (is_global_best)
            {
                snprintf(extra_buf, sizeof(extra_buf), "LIDER (0.0%%)");
            }
            else if (diff_s < 0.0001)
            {
                snprintf(extra_buf, sizeof(extra_buf), "+%.6fs (+%.1f%%)", diff_s, diff_pct);
            }
            else
            {
                snprintf(extra_buf, sizeof(extra_buf), "+%.4fs (+%.0f%%)", diff_s, diff_pct);
            }

            printf("  " C_BLUE "│" C_RESET " %s%-12.12s" C_RESET " " C_BLUE "│" C_RESET " %s%7s" C_RESET " " C_BLUE "│" C_RESET " %s%10s" C_RESET " " C_BLUE "│" C_RESET " %s%12s" C_RESET " " C_BLUE "│" C_RESET " %9s " C_BLUE "│" C_RESET " %s%10s" C_RESET " " C_BLUE "│" C_RESET " %s%-21.21s" C_RESET " " C_BLUE "│\n" C_RESET,
                   (t == 0 && a == leader_idx) ? (C_GREEN C_BOLD) : C_RESET, algo_lbl,
                   row_col, thread_buf,
                   row_col, time_buf,
                   row_col, thr_buf,
                   skal_buf,
                   eff_col, eff_buf,
                   is_global_best ? (C_GREEN C_BOLD) : C_DIM, extra_buf);
        }

        if (rank < active_count)
        {
            print_detail_table_rule("├", "┼", "┤");
        }
    }
    print_detail_table_rule("└", "┴", "┘");

    int term_cols = get_terminal_width();
    int bar_width = term_cols - 55;
    if (bar_width < 51)
        bar_width = 51;
    else if (bar_width > 80)
        bar_width = 80;

    double max_thr_axis = (best_overall_time > 0.0)
                              ? ((double)c->elem_count / 1e6) / best_overall_time
                              : 1.0;
    double min_thr_raw = (worst_overall_time > 0.0)
                             ? ((double)c->elem_count / 1e6) / worst_overall_time
                             : 0.1;
    double min_thr_axis = min_thr_raw * 0.75;
    if (min_thr_axis < 0.05)
        min_thr_axis = 0.05;
    if (min_thr_axis >= max_thr_axis)
        min_thr_axis = max_thr_axis * 0.1;

    printf("\n" C_BOLD "  2. Wykres przepustowosci (mln elementow / sekunde — skala %s):\n" C_RESET,
           (chart_scale == CHART_SCALE_LOG10) ? "logarytmiczna log10" : "liniowa 8x");
    printf("     Legenda: " C_GREEN "█ Lider" C_RESET "  " C_TEAL "█ Optimum alg." C_RESET "  " C_BLUE "█ >=75%% optimum" C_RESET "  " C_PURPLE "█ Skalowanie" C_RESET "  " C_AMBER "█ Baza 1T" C_RESET "  " C_RED "█ Wolniej niz 1T" C_RESET "\n");

    print_chart_box_rule(bar_width, "┌", "┬", "┐");

    char axis_buf[128];
    memset(axis_buf, ' ', (size_t)bar_width);
    axis_buf[bar_width] = '\0';

    char left_tick[24], mid_tick[24], right_tick[24];
    if (chart_scale == CHART_SCALE_LOG10)
    {
        double mid_thr = pow(10.0, 0.5 * (log10(min_thr_axis) + log10(max_thr_axis)));
        snprintf(left_tick, sizeof(left_tick), "%.2f", min_thr_axis);
        snprintf(mid_tick, sizeof(mid_tick), "%.1f", mid_thr);
        snprintf(right_tick, sizeof(right_tick), "%.1f mln/s", max_thr_axis);
    }
    else
    {
        snprintf(left_tick, sizeof(left_tick), "0");
        snprintf(mid_tick, sizeof(mid_tick), "%.1f", max_thr_axis * 0.5);
        snprintf(right_tick, sizeof(right_tick), "%.1f mln/s", max_thr_axis);
    }

    size_t l_len = strlen(left_tick);
    size_t m_len = strlen(mid_tick);
    size_t r_len = strlen(right_tick);
    if (l_len < (size_t)bar_width)
        memcpy(axis_buf, left_tick, l_len);
    int mid_pos = (bar_width - (int)m_len) / 2;
    if (mid_pos > (int)l_len + 1 && mid_pos + (int)m_len < bar_width)
    {
        memcpy(axis_buf + mid_pos, mid_tick, m_len);
    }
    int right_pos = bar_width - (int)r_len;
    if (right_pos > mid_pos + (int)m_len + 1 && right_pos >= 0)
    {
        memcpy(axis_buf + right_pos, right_tick, r_len);
    }

    printf("  " C_BLUE "│" C_RESET " %-18s " C_BLUE "│" C_RESET " " C_DIM "%-*.*s" C_RESET " " C_BLUE "│" C_RESET " %24s " C_BLUE "│\n" C_RESET,
           (chart_scale == CHART_SCALE_LOG10) ? "Skala: log10" : "Skala: liniowa",
           bar_width, bar_width, axis_buf,
           "Przepust.      Czas");

    print_chart_box_rule(bar_width, "├", "┼", "┤");

    double log_min = log10(min_thr_axis);
    double log_span = log10(max_thr_axis) - log_min;

    rank = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (!rows[a].active)
            continue;
        rank++;
        double t1 = rows[a].times[0];

        for (int t = 0; t < c->n_threads; t++)
        {
            int p = c->threads[t];
            double tp = rows[a].times[t];
            double thr = (tp > 0.0) ? ((double)c->elem_count / 1e6) / tp : 0.0;

            double ratio = 0.0;
            if (chart_scale == CHART_SCALE_LOG10 && log_span > 0.0 && thr > 0.0)
            {
                ratio = (log10(thr) - log_min) / log_span;
            }
            else if (max_thr_axis > 0.0)
            {
                ratio = thr / max_thr_axis;
            }

            bool is_algo_best = (t == rows[a].best_thread_idx);
            bool is_global_best = (a == leader_idx && is_algo_best);
            bool is_degraded = (t > 0 && tp > t1 * 1.005);
            double rel_to_algo_best = (tp > 0.0) ? (rows[a].best_time / tp) : 0.0;

            const char *row_col = C_RESET;
            const char *bar_col = C_PURPLE;
            if (is_global_best)
            {
                row_col = C_GREEN C_BOLD;
                bar_col = C_GREEN;
            }
            else if (is_algo_best)
            {
                row_col = C_TEAL;
                bar_col = C_TEAL;
            }
            else if (is_degraded)
            {
                row_col = C_RED;
                bar_col = C_RED;
            }
            else if (t == 0)
            {
                row_col = C_AMBER;
                bar_col = C_AMBER;
            }
            else if (rel_to_algo_best >= 0.75)
            {
                bar_col = C_BLUE;
            }

            char item_lbl[64];
            if (active_count > 1 && sort_mode != SORT_BY_DEFAULT)
            {
                snprintf(item_lbl, sizeof(item_lbl), "#%d %-8s (%2dT)", rank, rows[a].algo, p);
            }
            else
            {
                snprintf(item_lbl, sizeof(item_lbl), "%-11s (%2dT)", rows[a].algo, p);
            }

            char val_buf[64];
            snprintf(val_buf, sizeof(val_buf), "%7.2f mln/s  %8.4fs", thr, tp);

            printf("  " C_BLUE "│" C_RESET " %s%-18.18s" C_RESET " " C_BLUE "│" C_RESET " ",
                   row_col, item_lbl);
            print_bar_precise(ratio, bar_width, bar_col);
            printf(" " C_BLUE "│" C_RESET " %s%24.24s" C_RESET " " C_BLUE "│\n" C_RESET,
                   row_col, val_buf);
        }

        if (rank < active_count)
        {
            print_chart_box_rule(bar_width, "├", "┼", "┤");
        }
    }

    print_chart_box_rule(bar_width, "└", "┴", "┘");

    double mult = algo_memory_multiplier(rows[leader_idx].algo);
    const char *mem_fit = classify_cache_fit(c->elem_count, mult, cpu);

    printf("\n" C_BOLD "  3. Podsumowanie diagnostyczne:\n" C_RESET);
    if (rows[leader_idx].actual_runs[rows[leader_idx].best_thread_idx] > 1)
    {
        printf("   • " C_GREEN "Najszybszy wariant:" C_RESET " %s (%dT) -> %.6f s ± %.6f s (%.2f mln elem/s, n=%d)\n",
               rows[leader_idx].algo,
               c->threads[rows[leader_idx].best_thread_idx],
               rows[leader_idx].best_time,
               rows[leader_idx].best_std_dev,
               rows[leader_idx].max_throughput_m,
               rows[leader_idx].actual_runs[rows[leader_idx].best_thread_idx]);
    }
    else
    {
        printf("   • " C_GREEN "Najszybszy wariant:" C_RESET " %s (%dT) -> %.6f s (%.2f mln elem/s, efektywnosc %.1f%%)\n",
               rows[leader_idx].algo,
               c->threads[rows[leader_idx].best_thread_idx],
               rows[leader_idx].best_time,
               rows[leader_idx].max_throughput_m,
               rows[leader_idx].best_efficiency_pct);
    }

    if (best_speedup_idx >= 0)
    {
        printf("   • " C_AMBER "Najlepsze skalowanie:" C_RESET " %s (%.2fx przy %dT)\n",
               rows[best_speedup_idx].algo,
               rows[best_speedup_idx].best_speedup,
               c->threads[rows[best_speedup_idx].best_thread_idx]);
    }

    if (cpu != NULL)
    {
        printf("   • " C_TEAL "Dopasowanie do CPU:" C_RESET " %s — slad %.2f MB (%.0fxN) -> %s\n",
               cpu->model,
               ram_mb * mult,
               mult,
               mem_fit);
    }

    printf("\n" C_DIM "  [l] Skala wykresu (liniowa/log10) | [s / s1..s6] Sortowanie | ");
    if (hist->count > 1)
    {
        printf("[1..%zu] Przelacz zbior | ", hist->count);
    }
    printf("[Enter] Powrot do menu\n" C_RESET);
}

static bool benchmark_single_dataset(
    const char *sorter_bin,
    const DatasetEntry *ds,
    const bool algo_mask[ALGO_COUNT],
    const int *threads,
    int n_threads,
    int repeats,
    bool force_full_repeats,
    SortMode sort_mode,
    BenchmarkCache *out_cache)
{
    const char *algos[ALGO_COUNT] = {"merge", "quick", "radix", "bucket", "counting", "heap"};

    int active_algos = 0;
    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (algo_mask[a])
            active_algos++;
    }

    BenchmarkCache current;
    memset(&current, 0, sizeof(current));
    current.dataset = *ds;
    current.n_threads = n_threads;
    current.requested_repeats = repeats;
    for (int t = 0; t < n_threads; t++)
    {
        current.threads[t] = threads[t];
    }

    int total_steps = active_algos * n_threads;
    int current_step = 0;
    double samples[MAX_REPEAT_RUNS];

    for (int a = 0; a < ALGO_COUNT; a++)
    {
        if (!algo_mask[a])
            continue;

        snprintf(current.rows[a].algo, sizeof(current.rows[a].algo), "%s", algos[a]);
        current.rows[a].active = true;
        current.rows[a].best_time = 1e30;
        current.rows[a].best_thread_idx = 0;

        for (int t = 0; t < n_threads; t++)
        {
            current_step++;
            int target_runs = repeats;

            for (int r = 0; r < target_runs; r++)
            {
                if (target_runs > 1)
                {
                    printf("\r\033[2K  " C_DIM "[%2d/%2d] %s -> %-8s (%dT) [proba %d/%d]..." C_RESET,
                           current_step, total_steps, ds->name, algos[a], threads[t], r + 1, target_runs);
                }
                else
                {
                    printf("\r\033[2K  " C_DIM "[%2d/%2d] %s -> %-8s (%dT)..." C_RESET,
                           current_step, total_steps, ds->name, algos[a], threads[t]);
                }
                fflush(stdout);

                size_t n = 0;
                double sec = 0.0;
                if (execute_isolated_sort(sorter_bin, algos[a], ds->path, threads[t], &n, &sec) != 0)
                {
                    printf("\r\033[2K" C_RED "  [BLAD] Niepowodzenie sortowania (%s, %dT) dla %s.\n" C_RESET,
                           algos[a], threads[t], ds->name);
                    return false;
                }

                current.elem_count = n;
                samples[r] = sec;

                /* Ochrona przed wielogodzinnymi testami dla bardzo wolnych punktow (>5s na probe) */
                if (r == 0 && !force_full_repeats &&
                    target_runs > SLOW_RUN_MAX_REPEATS &&
                    sec > SLOW_RUN_THRESHOLD_SEC)
                {
                    target_runs = SLOW_RUN_MAX_REPEATS;
                }
            }

            double mean = 0.0, sd = 0.0, min_t = 0.0, med_t = 0.0;
            compute_sample_stats(samples, target_runs, &mean, &sd, &min_t, &med_t);

            current.rows[a].times[t] = mean;
            current.rows[a].std_devs[t] = sd;
            current.rows[a].min_times[t] = min_t;
            current.rows[a].medians[t] = med_t;
            current.rows[a].actual_runs[t] = target_runs;

            if (mean < current.rows[a].best_time)
            {
                current.rows[a].best_time = mean;
                current.rows[a].best_std_dev = sd;
                current.rows[a].best_thread_idx = t;
            }
        }

        double t1 = current.rows[a].times[0];
        int best_p = threads[current.rows[a].best_thread_idx];
        current.rows[a].max_t_time = current.rows[a].times[n_threads - 1];
        current.rows[a].best_speedup =
            (current.rows[a].best_time > 0.0) ? (t1 / current.rows[a].best_time) : 0.0;
        current.rows[a].best_efficiency_pct =
            (best_p > 0) ? (current.rows[a].best_speedup / (double)best_p) * 100.0 : 0.0;
        current.rows[a].max_throughput_m =
            (current.rows[a].best_time > 0.0)
                ? ((double)current.elem_count / 1e6) / current.rows[a].best_time
                : 0.0;
    }

    printf("\r\033[2K");
    current.valid = true;

    if (out_cache != NULL)
    {
        *out_cache = current;
    }

    render_benchmark_result(&current, sort_mode);
    return true;
}

static bool parse_sort_mode_arg(const char *arg, SortMode *out_mode)
{
    while (isspace((unsigned char)*arg))
        arg++;
    if (*arg == '\0')
    {
        *out_mode = (SortMode)((*out_mode + 1) % SORT_MODE_COUNT);
        return true;
    }

    char ch = (char)tolower((unsigned char)*arg);
    if (arg[1] == '\0' || isspace((unsigned char)arg[1]))
    {
        switch (ch)
        {
        case '1':
        case 't':
            *out_mode = SORT_BY_FASTEST;
            return true;
        case '2':
        case 'x':
            *out_mode = SORT_BY_SPEEDUP;
            return true;
        case '3':
            *out_mode = SORT_BY_1T;
            return true;
        case '4':
        case 'm':
            *out_mode = SORT_BY_MAX_T;
            return true;
        case '5':
        case 'a':
            *out_mode = SORT_BY_NAME;
            return true;
        case '6':
        case 'd':
            *out_mode = SORT_BY_DEFAULT;
            return true;
        default:
            return false;
        }
    }

    if ((ch == '1' && tolower((unsigned char)arg[1]) == 't') &&
        (arg[2] == '\0' || isspace((unsigned char)arg[2])))
    {
        *out_mode = SORT_BY_1T;
        return true;
    }
    if ((ch == 'm' && tolower((unsigned char)arg[1]) == 't') &&
        (arg[2] == '\0' || isspace((unsigned char)arg[2])))
    {
        *out_mode = SORT_BY_MAX_T;
        return true;
    }

    return false;
}

static void print_presets_help(void)
{
    printf("\n" C_TEAL "  Dostepne presety testowe (@nazwa[d][*N][:1..6]):\n" C_RESET);
    for (size_t i = 0; i < PRESET_COUNT; i++)
    {
        printf("   " C_GREEN C_BOLD "@%-7s" C_RESET " — " C_BOLD "%-34s" C_RESET " %s\n",
               PRESETS[i].key, PRESETS[i].title, PRESETS[i].desc);
    }
    printf(C_DIM "   Przyklady: '@smoke*10', 'all*5', '@edged*10', '1-7*10!' (! wymusza pelne N dla wolnych testow)\n" C_RESET);
}

static bool apply_preset_selection(
    const BenchmarkPreset *preset,
    const DatasetEntry *datasets,
    size_t dataset_count,
    bool *selected_datasets)
{
    memset(selected_datasets, 0, dataset_count * sizeof(bool));
    size_t matched_count = 0;

    if (preset->prefer_smallest || preset->prefer_largest)
    {
        for (size_t p = 0; preset->patterns[p] != NULL; p++)
        {
            size_t best_idx = dataset_count;
            for (size_t i = 0; i < dataset_count; i++)
            {
                if (!contains_ci(datasets[i].name, preset->patterns[p]))
                    continue;
                if (best_idx == dataset_count ||
                    (preset->prefer_smallest && datasets[i].file_mb < datasets[best_idx].file_mb) ||
                    (preset->prefer_largest && datasets[i].file_mb > datasets[best_idx].file_mb))
                {
                    best_idx = i;
                }
            }
            if (best_idx < dataset_count && !selected_datasets[best_idx])
            {
                selected_datasets[best_idx] = true;
                matched_count++;
            }
        }

        if (matched_count == 0 && dataset_count > 0)
        {
            size_t fallback_idx = 0;
            for (size_t i = 1; i < dataset_count; i++)
            {
                if ((preset->prefer_smallest && datasets[i].file_mb < datasets[fallback_idx].file_mb) ||
                    (preset->prefer_largest && datasets[i].file_mb > datasets[fallback_idx].file_mb))
                {
                    fallback_idx = i;
                }
            }
            selected_datasets[fallback_idx] = true;
            matched_count = 1;
        }
        return (matched_count > 0);
    }

    for (size_t i = 0; i < dataset_count; i++)
    {
        for (size_t p = 0; preset->patterns[p] != NULL; p++)
        {
            if (contains_ci(datasets[i].name, preset->patterns[p]))
            {
                selected_datasets[i] = true;
                matched_count++;
                break;
            }
        }
    }

    if (matched_count == 0)
    {
        printf(C_AMBER "  Brak zbiorow pasujacych do presetu '@%s'.\n" C_RESET, preset->key);
        return false;
    }

    return true;
}

static void print_dashboard_menu(
    const DatasetEntry *datasets,
    size_t count,
    size_t page,
    const CpuInfo *cpu,
    const int *threads,
    int n_threads,
    SortMode sort_mode,
    const BenchmarkHistory *history)
{
    char sched_buf[128] = {0};
    size_t pos = 0;
    for (int i = 0; i < n_threads && pos + 8 < sizeof(sched_buf); i++)
    {
        pos += (size_t)snprintf(sched_buf + pos, sizeof(sched_buf) - pos,
                                "%s%dT", (i > 0) ? ", " : "", threads[i]);
    }

    char cores_buf[32];
    if (cpu->physical_cores > 0 && cpu->physical_cores != cpu->logical_threads)
    {
        snprintf(cores_buf, sizeof(cores_buf), "%dR / %dW", cpu->physical_cores, cpu->logical_threads);
    }
    else
    {
        snprintf(cores_buf, sizeof(cores_buf), "%dW", cpu->logical_threads);
    }

    char l1_str[20], l2_str[20], l3_str[20];
    format_cache_size(cpu->l1d_bytes, l1_str, sizeof(l1_str));
    format_cache_size(cpu->l2_bytes, l2_str, sizeof(l2_str));
    format_cache_size(cpu->l3_bytes, l3_str, sizeof(l3_str));

    char cache_buf[96];
    snprintf(cache_buf, sizeof(cache_buf), "L1d %s | L2 %s | L3 %s", l1_str, l2_str, l3_str);

    size_t total_pages = (count > 0) ? ((count + FILES_PER_PAGE - 1) / FILES_PER_PAGE) : 1;
    if (page >= total_pages)
        page = total_pages - 1;

    printf("\n" C_TEAL "╔══════════════════════════════════════════════════════════════════════════════╗\n" C_RESET);
    printf(C_TEAL "║" C_RESET C_BOLD "  PARALLEL SORT BENCHMARK SUITE (C11 / Isolated Process Runner)               " C_RESET C_TEAL "║\n" C_RESET);
    printf(C_TEAL "║" C_RESET "  CPU: " C_BOLD "%-71.71s" C_RESET C_TEAL "║\n" C_RESET, cpu->model);
    printf(C_TEAL "║" C_RESET "  Rdzenie: " C_BOLD "%-14.14s" C_RESET " | Cache: " C_BOLD "%-43.43s" C_RESET C_TEAL "║\n" C_RESET,
           cores_buf, cache_buf);
    printf(C_TEAL "║" C_RESET "  Harmonogram watkow: " C_BOLD "%-56.56s" C_RESET C_TEAL "║\n" C_RESET,
           sched_buf);
    printf(C_TEAL "╚══════════════════════════════════════════════════════════════════════════════╝\n" C_RESET);

    if (count == 0)
    {
        printf(C_AMBER "  Brak plikow .txt/.bin w katalogu 'backup'. Dodaj pliki i nacisnij [r] lub Enter.\n" C_RESET);
    }
    else
    {
        size_t start_idx = page * FILES_PER_PAGE;
        size_t end_idx = start_idx + FILES_PER_PAGE;
        if (end_idx > count)
            end_idx = count;
        size_t visible_count = end_idx - start_idx;

        int term_cols = get_terminal_width();
        int cols = (term_cols >= 116) ? 3 : ((term_cols >= 78) ? 2 : 1);
        if ((size_t)cols > visible_count)
            cols = (int)visible_count;
        size_t rows = (visible_count + (size_t)cols - 1) / (size_t)cols;

        if (total_pages > 1)
        {
            printf("  Dostepne zbiory danych (folder backup — strona %zu/%zu, lacznie %zu plikow):\n",
                   page + 1, total_pages, count);
        }
        else
        {
            printf("  Dostepne zbiory danych (folder backup — %zu plikow):\n", count);
        }

        for (size_t r = 0; r < rows; r++)
        {
            printf("  ");
            for (int c = 0; c < cols; c++)
            {
                size_t idx = start_idx + (size_t)c * rows + r;
                if (idx < end_idx)
                {
                    printf(C_BOLD "[%2zu]" C_RESET " %-18.18s " C_DIM "(%6.2f MB)" C_RESET "   ",
                           idx + 1, datasets[idx].name, datasets[idx].file_mb);
                }
            }
            printf("\n");
        }
    }

    printf("\n   " C_BOLD "[all]" C_RESET " Wszystkie   " C_BOLD "[r]" C_RESET " Odswiez   " C_BOLD "[s]" C_RESET " Sort: " C_GREEN "%-13s" C_RESET " ",
           sort_mode_label(sort_mode));

    if (history->count > 0)
    {
        printf(C_BOLD "[d]" C_RESET " Szczegoly " C_DIM "(d, d2)" C_RESET "   " C_BOLD "[e]" C_RESET " Eksport JSON/CSV   ");
    }
    if (total_pages > 1)
    {
        printf(C_BOLD "[n/p]" C_RESET " Strona   ");
    }
    printf(C_BOLD "[q]" C_RESET " Wyjscie\n");

    printf(C_DIM "  Testy:   <nr|zakres|all>[m|q|r|b|c|h][d][p][*N][:1..6]  np. 'all*10', '1-7*5', '3rc*10'\n" C_RESET);
    printf(C_DIM "  Presety: @smoke  @comp  @linear  @edge  @scale  @race  (np. '@edge*10', '@' opis)\n" C_RESET);
}

static int resolve_algo_index(char mod)
{
    switch ((char)tolower((unsigned char)mod))
    {
    case 'm':
        return 0; /* merge */
    case 'q':
        return 1; /* quick */
    case 'r':
        return 2; /* radix */
    case 'b':
        return 3; /* bucket */
    case 'c':
        return 4; /* counting */
    case 'h':
        return 5; /* heap */
    default:
        return -1;
    }
}

static bool parse_dataset_selection(
    const char *str,
    size_t dataset_count,
    bool *selected,
    const char **out_rest)
{
    memset(selected, 0, dataset_count * sizeof(bool));
    const char *p = str;
    bool any = false;

    while (1)
    {
        char *end1 = NULL;
        long a = strtol(p, &end1, 10);
        if (end1 == p || a < 1 || (size_t)a > dataset_count)
            return false;
        p = end1;

        if (*p == '-')
        {
            p++;
            char *end2 = NULL;
            long b = strtol(p, &end2, 10);
            if (end2 == p || b < a || (size_t)b > dataset_count)
                return false;
            for (long i = a; i <= b; i++)
            {
                selected[i - 1] = true;
            }
            p = end2;
        }
        else
        {
            selected[a - 1] = true;
        }

        any = true;
        if (*p == ',')
        {
            p++;
            continue;
        }
        break;
    }

    *out_rest = p;
    return any;
}

static void run_detailed_stats_loop(
    const BenchmarkHistory *history,
    size_t initial_idx,
    SortMode *sort_mode,
    const CpuInfo *cpu)
{
    static ChartScale chart_scale = CHART_SCALE_LINEAR;
    size_t current_idx = initial_idx;
    char buf[64];

    while (1)
    {
        clear_screen();
        render_detailed_stats(history, current_idx, *sort_mode, chart_scale, cpu);

        printf("\n" C_TEAL "Statystyki > " C_RESET);
        fflush(stdout);

        if (fgets(buf, sizeof(buf), stdin) == NULL)
            break;

        char *p = buf;
        while (isspace((unsigned char)*p))
            p++;

        if (*p == '\0' || *p == 'b' || *p == 'B' || *p == 'q' || *p == 'Q')
            break;

        if (*p == 'l' || *p == 'L')
        {
            chart_scale = (chart_scale == CHART_SCALE_LINEAR) ? CHART_SCALE_LOG10 : CHART_SCALE_LINEAR;
            continue;
        }

        if (*p == 's' || *p == 'S')
        {
            parse_sort_mode_arg(p + 1, sort_mode);
            continue;
        }

        char *endp = NULL;
        long idx = strtol(p, &endp, 10);
        if (endp != p && idx >= 1 && (size_t)idx <= history->count)
        {
            current_idx = (size_t)(idx - 1);
        }
    }

    clear_screen();
}

int main(void)
{
    init_terminal();
    clear_screen();

#ifdef _WIN32
    const char *sorter_bin = ".\\sort_bench.exe";
#else
    const char *sorter_bin = "./sort_bench";
#endif
    const char *backup_dir = "backup";

    DatasetEntry datasets[MAX_DATASET_FILES];
    CpuInfo cpu_info;
    detect_cpu_info(&cpu_info);

    int thread_schedule[MAX_THREAD_VARIANTS];
    int thread_variants = build_thread_schedule(
        cpu_info.logical_threads, thread_schedule, MAX_THREAD_VARIANTS);

    SortMode sort_mode = SORT_BY_FASTEST;
    size_t current_page = 0;

    BenchmarkHistory history;
    memset(&history, 0, sizeof(history));

    char line[128];

    while (1)
    {
        size_t dataset_count = scan_datasets(backup_dir, datasets, MAX_DATASET_FILES);
        size_t total_pages = (dataset_count > 0)
                                 ? ((dataset_count + FILES_PER_PAGE - 1) / FILES_PER_PAGE)
                                 : 1;
        if (current_page >= total_pages)
            current_page = total_pages - 1;

        print_dashboard_menu(
            datasets,
            dataset_count,
            current_page,
            &cpu_info,
            thread_schedule,
            thread_variants,
            sort_mode,
            &history);

        printf("\n" C_TEAL "Wybor > " C_RESET);
        fflush(stdout);

        if (fgets(line, sizeof(line), stdin) == NULL)
            break;

        char *ptr = line;
        while (isspace((unsigned char)*ptr))
            ptr++;
        if (*ptr == '\0')
        {
            clear_screen();
            continue;
        }

        if ((*ptr == 'q' || *ptr == 'Q') && (ptr[1] == '\0' || isspace((unsigned char)ptr[1])))
            break;

        if ((*ptr == 'r' || *ptr == 'R') && (ptr[1] == '\0' || isspace((unsigned char)ptr[1])))
        {
            clear_screen();
            continue;
        }

        if ((*ptr == 'n' || *ptr == 'N') && (ptr[1] == '\0' || isspace((unsigned char)ptr[1])))
        {
            if (total_pages > 1)
                current_page = (current_page + 1) % total_pages;
            clear_screen();
            continue;
        }

        if ((*ptr == 'p' || *ptr == 'P') && (ptr[1] == '\0' || isspace((unsigned char)ptr[1])))
        {
            if (total_pages > 1)
                current_page = (current_page + total_pages - 1) % total_pages;
            clear_screen();
            continue;
        }

        if ((*ptr == 'e' || *ptr == 'E') && (ptr[1] == '\0' || isspace((unsigned char)ptr[1])))
        {
            clear_screen();
            if (history.count == 0)
            {
                printf(C_RED "  Brak wynikow do wyeksportowania. Najpierw uruchom test.\n" C_RESET);
                continue;
            }

            const char *json_path = directory_exists("benchmarks/data")
                                        ? "benchmarks/data/results.json"
                                        : "results.json";
            const char *csv_path = "benchmark_results.csv";

            bool ok_json = export_history_json(&history, &cpu_info, json_path);
            bool ok_csv = export_history_csv(&history, csv_path);

            if (ok_json && ok_csv)
            {
                printf(C_GREEN "  Wyeksportowano %zu testow do '%s' oraz '%s'.\n" C_RESET,
                       history.count, json_path, csv_path);
            }
            else
            {
                printf(C_RED "  Blad zapisu plikow eksportu.\n" C_RESET);
            }

            for (size_t i = 0; i < history.count; i++)
            {
                render_benchmark_result(&history.items[i], sort_mode);
            }
            continue;
        }

        if (*ptr == 's' || *ptr == 'S')
        {
            if (!parse_sort_mode_arg(ptr + 1, &sort_mode))
            {
                clear_screen();
                printf(C_RED "  Nieznany tryb sortowania (uzyj s lub s1..s6).\n" C_RESET);
                continue;
            }
            clear_screen();
            for (size_t i = 0; i < history.count; i++)
            {
                render_benchmark_result(&history.items[i], sort_mode);
            }
            continue;
        }

        if (*ptr == 'd' || *ptr == 'D')
        {
            if (history.count == 0)
            {
                clear_screen();
                printf(C_RED "  Najpierw uruchom test, aby zobaczyc statystyki.\n" C_RESET);
                continue;
            }
            size_t target = history.count - 1;
            char *endp = NULL;
            long num = strtol(ptr + 1, &endp, 10);
            if (endp != ptr + 1)
            {
                if (num < 1 || (size_t)num > history.count)
                {
                    clear_screen();
                    printf(C_RED "  Nieprawidlowy numer wyniku (zakres 1..%zu).\n" C_RESET, history.count);
                    continue;
                }
                target = (size_t)(num - 1);
            }
            run_detailed_stats_loop(&history, target, &sort_mode, &cpu_info);
            for (size_t i = 0; i < history.count; i++)
            {
                render_benchmark_result(&history.items[i], sort_mode);
            }
            continue;
        }

        if (*ptr == '@' && (ptr[1] == '\0' || ptr[1] == '?' || isspace((unsigned char)ptr[1])))
        {
            clear_screen();
            print_presets_help();
            continue;
        }

        if (dataset_count == 0)
        {
            clear_screen();
            printf(C_RED "  Brak plikow w katalogu '%s'.\n" C_RESET, backup_dir);
            continue;
        }

        bool selected_datasets[MAX_DATASET_FILES];
        bool algo_mask[ALGO_COUNT] = {false};
        bool any_algo_specified = false;
        bool open_details_after = false;
        bool process_race_mode = false;
        int repeats = 1;
        bool force_full_repeats = false;
        const char *mod_ptr = NULL;

        if (*ptr == '@')
        {
            const BenchmarkPreset *matched_preset = NULL;
            for (size_t p = 0; p < PRESET_COUNT; p++)
            {
                size_t klen = strlen(PRESETS[p].key);
                if (starts_with_ci(ptr + 1, PRESETS[p].key))
                {
                    matched_preset = &PRESETS[p];
                    mod_ptr = ptr + 1 + klen;
                    break;
                }
            }

            if (matched_preset == NULL)
            {
                clear_screen();
                printf(C_RED "  Nieznany preset.\n" C_RESET);
                print_presets_help();
                continue;
            }

            clear_screen();
            if (!apply_preset_selection(matched_preset, datasets, dataset_count, selected_datasets))
            {
                continue;
            }

            memcpy(algo_mask, matched_preset->algo_mask, sizeof(algo_mask));
            any_algo_specified = true;
            process_race_mode = matched_preset->race_mode;
            if (matched_preset->has_default_sort)
            {
                sort_mode = matched_preset->default_sort;
            }
        }
        else if (starts_with_ci(ptr, "all"))
        {
            for (size_t i = 0; i < dataset_count; i++)
            {
                selected_datasets[i] = true;
            }
            mod_ptr = ptr + 3;
        }
        else
        {
            if (!parse_dataset_selection(ptr, dataset_count, selected_datasets, &mod_ptr))
            {
                clear_screen();
                printf(C_RED "  Nieprawidlowy wybor zbioru danych (uzyj numeru, 'all' lub '@preset').\n" C_RESET);
                continue;
            }
        }

        bool bad_modifier = false;
        while (*mod_ptr != '\0' && !isspace((unsigned char)*mod_ptr))
        {
            char ch = (char)tolower((unsigned char)*mod_ptr);
            if (ch == ':')
            {
                if (!parse_sort_mode_arg(mod_ptr + 1, &sort_mode))
                {
                    clear_screen();
                    printf(C_RED "  Nieznany tryb sortowania po ':' (uzyj :1..:6 lub :t/:x/:a/:d).\n" C_RESET);
                    bad_modifier = true;
                }
                break;
            }
            else if (ch == '*')
            {
                char *end_rep = NULL;
                long rep_val = strtol(mod_ptr + 1, &end_rep, 10);
                if (end_rep == mod_ptr + 1 || rep_val < 1 || rep_val > MAX_REPEAT_RUNS)
                {
                    clear_screen();
                    printf(C_RED "  Nieprawidlowa liczba powtorzen po '*' (zakres 1..%d).\n" C_RESET,
                           MAX_REPEAT_RUNS);
                    bad_modifier = true;
                    break;
                }
                repeats = (int)rep_val;
                mod_ptr = end_rep;
                if (*mod_ptr == '!')
                {
                    force_full_repeats = true;
                    mod_ptr++;
                }
                continue;
            }
            else if (ch == 'd')
            {
                open_details_after = true;
            }
            else if (ch == 'p')
            {
                process_race_mode = true;
            }
            else
            {
                int algo_idx = resolve_algo_index(ch);
                if (algo_idx < 0)
                {
                    clear_screen();
                    printf(C_RED "  Nieznany modyfikator '%c' (uzyj m, q, r, b, c, h, d, p, *N lub :1..6).\n" C_RESET, ch);
                    bad_modifier = true;
                    break;
                }
                algo_mask[algo_idx] = true;
                any_algo_specified = true;
            }
            mod_ptr++;
        }

        if (bad_modifier)
            continue;

        if (!any_algo_specified)
        {
            for (int a = 0; a < ALGO_COUNT; a++)
            {
                algo_mask[a] = true;
            }
        }

        clear_screen();

        if (process_race_mode)
        {
            int max_t = thread_schedule[thread_variants - 1];
            for (size_t i = 0; i < dataset_count; i++)
            {
                if (selected_datasets[i])
                {
                    if (!run_process_race_view(sorter_bin, &datasets[i], max_t))
                    {
                        printf(C_RED "  [BLAD] Wyscig procesow zakonczyl sie bledem dla '%s'.\n" C_RESET,
                               datasets[i].name);
                    }
                }
            }
            continue;
        }

        memset(&history, 0, sizeof(history));

        for (size_t i = 0; i < dataset_count; i++)
        {
            if (!selected_datasets[i])
                continue;

            BenchmarkCache res;
            if (benchmark_single_dataset(
                    sorter_bin,
                    &datasets[i],
                    algo_mask,
                    thread_schedule,
                    thread_variants,
                    repeats,
                    force_full_repeats,
                    sort_mode,
                    &res))
            {
                history.items[history.count++] = res;
            }
        }

        if (open_details_after && history.count > 0)
        {
            run_detailed_stats_loop(&history, history.count - 1, &sort_mode, &cpu_info);
            for (size_t i = 0; i < history.count; i++)
            {
                render_benchmark_result(&history.items[i], sort_mode);
            }
        }
    }

    return 0;
}
