#include "mm/kmalloc.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/pmm.h"
#include "string.h"

#define HEAP_MAGIC         0x4B4D414CU /* "KMAL" */
#define INITIAL_HEAP_PAGES 16UL
#define MIN_GROW_PAGES     4UL
#define ALIGN16(x)         (((size_t)(x) + 15UL) & ~15UL)

struct heap_block {
    uint32_t magic;
    uint32_t is_free;
    size_t size;
    struct heap_block *prev;
    struct heap_block *next;
};

static struct heap_block *g_head = NULL;
static struct heap_block *g_tail = NULL;
static size_t g_alloc_count = 0;
static size_t g_free_count = 0;
static struct spinlock g_heap_lock = SPINLOCK_INIT("heap");

static inline bool blocks_adjacent(const struct heap_block *a, const struct heap_block *b) {
    return ((const uint8_t *)a + sizeof(struct heap_block) + a->size) == (const uint8_t *)b;
}

static struct heap_block *grow_heap(size_t min_payload) {
    size_t needed = sizeof(struct heap_block) + min_payload;
    size_t pages = PAGE_ALIGN_UP(needed) >> PAGE_SHIFT;
    if (pages < MIN_GROW_PAGES) {
        pages = MIN_GROW_PAGES;
    }

    void *mem = pmm_alloc_pages(pages);
    if (!mem) {
        return NULL;
    }

    struct heap_block *blk = (struct heap_block *)mem;
    blk->magic = HEAP_MAGIC;
    blk->is_free = 1U;
    blk->size = pages * PAGE_SIZE - sizeof(struct heap_block);
    blk->prev = g_tail;
    blk->next = NULL;

    if (!g_head) {
        g_head = blk;
        g_tail = blk;
    } else {
        g_tail->next = blk;
        g_tail = blk;

        /* Coalesce with tail if the new region is physically contiguous */
        struct heap_block *prev = blk->prev;
        if (prev && prev->is_free && blocks_adjacent(prev, blk)) {
            prev->size += sizeof(struct heap_block) + blk->size;
            prev->next = NULL;
            g_tail = prev;
            blk = prev;
        }
    }

    return blk;
}

static void split_block(struct heap_block *blk, size_t aligned_size) {
    if (blk->size >= aligned_size + sizeof(struct heap_block) + 16UL) {
        struct heap_block *rem = (struct heap_block *)((uint8_t *)blk + sizeof(struct heap_block) + aligned_size);
        rem->magic = HEAP_MAGIC;
        rem->is_free = 1U;
        rem->size = blk->size - aligned_size - sizeof(struct heap_block);
        rem->prev = blk;
        rem->next = blk->next;

        if (blk->next) {
            blk->next->prev = rem;
        } else {
            g_tail = rem;
        }
        blk->next = rem;
        blk->size = aligned_size;
    }
}

void kmalloc_init(void) {
    g_head = NULL;
    g_tail = NULL;
    g_alloc_count = 0;
    g_free_count = 0;

    if (!grow_heap(INITIAL_HEAP_PAGES * PAGE_SIZE - sizeof(struct heap_block))) {
        panic("kmalloc: failed to allocate initial kernel heap");
    }
}

static void *kmalloc_locked(size_t size) {
    if (size == 0) {
        return NULL;
    }

    size_t aligned = ALIGN16(size);
    struct heap_block *blk = g_head;

    while (blk) {
        if (blk->magic != HEAP_MAGIC) {
            panic("kmalloc: heap corruption detected at %p (magic=0x%x)", blk, blk->magic);
        }
        if (blk->is_free && blk->size >= aligned) {
            break;
        }
        blk = blk->next;
    }

    if (!blk) {
        blk = grow_heap(aligned);
        if (!blk) {
            return NULL;
        }
    }

    split_block(blk, aligned);
    blk->is_free = 0U;
    g_alloc_count++;
    return (void *)((uint8_t *)blk + sizeof(struct heap_block));
}

static void kfree_locked(void *ptr) {
    if (!ptr) {
        return;
    }

    struct heap_block *blk = (struct heap_block *)((uint8_t *)ptr - sizeof(struct heap_block));
    if (blk->magic != HEAP_MAGIC) {
        panic("kfree: invalid or corrupted pointer %p (magic=0x%x)", ptr, blk->magic);
    }
    if (blk->is_free) {
        panic("kfree: double free detected at %p", ptr);
    }

    blk->is_free = 1U;
    g_free_count++;

    /* Coalesce with physically adjacent next block */
    if (blk->next && blk->next->is_free && blocks_adjacent(blk, blk->next)) {
        struct heap_block *next = blk->next;
        blk->size += sizeof(struct heap_block) + next->size;
        blk->next = next->next;
        if (next->next) {
            next->next->prev = blk;
        } else {
            g_tail = blk;
        }
        next->magic = 0U;
    }

    /* Coalesce with physically adjacent previous block */
    if (blk->prev && blk->prev->is_free && blocks_adjacent(blk->prev, blk)) {
        struct heap_block *prev = blk->prev;
        prev->size += sizeof(struct heap_block) + blk->size;
        prev->next = blk->next;
        if (blk->next) {
            blk->next->prev = prev;
        } else {
            g_tail = prev;
        }
        blk->magic = 0U;
    }
}

void *kmalloc(size_t size) {
    spin_lock(&g_heap_lock);
    void *ptr = kmalloc_locked(size);
    spin_unlock(&g_heap_lock);
    return ptr;
}

void *kcalloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0) {
        return NULL;
    }
    if (nmemb > (~(size_t)0) / size) {
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = kmalloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void *krealloc(void *ptr, size_t new_size) {
    if (!ptr) {
        return kmalloc(new_size);
    }
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    spin_lock(&g_heap_lock);
    struct heap_block *blk = (struct heap_block *)((uint8_t *)ptr - sizeof(struct heap_block));
    if (blk->magic != HEAP_MAGIC || blk->is_free) {
        panic("krealloc: invalid pointer %p", ptr);
    }

    size_t aligned = ALIGN16(new_size);
    if (aligned <= blk->size) {
        split_block(blk, aligned);
        spin_unlock(&g_heap_lock);
        return ptr;
    }

    void *new_ptr = kmalloc_locked(new_size);
    if (!new_ptr) {
        spin_unlock(&g_heap_lock);
        return NULL;
    }
    memcpy(new_ptr, ptr, blk->size);
    kfree_locked(ptr);
    spin_unlock(&g_heap_lock);
    return new_ptr;
}

void kfree(void *ptr) {
    if (!ptr) {
        return;
    }
    spin_lock(&g_heap_lock);
    kfree_locked(ptr);
    spin_unlock(&g_heap_lock);
}

void kmalloc_get_stats(struct kmalloc_stats *out) {
    if (!out) {
        return;
    }
    spin_lock(&g_heap_lock);
    memset(out, 0, sizeof(*out));
    out->alloc_count = g_alloc_count;
    out->free_count = g_free_count;

    struct heap_block *blk = g_head;
    while (blk) {
        out->block_count++;
        out->total_bytes += blk->size;
        if (blk->is_free) {
            out->free_bytes += blk->size;
        } else {
            out->used_bytes += blk->size;
        }
        blk = blk->next;
    }
    spin_unlock(&g_heap_lock);
}
