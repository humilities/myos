#include "mm/vmm.h"
#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "drivers/plic.h"
#include "drivers/uart.h"
#include "kprintf.h"
#include "mm/pmm.h"
#include "string.h"

extern char _kernel_start[];
extern char _text_start[];
extern char _text_end[];
extern char _rodata_start[];
extern char _rodata_end[];

#define PA2PTE(pa)       ((((uint64_t)(pa)) >> PAGE_SHIFT) << 10)
#define PTE2PA(pte)      ((((uint64_t)(pte)) >> 10) << PAGE_SHIFT)
#define VPN(va, level)   ((((uint64_t)(va)) >> (PAGE_SHIFT + 9U * (level))) & 0x1FFUL)

static pagetable_t g_kernel_pgtbl = NULL;

static inline bool va_is_canonical(uintptr_t va) {
    uint64_t top = (uint64_t)va >> 38;
    return (top == 0ULL) || (top == 0x3FFFFFFULL);
}

/* Kernel MMIO L1 entries shared inside L2[0] (PLIC 0x0C000000..0x0C3FFFFF, UART0 0x10000000) */
static inline bool is_shared_l1_idx(int l2_idx, int l1_idx) {
    return (l2_idx == 0) && (l1_idx == 0x60 || l1_idx == 0x61 || l1_idx == 0x80);
}

pte_t *vmm_walk(pagetable_t pt, uintptr_t va, bool alloc) {
    if (!va_is_canonical(va)) {
        panic("VMM: non-canonical Sv39 address 0x%016lx", (uint64_t)va);
    }

    for (int level = 2; level > 0; level--) {
        pte_t *pte = &pt[VPN(va, (unsigned int)level)];
        if (*pte & PTE_V) {
            if (*pte & (PTE_R | PTE_W | PTE_X)) {
                panic("VMM: unexpected leaf PTE at level %d for va=0x%016lx",
                      level, (uint64_t)va);
            }
            pt = (pagetable_t)PTE2PA(*pte);
        } else {
            if (!alloc) {
                return NULL;
            }
            pagetable_t child = (pagetable_t)pmm_alloc_page();
            if (!child) {
                panic("VMM: out of physical pages while allocating page table");
            }
            *pte = PA2PTE(child) | PTE_V;
            pt = child;
        }
    }

    return &pt[VPN(va, 0U)];
}

void vmm_flush_tlb_local_all(void) {
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
}

void vmm_flush_tlb_all(void) {
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
    smp_tlb_shootdown_all();
}

void vmm_flush_tlb_page(uintptr_t va) {
    __asm__ volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
    smp_tlb_shootdown_page(va);
}

pagetable_t vmm_kernel_pagetable(void) {
    return g_kernel_pgtbl;
}

uint64_t vmm_make_satp(pagetable_t pt) {
    return SATP_MODE_SV39 | ((uintptr_t)pt >> PAGE_SHIFT);
}

uint64_t vmm_kernel_satp(void) {
    return vmm_make_satp(g_kernel_pgtbl);
}

void vmm_map_page(pagetable_t pt, uintptr_t va, uintptr_t pa, uint64_t flags) {
    if (!pt) {
        panic("VMM: null page table");
    }
    if ((va & (PAGE_SIZE - 1UL)) != 0 || (pa & (PAGE_SIZE - 1UL)) != 0) {
        panic("VMM: unaligned mapping va=0x%016lx pa=0x%016lx",
              (uint64_t)va, (uint64_t)pa);
    }

    pte_t *pte = vmm_walk(pt, va, true);
    /* Pre-set A (and D when writable) for cores without hardware A/D updates */
    uint64_t ad_flags = PTE_A | ((flags & PTE_W) ? PTE_D : 0UL);
    *pte = PA2PTE(pa) | flags | ad_flags | PTE_V;
}

void vmm_map_range(pagetable_t pt, uintptr_t va, uintptr_t pa, size_t size, uint64_t flags) {
    if (size == 0) {
        return;
    }

    uintptr_t cur_va = PAGE_ALIGN_DOWN(va);
    uintptr_t cur_pa = PAGE_ALIGN_DOWN(pa);
    uintptr_t end_va = PAGE_ALIGN_UP(va + size);

    for (; cur_va < end_va; cur_va += PAGE_SIZE, cur_pa += PAGE_SIZE) {
        vmm_map_page(pt, cur_va, cur_pa, flags);
    }
}

void vmm_unmap_page(pagetable_t pt, uintptr_t va) {
    if (!pt) {
        return;
    }
    pte_t *pte = vmm_walk(pt, PAGE_ALIGN_DOWN(va), false);
    if (!pte || (*pte & PTE_V) == 0) {
        return;
    }
    *pte = 0ULL;
    vmm_flush_tlb_page(PAGE_ALIGN_DOWN(va));
}

