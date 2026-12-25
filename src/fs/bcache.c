#include "fs/bcache.h"
#include "drivers/virtio_blk.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/pmm.h"
#include "string.h"

/* Lock order: g_ext2_lock -> g_bcache_lock -> g_blk_lock */
static struct spinlock g_bcache_lock = SPINLOCK_INIT("bcache");
static bool g_bcache_ready = false;
static struct bcache_buf g_pool[BCACHE_SLOTS];
static struct bcache_buf *g_hash[BCACHE_BUCKETS];
static struct bcache_buf *g_lru_head = NULL; /* MRU */
static struct bcache_buf *g_lru_tail = NULL; /* LRU */
static struct bcache_stats g_stats;

static inline uint32_t hash_idx(uint64_t block_idx) {
    return (uint32_t)(block_idx % BCACHE_BUCKETS);
}

static void lru_remove_locked(struct bcache_buf *b) {
    if (b->lru_prev) {
        b->lru_prev->lru_next = b->lru_next;
    } else if (g_lru_head == b) {
        g_lru_head = b->lru_next;
    }
    if (b->lru_next) {
        b->lru_next->lru_prev = b->lru_prev;
    } else if (g_lru_tail == b) {
        g_lru_tail = b->lru_prev;
    }
    b->lru_prev = NULL;
    b->lru_next = NULL;
}

static void lru_push_front_locked(struct bcache_buf *b) {
    b->lru_prev = NULL;
    b->lru_next = g_lru_head;
    if (g_lru_head) {
        g_lru_head->lru_prev = b;
    } else {
        g_lru_tail = b;
    }
    g_lru_head = b;
}

