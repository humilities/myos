#include "fs/ext2.h"
#include "arch/riscv64/trap.h"
#include "drivers/virtio_blk.h"
#include "fs/bcache.h"
#include "fs/vfs.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/kmalloc.h"
#include "string.h"

#define EXT2_MAGIC       0xEF53U
#define EXT2_ROOT_INO    2U
#define EXT2_S_IFMT      0xF000U
#define EXT2_S_IFREG     0x8000U
#define EXT2_S_IFDIR     0x4000U
#define EXT2_FT_REG_FILE 1U
#define EXT2_FT_DIR      2U
#define EXT2_NDIR_BLOCKS 12U
#define EXT2_IND_BLOCK   12U
#define EXT2_MAX_BLOCK   4096U
#define EXT2_MAX_DEPTH   16U

struct ext2_superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
} __attribute__((packed));

struct ext2_group_desc {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint32_t bg_reserved[3];
} __attribute__((packed));

struct ext2_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} __attribute__((packed));

struct ext2_dir_entry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed));

struct ext2_vnode_priv {
    uint32_t ino;
};

/* Lock order: g_ext2_lock -> g_bcache_lock -> g_blk_lock */
/* Never hold g_vfs_lock while acquiring g_ext2_lock. */
static struct spinlock g_ext2_lock = SPINLOCK_INIT("ext2");
static bool g_mounted = false;
static uint32_t g_block_size = 0;
static uint32_t g_inode_size = 0;
static uint32_t g_sectors_per_block = 0;
static uint32_t g_ptrs_per_block = 0;
static struct ext2_superblock g_sb;
static struct ext2_group_desc g_bgd;
static char g_mount_path[VFS_PATH_MAX];

static const struct vnode_ops g_ext2_file_ops;
static const struct vnode_ops g_ext2_dir_ops;

static uint32_t ext2_now_sec(void) {
    /* Use a realistic Unix epoch base so i_dtime is never mistaken for an orphan inode link */
    return 1700000000U + (uint32_t)(timer_get_ticks() / TIMER_FREQ_HZ);
}

static uint32_t vnode_ino_of(const struct vnode *vn) {
    if (!vn || !vn->priv) {
        return 0;
    }
    return ((const struct ext2_vnode_priv *)vn->priv)->ino;
}

static bool valid_entry_name(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    size_t len = strlen(name);
    if (len >= VFS_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '/') {
            return false;
        }
    }
    return true;
}

static int flush_super_locked(void) {
    uint32_t sb_block_idx = (g_block_size == 1024U) ? 1U : 0U;
    uint32_t sb_off = (g_block_size == 1024U) ? 0U : 1024U;

    struct bcache_buf *sb_buf = bcache_get(sb_block_idx, g_block_size);
    if (!sb_buf) {
        return -1;
    }
    memcpy(sb_buf->data + sb_off, &g_sb, sizeof(g_sb));
    bcache_mark_dirty(sb_buf);
    bcache_release(sb_buf);

    uint32_t bgd_block_idx = g_sb.s_first_data_block + 1U;
    struct bcache_buf *bgd_buf = bcache_get(bgd_block_idx, g_block_size);
    if (!bgd_buf) {
        return -1;
    }
    memcpy(bgd_buf->data, &g_bgd, sizeof(g_bgd));
    bcache_mark_dirty(bgd_buf);
    bcache_release(bgd_buf);
    return 0;
}

static int read_inode_locked(uint32_t ino, struct ext2_inode *out) {
    if (ino == 0 || ino > g_sb.s_inodes_per_group) {
        return -1;
    }
    uint32_t idx = ino - 1U;
    uint32_t byte_off = idx * g_inode_size;
    uint32_t blk = g_bgd.bg_inode_table + (byte_off / g_block_size);
    uint32_t off = byte_off % g_block_size;

    struct bcache_buf *b = bcache_get(blk, g_block_size);
    if (!b) {
        return -1;
    }
    memcpy(out, b->data + off, sizeof(*out));
    bcache_release(b);
    return 0;
}

static int write_inode_locked(uint32_t ino, const struct ext2_inode *in) {
    if (ino == 0 || ino > g_sb.s_inodes_per_group) {
        return -1;
    }
    uint32_t idx = ino - 1U;
    uint32_t byte_off = idx * g_inode_size;
    uint32_t blk = g_bgd.bg_inode_table + (byte_off / g_block_size);
    uint32_t off = byte_off % g_block_size;

    struct bcache_buf *b = bcache_get(blk, g_block_size);
    if (!b) {
        return -1;
    }
    memcpy(b->data + off, in, sizeof(*in));
    bcache_mark_dirty(b);
    bcache_release(b);
    return 0;
}

