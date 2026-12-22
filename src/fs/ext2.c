#include "fs/ext2.h"
#include "drivers/virtio_blk.h"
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
#define EXT2_NDIR_BLOCKS 12U
#define EXT2_IND_BLOCK   12U
#define EXT2_MAX_BLOCK   4096U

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

static struct spinlock g_ext2_lock = SPINLOCK_INIT("ext2");
static bool g_mounted = false;
static uint32_t g_block_size = 0;
static uint32_t g_inode_size = 0;
static uint32_t g_sectors_per_block = 0;
static uint32_t g_ptrs_per_block = 0;
static struct ext2_superblock g_sb;
static struct ext2_group_desc g_bgd;
static uint8_t g_sb_block[EXT2_MAX_BLOCK];
static uint8_t g_blk_buf[EXT2_MAX_BLOCK];
static uint8_t g_ind_buf[EXT2_MAX_BLOCK];

static int flush_super_locked(void) {
    uint32_t sb_block_idx = (g_block_size == 1024U) ? 1U : 0U;
    uint32_t sb_off = (g_block_size == 1024U) ? 0U : 1024U;

    if (virtio_blk_read_block(sb_block_idx, g_block_size, g_sb_block) != 0) {
        return -1;
    }
    memcpy(g_sb_block + sb_off, &g_sb, sizeof(g_sb));
    if (virtio_blk_write_block(sb_block_idx, g_block_size, g_sb_block) != 0) {
        return -1;
    }

    uint32_t bgd_block_idx = g_sb.s_first_data_block + 1U;
    if (virtio_blk_read_block(bgd_block_idx, g_block_size, g_sb_block) != 0) {
        return -1;
    }
    memcpy(g_sb_block, &g_bgd, sizeof(g_bgd));
    if (virtio_blk_write_block(bgd_block_idx, g_block_size, g_sb_block) != 0) {
        return -1;
    }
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

    if (virtio_blk_read_block(blk, g_block_size, g_blk_buf) != 0) {
        return -1;
    }
    memcpy(out, g_blk_buf + off, sizeof(*out));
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

    if (virtio_blk_read_block(blk, g_block_size, g_blk_buf) != 0) {
        return -1;
    }
    memcpy(g_blk_buf + off, in, sizeof(*in));
    return virtio_blk_write_block(blk, g_block_size, g_blk_buf);
}

static uint32_t alloc_block_locked(void) {
    if (g_bgd.bg_free_blocks_count == 0) {
        return 0;
    }
    if (virtio_blk_read_block(g_bgd.bg_block_bitmap, g_block_size, g_blk_buf) != 0) {
        return 0;
    }

    uint32_t max_bits = g_sb.s_blocks_per_group;
    if (max_bits > g_sb.s_blocks_count - g_sb.s_first_data_block) {
        max_bits = g_sb.s_blocks_count - g_sb.s_first_data_block;
    }

    for (uint32_t bit = 0; bit < max_bits; bit++) {
        uint32_t byte_i = bit >> 3;
        uint8_t mask = (uint8_t)(1U << (bit & 7U));
        if ((g_blk_buf[byte_i] & mask) == 0U) {
            g_blk_buf[byte_i] |= mask;
            if (virtio_blk_write_block(g_bgd.bg_block_bitmap, g_block_size, g_blk_buf) != 0) {
                return 0;
            }
            uint32_t phys_blk = g_sb.s_first_data_block + bit;
            g_bgd.bg_free_blocks_count--;
            g_sb.s_free_blocks_count--;
            flush_super_locked();

            memset(g_blk_buf, 0, g_block_size);
            virtio_blk_write_block(phys_blk, g_block_size, g_blk_buf);
            return phys_blk;
        }
    }
    return 0;
}

static void free_block_locked(uint32_t phys_blk) {
    if (phys_blk < g_sb.s_first_data_block || phys_blk >= g_sb.s_blocks_count) {
        return;
    }
    uint32_t bit = phys_blk - g_sb.s_first_data_block;
    if (virtio_blk_read_block(g_bgd.bg_block_bitmap, g_block_size, g_blk_buf) != 0) {
        return;
    }
    uint32_t byte_i = bit >> 3;
    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if ((g_blk_buf[byte_i] & mask) != 0U) {
        g_blk_buf[byte_i] &= (uint8_t)~mask;
        virtio_blk_write_block(g_bgd.bg_block_bitmap, g_block_size, g_blk_buf);
        g_bgd.bg_free_blocks_count++;
        g_sb.s_free_blocks_count++;
        flush_super_locked();
    }
}

