#ifndef MYOS_MM_KMALLOC_H
#define MYOS_MM_KMALLOC_H

#include "types.h"

struct kmalloc_stats {
    size_t total_bytes;
    size_t used_bytes;
    size_t free_bytes;
    size_t alloc_count;
    size_t free_count;
    size_t block_count;
};

void kmalloc_init(void);
void *kmalloc(size_t size);
void *kcalloc(size_t nmemb, size_t size);
void *krealloc(void *ptr, size_t new_size);
void kfree(void *ptr);
void kmalloc_get_stats(struct kmalloc_stats *out);

#endif /* MYOS_MM_KMALLOC_H */