static uint32_t alloc_block_locked(void) {
    if (g_bgd.bg_free_blocks_count == 0) {
        return 0;
    }
    struct bcache_buf *bm = bcache_get(g_bgd.bg_block_bitmap, g_block_size);
    if (!bm) {
        return 0;
    }

    uint32_t max_bits = g_sb.s_blocks_per_group;
    if (max_bits > g_sb.s_blocks_count - g_sb.s_first_data_block) {
        max_bits = g_sb.s_blocks_count - g_sb.s_first_data_block;
    }

    uint32_t phys_blk = 0;
    for (uint32_t bit = 0; bit < max_bits; bit++) {
        uint32_t byte_i = bit >> 3;
        uint8_t mask = (uint8_t)(1U << (bit & 7U));
        if ((bm->data[byte_i] & mask) == 0U) {
            bm->data[byte_i] |= mask;
            bcache_mark_dirty(bm);
            phys_blk = g_sb.s_first_data_block + bit;
            break;
        }
    }
    bcache_release(bm);

    if (phys_blk == 0) {
        return 0;
    }

    g_bgd.bg_free_blocks_count--;
    g_sb.s_free_blocks_count--;
    flush_super_locked();

    /* Zero-allocate in cache without a wasted disk read */
    struct bcache_buf *zb = bcache_get_zero(phys_blk, g_block_size);
    if (zb) {
        bcache_release(zb);
    }
    return phys_blk;
}

static void free_block_locked(uint32_t phys_blk) {
    if (phys_blk < g_sb.s_first_data_block || phys_blk >= g_sb.s_blocks_count) {
        return;
    }
    uint32_t bit = phys_blk - g_sb.s_first_data_block;
    struct bcache_buf *bm = bcache_get(g_bgd.bg_block_bitmap, g_block_size);
    if (!bm) {
        return;
    }
    uint32_t byte_i = bit >> 3;
    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    bool cleared = false;
    if ((bm->data[byte_i] & mask) != 0U) {
        bm->data[byte_i] &= (uint8_t)~mask;
        bcache_mark_dirty(bm);
        cleared = true;
    }
    bcache_release(bm);

    if (cleared) {
        g_bgd.bg_free_blocks_count++;
        g_sb.s_free_blocks_count++;
        flush_super_locked();
    }
}

static uint32_t alloc_inode_locked(void) {
    if (g_bgd.bg_free_inodes_count == 0) {
        return 0;
    }
    struct bcache_buf *bm = bcache_get(g_bgd.bg_inode_bitmap, g_block_size);
    if (!bm) {
        return 0;
    }

    uint32_t start = (g_sb.s_rev_level >= 1 && g_sb.s_first_ino > 0)
                         ? (g_sb.s_first_ino - 1U)
                         : 10U;
    uint32_t ino = 0;
    for (uint32_t bit = start; bit < g_sb.s_inodes_per_group; bit++) {
        uint32_t byte_i = bit >> 3;
        uint8_t mask = (uint8_t)(1U << (bit & 7U));
        if ((bm->data[byte_i] & mask) == 0U) {
            bm->data[byte_i] |= mask;
            bcache_mark_dirty(bm);
            ino = bit + 1U;
            break;
        }
    }
    bcache_release(bm);

    if (ino == 0) {
        return 0;
    }

    g_bgd.bg_free_inodes_count--;
    g_sb.s_free_inodes_count--;
    flush_super_locked();
    return ino;
}

static void free_inode_locked(uint32_t ino, bool is_dir) {
    if (ino == 0 || ino > g_sb.s_inodes_per_group) {
        return;
    }

    /* Record deletion time and clear inode metadata before releasing bitmap bit */
    struct ext2_inode cleared;
    memset(&cleared, 0, sizeof(cleared));
    cleared.i_dtime = ext2_now_sec();
    write_inode_locked(ino, &cleared);

    uint32_t bit = ino - 1U;
    struct bcache_buf *bm = bcache_get(g_bgd.bg_inode_bitmap, g_block_size);
    if (!bm) {
        return;
    }
    uint32_t byte_i = bit >> 3;
    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    bool was_set = false;
    if ((bm->data[byte_i] & mask) != 0U) {
        bm->data[byte_i] &= (uint8_t)~mask;
        bcache_mark_dirty(bm);
        was_set = true;
    }
    bcache_release(bm);

    if (was_set) {
        g_bgd.bg_free_inodes_count++;
        g_sb.s_free_inodes_count++;
        if (is_dir && g_bgd.bg_used_dirs_count > 0) {
            g_bgd.bg_used_dirs_count--;
        }
        flush_super_locked();
    }
}

static uint32_t get_data_block_locked(struct ext2_inode *inode, uint32_t logical, bool alloc) {
    if (logical < EXT2_NDIR_BLOCKS) {
        if (inode->i_block[logical] == 0 && alloc) {
            uint32_t blk = alloc_block_locked();
            if (blk == 0) {
                return 0;
            }
            inode->i_block[logical] = blk;
            inode->i_blocks += g_sectors_per_block;
        }
        return inode->i_block[logical];
    }

    uint32_t ind_idx = logical - EXT2_NDIR_BLOCKS;
    if (ind_idx >= g_ptrs_per_block) {
        return 0;
    }

    if (inode->i_block[EXT2_IND_BLOCK] == 0) {
        if (!alloc) {
            return 0;
        }
        uint32_t ind_blk = alloc_block_locked();
        if (ind_blk == 0) {
            return 0;
        }
        inode->i_block[EXT2_IND_BLOCK] = ind_blk;
        inode->i_blocks += g_sectors_per_block;
    }

    uint32_t ind_blk = inode->i_block[EXT2_IND_BLOCK];
    struct bcache_buf *ib = bcache_get(ind_blk, g_block_size);
    if (!ib) {
        return 0;
    }
    uint32_t *ptrs = (uint32_t *)ib->data;
    uint32_t phys = ptrs[ind_idx];
    if (phys == 0 && alloc) {
        uint32_t blk = alloc_block_locked();
        if (blk == 0) {
            bcache_release(ib);
            return 0;
        }
        ptrs[ind_idx] = blk;
        bcache_mark_dirty(ib);
        inode->i_blocks += g_sectors_per_block;
        phys = blk;
    }
    bcache_release(ib);
    return phys;
}

