#ifndef COUNTING_SORT_H
#define COUNTING_SORT_H

#include <stddef.h>

int sequential_counting_sort(float *array, size_t count);
int parallel_counting_sort(float *array, size_t count, int thread_count);

#endif