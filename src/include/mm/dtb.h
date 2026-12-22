#ifndef MYOS_MM_DTB_H
#define MYOS_MM_DTB_H

#include "types.h"

#define MAX_BOOT_HARTS 8

struct boot_mem_info {
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t dtb_base;
    uint64_t dtb_size;
    uint64_t timebase_freq;
    uint32_t num_harts;
    uint64_t hart_ids[MAX_BOOT_HARTS];
    char isa_str[64];
    char model[64];
    bool valid;
};

void dtb_parse(uintptr_t dtb_addr, struct boot_mem_info *out);

#endif /* MYOS_MM_DTB_H */