static void free_inode_blocks_from_locked(struct ext2_inode *inode, uint32_t keep_blocks) {
    for (uint32_t i = keep_blocks; i < EXT2_NDIR_BLOCKS; i++) {
        if (inode->i_block[i] != 0) {
            free_block_locked(inode->i_block[i]);
            inode->i_block[i] = 0;
            if (inode->i_blocks >= g_sectors_per_block) {
                inode->i_blocks -= g_sectors_per_block;
            }
        }
    }

    if (inode->i_block[EXT2_IND_BLOCK] != 0) {
        uint32_t ind_blk = inode->i_block[EXT2_IND_BLOCK];
        uint32_t start_idx = (keep_blocks > EXT2_NDIR_BLOCKS)
                                 ? (keep_blocks - EXT2_NDIR_BLOCKS)
                                 : 0U;
        struct bcache_buf *ib = bcache_get(ind_blk, g_block_size);
        if (ib) {
            uint32_t *ptrs = (uint32_t *)ib->data;
            bool modified = false;
            bool any_left = false;
            for (uint32_t i = 0; i < g_ptrs_per_block; i++) {
                if (i >= start_idx && ptrs[i] != 0) {
                    free_block_locked(ptrs[i]);
                    ptrs[i] = 0;
                    modified = true;
                    if (inode->i_blocks >= g_sectors_per_block) {
                        inode->i_blocks -= g_sectors_per_block;
                    }
                } else if (ptrs[i] != 0) {
                    any_left = true;
                }
            }
            if (modified) {
                bcache_mark_dirty(ib);
            }
            bcache_release(ib);

            if (!any_left && keep_blocks <= EXT2_NDIR_BLOCKS) {
                free_block_locked(ind_blk);
                inode->i_block[EXT2_IND_BLOCK] = 0;
                if (inode->i_blocks >= g_sectors_per_block) {
                    inode->i_blocks -= g_sectors_per_block;
                }
            }
        }
    }
}

/* ---------- Directory entry helpers (caller holds g_ext2_lock) ---------- */

static int dir_find_entry_locked(uint32_t dir_ino, const char *name,
                                 uint32_t *out_ino, uint8_t *out_ftype) {
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        return -1;
    }
    size_t nlen = strlen(name);
    uint32_t num_blks = (dir.i_size + g_block_size - 1U) / g_block_size;

    for (uint32_t i = 0; i < num_blks; i++) {
        uint32_t blk = get_data_block_locked(&dir, i, false);
        if (blk == 0) {
            continue;
        }
        struct bcache_buf *b = bcache_get(blk, g_block_size);
        if (!b) {
            return -1;
        }
        uint32_t off = 0;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(b->data + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            if (ent->inode != 0 && ent->name_len == nlen &&
                memcmp(ent->name, name, nlen) == 0) {
                if (out_ino) *out_ino = ent->inode;
                if (out_ftype) *out_ftype = ent->file_type;
                bcache_release(b);
                return 0;
            }
            off += ent->rec_len;
        }
        bcache_release(b);
    }
    return -1;
}

static int dir_add_entry_locked(uint32_t dir_ino, uint32_t child_ino,
                                const char *name, uint8_t ftype) {
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        return -1;
    }

    size_t nlen = strlen(name);
    if (nlen == 0 || nlen > 255) {
        return -1;
    }
    uint16_t needed = (uint16_t)((8U + nlen + 3U) & ~3U);
    uint32_t num_blks = dir.i_size / g_block_size;

    for (uint32_t i = 0; i < num_blks; i++) {
        uint32_t blk = get_data_block_locked(&dir, i, false);
        if (blk == 0) {
            continue;
        }
        struct bcache_buf *b = bcache_get(blk, g_block_size);
        if (!b) {
            return -1;
        }

        uint32_t off = 0;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(b->data + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            uint16_t actual = (ent->inode == 0)
                                  ? 0U
                                  : (uint16_t)((8U + ent->name_len + 3U) & ~3U);
            if (ent->rec_len >= actual + needed) {
                if (ent->inode == 0) {
                    ent->inode = child_ino;
                    ent->name_len = (uint8_t)nlen;
                    ent->file_type = ftype;
                    memcpy(ent->name, name, nlen);
                } else {
                    uint16_t old_rec = ent->rec_len;
                    ent->rec_len = actual;
                    struct ext2_dir_entry *n = (struct ext2_dir_entry *)(b->data + off + actual);
                    n->inode = child_ino;
                    n->rec_len = (uint16_t)(old_rec - actual);
                    n->name_len = (uint8_t)nlen;
                    n->file_type = ftype;
                    memcpy(n->name, name, nlen);
                }
                bcache_mark_dirty(b);
                bcache_release(b);
                dir.i_mtime = ext2_now_sec();
                dir.i_ctime = dir.i_mtime;
                return write_inode_locked(dir_ino, &dir);
            }
            off += ent->rec_len;
        }
        bcache_release(b);
    }

    /* No space in existing directory blocks: allocate next block (direct or indirect) */
    uint32_t new_blk = get_data_block_locked(&dir, num_blks, true);
    if (new_blk == 0) {
        return -1;
    }
    struct bcache_buf *nb = bcache_get_zero(new_blk, g_block_size);
    if (!nb) {
        return -1;
    }
    struct ext2_dir_entry *n = (struct ext2_dir_entry *)nb->data;
    n->inode = child_ino;
    n->rec_len = (uint16_t)g_block_size;
    n->name_len = (uint8_t)nlen;
    n->file_type = ftype;
    memcpy(n->name, name, nlen);
    bcache_mark_dirty(nb);
    bcache_release(nb);

    dir.i_size += g_block_size;
    dir.i_mtime = ext2_now_sec();
    dir.i_ctime = dir.i_mtime;
    return write_inode_locked(dir_ino, &dir);
}

