#ifndef BUCKET_SORT_H
#define BUCKET_SORT_H

#include <stddef.h>

int sequential_bucket_sort(float *array, size_t count);
int parallel_bucket_sort(float *array, size_t count, int thread_count);

#endif