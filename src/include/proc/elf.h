#ifndef MYOS_PROC_ELF_H
#define MYOS_PROC_ELF_H

#include "mm/vmm.h"
#include "types.h"

struct elf_load_result {
    uintptr_t entry;
    uintptr_t brk_start;
};

int elf_load(pagetable_t pt, const uint8_t *elf_data, size_t elf_size,
             struct elf_load_result *out);

int elf_setup_user_stack(pagetable_t pt, int argc, char *const argv[],
                         uintptr_t *out_sp, uintptr_t *out_argv_uptr);

#endif /* MYOS_PROC_ELF_H */
