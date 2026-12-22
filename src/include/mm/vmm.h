#ifndef MYOS_MM_VMM_H
#define MYOS_MM_VMM_H

#include "mm/dtb.h"
#include "types.h"

typedef uint64_t pte_t;
typedef uint64_t *pagetable_t;

#define KERNEL_DIRECT_MAP_BASE 0xFFFFFFC000000000UL

/* User virtual address space layout (within L2 entries 0 and 1: < 2 GiB) */
#define USER_ADDR_MAX    0x000000007FFFFFFFUL
#define USER_MMAP_BASE   0x0000000040000000UL
#define USER_STACK_TOP      0x000000007F000000UL
#define USER_STACK_PAGES    4UL
#define USER_STACK_SIZE     (USER_STACK_PAGES * PAGE_SIZE)
#define USER_STACK_MAX_SIZE (1024UL * 1024UL)

/* Sv39 Page Table Entry flags */
#define PTE_V   (1UL << 0) /* Valid */
#define PTE_R   (1UL << 1) /* Readable */
#define PTE_W   (1UL << 2) /* Writable */
#define PTE_X   (1UL << 3) /* Executable */
#define PTE_U   (1UL << 4) /* User-accessible */
#define PTE_G   (1UL << 5) /* Global */
#define PTE_A   (1UL << 6) /* Accessed */
#define PTE_D   (1UL << 7) /* Dirty */
#define PTE_COW (1UL << 8) /* Software RSW: Copy-on-Write shared page */

void vmm_init(const struct boot_mem_info *info);
pagetable_t vmm_kernel_pagetable(void);
uint64_t vmm_make_satp(pagetable_t pt);
uint64_t vmm_kernel_satp(void);

pte_t *vmm_walk(pagetable_t pt, uintptr_t va, bool alloc);
void vmm_map_page(pagetable_t pt, uintptr_t va, uintptr_t pa, uint64_t flags);
void vmm_map_range(pagetable_t pt, uintptr_t va, uintptr_t pa, size_t size, uint64_t flags);
void vmm_unmap_page(pagetable_t pt, uintptr_t va);
uintptr_t vmm_translate(pagetable_t pt, uintptr_t va);
void vmm_flush_tlb_local_all(void);
void vmm_flush_tlb_all(void);
void vmm_flush_tlb_page(uintptr_t va);

/* Per-process user address spaces */
pagetable_t vmm_create_user_pagetable(void);
pagetable_t vmm_clone_user_pagetable(pagetable_t src);
void vmm_destroy_user_pagetable(pagetable_t pt);
int vmm_handle_cow_fault(pagetable_t pt, uintptr_t va);
int vmm_handle_user_page_fault(pagetable_t pt, uintptr_t va, bool is_store);
int vmm_mprotect(pagetable_t pt, uintptr_t addr, size_t len, uint64_t rwx_flags);

/* Safe user memory access helpers */
uintptr_t vmm_translate_user(pagetable_t pt, uintptr_t uva, bool need_write);
int copy_from_user(pagetable_t pt, void *kdst, uintptr_t usrc, size_t len);
int copy_to_user(pagetable_t pt, uintptr_t udst, const void *ksrc, size_t len);
int copy_str_from_user(pagetable_t pt, char *kdst, uintptr_t usrc, size_t max_len);

#endif /* MYOS_MM_VMM_H */
