#include "mm/dtb.h"
#include "string.h"

#define FDT_MAGIC      0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_NOP        4U
#define FDT_END        9U

#define DEFAULT_RAM_BASE      0x80000000UL
#define DEFAULT_RAM_SIZE      (128UL * 1024UL * 1024UL)
#define DEFAULT_TIMEBASE_FREQ 10000000UL

struct fdt_header {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
};

static uint32_t be32_to_cpu(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells) {
    if (cells == 1U) {
        return (uint64_t)be32_to_cpu(p);
    }
    if (cells == 2U) {
        uint64_t hi = (uint64_t)be32_to_cpu(p);
        uint64_t lo = (uint64_t)be32_to_cpu(p + 4);
        return (hi << 32) | lo;
    }
    return 0ULL;
}

static size_t align4(size_t off) {
    return (off + 3U) & ~3U;
}

static void set_defaults(uintptr_t dtb_addr, struct boot_mem_info *out) {
    memset(out, 0, sizeof(*out));
    out->ram_base = DEFAULT_RAM_BASE;
    out->ram_size = DEFAULT_RAM_SIZE;
    out->dtb_base = (uint64_t)dtb_addr;
    out->dtb_size = 0;
    out->timebase_freq = DEFAULT_TIMEBASE_FREQ;
    out->num_harts = 1U;
    out->hart_ids[0] = 0ULL;
    strncpy(out->isa_str, "rv64imafdc", sizeof(out->isa_str) - 1);
    strncpy(out->model, "unknown", sizeof(out->model) - 1);
    out->valid = false;
}

static void add_hart_id(struct boot_mem_info *out, uint64_t hartid) {
    for (uint32_t i = 0; i < out->num_harts; i++) {
        if (out->hart_ids[i] == hartid) {
            return;
        }
    }
    if (out->num_harts < MAX_BOOT_HARTS) {
        out->hart_ids[out->num_harts++] = hartid;
    }
}

