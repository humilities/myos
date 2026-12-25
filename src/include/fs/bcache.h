#ifndef MYOS_FS_BCACHE_H
#define MYOS_FS_BCACHE_H

#include "types.h"

#define BCACHE_SLOTS   64U
#define BCACHE_BUCKETS 64U
#define BCACHE_MAX_BLK 4096U

struct bcache_buf {
    uint64_t block_idx;
    uint32_t block_size;
    bool valid;
    bool dirty;
    uint32_t refcount;
    uint8_t *data;

    struct bcache_buf *hash_next;
    struct bcache_buf *lru_prev;
    struct bcache_buf *lru_next;
};

struct bcache_stats {
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t writebacks;
    uint64_t sync_calls;
    uint32_t valid_count;
    uint32_t dirty_count;
    uint32_t capacity;
};

bool bcache_init(void);
struct bcache_buf *bcache_get(uint64_t block_idx, uint32_t block_size);
struct bcache_buf *bcache_get_zero(uint64_t block_idx, uint32_t block_size);
void bcache_mark_dirty(struct bcache_buf *b);
void bcache_release(struct bcache_buf *b);
int bcache_sync(void);
void bcache_get_stats(struct bcache_stats *out);
size_t bcache_format_stats(char *buf, size_t cap);

#endif /* MYOS_FS_BCACHE_H */
