#include "mm/pmm.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "string.h"

extern char _kernel_end[];

static struct spinlock g_pmm_lock = SPINLOCK_INIT("pmm");

static uint8_t *g_bitmap = NULL;
static uint16_t *g_refcnt = NULL;
static uint64_t g_ram_base = 0;
static uint64_t g_ram_size = 0;
static uint64_t g_ram_end = 0;
static uint64_t g_usable_start = 0;
static uint64_t g_total_pages = 0;
static uint64_t g_free_pages = 0;

static inline bool bitmap_test(uint64_t idx) {
    return (g_bitmap[idx >> 3] & (uint8_t)(1U << (idx & 7U))) != 0;
}

static inline void bitmap_set(uint64_t idx) {
    g_bitmap[idx >> 3] |= (uint8_t)(1U << (idx & 7U));
}

static inline void bitmap_clear(uint64_t idx) {
    g_bitmap[idx >> 3] &= (uint8_t)~(1U << (idx & 7U));
}

static void mark_range_free(uintptr_t start, uintptr_t end) {
    uintptr_t cur = PAGE_ALIGN_UP(start);
    uintptr_t lim = PAGE_ALIGN_DOWN(end);

    if (cur < g_ram_base) {
        cur = g_ram_base;
    }
    if (lim > g_ram_end) {
        lim = g_ram_end;
    }

    for (uintptr_t addr = cur; addr < lim; addr += PAGE_SIZE) {
        uint64_t idx = (addr - g_ram_base) >> PAGE_SHIFT;
        if (bitmap_test(idx)) {
            bitmap_clear(idx);
            g_free_pages++;
        }
    }
}

static void mark_range_used(uintptr_t start, uintptr_t end) {
    uintptr_t cur = PAGE_ALIGN_DOWN(start);
    uintptr_t lim = PAGE_ALIGN_UP(end);

    if (cur < g_ram_base) {
        cur = g_ram_base;
    }
    if (lim > g_ram_end) {
        lim = g_ram_end;
    }

    for (uintptr_t addr = cur; addr < lim; addr += PAGE_SIZE) {
        uint64_t idx = (addr - g_ram_base) >> PAGE_SHIFT;
        if (!bitmap_test(idx)) {
            bitmap_set(idx);
            g_free_pages--;
        }
    }
}

void pmm_init(const struct boot_mem_info *info) {
    if (!info || info->ram_size < PAGE_SIZE) {
        panic("PMM: invalid memory info");
    }

    g_ram_base = PAGE_ALIGN_DOWN(info->ram_base);
    g_ram_end = PAGE_ALIGN_DOWN(info->ram_base + info->ram_size);
    g_ram_size = g_ram_end - g_ram_base;
    g_total_pages = g_ram_size >> PAGE_SHIFT;
    g_free_pages = 0;

    uintptr_t bitmap_phys = PAGE_ALIGN_UP((uintptr_t)_kernel_end);
    size_t bitmap_bytes = (size_t)((g_total_pages + 7ULL) >> 3);
    size_t bitmap_pages = PAGE_ALIGN_UP(bitmap_bytes) >> PAGE_SHIFT;

    uintptr_t refcnt_phys = bitmap_phys + bitmap_pages * PAGE_SIZE;
    size_t refcnt_bytes = (size_t)(g_total_pages * sizeof(uint16_t));
    size_t refcnt_pages = PAGE_ALIGN_UP(refcnt_bytes) >> PAGE_SHIFT;

    g_usable_start = refcnt_phys + refcnt_pages * PAGE_SIZE;

    if (g_usable_start >= g_ram_end) {
        panic("PMM: not enough RAM for frame bitmap and refcnt table");
    }

    g_bitmap = (uint8_t *)bitmap_phys;
    g_refcnt = (uint16_t *)refcnt_phys;
    /* Initially mark all physical frames as used/reserved with zero refcounts */
    memset(g_bitmap, 0xFF, bitmap_pages * PAGE_SIZE);
    memset(g_refcnt, 0, refcnt_pages * PAGE_SIZE);

    /* Release memory after kernel + bitmap */
    mark_range_free(g_usable_start, g_ram_end);

    /* Reserve DTB region so allocations never clobber it */
    if (info->dtb_size > 0) {
        mark_range_used((uintptr_t)info->dtb_base,
                        (uintptr_t)(info->dtb_base + info->dtb_size));
    }
}