uintptr_t vmm_translate(pagetable_t pt, uintptr_t va) {
    if (!pt || !va_is_canonical(va)) {
        return 0;
    }

    for (int level = 2; level >= 0; level--) {
        pte_t pte = pt[VPN(va, (unsigned int)level)];
        if ((pte & PTE_V) == 0) {
            return 0;
        }
        if (pte & (PTE_R | PTE_W | PTE_X)) {
            uint64_t offset_mask = (1UL << (PAGE_SHIFT + 9U * (unsigned int)level)) - 1UL;
            return (uintptr_t)((PTE2PA(pte) & ~offset_mask) | (va & offset_mask));
        }
        pt = (pagetable_t)PTE2PA(pte);
    }

    return 0;
}

pagetable_t vmm_create_user_pagetable(void) {
    pagetable_t pt = (pagetable_t)pmm_alloc_page();
    if (!pt) {
        return NULL;
    }

    /* Share kernel identity map, high-half direct map, and everything >= 2 GiB */
    for (int i = 2; i < 512; i++) {
        pt[i] = g_kernel_pgtbl[i];
    }

    /* Allocate a fresh L1 table for L2[0] and share only the 3 MMIO L1 entries */
    pagetable_t user_l1 = (pagetable_t)pmm_alloc_page();
    if (!user_l1) {
        pmm_free_page(pt);
        return NULL;
    }
    pagetable_t kern_l1 = (pagetable_t)PTE2PA(g_kernel_pgtbl[0]);
    user_l1[0x60] = kern_l1[0x60]; /* PLIC 0x0C000000..0x0C1FFFFF */
    user_l1[0x61] = kern_l1[0x61]; /* PLIC 0x0C200000..0x0C3FFFFF */
    user_l1[0x80] = kern_l1[0x80]; /* UART0 0x10000000..0x101FFFFF */
    pt[0] = PA2PTE(user_l1) | PTE_V;

    return pt;
}

pagetable_t vmm_clone_user_pagetable(pagetable_t src) {
    if (!src) {
        return NULL;
    }

    pagetable_t dst = vmm_create_user_pagetable();
    if (!dst) {
        return NULL;
    }

    for (int l2 = 0; l2 < 2; l2++) {
        if (!(src[l2] & PTE_V)) {
            continue;
        }
        pagetable_t src_l1 = (pagetable_t)PTE2PA(src[l2]);
        for (int l1 = 0; l1 < 512; l1++) {
            if (is_shared_l1_idx(l2, l1)) {
                continue;
            }
            if (!(src_l1[l1] & PTE_V)) {
                continue;
            }
            pagetable_t src_l0 = (pagetable_t)PTE2PA(src_l1[l1]);
            for (int l0 = 0; l0 < 512; l0++) {
                pte_t *src_pte = &src_l0[l0];
                pte_t pte = *src_pte;
                if ((pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U)) {
                    continue;
                }
                uintptr_t va = ((uintptr_t)l2 << 30) | ((uintptr_t)l1 << 21) | ((uintptr_t)l0 << 12);
                uintptr_t pa = (uintptr_t)PTE2PA(pte);
                uint64_t flags = pte & (PTE_R | PTE_W | PTE_X | PTE_U | PTE_G | PTE_A | PTE_D | PTE_COW);

                /* Copy-on-Write: share physical page read-only, downgrade writable to CoW */
                if (flags & PTE_W) {
                    flags = (flags & ~PTE_W) | PTE_COW;
                    *src_pte = PA2PTE(pa) | flags | PTE_V;
                    vmm_flush_tlb_page(va);
                }

                pmm_page_ref_inc((void *)pa);
                vmm_map_page(dst, va, pa, flags);
            }
        }
    }

    return dst;
}

int vmm_handle_cow_fault(pagetable_t pt, uintptr_t va) {
    if (!pt || !va_is_canonical(va) || va > USER_ADDR_MAX) {
        return -1;
    }

    uintptr_t page_va = PAGE_ALIGN_DOWN(va);
    pte_t *pte = vmm_walk(pt, page_va, false);
    if (!pte) {
        return -1;
    }
    pte_t val = *pte;
    if ((val & (PTE_V | PTE_U | PTE_COW)) != (PTE_V | PTE_U | PTE_COW)) {
        return -1;
    }

    uintptr_t old_pa = (uintptr_t)PTE2PA(val);
    uint64_t base_flags = val & (PTE_R | PTE_X | PTE_U | PTE_G);

    if (pmm_page_ref_get((void *)old_pa) == 1U) {
        /* Sole owner: promote back to writable in-place */
        *pte = PA2PTE(old_pa) | base_flags | PTE_W | PTE_A | PTE_D | PTE_V;
        vmm_flush_tlb_page(page_va);
        return 0;
    }

    void *new_pa = pmm_alloc_page();
    if (!new_pa) {
        return -1;
    }
    memcpy(new_pa, (const void *)old_pa, PAGE_SIZE);
    *pte = PA2PTE(new_pa) | base_flags | PTE_W | PTE_A | PTE_D | PTE_V;
    pmm_free_page((void *)old_pa);
    vmm_flush_tlb_page(page_va);
    return 0;
}