static int dir_remove_entry_locked(uint32_t dir_ino, const char *name,
                                   uint32_t *out_ino, uint8_t *out_ftype) {
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        return -1;
    }
    size_t nlen = strlen(name);
    uint32_t num_blks = (dir.i_size + g_block_size - 1U) / g_block_size;

    for (uint32_t i = 0; i < num_blks; i++) {
        uint32_t blk = get_data_block_locked(&dir, i, false);
        if (blk == 0) {
            continue;
        }
        struct bcache_buf *b = bcache_get(blk, g_block_size);
        if (!b) {
            return -1;
        }

        uint32_t off = 0;
        struct ext2_dir_entry *prev = NULL;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(b->data + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            if (ent->inode != 0 && ent->name_len == nlen &&
                memcmp(ent->name, name, nlen) == 0) {
                if (out_ino) *out_ino = ent->inode;
                if (out_ftype) *out_ftype = ent->file_type;
                if (prev) {
                    prev->rec_len = (uint16_t)(prev->rec_len + ent->rec_len);
                } else {
                    ent->inode = 0;
                }
                bcache_mark_dirty(b);
                bcache_release(b);
                dir.i_mtime = ext2_now_sec();
                dir.i_ctime = dir.i_mtime;
                return write_inode_locked(dir_ino, &dir);
            }
            prev = ent;
            off += ent->rec_len;
        }
        bcache_release(b);
    }
    return -1;
}

static bool dir_is_empty_locked(uint32_t dir_ino) {
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        return false;
    }
    uint32_t num_blks = (dir.i_size + g_block_size - 1U) / g_block_size;

    for (uint32_t i = 0; i < num_blks; i++) {
        uint32_t blk = get_data_block_locked(&dir, i, false);
        if (blk == 0) {
            continue;
        }
        struct bcache_buf *b = bcache_get(blk, g_block_size);
        if (!b) {
            return false;
        }
        uint32_t off = 0;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(b->data + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            if (ent->inode != 0) {
                bool is_dot = (ent->name_len == 1 && ent->name[0] == '.');
                bool is_dotdot = (ent->name_len == 2 &&
                                  ent->name[0] == '.' && ent->name[1] == '.');
                if (!is_dot && !is_dotdot) {
                    bcache_release(b);
                    return false;
                }
            }
            off += ent->rec_len;
        }
        bcache_release(b);
    }
    return true;
}

static int dir_update_dotdot_locked(uint32_t dir_ino, uint32_t new_parent_ino) {
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        return -1;
    }
    uint32_t blk = get_data_block_locked(&dir, 0, false);
    if (blk == 0) {
        return -1;
    }
    struct bcache_buf *b = bcache_get(blk, g_block_size);
    if (!b) {
        return -1;
    }
    uint32_t off = 0;
    while (off + 8U <= g_block_size) {
        struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(b->data + off);
        if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
            break;
        }
        if (ent->inode != 0 && ent->name_len == 2 &&
            ent->name[0] == '.' && ent->name[1] == '.') {
            ent->inode = new_parent_ino;
            bcache_mark_dirty(b);
            bcache_release(b);
            return 0;
        }
        off += ent->rec_len;
    }
    bcache_release(b);
    return -1;
}

static bool is_vnode_descendant(const struct vnode *ancestor, const struct vnode *node) {
    for (const struct vnode *cur = node; cur; cur = cur->parent) {
        if (cur == ancestor) {
            return true;
        }
        if (cur->parent == cur) {
            break;
        }
    }
    return false;
}

/* ---------- VFS file ops ---------- */

static ssize_t ext2_file_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    uint32_t ino = vnode_ino_of(vn);
    if (ino == 0 || count == 0) {
        return 0;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(ino, &inode) != 0) {
        spin_unlock(&g_ext2_lock);
        return -1;
    }
    if (offset >= inode.i_size) {
        spin_unlock(&g_ext2_lock);
        return 0;
    }

    size_t avail = inode.i_size - offset;
    if (avail > count) {
        avail = count;
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < avail) {
        uint32_t logical = (uint32_t)((offset + done) / g_block_size);
        uint32_t off_in_blk = (uint32_t)((offset + done) % g_block_size);
        size_t chunk = g_block_size - off_in_blk;
        if (chunk > avail - done) {
            chunk = avail - done;
        }

        uint32_t phys = get_data_block_locked(&inode, logical, false);
        if (phys == 0) {
            memset(dst + done, 0, chunk);
        } else {
            struct bcache_buf *b = bcache_get(phys, g_block_size);
            if (!b) {
                spin_unlock(&g_ext2_lock);
                return (done > 0) ? (ssize_t)done : -1;
            }
            memcpy(dst + done, b->data + off_in_blk, chunk);
            bcache_release(b);
        }
        done += chunk;
    }

    spin_unlock(&g_ext2_lock);
    return (ssize_t)done;
}

