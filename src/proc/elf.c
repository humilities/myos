#include "proc/elf.h"
#include "arch/riscv64/csr.h"
#include "drivers/plic.h"
#include "mm/pmm.h"
#include "string.h"

#define EI_CLASS    4
#define EI_DATA     5
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ET_EXEC     2
#define ET_DYN      3
#define EM_RISCV    243
#define PT_LOAD     1
#define PT_INTERP   3

#define PF_X (1U << 0)
#define PF_W (1U << 1)
#define PF_R (1U << 2)

#define ET_DYN_LOAD_BIAS 0x00100000UL
#define ELF_MAX_VADDR    PLIC_BASE /* 0x0C000000: ~192 MiB user code/data/brk room */

/* Linux auxiliary vector (auxv) types */
#define AT_NULL   0UL
#define AT_PHDR   3UL
#define AT_PHENT  4UL
#define AT_PHNUM  5UL
#define AT_PAGESZ 6UL
#define AT_BASE   7UL
#define AT_FLAGS  8UL
#define AT_ENTRY  9UL
#define AT_UID    11UL
#define AT_EUID   12UL
#define AT_GID    13UL
#define AT_EGID   14UL
#define AT_HWCAP  16UL
#define AT_CLKTCK 17UL
#define AT_SECURE 23UL
#define AT_RANDOM 25UL
#define AT_EXECFN 31UL

#define RV64GC_HWCAP 0x112dUL /* I | M | A | F | D | C */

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

struct auxv_entry {
    uint64_t type;
    uint64_t val;
};

static void fill_random16(uint8_t out[16]) {
    uint64_t x = rdtime() ^ 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 2; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        memcpy(out + (size_t)i * 8, &x, 8);
    }
}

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
    if ((eh->e_type != ET_EXEC && eh->e_type != ET_DYN) || eh->e_machine != EM_RISCV) {
        return -1;
    }
    if (eh->e_phentsize < sizeof(struct elf64_phdr) || eh->e_phnum == 0) {
        return -1;
    }
    if (eh->e_phoff > elf_size ||
        (size_t)eh->e_phnum * eh->e_phentsize > elf_size - eh->e_phoff) {
        return -1;
    }

    /* Reject dynamically linked binaries requiring an external PT_INTERP */
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            (elf_data + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type == PT_INTERP) {
            return -1;
        }
    }

    uintptr_t load_bias = (eh->e_type == ET_DYN) ? ET_DYN_LOAD_BIAS : 0UL;
    uintptr_t max_end = 0;
    uintptr_t phdr_vaddr = load_bias + (uintptr_t)eh->e_phoff;
    bool phdr_found = false;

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

        uintptr_t seg_start = load_bias + (uintptr_t)ph->p_vaddr;
        if (seg_start < PAGE_SIZE || seg_start >= ELF_MAX_VADDR ||
            ph->p_memsz > ELF_MAX_VADDR - seg_start) {
            return -1;
        }

        if (!phdr_found && eh->e_phoff >= ph->p_offset &&
            eh->e_phoff < ph->p_offset + ph->p_filesz) {
            phdr_vaddr = seg_start + (uintptr_t)(eh->e_phoff - ph->p_offset);
            phdr_found = true;
        }

        uint64_t seg_flags = PTE_U;
        if (ph->p_flags & PF_R) seg_flags |= PTE_R;
        if (ph->p_flags & PF_W) seg_flags |= PTE_W;
        if (ph->p_flags & PF_X) seg_flags |= PTE_X;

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

    out->entry = load_bias + (uintptr_t)eh->e_entry;
    out->brk_start = PAGE_ALIGN_UP(max_end);
    out->phdr_vaddr = phdr_vaddr;
    out->phent = eh->e_phentsize;
    out->phnum = eh->e_phnum;
    return 0;
}