static uint32_t alloc_inode_locked(void) {
    if (g_bgd.bg_free_inodes_count == 0) {
        return 0;
    }
    if (virtio_blk_read_block(g_bgd.bg_inode_bitmap, g_block_size, g_blk_buf) != 0) {
        return 0;
    }

    uint32_t start = (g_sb.s_rev_level >= 1 && g_sb.s_first_ino > 0) ? (g_sb.s_first_ino - 1U) : 10U;
    for (uint32_t bit = start; bit < g_sb.s_inodes_per_group; bit++) {
        uint32_t byte_i = bit >> 3;
        uint8_t mask = (uint8_t)(1U << (bit & 7U));
        if ((g_blk_buf[byte_i] & mask) == 0U) {
            g_blk_buf[byte_i] |= mask;
            if (virtio_blk_write_block(g_bgd.bg_inode_bitmap, g_block_size, g_blk_buf) != 0) {
                return 0;
            }
            g_bgd.bg_free_inodes_count--;
            g_sb.s_free_inodes_count--;
            flush_super_locked();
            return bit + 1U;
        }
    }
    return 0;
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

    if (virtio_blk_read_block(inode->i_block[EXT2_IND_BLOCK], g_block_size, g_ind_buf) != 0) {
        return 0;
    }
    uint32_t *ptrs = (uint32_t *)g_ind_buf;
    if (ptrs[ind_idx] == 0 && alloc) {
        uint32_t blk = alloc_block_locked();
        if (blk == 0) {
            return 0;
        }
        /* Re-read indirect block because alloc_block_locked uses g_blk_buf (not g_ind_buf) */
        ptrs[ind_idx] = blk;
        if (virtio_blk_write_block(inode->i_block[EXT2_IND_BLOCK], g_block_size, g_ind_buf) != 0) {
            return 0;
        }
        inode->i_blocks += g_sectors_per_block;
    }
    return ptrs[ind_idx];
}

static int dir_add_entry_locked(uint32_t dir_ino, uint32_t child_ino, const char *name, uint8_t ftype) {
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

    for (uint32_t i = 0; i < num_blks && i < EXT2_NDIR_BLOCKS; i++) {
        uint32_t blk = dir.i_block[i];
        if (blk == 0) {
            continue;
        }
        if (virtio_blk_read_block(blk, g_block_size, g_blk_buf) != 0) {
            return -1;
        }

        uint32_t off = 0;
        while (off + 8U <= g_block_size) {
            struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(g_blk_buf + off);
            if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                break;
            }
            uint16_t actual = (ent->inode == 0) ? 0U : (uint16_t)((8U + ent->name_len + 3U) & ~3U);
            if (ent->rec_len >= actual + needed) {
                if (ent->inode == 0) {
                    ent->inode = child_ino;
                    ent->name_len = (uint8_t)nlen;
                    ent->file_type = ftype;
                    memcpy(ent->name, name, nlen);
                } else {
                    uint16_t old_rec = ent->rec_len;
                    ent->rec_len = actual;
                    struct ext2_dir_entry *n = (struct ext2_dir_entry *)(g_blk_buf + off + actual);
                    n->inode = child_ino;
                    n->rec_len = (uint16_t)(old_rec - actual);
                    n->name_len = (uint8_t)nlen;
                    n->file_type = ftype;
                    memcpy(n->name, name, nlen);
                }
                return virtio_blk_write_block(blk, g_block_size, g_blk_buf);
            }
            off += ent->rec_len;
        }
    }

    /* No room in existing directory blocks: allocate a new direct block */
    if (num_blks >= EXT2_NDIR_BLOCKS) {
        return -1;
    }
    uint32_t new_blk = alloc_block_locked();
    if (new_blk == 0) {
        return -1;
    }
    memset(g_blk_buf, 0, g_block_size);
    struct ext2_dir_entry *n = (struct ext2_dir_entry *)g_blk_buf;
    n->inode = child_ino;
    n->rec_len = (uint16_t)g_block_size;
    n->name_len = (uint8_t)nlen;
    n->file_type = ftype;
    memcpy(n->name, name, nlen);
    if (virtio_blk_write_block(new_blk, g_block_size, g_blk_buf) != 0) {
        return -1;
    }

    dir.i_block[num_blks] = new_blk;
    dir.i_size += g_block_size;
    dir.i_blocks += g_sectors_per_block;
    return write_inode_locked(dir_ino, &dir);
}