int vmm_handle_user_page_fault(pagetable_t pt, uintptr_t va, bool is_store) {
    if (!pt || !va_is_canonical(va) || va > USER_ADDR_MAX) {
        return -1;
    }

    if (is_store && vmm_handle_cow_fault(pt, va) == 0) {
        return 0;
    }

    /* Demand-grow user stack down to USER_STACK_TOP - USER_STACK_MAX_SIZE */
    if (va >= USER_STACK_TOP - USER_STACK_MAX_SIZE && va < USER_STACK_TOP) {
        uintptr_t page_va = PAGE_ALIGN_DOWN(va);
        pte_t *pte = vmm_walk(pt, page_va, true);
        if (pte && (*pte & PTE_V) == 0) {
            void *page = pmm_alloc_page();
            if (!page) {
                return -1;
            }
            vmm_map_page(pt, page_va, (uintptr_t)page, PTE_U | PTE_R | PTE_W);
            vmm_flush_tlb_page(page_va);
            return 0;
        }
    }

    return -1;
}

int vmm_mprotect(pagetable_t pt, uintptr_t addr, size_t len, uint64_t rwx_flags) {
    if (!pt || len == 0 || (addr & (PAGE_SIZE - 1UL)) != 0 || addr > USER_ADDR_MAX) {
        return -1;
    }
    uintptr_t end = PAGE_ALIGN_UP(addr + len);
    if (end < addr || end > USER_ADDR_MAX + 1UL) {
        return -1;
    }

    for (uintptr_t va = addr; va < end; va += PAGE_SIZE) {
        pte_t *pte = vmm_walk(pt, va, false);
        if (!pte || (*pte & (PTE_V | PTE_U)) != (PTE_V | PTE_U)) {
            continue;
        }
        uint64_t val = *pte;
        uint64_t keep = val & (PTE_V | PTE_U | PTE_G | PTE_A | PTE_D);
        uint64_t new_rwx = rwx_flags & (PTE_R | PTE_X);

        if (rwx_flags & PTE_W) {
            if (val & PTE_COW) {
                /* Preserve CoW until an actual write triggers a private copy */
                keep |= PTE_COW;
            } else {
                new_rwx |= PTE_W | PTE_D;
            }
        }
        *pte = PA2PTE(PTE2PA(val)) | keep | new_rwx;
        vmm_flush_tlb_page(va);
    }
    return 0;
}