static ssize_t ext2_file_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    uint32_t ino = vnode_ino_of(vn);
    if (ino == 0 || count == 0) {
        return 0;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(ino, &inode) != 0) {
        spin_unlock(&g_ext2_lock);
        return -1;
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        uint32_t logical = (uint32_t)((offset + done) / g_block_size);
        uint32_t off_in_blk = (uint32_t)((offset + done) % g_block_size);
        size_t chunk = g_block_size - off_in_blk;
        if (chunk > count - done) {
            chunk = count - done;
        }

        bool was_unalloc = (get_data_block_locked(&inode, logical, false) == 0);
        uint32_t phys = get_data_block_locked(&inode, logical, true);
        if (phys == 0) {
            break;
        }

        struct bcache_buf *b = (was_unalloc && chunk == g_block_size)
                                   ? bcache_get_zero(phys, g_block_size)
                                   : bcache_get(phys, g_block_size);
        if (!b) {
            break;
        }
        memcpy(b->data + off_in_blk, src + done, chunk);
        bcache_mark_dirty(b);
        bcache_release(b);
        done += chunk;
    }

    if (offset + done > inode.i_size) {
        inode.i_size = (uint32_t)(offset + done);
    }
    inode.i_mtime = ext2_now_sec();
    inode.i_ctime = inode.i_mtime;
    write_inode_locked(ino, &inode);
    vn->size = inode.i_size;

    spin_unlock(&g_ext2_lock);
    return (done > 0) ? (ssize_t)done : -1;
}

static int ext2_file_truncate_len(struct vnode *vn, size_t new_len) {
    uint32_t ino = vnode_ino_of(vn);
    if (ino == 0) {
        return -1;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(ino, &inode) != 0) {
        spin_unlock(&g_ext2_lock);
        return -1;
    }

    if (new_len < inode.i_size) {
        uint32_t keep_blocks = (uint32_t)((new_len + g_block_size - 1U) / g_block_size);
        uint32_t tail_off = (uint32_t)(new_len % g_block_size);
        if (tail_off != 0 && keep_blocks > 0) {
            uint32_t last_phys = get_data_block_locked(&inode, keep_blocks - 1U, false);
            if (last_phys != 0) {
                struct bcache_buf *b = bcache_get(last_phys, g_block_size);
                if (b) {
                    memset(b->data + tail_off, 0, g_block_size - tail_off);
                    bcache_mark_dirty(b);
                    bcache_release(b);
                }
            }
        }
        free_inode_blocks_from_locked(&inode, keep_blocks);
    }

    inode.i_size = (uint32_t)new_len;
    inode.i_mtime = ext2_now_sec();
    inode.i_ctime = inode.i_mtime;
    write_inode_locked(ino, &inode);
    vn->size = inode.i_size;

    spin_unlock(&g_ext2_lock);
    return 0;
}

static int ext2_file_truncate(struct vnode *vn) {
    return ext2_file_truncate_len(vn, 0);
}

static const struct vnode_ops g_ext2_file_ops = {
    .read = ext2_file_read,
    .write = ext2_file_write,
    .truncate = ext2_file_truncate,
    .truncate_len = ext2_file_truncate_len,
};

/* ---------- VFS directory ops ---------- */

static struct vnode *ext2_vfs_create(struct vnode *dir, const char *name) {
    uint32_t dir_ino = vnode_ino_of(dir);
    if (!g_mounted || dir_ino == 0 || !valid_entry_name(name)) {
        return NULL;
    }

    spin_lock(&g_ext2_lock);
    if (dir_find_entry_locked(dir_ino, name, NULL, NULL) == 0) {
        spin_unlock(&g_ext2_lock);
        return NULL;
    }
    uint32_t ino = alloc_inode_locked();
    if (ino == 0) {
        spin_unlock(&g_ext2_lock);
        return NULL;
    }

    uint32_t now = ext2_now_sec();
    struct ext2_inode inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode = EXT2_S_IFREG | 0644U;
    inode.i_links_count = 1U;
    inode.i_atime = now;
    inode.i_ctime = now;
    inode.i_mtime = now;
    if (write_inode_locked(ino, &inode) != 0 ||
        dir_add_entry_locked(dir_ino, ino, name, EXT2_FT_REG_FILE) != 0) {
        free_inode_locked(ino, false);
        spin_unlock(&g_ext2_lock);
        return NULL;
    }
    spin_unlock(&g_ext2_lock);

    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)kmalloc(sizeof(*priv));
    if (!priv) {
        return NULL;
    }
    priv->ino = ino;

    struct vnode *vn = vfs_attach_child(dir, name, VNODE_FILE, &g_ext2_file_ops, priv, 0);
    if (!vn) {
        kfree(priv);
    }
    return vn;
}