/* ---------- VFS ops ---------- */

static ssize_t ext2_file_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)vn->priv;
    if (!priv || count == 0) {
        return 0;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(priv->ino, &inode) != 0) {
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
            if (virtio_blk_read_block(phys, g_block_size, g_blk_buf) != 0) {
                spin_unlock(&g_ext2_lock);
                return (done > 0) ? (ssize_t)done : -1;
            }
            memcpy(dst + done, g_blk_buf + off_in_blk, chunk);
        }
        done += chunk;
    }

    spin_unlock(&g_ext2_lock);
    return (ssize_t)done;
}

static ssize_t ext2_file_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)vn->priv;
    if (!priv || count == 0) {
        return 0;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(priv->ino, &inode) != 0) {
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

        uint32_t phys = get_data_block_locked(&inode, logical, true);
        if (phys == 0) {
            break;
        }
        if (virtio_blk_read_block(phys, g_block_size, g_blk_buf) != 0) {
            break;
        }
        memcpy(g_blk_buf + off_in_blk, src + done, chunk);
        if (virtio_blk_write_block(phys, g_block_size, g_blk_buf) != 0) {
            break;
        }
        done += chunk;
    }

    if (offset + done > inode.i_size) {
        inode.i_size = (uint32_t)(offset + done);
    }
    write_inode_locked(priv->ino, &inode);
    vn->size = inode.i_size;

    spin_unlock(&g_ext2_lock);
    return (done > 0) ? (ssize_t)done : -1;
}

static int ext2_file_truncate(struct vnode *vn) {
    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)vn->priv;
    if (!priv) {
        return -1;
    }

    spin_lock(&g_ext2_lock);
    struct ext2_inode inode;
    if (read_inode_locked(priv->ino, &inode) != 0) {
        spin_unlock(&g_ext2_lock);
        return -1;
    }

    for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++) {
        if (inode.i_block[i] != 0) {
            free_block_locked(inode.i_block[i]);
            inode.i_block[i] = 0;
        }
    }
    if (inode.i_block[EXT2_IND_BLOCK] != 0) {
        uint32_t ind_blk = inode.i_block[EXT2_IND_BLOCK];
        if (virtio_blk_read_block(ind_blk, g_block_size, g_ind_buf) == 0) {
            uint32_t *ptrs = (uint32_t *)g_ind_buf;
            for (uint32_t i = 0; i < g_ptrs_per_block; i++) {
                if (ptrs[i] != 0) {
                    free_block_locked(ptrs[i]);
                }
            }
        }
        free_block_locked(ind_blk);
        inode.i_block[EXT2_IND_BLOCK] = 0;
    }

    inode.i_size = 0;
    inode.i_blocks = 0;
    write_inode_locked(priv->ino, &inode);
    vn->size = 0;

    spin_unlock(&g_ext2_lock);
    return 0;
}

static const struct vnode_ops g_ext2_file_ops = {
    .read = ext2_file_read,
    .write = ext2_file_write,
    .truncate = ext2_file_truncate,
};

static char g_mount_path[VFS_PATH_MAX];

static struct vnode *ext2_vfs_create(struct vnode *dir, const char *name) {
    UNUSED(dir);
    if (!g_mounted || !name || name[0] == '\0') {
        return NULL;
    }

    spin_lock(&g_ext2_lock);
    uint32_t ino = alloc_inode_locked();
    if (ino == 0) {
        spin_unlock(&g_ext2_lock);
        return NULL;
    }

    struct ext2_inode inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode = EXT2_S_IFREG | 0644U;
    inode.i_links_count = 1U;
    if (write_inode_locked(ino, &inode) != 0) {
        spin_unlock(&g_ext2_lock);
        return NULL;
    }
    if (dir_add_entry_locked(EXT2_ROOT_INO, ino, name, EXT2_FT_REG_FILE) != 0) {
        spin_unlock(&g_ext2_lock);
        return NULL;
    }
    spin_unlock(&g_ext2_lock);

    struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)kmalloc(sizeof(*priv));
    if (!priv) {
        return NULL;
    }
    priv->ino = ino;

    char full_path[VFS_PATH_MAX];
    size_t mpl = strlen(g_mount_path);
    size_t nlen = strlen(name);
    if (mpl + 1 + nlen >= sizeof(full_path)) {
        kfree(priv);
        return NULL;
    }
    memcpy(full_path, g_mount_path, mpl);
    full_path[mpl] = '/';
    memcpy(full_path + mpl + 1, name, nlen + 1);

    return vfs_add_file(full_path, VNODE_FILE, &g_ext2_file_ops, priv, 0);
}

