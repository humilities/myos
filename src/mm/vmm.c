#include "mm/vmm.h"
#include "arch/riscv64/csr.h"
#include "drivers/plic.h"
#include "drivers/uart.h"
#include "kprintf.h"
#include "mm/pmm.h"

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

static pte_t *walk(pagetable_t pt, uintptr_t va, bool alloc) {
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

void vmm_flush_tlb_all(void) {
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
}

void vmm_flush_tlb_page(uintptr_t va) {
    __asm__ volatile("sfence.vma %0, zero" :: "r"(va) : "memory");
}

pagetable_t vmm_kernel_pagetable(void) {
    return g_kernel_pgtbl;
}

void vmm_map_page(pagetable_t pt, uintptr_t va, uintptr_t pa, uint64_t flags) {
    if (!pt) {
        panic("VMM: null page table");
    }
    if ((va & (PAGE_SIZE - 1UL)) != 0 || (pa & (PAGE_SIZE - 1UL)) != 0) {
        panic("VMM: unaligned mapping va=0x%016lx pa=0x%016lx",
              (uint64_t)va, (uint64_t)pa);
    }

    pte_t *pte = walk(pt, va, true);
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
    pte_t *pte = walk(pt, PAGE_ALIGN_DOWN(va), false);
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

    /* 3. Identity-map MMIO peripherals (UART0 and PLIC) */
    vmm_map_range(g_kernel_pgtbl, UART0_BASE, UART0_BASE, PAGE_SIZE, PTE_R | PTE_W);
    vmm_map_range(g_kernel_pgtbl, PLIC_BASE, PLIC_BASE, 0x00400000UL, PTE_R | PTE_W);

    /* 4. Activate Sv39 paging */
    vmm_flush_tlb_all();
    csr_write(satp, SATP_MODE_SV39 | ((uintptr_t)g_kernel_pgtbl >> PAGE_SHIFT));
    vmm_flush_tlb_all();
}
