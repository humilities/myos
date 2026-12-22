#ifndef MYOS_MM_VMM_H
#define MYOS_MM_VMM_H

#include "mm/dtb.h"
#include "types.h"

typedef uint64_t pte_t;
typedef uint64_t *pagetable_t;

#define KERNEL_DIRECT_MAP_BASE 0xFFFFFFC000000000UL

/* Sv39 Page Table Entry flags */
#define PTE_V (1UL << 0) /* Valid */
#define PTE_R (1UL << 1) /* Readable */
#define PTE_W (1UL << 2) /* Writable */
#define PTE_X (1UL << 3) /* Executable */
#define PTE_U (1UL << 4) /* User-accessible */
#define PTE_G (1UL << 5) /* Global */
#define PTE_A (1UL << 6) /* Accessed */
#define PTE_D (1UL << 7) /* Dirty */

void vmm_init(const struct boot_mem_info *info);
pagetable_t vmm_kernel_pagetable(void);
void vmm_map_page(pagetable_t pt, uintptr_t va, uintptr_t pa, uint64_t flags);
void vmm_map_range(pagetable_t pt, uintptr_t va, uintptr_t pa, size_t size, uint64_t flags);
void vmm_unmap_page(pagetable_t pt, uintptr_t va);
uintptr_t vmm_translate(pagetable_t pt, uintptr_t va);
void vmm_flush_tlb_all(void);
void vmm_flush_tlb_page(uintptr_t va);

#endif /* MYOS_MM_VMM_H */