void dtb_parse(uintptr_t dtb_addr, struct boot_mem_info *out) {
    set_defaults(dtb_addr, out);

    if (dtb_addr == 0) {
        return;
    }

    const uint8_t *base = (const uint8_t *)dtb_addr;
    uint32_t magic = be32_to_cpu(base + offsetof(struct fdt_header, magic));
    if (magic != FDT_MAGIC) {
        return;
    }

    uint32_t totalsize      = be32_to_cpu(base + offsetof(struct fdt_header, totalsize));
    uint32_t off_dt_struct  = be32_to_cpu(base + offsetof(struct fdt_header, off_dt_struct));
    uint32_t off_dt_strings = be32_to_cpu(base + offsetof(struct fdt_header, off_dt_strings));
    uint32_t size_dt_struct = be32_to_cpu(base + offsetof(struct fdt_header, size_dt_struct));
    uint32_t size_dt_strs   = be32_to_cpu(base + offsetof(struct fdt_header, size_dt_strings));

    if (totalsize < sizeof(struct fdt_header) ||
        off_dt_struct + size_dt_struct > totalsize ||
        off_dt_strings + size_dt_strs > totalsize) {
        return;
    }

    out->dtb_size = totalsize;
    out->valid = true;

    const uint8_t *struct_base = base + off_dt_struct;
    const char *strings_base = (const char *)(base + off_dt_strings);

    size_t off = 0;
    int depth = 0;
    uint32_t addr_cells = 2U;
    uint32_t size_cells = 2U;
    uint32_t cpus_addr_cells = 1U;
    bool in_cpus = false;
    bool in_cpu_node = false;
    bool in_memory = false;
    uint32_t saved_num_harts = out->num_harts;
    out->num_harts = 0U;

    while (off + 4U <= size_dt_struct) {
        uint32_t token = be32_to_cpu(struct_base + off);
        off += 4U;

        if (token == FDT_BEGIN_NODE) {
            const char *name = (const char *)(struct_base + off);
            size_t name_len = 0;
            while (off + name_len < size_dt_struct && name[name_len] != '\0') {
                name_len++;
            }
            if (off + name_len >= size_dt_struct) {
                break;
            }
            off = align4(off + name_len + 1U);
            depth++;

            if (depth == 2) {
                in_cpus = (strcmp(name, "cpus") == 0);
                in_memory = (strcmp(name, "memory") == 0 ||
                             strncmp(name, "memory@", 7) == 0);
            } else if (depth == 3 && in_cpus) {
                in_cpu_node = (strncmp(name, "cpu@", 4) == 0);
            }
        } else if (token == FDT_END_NODE) {
            if (depth == 3) {
                in_cpu_node = false;
            } else if (depth == 2) {
                in_cpus = false;
                in_memory = false;
            }
            if (depth > 0) {
                depth--;
            }
        } else if (token == FDT_PROP) {
            if (off + 8U > size_dt_struct) {
                break;
            }
            uint32_t len = be32_to_cpu(struct_base + off);
            uint32_t nameoff = be32_to_cpu(struct_base + off + 4U);
            off += 8U;
            if (off + len > size_dt_struct) {
                break;
            }

            const uint8_t *prop_data = struct_base + off;
            const char *prop_name = (nameoff < size_dt_strs) ? (strings_base + nameoff) : "";

            if (depth == 1) {
                if (strcmp(prop_name, "#address-cells") == 0 && len == 4U) {
                    addr_cells = be32_to_cpu(prop_data);
                } else if (strcmp(prop_name, "#size-cells") == 0 && len == 4U) {
                    size_cells = be32_to_cpu(prop_data);
                } else if (strcmp(prop_name, "model") == 0 && len > 0U) {
                    size_t copy_len = len;
                    if (copy_len >= sizeof(out->model)) {
                        copy_len = sizeof(out->model) - 1U;
                    }
                    memcpy(out->model, prop_data, copy_len);
                    out->model[copy_len] = '\0';
                }
            } else if (depth == 2 && in_cpus) {
                if (strcmp(prop_name, "#address-cells") == 0 && len == 4U) {
                    cpus_addr_cells = be32_to_cpu(prop_data);
                } else if (strcmp(prop_name, "timebase-frequency") == 0) {
                    if (len == 4U) {
                        out->timebase_freq = (uint64_t)be32_to_cpu(prop_data);
                    } else if (len == 8U) {
                        out->timebase_freq = read_cells(prop_data, 2U);
                    }
                }
            } else if (depth == 3 && in_cpu_node) {
                if (strcmp(prop_name, "reg") == 0) {
                    uint32_t cells = (cpus_addr_cells == 2U && len >= 8U) ? 2U : 1U;
                    if (len >= cells * 4U) {
                        add_hart_id(out, read_cells(prop_data, cells));
                    }
                } else if (strcmp(prop_name, "riscv,isa") == 0 && len > 0U) {
                    size_t copy_len = len;
                    if (copy_len >= sizeof(out->isa_str)) {
                        copy_len = sizeof(out->isa_str) - 1U;
                    }
                    memcpy(out->isa_str, prop_data, copy_len);
                    out->isa_str[copy_len] = '\0';
                }
            } else if (depth == 2 && in_memory) {
                if (strcmp(prop_name, "reg") == 0) {
                    uint32_t entry_bytes = (addr_cells + size_cells) * 4U;
                    if ((addr_cells == 1U || addr_cells == 2U) &&
                        (size_cells == 1U || size_cells == 2U) &&
                        len >= entry_bytes) {
                        uint64_t base_val = read_cells(prop_data, addr_cells);
                        uint64_t size_val = read_cells(prop_data + addr_cells * 4U, size_cells);
                        if (size_val > 0ULL) {
                            out->ram_base = base_val;
                            out->ram_size = size_val;
                        }
                    }
                }
            }

            off = align4(off + len);
        } else if (token == FDT_NOP) {
            continue;
        } else if (token == FDT_END) {
            break;
        } else {
            break;
        }
    }

    if (out->num_harts == 0U) {
        out->num_harts = saved_num_harts;
        out->hart_ids[0] = 0ULL;
    }
}
