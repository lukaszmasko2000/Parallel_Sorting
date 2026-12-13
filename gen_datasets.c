#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(path) _mkdir(path)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MKDIR(path) mkdir(path, 0755)
#endif

#define BIN_CACHE_MAGIC 0x314E4942544C4655ULL /* "UFLTBIN1" */
#define IO_CHUNK_FLOATS (32ULL * 1024ULL * 1024ULL)

typedef struct {
    uint64_t magic;
    uint64_t count;
} FloatBinHeader;

/* Szybki, deterministyczny PRNG 64-bit (xorshift64*) */
static uint64_t rng_next_u64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static float rng_uniform(uint64_t *state, float min_val, float max_val)
{
    double unit = (double)(rng_next_u64(state) >> 11) * 0x1.0p-53;
    return min_val + (float)(unit * (double)(max_val - min_val));
}

static int save_bin_dataset(const char *filepath, const float *data, size_t count)
{
    FILE *f = fopen(filepath, "wb");
    if (f == NULL) {
        perror(filepath);
        return -1;
    }

    FloatBinHeader hdr = {
        .magic = BIN_CACHE_MAGIC,
        .count = (uint64_t)count
    };

    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1) {
        fclose(f);
        return -1;
    }

    size_t written = 0;
    while (written < count) {
        size_t chunk = count - written;
        if (chunk > (size_t)IO_CHUNK_FLOATS) {
            chunk = (size_t)IO_CHUNK_FLOATS;
        }
        if (fwrite(data + written, sizeof(float), chunk, f) != chunk) {
            fclose(f);
            return -1;
        }
        written += chunk;
    }

    fclose(f);
    printf("  [OK] %-32s (%.2f MB)\n",
           filepath, (double)(sizeof(hdr) + count * sizeof(float)) / (1024.0 * 1024.0));
    return 0;
}

static void format_size_tag(size_t n, char *buf, size_t buf_size)
{
    if (n >= 1000000ULL && n % 1000000ULL == 0) {
        snprintf(buf, buf_size, "%llum", (unsigned long long)(n / 1000000ULL));
    } else if (n >= 1000ULL && n % 1000ULL == 0) {
        snprintf(buf, buf_size, "%lluk", (unsigned long long)(n / 1000ULL));
    } else {
        snprintf(buf, buf_size, "%llu", (unsigned long long)n);
    }
}

int main(int argc, char *argv[])
{
    size_t n = (argc >= 2) ? (size_t)strtoull(argv[1], NULL, 10) : 10000000ULL;
    if (n == 0) {
        fprintf(stderr, "Uzycie: %s [liczba_elementow]\n", argv[0]);
        return 1;
    }

    if (MKDIR("backup") != 0 && errno != EEXIST) {
        perror("Nie mozna utworzyc katalogu backup");
        return 1;
    }

    float *buf = malloc(n * sizeof(float));
    if (buf == NULL) {
        fprintf(stderr, "Brak pamieci dla %zu elementow float.\n", n);
        return 1;
    }

    char tag[32];
    char path[256];
    format_size_tag(n, tag, sizeof(tag));

    printf("Generowanie 7 kategorii zbiorow testowych (N = %zu)...\n", n);

    /* 1. Rozklad jednostajny [0, 100000] */
    uint64_t seed = 0x123456789ABCDEF0ULL;
    for (size_t i = 0; i < n; i++) {
        buf[i] = rng_uniform(&seed, 0.0f, 100000.0f);
    }
    snprintf(path, sizeof(path), "backup/01_rand_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 2. Juz posortowane rosnaco */
    float step = 100000.0f / (float)n;
    for (size_t i = 0; i < n; i++) {
        buf[i] = (float)i * step;
    }
    snprintf(path, sizeof(path), "backup/02_sorted_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 3. Prawie posortowane (1% losowych zamian) */
    size_t swaps = n / 100;
    for (size_t s = 0; s < swaps; s++) {
        size_t i = (size_t)(rng_next_u64(&seed) % n);
        size_t j = (size_t)(rng_next_u64(&seed) % n);
        float tmp = buf[i];
        buf[i] = buf[j];
        buf[j] = tmp;
    }
    snprintf(path, sizeof(path), "backup/03_nearly_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 4. Odwrotnie posortowane (malejaco) */
    for (size_t i = 0; i < n; i++) {
        buf[i] = (float)(n - 1 - i) * step;
    }
    snprintf(path, sizeof(path), "backup/04_rev_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 5. Duzo duplikatow (tylko 16 unikalnych wartosci) */
    float palette[16];
    for (int k = 0; k < 16; k++) {
        palette[k] = (float)(k * 125) + 0.5f;
    }
    for (size_t i = 0; i < n; i++) {
        buf[i] = palette[rng_next_u64(&seed) & 15U];
    }
    snprintf(path, sizeof(path), "backup/05_dups_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 6. Rozklad skosny / skupiony (95% w [0, 1], 5% w [1, 1000000]) */
    for (size_t i = 0; i < n; i++) {
        if ((rng_next_u64(&seed) % 100U) < 95U) {
            buf[i] = rng_uniform(&seed, 0.0f, 1.0f);
        } else {
            buf[i] = rng_uniform(&seed, 1.0f, 1000000.0f);
        }
    }
    snprintf(path, sizeof(path), "backup/06_skew_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    /* 7. Ujemne i dodatnie [-1000000, +1000000] */
    for (size_t i = 0; i < n; i++) {
        buf[i] = rng_uniform(&seed, -1000000.0f, 1000000.0f);
    }
    snprintf(path, sizeof(path), "backup/07_neg_%s.bin", tag);
    save_bin_dataset(path, buf, n);

    free(buf);
    printf("Gotowe. Nacisnij [r] w runnerze, aby odswiezyc liste.\n");
    return 0;
}