static void hash_remove_locked(struct bcache_buf *b) {
    uint32_t h = hash_idx(b->block_idx);
    struct bcache_buf **pp = &g_hash[h];
    while (*pp) {
        if (*pp == b) {
            *pp = b->hash_next;
            b->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void hash_insert_locked(struct bcache_buf *b) {
    uint32_t h = hash_idx(b->block_idx);
    b->hash_next = g_hash[h];
    g_hash[h] = b;
}

static struct bcache_buf *hash_find_locked(uint64_t block_idx) {
    uint32_t h = hash_idx(block_idx);
    for (struct bcache_buf *b = g_hash[h]; b; b = b->hash_next) {
        if (b->block_idx == block_idx) {
            return b;
        }
    }
    return NULL;
}

bool bcache_init(void) {
    spin_lock(&g_bcache_lock);
    if (g_bcache_ready) {
        spin_unlock(&g_bcache_lock);
        return true;
    }

    memset(g_pool, 0, sizeof(g_pool));
    memset(g_hash, 0, sizeof(g_hash));
    memset(&g_stats, 0, sizeof(g_stats));
    g_lru_head = NULL;
    g_lru_tail = NULL;

    for (uint32_t i = 0; i < BCACHE_SLOTS; i++) {
        void *page = pmm_alloc_page();
        if (!page) {
            for (uint32_t j = 0; j < i; j++) {
                pmm_free_page(g_pool[j].data);
                g_pool[j].data = NULL;
            }
            spin_unlock(&g_bcache_lock);
            kprintf("[bcache] failed to allocate cache pages\n");
            return false;
        }
        g_pool[i].data = (uint8_t *)page;
        lru_push_front_locked(&g_pool[i]);
    }

    g_stats.capacity = BCACHE_SLOTS;
    g_bcache_ready = true;
    spin_unlock(&g_bcache_lock);

    kprintf("[init] bcache ready: %u slots x %u B (%u KiB LRU write-back pool)\n",
            BCACHE_SLOTS, BCACHE_MAX_BLK, (BCACHE_SLOTS * BCACHE_MAX_BLK) / 1024U);
    return true;
}

static struct bcache_buf *bcache_acquire_internal(uint64_t block_idx, uint32_t block_size,
                                                  bool zero_fill) {
    if (!g_bcache_ready || block_size == 0 || block_size > BCACHE_MAX_BLK) {
        return NULL;
    }

    spin_lock(&g_bcache_lock);

    struct bcache_buf *b = hash_find_locked(block_idx);
    if (b && b->valid && b->block_size == block_size) {
        g_stats.hits++;
        b->refcount++;
        lru_remove_locked(b);
        lru_push_front_locked(b);
        if (zero_fill) {
            memset(b->data, 0, block_size);
            b->dirty = true;
        }
        spin_unlock(&g_bcache_lock);
        return b;
    }

    /* Cache miss: choose LRU unpinned victim */
    g_stats.misses++;
    struct bcache_buf *victim = NULL;
    if (b) {
        /* Same block_idx existed with different block_size or invalid */
        if (b->refcount == 0) {
            victim = b;
        }
    }
    if (!victim) {
        for (struct bcache_buf *cur = g_lru_tail; cur; cur = cur->lru_prev) {
            if (cur->refcount == 0) {
                victim = cur;
                break;
            }
        }
    }
    if (!victim) {
        spin_unlock(&g_bcache_lock);
        kprintf("[bcache] all %u slots pinned!\n", BCACHE_SLOTS);
        return NULL;
    }

    if (victim->valid) {
        if (victim->dirty) {
            if (virtio_blk_write_block(victim->block_idx, victim->block_size,
                                       victim->data) != 0) {
                spin_unlock(&g_bcache_lock);
                return NULL;
            }
            victim->dirty = false;
            g_stats.writebacks++;
        }
        g_stats.evictions++;
        hash_remove_locked(victim);
        victim->valid = false;
    } else if (victim == b) {
        hash_remove_locked(victim);
    }

    victim->block_idx = block_idx;
    victim->block_size = block_size;
    victim->dirty = false;
    victim->refcount = 1U;

    if (zero_fill) {
        memset(victim->data, 0, block_size);
        victim->dirty = true;
        victim->valid = true;
    } else {
        if (virtio_blk_read_block(block_idx, block_size, victim->data) != 0) {
            victim->refcount = 0U;
            victim->valid = false;
            spin_unlock(&g_bcache_lock);
            return NULL;
        }
        victim->valid = true;
    }

    hash_insert_locked(victim);
    lru_remove_locked(victim);
    lru_push_front_locked(victim);

    spin_unlock(&g_bcache_lock);
    return victim;
}

struct bcache_buf *bcache_get(uint64_t block_idx, uint32_t block_size) {
    return bcache_acquire_internal(block_idx, block_size, false);
}

struct bcache_buf *bcache_get_zero(uint64_t block_idx, uint32_t block_size) {
    return bcache_acquire_internal(block_idx, block_size, true);
}

void bcache_mark_dirty(struct bcache_buf *b) {
    if (!b) {
        return;
    }
    spin_lock(&g_bcache_lock);
    b->dirty = true;
    spin_unlock(&g_bcache_lock);
}

void bcache_release(struct bcache_buf *b) {
    if (!b) {
        return;
    }
    spin_lock(&g_bcache_lock);
    if (b->refcount > 0) {
        b->refcount--;
    }
    lru_remove_locked(b);
    lru_push_front_locked(b);
    spin_unlock(&g_bcache_lock);
}

int bcache_sync(void) {
    if (!g_bcache_ready) {
        return 0;
    }
    int rc = 0;
    spin_lock(&g_bcache_lock);
    g_stats.sync_calls++;
    for (uint32_t i = 0; i < BCACHE_SLOTS; i++) {
        struct bcache_buf *b = &g_pool[i];
        if (b->valid && b->dirty) {
            if (virtio_blk_write_block(b->block_idx, b->block_size, b->data) != 0) {
                rc = -1;
                continue;
            }
            b->dirty = false;
            g_stats.writebacks++;
        }
    }
    spin_unlock(&g_bcache_lock);
    return rc;
}

void bcache_get_stats(struct bcache_stats *out) {
    if (!out) {
        return;
    }
    spin_lock(&g_bcache_lock);
    *out = g_stats;
    uint32_t valid_n = 0, dirty_n = 0;
    for (uint32_t i = 0; i < BCACHE_SLOTS; i++) {
        if (g_pool[i].valid) valid_n++;
        if (g_pool[i].valid && g_pool[i].dirty) dirty_n++;
    }
    out->valid_count = valid_n;
    out->dirty_count = dirty_n;
    spin_unlock(&g_bcache_lock);
}

static void bc_append_char(char *buf, size_t cap, size_t *pos, char c) {
    if (*pos + 1 < cap) {
        buf[(*pos)++] = c;
        buf[*pos] = '\0';
    }
}

static void bc_append_str(char *buf, size_t cap, size_t *pos, const char *s) {
    while (*s) {
        bc_append_char(buf, cap, pos, *s++);
    }
}

static void bc_append_u64(char *buf, size_t cap, size_t *pos, uint64_t val) {
    char tmp[24];
    int i = 0;
    if (val == 0) {
        bc_append_char(buf, cap, pos, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (i > 0) {
        bc_append_char(buf, cap, pos, tmp[--i]);
    }
}

size_t bcache_format_stats(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    struct bcache_stats st;
    bcache_get_stats(&st);
    uint64_t total = st.hits + st.misses;
    uint64_t rate_x10 = (total > 0) ? ((st.hits * 1000ULL) / total) : 0ULL;

    buf[0] = '\0';
    size_t pos = 0;
    bc_append_str(buf, cap, &pos, "Capacity:   ");
    bc_append_u64(buf, cap, &pos, st.capacity);
    bc_append_str(buf, cap, &pos, " blocks\nValid:      ");
    bc_append_u64(buf, cap, &pos, st.valid_count);
    bc_append_str(buf, cap, &pos, "\nDirty:      ");
    bc_append_u64(buf, cap, &pos, st.dirty_count);
    bc_append_str(buf, cap, &pos, "\nHits:       ");
    bc_append_u64(buf, cap, &pos, st.hits);
    bc_append_str(buf, cap, &pos, "\nMisses:     ");
    bc_append_u64(buf, cap, &pos, st.misses);
    bc_append_str(buf, cap, &pos, "\nHitRate:    ");
    bc_append_u64(buf, cap, &pos, rate_x10 / 10ULL);
    bc_append_char(buf, cap, &pos, '.');
    bc_append_u64(buf, cap, &pos, rate_x10 % 10ULL);
    bc_append_str(buf, cap, &pos, "%\nEvictions:  ");
    bc_append_u64(buf, cap, &pos, st.evictions);
    bc_append_str(buf, cap, &pos, "\nWritebacks: ");
    bc_append_u64(buf, cap, &pos, st.writebacks);
    bc_append_str(buf, cap, &pos, "\nSyncCalls:  ");
    bc_append_u64(buf, cap, &pos, st.sync_calls);
    bc_append_char(buf, cap, &pos, '\n');
    return pos;
}
