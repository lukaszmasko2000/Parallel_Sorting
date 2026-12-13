#ifndef MERGE_SORT_H
#define MERGE_SORT_H

#include <stdbool.h>
#include <stdio.h>

int sequential_merge_sort(float *array, size_t size);
int parallel_merge_sort(float *array, size_t count, int thread_count);
bool is_sorted(const float *array, size_t count);


#endif