static int ext2_vfs_mkdir(struct vnode *dir, const char *name, struct vnode **out) {
    uint32_t parent_ino = vnode_ino_of(dir);
    if (!g_mounted || parent_ino == 0 || !valid_entry_name(name)) {
        return -22; /* -EINVAL */
    }

    spin_lock(&g_ext2_lock);
    if (dir_find_entry_locked(parent_ino, name, NULL, NULL) == 0) {
        spin_unlock(&g_ext2_lock);
        return -17; /* -EEXIST */
    }

    uint32_t new_ino = alloc_inode_locked();
    if (new_ino == 0) {
        spin_unlock(&g_ext2_lock);
        return -28; /* -ENOSPC */
    }
    uint32_t blk = alloc_block_locked();
    if (blk == 0) {
        free_inode_locked(new_ino, false);
        spin_unlock(&g_ext2_lock);
        return -28;
    }

    /* Initialize '.' and '..' entries */
    struct bcache_buf *b = bcache_get_zero(blk, g_block_size);
    if (!b) {
        free_block_locked(blk);
        free_inode_locked(new_ino, false);
        spin_unlock(&g_ext2_lock);
        return -5; /* -EIO */
    }
    struct ext2_dir_entry *dot = (struct ext2_dir_entry *)b->data;
    dot->inode = new_ino;
    dot->rec_len = 12U;
    dot->name_len = 1U;
    dot->file_type = EXT2_FT_DIR;
    dot->name[0] = '.';

    struct ext2_dir_entry *dotdot = (struct ext2_dir_entry *)(b->data + 12U);
    dotdot->inode = parent_ino;
    dotdot->rec_len = (uint16_t)(g_block_size - 12U);
    dotdot->name_len = 2U;
    dotdot->file_type = EXT2_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    bcache_mark_dirty(b);
    bcache_release(b);

    uint32_t now = ext2_now_sec();
    struct ext2_inode dir_inode;
    memset(&dir_inode, 0, sizeof(dir_inode));
    dir_inode.i_mode = EXT2_S_IFDIR | 0755U;
    dir_inode.i_size = g_block_size;
    dir_inode.i_links_count = 2U;
    dir_inode.i_blocks = g_sectors_per_block;
    dir_inode.i_block[0] = blk;
    dir_inode.i_atime = now;
    dir_inode.i_ctime = now;
    dir_inode.i_mtime = now;
    if (write_inode_locked(new_ino, &dir_inode) != 0) {
        free_block_locked(blk);
        free_inode_locked(new_ino, false);
        spin_unlock(&g_ext2_lock);
        return -5;
    }

    if (dir_add_entry_locked(parent_ino, new_ino, name, EXT2_FT_DIR) != 0) {
        free_block_locked(blk);
        free_inode_locked(new_ino, false);
        spin_unlock(&g_ext2_lock);
        return -28;
    }

    struct ext2_inode parent_inode;
    if (read_inode_locked(parent_ino, &parent_inode) == 0) {
        parent_inode.i_links_count++;
        parent_inode.i_mtime = now;
        parent_inode.i_ctime = now;
        write_inode_locked(parent_ino, &parent_inode);
    }

    g_bgd.bg_used_dirs_count++;
    flush_super_locked();
    spin_unlock(&g_ext2_lock);

    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)kmalloc(sizeof(*priv));
    if (!priv) {
        return -12; /* -ENOMEM */
    }
    priv->ino = new_ino;

    struct vnode *vn = vfs_attach_child(dir, name, VNODE_DIR, &g_ext2_dir_ops,
                                        priv, g_block_size);
    if (!vn) {
        kfree(priv);
        return -12;
    }
    if (out) {
        *out = vn;
    }
    return 0;
}

