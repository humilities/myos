#include "proc/elf.h"
#include "mm/pmm.h"
#include "string.h"

#define EI_CLASS    4
#define EI_DATA     5
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ET_EXEC     2
#define EM_RISCV    243
#define PT_LOAD     1

#define PF_X (1U << 0)
#define PF_W (1U << 1)
#define PF_R (1U << 2)

#define PTE2PA(pte) ((((uint64_t)(pte)) >> 10) << PAGE_SHIFT)

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

int elf_load(pagetable_t pt, const uint8_t *elf_data, size_t elf_size,
             struct elf_load_result *out) {
    if (!pt || !elf_data || !out || elf_size < sizeof(struct elf64_ehdr)) {
        return -1;
    }

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)elf_data;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L'  || eh->e_ident[3] != 'F') {
        return -1;
    }
    if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB) {
        return -1;
    }
    if (eh->e_type != ET_EXEC || eh->e_machine != EM_RISCV) {
        return -1;
    }
    if (eh->e_phentsize < sizeof(struct elf64_phdr) || eh->e_phnum == 0) {
        return -1;
    }
    if (eh->e_phoff > elf_size ||
        (size_t)eh->e_phnum * eh->e_phentsize > elf_size - eh->e_phoff) {
        return -1;
    }

    uintptr_t max_end = 0;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            (elf_data + eh->e_phoff + (size_t)i * eh->e_phentsize);

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz) {
            return -1;
        }
        if (ph->p_offset > elf_size || ph->p_filesz > elf_size - ph->p_offset) {
            return -1;
        }
        if (ph->p_vaddr < PAGE_SIZE || ph->p_vaddr > USER_MMAP_BASE ||
            ph->p_memsz > USER_MMAP_BASE - ph->p_vaddr) {
            return -1;
        }

        uint64_t seg_flags = PTE_U;
        if (ph->p_flags & PF_R) seg_flags |= PTE_R;
        if (ph->p_flags & PF_W) seg_flags |= PTE_W;
        if (ph->p_flags & PF_X) seg_flags |= PTE_X;

        uintptr_t seg_start = (uintptr_t)ph->p_vaddr;
        uintptr_t seg_file_end = seg_start + (size_t)ph->p_filesz;
        uintptr_t seg_end = seg_start + (size_t)ph->p_memsz;

        uintptr_t map_start = PAGE_ALIGN_DOWN(seg_start);
        uintptr_t map_end = PAGE_ALIGN_UP(seg_end);

        for (uintptr_t va = map_start; va < map_end; va += PAGE_SIZE) {
            pte_t *pte = vmm_walk(pt, va, true);
            if (!pte) {
                return -1;
            }

            uintptr_t pa;
            if (*pte & PTE_V) {
                /* Reuse page if an earlier PT_LOAD segment already mapped it */
                pa = (uintptr_t)PTE2PA(*pte);
                uint64_t merged = (*pte & (PTE_R | PTE_W | PTE_X | PTE_U)) | seg_flags;
                vmm_map_page(pt, va, pa, merged);
            } else {
                void *page = pmm_alloc_page();
                if (!page) {
                    return -1;
                }
                pa = (uintptr_t)page;
                vmm_map_page(pt, va, pa, seg_flags);
            }

            uintptr_t copy_lo = (va > seg_start) ? va : seg_start;
            uintptr_t copy_hi = ((va + PAGE_SIZE) < seg_file_end) ? (va + PAGE_SIZE) : seg_file_end;
            if (copy_lo < copy_hi) {
                size_t file_off = (size_t)ph->p_offset + (copy_lo - seg_start);
                size_t page_off = copy_lo - va;
                memcpy((void *)(pa + page_off), elf_data + file_off, copy_hi - copy_lo);
            }
        }

        if (seg_end > max_end) {
            max_end = seg_end;
        }
    }

    if (max_end == 0) {
        return -1;
    }

    out->entry = (uintptr_t)eh->e_entry;
    out->brk_start = PAGE_ALIGN_UP(max_end);
    return 0;
}

int elf_setup_user_stack(pagetable_t pt, int argc, char *const argv[],
                         uintptr_t *out_sp, uintptr_t *out_argv_uptr) {
    if (!pt || !out_sp || !out_argv_uptr || argc < 0 || argc > 32) {
        return -1;
    }

    uintptr_t stack_base = USER_STACK_TOP - USER_STACK_SIZE;
    for (uintptr_t va = stack_base; va < USER_STACK_TOP; va += PAGE_SIZE) {
        void *page = pmm_alloc_page();
        if (!page) {
            return -1;
        }
        vmm_map_page(pt, va, (uintptr_t)page, PTE_U | PTE_R | PTE_W);
    }

    uintptr_t sp = USER_STACK_TOP;
    uintptr_t argv_uptrs[33];

    for (int i = argc - 1; i >= 0; i--) {
        const char *s = argv[i] ? argv[i] : "";
        size_t len = strlen(s) + 1;
        if (sp - stack_base < len) {
            return -1;
        }
        sp -= len;
        if (copy_to_user(pt, sp, s, len) != 0) {
            return -1;
        }
        argv_uptrs[i] = sp;
    }
    argv_uptrs[argc] = 0;

    sp &= ~0xFUL;
    size_t ptrs_bytes = (size_t)(argc + 1) * sizeof(uint64_t);
    if (sp - stack_base < ptrs_bytes + 16) {
        return -1;
    }
    sp -= ptrs_bytes;
    uintptr_t argv_uptr = sp;
    if (copy_to_user(pt, argv_uptr, argv_uptrs, ptrs_bytes) != 0) {
        return -1;
    }

    /* Keep stack 16-byte aligned and place argc below argv (Linux ABI style) */
    sp &= ~0xFUL;
    sp -= 16;
    uint64_t argc64 = (uint64_t)argc;
    if (copy_to_user(pt, sp, &argc64, sizeof(argc64)) != 0) {
        return -1;
    }

    *out_sp = sp;
    *out_argv_uptr = argv_uptr;
    return 0;
}
