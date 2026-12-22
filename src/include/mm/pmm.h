#ifndef MYOS_MM_PMM_H
#define MYOS_MM_PMM_H

#include "mm/dtb.h"
#include "types.h"

#define PAGE_SIZE       4096UL
#define PAGE_SHIFT      12U
#define PAGE_ALIGN_UP(x)   (((uintptr_t)(x) + PAGE_SIZE - 1UL) & ~(PAGE_SIZE - 1UL))
#define PAGE_ALIGN_DOWN(x) ((uintptr_t)(x) & ~(PAGE_SIZE - 1UL))

struct pmm_stats {
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t total_pages;
    uint64_t used_pages;
    uint64_t free_pages;
};

void pmm_init(const struct boot_mem_info *info);
void *pmm_alloc_page(void);
void *pmm_alloc_pages(size_t count);
void pmm_free_page(void *pa);
void pmm_free_pages(void *pa, size_t count);
void pmm_page_ref_inc(void *pa);
uint16_t pmm_page_ref_get(void *pa);
void pmm_get_stats(struct pmm_stats *out);

#endif /* MYOS_MM_PMM_H */