static int ext2_unlink_inode_locked(uint32_t parent_ino, const char *name,
                                    uint32_t expected_ino, bool is_dir) {
    struct ext2_inode target;
    if (read_inode_locked(expected_ino, &target) != 0) {
        return -2; /* -ENOENT */
    }
    bool actually_dir = ((target.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    if (is_dir) {
        if (!actually_dir) {
            return -20; /* -ENOTDIR */
        }
        if (!dir_is_empty_locked(expected_ino)) {
            return -39; /* -ENOTEMPTY */
        }
    } else if (actually_dir) {
        return -21; /* -EISDIR */
    }

    uint32_t removed_ino = 0;
    if (dir_remove_entry_locked(parent_ino, name, &removed_ino, NULL) != 0) {
        return -2;
    }

    if (actually_dir) {
        struct ext2_inode parent_inode;
        if (read_inode_locked(parent_ino, &parent_inode) == 0 &&
            parent_inode.i_links_count > 0) {
            parent_inode.i_links_count--;
            write_inode_locked(parent_ino, &parent_inode);
        }
        free_inode_blocks_from_locked(&target, 0);
        target.i_size = 0;
        target.i_links_count = 0;
        write_inode_locked(expected_ino, &target);
        free_inode_locked(expected_ino, true);
    } else {
        if (target.i_links_count > 0) {
            target.i_links_count--;
        }
        if (target.i_links_count == 0) {
            free_inode_blocks_from_locked(&target, 0);
            target.i_size = 0;
            write_inode_locked(expected_ino, &target);
            free_inode_locked(expected_ino, false);
        } else {
            write_inode_locked(expected_ino, &target);
        }
    }
    return 0;
}

static int ext2_vfs_unlink(struct vnode *dir, const char *name,
                           struct vnode *target, bool is_dir) {
    uint32_t parent_ino = vnode_ino_of(dir);
    uint32_t target_ino = vnode_ino_of(target);
    if (!g_mounted || parent_ino == 0 || target_ino == 0 || !valid_entry_name(name)) {
        return -22;
    }
    if (target_ino == EXT2_ROOT_INO) {
        return -22;
    }

    spin_lock(&g_ext2_lock);
    int rc = ext2_unlink_inode_locked(parent_ino, name, target_ino, is_dir);
    spin_unlock(&g_ext2_lock);
    if (rc != 0) {
        return rc;
    }

    void *priv = target->priv;
    vfs_detach_and_free_child(dir, target);
    if (priv) {
        kfree(priv);
    }
    return 0;
}

static int ext2_vfs_rename(struct vnode *old_dir, const char *old_name,
                           struct vnode *new_dir, const char *new_name,
                           struct vnode *src, struct vnode *dst) {
    uint32_t old_pino = vnode_ino_of(old_dir);
    uint32_t new_pino = vnode_ino_of(new_dir);
    uint32_t src_ino = vnode_ino_of(src);
    if (!g_mounted || old_pino == 0 || new_pino == 0 || src_ino == 0 ||
        !valid_entry_name(old_name) || !valid_entry_name(new_name)) {
        return -22;
    }
    bool src_is_dir = (src->type == VNODE_DIR);
    if (src_is_dir && is_vnode_descendant(src, new_dir)) {
        return -22; /* -EINVAL: cannot move directory into itself */
    }
    if (dst) {
        if (src_is_dir && dst->type != VNODE_DIR) {
            return -20; /* -ENOTDIR */
        }
        if (!src_is_dir && dst->type == VNODE_DIR) {
            return -21; /* -EISDIR */
        }
    }

    spin_lock(&g_ext2_lock);
    if (dst) {
        uint32_t dst_ino = vnode_ino_of(dst);
        int urc = ext2_unlink_inode_locked(new_pino, new_name, dst_ino, dst->type == VNODE_DIR);
        if (urc != 0) {
            spin_unlock(&g_ext2_lock);
            return urc;
        }
    }

    uint8_t ftype = src_is_dir ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
    if (dir_add_entry_locked(new_pino, src_ino, new_name, ftype) != 0) {
        spin_unlock(&g_ext2_lock);
        return -28;
    }
    dir_remove_entry_locked(old_pino, old_name, NULL, NULL);

    if (src_is_dir && old_pino != new_pino) {
        dir_update_dotdot_locked(src_ino, new_pino);
        struct ext2_inode op, np;
        if (read_inode_locked(old_pino, &op) == 0 && op.i_links_count > 0) {
            op.i_links_count--;
            write_inode_locked(old_pino, &op);
        }
        if (read_inode_locked(new_pino, &np) == 0) {
            np.i_links_count++;
            write_inode_locked(new_pino, &np);
        }
    }
    spin_unlock(&g_ext2_lock);

    void *dst_priv = dst ? dst->priv : NULL;
    vfs_move_child(old_dir, new_dir, src, new_name, dst);
    if (dst_priv) {
        kfree(dst_priv);
    }
    return 0;
}

static const struct vnode_ops g_ext2_dir_ops = {
    .create = ext2_vfs_create,
    .mkdir  = ext2_vfs_mkdir,
    .unlink = ext2_vfs_unlink,
    .rename = ext2_vfs_rename,
};

/* ---------- Recursive mount loader ---------- */

static size_t mount_dir_recursive(struct vnode *parent_vn, uint32_t dir_ino, uint32_t depth) {
    if (depth >= EXT2_MAX_DEPTH) {
        return 0;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode dir;
    if (read_inode_locked(dir_ino, &dir) != 0) {
        spin_unlock(&g_ext2_lock);
        return 0;
    }
    uint32_t num_blks = (dir.i_size + g_block_size - 1U) / g_block_size;
    spin_unlock(&g_ext2_lock);

    size_t loaded = 0;
    uint8_t *block_copy = (uint8_t *)kmalloc(g_block_size);
    if (!block_copy) {
        return 0;
    }

    for (uint32_t i = 0; i < num_blks; i++) {
        spin_lock(&g_ext2_lock);
        uint32_t blk = get_data_block_locked(&dir, i, false);
        if (blk == 0) {
            spin_unlock(&g_ext2_lock);
            continue;
        }
        struct bcache_buf *b = bcache_get(blk, g_block_size);
        if (!b) {
            spin_unlock(&g_ext2_lock);
            break;
        }
        memcpy(block_copy, b->data, g_block_size);
        bcache_release(b);
        spin_unlock(&g_ext2_lock);

        uint32_t off = 0;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(block_copy + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            if (ent->inode != 0 && ent->name_len > 0 && ent->name_len < VFS_NAME_MAX) {
                uint32_t child_ino = ent->inode;
                uint8_t nlen = ent->name_len;
                char name[VFS_NAME_MAX];
                memcpy(name, ent->name, nlen);
                name[nlen] = '\0';

                bool skip = (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                             (depth == 0 && strcmp(name, "lost+found") == 0));
                if (!skip) {
                    struct ext2_inode cinode;
                    spin_lock(&g_ext2_lock);
                    int rrc = read_inode_locked(child_ino, &cinode);
                    spin_unlock(&g_ext2_lock);
                    if (rrc == 0) {
                        uint16_t fmt = cinode.i_mode & EXT2_S_IFMT;
                        if (fmt == EXT2_S_IFREG || fmt == EXT2_S_IFDIR) {
                            struct ext2_vnode_priv *priv =
                                (struct ext2_vnode_priv *)kmalloc(sizeof(*priv));
                            if (priv) {
                                priv->ino = child_ino;
                                bool is_dir = (fmt == EXT2_S_IFDIR);
                                struct vnode *child = vfs_attach_child(
                                    parent_vn, name,
                                    is_dir ? VNODE_DIR : VNODE_FILE,
                                    is_dir ? &g_ext2_dir_ops : &g_ext2_file_ops,
                                    priv, cinode.i_size);
                                if (child) {
                                    loaded++;
                                    if (is_dir) {
                                        loaded += mount_dir_recursive(child, child_ino, depth + 1U);
                                    }
                                } else {
                                    kfree(priv);
                                }
                            }
                        }
                    }
                }
            }
            off += ent->rec_len;
        }
    }

    kfree(block_copy);
    return loaded;
}

bool ext2_mount(const char *mount_path) {
    if (!virtio_blk_is_ready() || !mount_path) {
        return false;
    }

    if (!bcache_init()) {
        return false;
    }

    /* Read superblock at byte offset 1024 (sectors 2..3) to learn block size */
    uint8_t sb_raw[1024];
    if (virtio_blk_read_sector(2, sb_raw) != 0 ||
        virtio_blk_read_sector(3, sb_raw + 512) != 0) {
        kprintf("[ext2] failed to read superblock\n");
        return false;
    }

    memcpy(&g_sb, sb_raw, sizeof(g_sb));
    if (g_sb.s_magic != EXT2_MAGIC) {
        kprintf("[ext2] invalid magic 0x%x\n", g_sb.s_magic);
        return false;
    }

    g_block_size = 1024U << g_sb.s_log_block_size;
    if (g_block_size > EXT2_MAX_BLOCK || g_block_size < 1024U) {
        kprintf("[ext2] unsupported block size %u\n", g_block_size);
        return false;
    }
    g_inode_size = (g_sb.s_rev_level >= 1 && g_sb.s_inode_size >= 128U) ? g_sb.s_inode_size : 128U;
    g_sectors_per_block = g_block_size / (uint32_t)VIRTIO_SECTOR_SIZE;
    g_ptrs_per_block = g_block_size / sizeof(uint32_t);

    /* Load block group descriptor 0 through LRU block cache */
    uint32_t bgd_blk = g_sb.s_first_data_block + 1U;
    struct bcache_buf *bgd_buf = bcache_get(bgd_blk, g_block_size);
    if (!bgd_buf) {
        kprintf("[ext2] failed to read block group descriptor\n");
        return false;
    }
    memcpy(&g_bgd, bgd_buf->data, sizeof(g_bgd));
    bcache_release(bgd_buf);

    strncpy(g_mount_path, mount_path, sizeof(g_mount_path) - 1);
    g_mount_path[sizeof(g_mount_path) - 1] = '\0';

    struct vnode *mp = vfs_mkdir_p(mount_path);
    if (!mp) {
        return false;
    }
    struct ext2_vnode_priv *root_priv = (struct ext2_vnode_priv *)kmalloc(sizeof(*root_priv));
    if (!root_priv) {
        return false;
    }
    root_priv->ino = EXT2_ROOT_INO;
    mp->ops = &g_ext2_dir_ops;
    mp->priv = root_priv;
    g_mounted = true;

    size_t loaded = mount_dir_recursive(mp, EXT2_ROOT_INO, 0);

    kprintf("[init] ext2 mounted at %s (block=%u B, inode=%u B, free_blks=%u, free_inos=%u, entries=%lu)\n",
            mount_path, g_block_size, g_inode_size,
            g_bgd.bg_free_blocks_count, g_bgd.bg_free_inodes_count, (uint64_t)loaded);
    return true;
}

bool ext2_is_mounted(void) {
    return g_mounted;
}

int ext2_sync(void) {
    if (!g_mounted) {
        return 0;
    }
    return bcache_sync();
}

void ext2_print_info(void) {
    if (!g_mounted) {
        kprintf("[ext2] not mounted\n");
        return;
    }
    spin_lock(&g_ext2_lock);
    kprintf("[ext2] mount=%s block=%u B inode=%u B blocks=%u/%u free inodes=%u/%u free dirs=%u\n",
            g_mount_path, g_block_size, g_inode_size,
            g_bgd.bg_free_blocks_count, g_sb.s_blocks_count,
            g_bgd.bg_free_inodes_count, g_sb.s_inodes_count,
            g_bgd.bg_used_dirs_count);
    spin_unlock(&g_ext2_lock);

    struct bcache_stats bs;
    bcache_get_stats(&bs);
    uint64_t total = bs.hits + bs.misses;
    uint64_t rate_x10 = (total > 0) ? ((bs.hits * 1000ULL) / total) : 0ULL;
    kprintf("[bcache] %u/%u valid (%u dirty) hits=%lu misses=%lu (%lu.%lu%%) evict=%lu wb=%lu sync=%lu\n",
            bs.valid_count, bs.capacity, bs.dirty_count,
            bs.hits, bs.misses, rate_x10 / 10ULL, rate_x10 % 10ULL,
            bs.evictions, bs.writebacks, bs.sync_calls);
}
