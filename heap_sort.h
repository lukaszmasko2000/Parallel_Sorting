#ifndef HEAP_SORT_H
#define HEAP_SORT_H

#include <stddef.h>

void sequential_heap_sort(float *array, size_t count);
int parallel_heap_sort(float *array, size_t count, int thread_count);

#endif