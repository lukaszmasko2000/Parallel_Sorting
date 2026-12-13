#ifndef QUICK_SORT_H
#define QUICK_SORT_H

#include <stddef.h>

void sequential_quick_sort(float *array, size_t count);
void parallel_quick_sort(float *array, size_t count, int thread_count);

#endif