int elf_setup_user_stack(pagetable_t pt, int argc, char *const argv[],
                         int envc, char *const envp[],
                         const struct elf_load_result *res,
                         const char *exec_path,
                         uintptr_t *out_sp, uintptr_t *out_argv_uptr) {
    static const char *const default_env[] = {
        "PATH=/bin:/usr/bin",
        "HOME=/",
        "TERM=vt100",
    };

    if (!pt || !res || !out_sp || !out_argv_uptr || argc < 0 || argc > 32 || envc < 0 || envc > 32) {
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

    /* 1. 16 random bytes for AT_RANDOM (musl/glibc stack canary seed) */
    uint8_t rand_bytes[16];
    fill_random16(rand_bytes);
    sp -= 16;
    uintptr_t at_random_uptr = sp;
    if (copy_to_user(pt, at_random_uptr, rand_bytes, sizeof(rand_bytes)) != 0) {
        return -1;
    }

    /* 2. AT_EXECFN string */
    const char *efn = exec_path ? exec_path : "";
    size_t efn_len = strlen(efn) + 1;
    if (sp - stack_base < efn_len) {
        return -1;
    }
    sp -= efn_len;
    uintptr_t at_execfn_uptr = sp;
    if (copy_to_user(pt, at_execfn_uptr, efn, efn_len) != 0) {
        return -1;
    }

    /* 3. Environment strings */
    int eff_envc = envc;
    char *const *eff_envp = envp;
    if (eff_envc == 0) {
        eff_envc = (int)(sizeof(default_env) / sizeof(default_env[0]));
        eff_envp = (char *const *)default_env;
    }

    uint64_t envp_uptrs[33];
    for (int i = eff_envc - 1; i >= 0; i--) {
        const char *s = eff_envp[i] ? eff_envp[i] : "";
        size_t len = strlen(s) + 1;
        if (sp - stack_base < len) {
            return -1;
        }
        sp -= len;
        if (copy_to_user(pt, sp, s, len) != 0) {
            return -1;
        }
        envp_uptrs[i] = (uint64_t)sp;
    }
    envp_uptrs[eff_envc] = 0ULL;

    /* 4. Argument strings */
    uint64_t argv_uptrs[33];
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
        argv_uptrs[i] = (uint64_t)sp;
    }
    argv_uptrs[argc] = 0ULL;

    /* 5. Linux RISC-V64 auxiliary vector (auxv) */
    struct auxv_entry auxv[] = {
        { AT_PHDR,   (uint64_t)res->phdr_vaddr },
        { AT_PHENT,  (uint64_t)res->phent },
        { AT_PHNUM,  (uint64_t)res->phnum },
        { AT_PAGESZ, (uint64_t)PAGE_SIZE },
        { AT_BASE,   0ULL },
        { AT_FLAGS,  0ULL },
        { AT_ENTRY,  (uint64_t)res->entry },
        { AT_UID,    0ULL },
        { AT_EUID,   0ULL },
        { AT_GID,    0ULL },
        { AT_EGID,   0ULL },
        { AT_HWCAP,  RV64GC_HWCAP },
        { AT_CLKTCK, 100ULL },
        { AT_SECURE, 0ULL },
        { AT_RANDOM, (uint64_t)at_random_uptr },
        { AT_EXECFN, (uint64_t)at_execfn_uptr },
        { AT_NULL,   0ULL },
    };
    const size_t auxv_count = sizeof(auxv) / sizeof(auxv[0]);

    /* Compute final 16-byte-aligned sp holding [argc, argv[], NULL, envp[], NULL, auxv[]] */
    size_t total_bytes = sizeof(uint64_t) +
                         (size_t)(argc + 1) * sizeof(uint64_t) +
                         (size_t)(eff_envc + 1) * sizeof(uint64_t) +
                         auxv_count * sizeof(struct auxv_entry);
    if (sp - stack_base < total_bytes + 16) {
        return -1;
    }

    sp = (sp - total_bytes) & ~0xFUL;
    uintptr_t cursor = sp;

    uint64_t argc64 = (uint64_t)argc;
    if (copy_to_user(pt, cursor, &argc64, sizeof(argc64)) != 0) {
        return -1;
    }
    cursor += sizeof(uint64_t);

    uintptr_t argv_uptr = cursor;
    size_t argv_bytes = (size_t)(argc + 1) * sizeof(uint64_t);
    if (copy_to_user(pt, cursor, argv_uptrs, argv_bytes) != 0) {
        return -1;
    }
    cursor += argv_bytes;

    size_t envp_bytes = (size_t)(eff_envc + 1) * sizeof(uint64_t);
    if (copy_to_user(pt, cursor, envp_uptrs, envp_bytes) != 0) {
        return -1;
    }
    cursor += envp_bytes;

    if (copy_to_user(pt, cursor, auxv, sizeof(auxv)) != 0) {
        return -1;
    }

    *out_sp = sp;
    *out_argv_uptr = argv_uptr;
    return 0;
}