void *pmm_alloc_pages(size_t count) {
    if (count == 0) {
        return NULL;
    }

    spin_lock(&g_pmm_lock);
    if (count > g_free_pages) {
        spin_unlock(&g_pmm_lock);
        return NULL;
    }

    uint64_t start_idx = (g_usable_start - g_ram_base) >> PAGE_SHIFT;
    uint64_t run_start = 0;
    size_t run_len = 0;

    for (uint64_t idx = start_idx; idx < g_total_pages; idx++) {
        if (!bitmap_test(idx)) {
            if (run_len == 0) {
                run_start = idx;
            }
            run_len++;
            if (run_len == count) {
                for (size_t i = 0; i < count; i++) {
                    bitmap_set(run_start + i);
                    g_refcnt[run_start + i] = 1U;
                }
                g_free_pages -= count;
                uintptr_t pa = g_ram_base + (run_start << PAGE_SHIFT);
                spin_unlock(&g_pmm_lock);
                memset((void *)pa, 0, count * PAGE_SIZE);
                return (void *)pa;
            }
        } else {
            run_len = 0;
        }
    }

    spin_unlock(&g_pmm_lock);
    return NULL;
}

void *pmm_alloc_page(void) {
    return pmm_alloc_pages(1);
}

void pmm_free_pages(void *pa, size_t count) {
    if (!pa || count == 0) {
        return;
    }

    uintptr_t addr = (uintptr_t)pa;
    spin_lock(&g_pmm_lock);
    if ((addr & (PAGE_SIZE - 1UL)) != 0) {
        panic("PMM: unaligned free address %p", pa);
    }
    if (count > (g_ram_end - g_usable_start) >> PAGE_SHIFT) {
        panic("PMM: invalid free count %lu at %p", (uint64_t)count, pa);
    }
    size_t bytes = count * PAGE_SIZE;
    if (addr < g_usable_start || addr > g_ram_end - bytes) {
        panic("PMM: out-of-range free %p (count=%lu)", pa, (uint64_t)count);
    }

    uint64_t start_idx = (addr - g_ram_base) >> PAGE_SHIFT;
    for (size_t i = 0; i < count; i++) {
        uint64_t idx = start_idx + i;
        if (!bitmap_test(idx) || g_refcnt[idx] == 0U) {
            panic("PMM: double free at %p (page +%lu)", pa, (uint64_t)i);
        }
        g_refcnt[idx]--;
        if (g_refcnt[idx] == 0U) {
            bitmap_clear(idx);
            g_free_pages++;
        }
    }
    spin_unlock(&g_pmm_lock);
}

void pmm_free_page(void *pa) {
    pmm_free_pages(pa, 1);
}

void pmm_page_ref_inc(void *pa) {
    if (!pa) {
        panic("PMM: ref_inc on NULL");
    }
    uintptr_t addr = (uintptr_t)pa;
    spin_lock(&g_pmm_lock);
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || addr < g_usable_start || addr >= g_ram_end) {
        panic("PMM: invalid ref_inc address %p", pa);
    }
    uint64_t idx = (addr - g_ram_base) >> PAGE_SHIFT;
    if (!bitmap_test(idx) || g_refcnt[idx] == 0U || g_refcnt[idx] == 0xFFFFU) {
        panic("PMM: bad ref_inc state at %p (cnt=%u)", pa, g_refcnt[idx]);
    }
    g_refcnt[idx]++;
    spin_unlock(&g_pmm_lock);
}

uint16_t pmm_page_ref_get(void *pa) {
    if (!pa) {
        return 0U;
    }
    uintptr_t addr = (uintptr_t)pa;
    spin_lock(&g_pmm_lock);
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || addr < g_usable_start || addr >= g_ram_end) {
        spin_unlock(&g_pmm_lock);
        return 0U;
    }
    uint64_t idx = (addr - g_ram_base) >> PAGE_SHIFT;
    uint16_t cnt = g_refcnt[idx];
    spin_unlock(&g_pmm_lock);
    return cnt;
}

void pmm_get_stats(struct pmm_stats *out) {
    if (!out) {
        return;
    }
    spin_lock(&g_pmm_lock);
    out->ram_base = g_ram_base;
    out->ram_size = g_ram_size;
    out->total_pages = g_total_pages;
    out->free_pages = g_free_pages;
    out->used_pages = g_total_pages - g_free_pages;
    spin_unlock(&g_pmm_lock);
}