static const struct vnode_ops g_ext2_dir_ops = {
    .create = ext2_vfs_create,
};

bool ext2_mount(const char *mount_path) {
    if (!virtio_blk_is_ready() || !mount_path) {
        return false;
    }

    /* Read superblock at byte offset 1024 (sectors 2..3) */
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

    /* Read block group descriptor 0 */
    uint32_t bgd_blk = g_sb.s_first_data_block + 1U;
    if (virtio_blk_read_block(bgd_blk, g_block_size, g_blk_buf) != 0) {
        kprintf("[ext2] failed to read block group descriptor\n");
        return false;
    }
    memcpy(&g_bgd, g_blk_buf, sizeof(g_bgd));

    strncpy(g_mount_path, mount_path, sizeof(g_mount_path) - 1);
    g_mount_path[sizeof(g_mount_path) - 1] = '\0';

    struct vnode *mp = vfs_mkdir_p(mount_path);
    if (!mp) {
        return false;
    }
    mp->ops = &g_ext2_dir_ops;
    g_mounted = true;

    /* Populate VFS with existing regular files from root inode (ino 2) */
    struct ext2_inode root;
    size_t loaded = 0;
    uint8_t dir_buf[EXT2_MAX_BLOCK];
    if (read_inode_locked(EXT2_ROOT_INO, &root) == 0) {
        uint32_t num_blks = root.i_size / g_block_size;
        for (uint32_t i = 0; i < num_blks && i < EXT2_NDIR_BLOCKS; i++) {
            uint32_t blk = root.i_block[i];
            if (blk == 0) {
                continue;
            }
            if (virtio_blk_read_block(blk, g_block_size, dir_buf) != 0) {
                break;
            }
            uint32_t off = 0;
            while (off + 8U <= g_block_size) {
                struct ext2_dir_entry *ent = (struct ext2_dir_entry *)(dir_buf + off);
                if (ent->rec_len < 8U || off + ent->rec_len > g_block_size) {
                    break;
                }
                if (ent->inode != 0 && ent->name_len > 0 && ent->name_len < VFS_NAME_MAX) {
                    uint32_t child_ino = ent->inode;
                    uint8_t name_len = ent->name_len;
                    char name[VFS_NAME_MAX];
                    memcpy(name, ent->name, name_len);
                    name[name_len] = '\0';
                    if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0 &&
                        strcmp(name, "lost+found") != 0) {
                        struct ext2_inode finode;
                        if (read_inode_locked(child_ino, &finode) == 0 &&
                            (finode.i_mode & EXT2_S_IFMT) == EXT2_S_IFREG) {
                            struct ext2_vnode_priv *priv = (struct ext2_vnode_priv *)kmalloc(sizeof(*priv));
                            if (priv) {
                                priv->ino = child_ino;
                                char full_path[VFS_PATH_MAX];
                                size_t mpl = strlen(mount_path);
                                memcpy(full_path, mount_path, mpl);
                                full_path[mpl] = '/';
                                memcpy(full_path + mpl + 1, name, name_len + 1);
                                vfs_add_file(full_path, VNODE_FILE, &g_ext2_file_ops,
                                             priv, finode.i_size);
                                loaded++;
                            }
                        }
                    }
                }
                off += ent->rec_len;
            }
        }
    }

    kprintf("[init] ext2 mounted at %s (block=%u B, inode=%u B, free_blks=%u, free_inos=%u, files=%lu)\n",
            mount_path, g_block_size, g_inode_size,
            g_bgd.bg_free_blocks_count, g_bgd.bg_free_inodes_count, (uint64_t)loaded);
    return true;
}

bool ext2_is_mounted(void) {
    return g_mounted;
}

void ext2_print_info(void) {
    if (!g_mounted) {
        kprintf("[ext2] not mounted\n");
        return;
    }
    spin_lock(&g_ext2_lock);
    kprintf("[ext2] mount=%s block=%u B inode=%u B blocks=%u/%u free inodes=%u/%u free\n",
            g_mount_path, g_block_size, g_inode_size,
            g_bgd.bg_free_blocks_count, g_sb.s_blocks_count,
            g_bgd.bg_free_inodes_count, g_sb.s_inodes_count);
    spin_unlock(&g_ext2_lock);
}
