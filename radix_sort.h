#ifndef RADIX_SORT_H
#define RADIX_SORT_H

#include <stddef.h>

int sequential_radix_sort(float *array, size_t count);
int parallel_radix_sort(float *array, size_t count, int thread_count);

#endif