void vmm_destroy_user_pagetable(pagetable_t pt) {
    if (!pt || pt == g_kernel_pgtbl) {
        return;
    }

    for (int l2 = 0; l2 < 2; l2++) {
        if (!(pt[l2] & PTE_V)) {
            continue;
        }
        pagetable_t l1_tbl = (pagetable_t)PTE2PA(pt[l2]);
        for (int l1 = 0; l1 < 512; l1++) {
            if (is_shared_l1_idx(l2, l1)) {
                continue;
            }
            if (!(l1_tbl[l1] & PTE_V)) {
                continue;
            }
            pagetable_t l0_tbl = (pagetable_t)PTE2PA(l1_tbl[l1]);
            for (int l0 = 0; l0 < 512; l0++) {
                pte_t pte = l0_tbl[l0];
                if ((pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                    pmm_free_page((void *)PTE2PA(pte));
                }
            }
            pmm_free_page(l0_tbl);
        }
        pmm_free_page(l1_tbl);
    }

    pmm_free_page(pt);
}

uintptr_t vmm_translate_user(pagetable_t pt, uintptr_t uva, bool need_write) {
    if (!pt || !va_is_canonical(uva) || uva > USER_ADDR_MAX) {
        return 0;
    }

    pte_t *pte = vmm_walk(pt, uva, false);
    if (!pte) {
        return 0;
    }
    uint64_t val = *pte;
    if ((val & (PTE_V | PTE_U | PTE_R)) != (PTE_V | PTE_U | PTE_R)) {
        return 0;
    }
    if (need_write && !(val & PTE_W)) {
        return 0;
    }
    return (uintptr_t)(PTE2PA(val) | (uva & (PAGE_SIZE - 1UL)));
}

int copy_from_user(pagetable_t pt, void *kdst, uintptr_t usrc, size_t len) {
    uint8_t *dst = (uint8_t *)kdst;
    size_t done = 0;

    while (done < len) {
        uintptr_t uva = usrc + done;
        if (uva < usrc || uva > USER_ADDR_MAX) {
            return -1;
        }
        uintptr_t pa = vmm_translate_user(pt, uva, false);
        if (!pa) {
            return -1;
        }
        size_t chunk = PAGE_SIZE - (uva & (PAGE_SIZE - 1UL));
        if (chunk > len - done) {
            chunk = len - done;
        }
        memcpy(dst + done, (const void *)pa, chunk);
        done += chunk;
    }

    return 0;
}

int copy_to_user(pagetable_t pt, uintptr_t udst, const void *ksrc, size_t len) {
    const uint8_t *src = (const uint8_t *)ksrc;
    size_t done = 0;

    while (done < len) {
        uintptr_t uva = udst + done;
        if (uva < udst || uva > USER_ADDR_MAX) {
            return -1;
        }
        uintptr_t pa = vmm_translate_user(pt, uva, true);
        if (!pa) {
            if (vmm_handle_user_page_fault(pt, uva, true) != 0) {
                return -1;
            }
            pa = vmm_translate_user(pt, uva, true);
            if (!pa) {
                return -1;
            }
        }
        size_t chunk = PAGE_SIZE - (uva & (PAGE_SIZE - 1UL));
        if (chunk > len - done) {
            chunk = len - done;
        }
        memcpy((void *)pa, src + done, chunk);
        done += chunk;
    }

    return 0;
}

int copy_str_from_user(pagetable_t pt, char *kdst, uintptr_t usrc, size_t max_len) {
    if (!kdst || max_len == 0) {
        return -1;
    }

    for (size_t i = 0; i < max_len; i++) {
        uintptr_t uva = usrc + i;
        if (uva < usrc || uva > USER_ADDR_MAX) {
            return -1;
        }
        uintptr_t pa = vmm_translate_user(pt, uva, false);
        if (!pa) {
            return -1;
        }
        char c = *(const char *)pa;
        kdst[i] = c;
        if (c == '\0') {
            return 0;
        }
    }

    kdst[max_len - 1] = '\0';
    return -1;
}

void vmm_init(const struct boot_mem_info *info) {
    if (!info || info->ram_size < PAGE_SIZE) {
        panic("VMM: invalid memory info");
    }

    g_kernel_pgtbl = (pagetable_t)pmm_alloc_page();
    if (!g_kernel_pgtbl) {
        panic("VMM: failed to allocate root page table");
    }

    uintptr_t ram_end = PAGE_ALIGN_DOWN(info->ram_base + info->ram_size);
    uintptr_t text_start = (uintptr_t)_text_start;
    uintptr_t text_end = (uintptr_t)_text_end;
    uintptr_t rodata_start = (uintptr_t)_rodata_start;
    uintptr_t rodata_end = (uintptr_t)_rodata_end;
    uintptr_t kernel_start = (uintptr_t)_kernel_start;

    /* 1. Identity-map kernel with strict W^X permissions (excludes OpenSBI region) */
    if (text_end > text_start) {
        vmm_map_range(g_kernel_pgtbl, text_start, text_start,
                      text_end - text_start, PTE_R | PTE_X);
    }
    if (rodata_end > rodata_start) {
        vmm_map_range(g_kernel_pgtbl, rodata_start, rodata_start,
                      rodata_end - rodata_start, PTE_R);
    }
    if (ram_end > rodata_end) {
        vmm_map_range(g_kernel_pgtbl, rodata_end, rodata_end,
                      ram_end - rodata_end, PTE_R | PTE_W);
    }

    /* 2. High-half direct map of accessible physical RAM */
    if (ram_end > kernel_start) {
        vmm_map_range(g_kernel_pgtbl,
                      KERNEL_DIRECT_MAP_BASE + kernel_start,
                      kernel_start,
                      ram_end - kernel_start,
                      PTE_R | PTE_W);
    }

    /* 3. Identity-map MMIO peripherals (UART0, VirtIO-MMIO slots 0..7, and PLIC) */
    vmm_map_range(g_kernel_pgtbl, UART0_BASE, UART0_BASE, PAGE_SIZE, PTE_R | PTE_W);
    vmm_map_range(g_kernel_pgtbl, 0x10001000UL, 0x10001000UL, 8UL * PAGE_SIZE, PTE_R | PTE_W);
    vmm_map_range(g_kernel_pgtbl, PLIC_BASE, PLIC_BASE, 0x00400000UL, PTE_R | PTE_W);

    /* 4. Activate Sv39 paging */
    vmm_flush_tlb_all();
    csr_write(satp, vmm_make_satp(g_kernel_pgtbl));
    vmm_flush_tlb_all();
}
