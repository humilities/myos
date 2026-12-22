#include "fs/vfs.h"
#include "arch/riscv64/trap.h"
#include "drivers/uart.h"
#include "lib/spinlock.h"
#include "mm/kmalloc.h"
#include "mm/pmm.h"
#include "string.h"

static struct spinlock g_vfs_lock = SPINLOCK_INIT("vfs");
static struct vnode *g_root = NULL;
static uint64_t g_next_ino = 1;

/* ---------- Small buffer formatter for /proc files ---------- */

struct strbuf {
    char *buf;
    size_t cap;
    size_t len;
};

static void sb_append_char(struct strbuf *sb, char c) {
    if (sb->len + 1 < sb->cap) {
        sb->buf[sb->len++] = c;
        sb->buf[sb->len] = '\0';
    }
}

static void sb_append_str(struct strbuf *sb, const char *s) {
    while (*s) {
        sb_append_char(sb, *s++);
    }
}

static void sb_append_u64(struct strbuf *sb, uint64_t val) {
    char tmp[24];
    int i = 0;
    if (val == 0) {
        sb_append_char(sb, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (i > 0) {
        sb_append_char(sb, tmp[--i]);
    }
}

static ssize_t slice_read(const char *src, size_t src_len, size_t offset, void *buf, size_t count) {
    if (offset >= src_len || count == 0) {
        return 0;
    }
    size_t avail = src_len - offset;
    if (avail > count) {
        avail = count;
    }
    memcpy(buf, src + offset, avail);
    return (ssize_t)avail;
}

/* ---------- /dev character devices ---------- */

static ssize_t console_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    if (count == 0) {
        return 0;
    }
    int ch = uart_getc_blocking();
    if (ch < 0) {
        return 0;
    }
    if (ch == '\r') {
        ch = '\n';
    }
    *(char *)buf = (char)ch;
    return 1;
}

static ssize_t console_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    const char *p = (const char *)buf;
    for (size_t i = 0; i < count; i++) {
        if (p[i] == '\n') {
            uart_putc('\r');
        }
        uart_putc(p[i]);
    }
    return (ssize_t)count;
}

static ssize_t null_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    UNUSED(buf);
    UNUSED(count);
    return 0;
}

static ssize_t null_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    UNUSED(buf);
    return (ssize_t)count;
}

static ssize_t zero_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    UNUSED(offset);
    memset(buf, 0, count);
    return (ssize_t)count;
}

static const struct vnode_ops g_console_ops = {
    .read = console_read,
    .write = console_write,
};

static const struct vnode_ops g_null_ops = {
    .read = null_read,
    .write = null_write,
};

static const struct vnode_ops g_zero_ops = {
    .read = zero_read,
    .write = null_write,
};

/* ---------- /proc virtual files ---------- */

static ssize_t proc_version_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    static const char version_str[] = "MyOS 0.4.0 (riscv64) Linux-like POSIX kernel\n";
    return slice_read(version_str, sizeof(version_str) - 1, offset, buf, count);
}

static ssize_t proc_uptime_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    uint64_t ticks = timer_get_ticks();
    char tmp[64];
    struct strbuf sb = { .buf = tmp, .cap = sizeof(tmp), .len = 0 };
    sb_append_u64(&sb, ticks / TIMER_FREQ_HZ);
    sb_append_char(&sb, '.');
    sb_append_u64(&sb, (ticks % TIMER_FREQ_HZ) * (100ULL / TIMER_FREQ_HZ));
    sb_append_str(&sb, " (ticks=");
    sb_append_u64(&sb, ticks);
    sb_append_str(&sb, ")\n");
    return slice_read(tmp, sb.len, offset, buf, count);
}

static ssize_t proc_meminfo_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    struct pmm_stats st;
    pmm_get_stats(&st);

    uint64_t total_kb = st.total_pages * (PAGE_SIZE / 1024UL);
    uint64_t used_kb  = st.used_pages  * (PAGE_SIZE / 1024UL);
    uint64_t free_kb  = st.free_pages  * (PAGE_SIZE / 1024UL);

    char tmp[256];
    struct strbuf sb = { .buf = tmp, .cap = sizeof(tmp), .len = 0 };
    sb_append_str(&sb, "MemTotal:  ");
    sb_append_u64(&sb, total_kb);
    sb_append_str(&sb, " kB\nMemUsed:   ");
    sb_append_u64(&sb, used_kb);
    sb_append_str(&sb, " kB\nMemFree:   ");
    sb_append_u64(&sb, free_kb);
    sb_append_str(&sb, " kB\nPageSize:  4096 B\n");
    return slice_read(tmp, sb.len, offset, buf, count);
}

static const struct vnode_ops g_proc_version_ops = { .read = proc_version_read, .write = NULL };
static const struct vnode_ops g_proc_uptime_ops  = { .read = proc_uptime_read,  .write = NULL };
static const struct vnode_ops g_proc_meminfo_ops = { .read = proc_meminfo_read, .write = NULL };

/* ---------- Tree helpers ---------- */

static struct vnode *alloc_vnode(const char *name, enum vnode_type type,
                                 const struct vnode_ops *ops, void *priv, size_t size) {
    struct vnode *vn = (struct vnode *)kmalloc(sizeof(struct vnode));
    if (!vn) {
        return NULL;
    }
    memset(vn, 0, sizeof(*vn));
    vn->ino = g_next_ino++;
    strncpy(vn->name, name, VFS_NAME_MAX - 1);
    vn->type = type;
    vn->ops = ops;
    vn->priv = priv;
    vn->size = size;
    return vn;
}

static struct vnode *find_child_locked(struct vnode *dir, const char *name) {
    if (!dir || dir->type != VNODE_DIR) {
        return NULL;
    }
    if (strcmp(name, ".") == 0) {
        return dir;
    }
    if (strcmp(name, "..") == 0) {
        return dir->parent ? dir->parent : dir;
    }
    for (struct vnode *c = dir->first_child; c; c = c->next_sibling) {
        if (strcmp(c->name, name) == 0) {
            return c;
        }
    }
    return NULL;
}

static void add_child_locked(struct vnode *dir, struct vnode *child) {
    child->parent = dir;
    child->next_sibling = NULL;
    if (!dir->first_child) {
        dir->first_child = child;
    } else {
        struct vnode *tail = dir->first_child;
        while (tail->next_sibling) {
            tail = tail->next_sibling;
        }
        tail->next_sibling = child;
    }
}

static bool next_component(const char **cursor, char *out, size_t out_size) {
    const char *p = *cursor;
    while (*p == '/') {
        p++;
    }
    if (*p == '\0') {
        *cursor = p;
        return false;
    }
    size_t len = 0;
    while (*p != '\0' && *p != '/') {
        if (len + 1 < out_size) {
            out[len++] = *p;
        }
        p++;
    }
    out[len] = '\0';
    *cursor = p;
    return true;
}

static struct vnode *lookup_locked(const char *path) {
    if (!path || !g_root) {
        return NULL;
    }
    struct vnode *cur = g_root;
    const char *p = path;
    char comp[VFS_NAME_MAX];

    while (next_component(&p, comp, sizeof(comp))) {
        cur = find_child_locked(cur, comp);
        if (!cur) {
            return NULL;
        }
    }
    return cur;
}

static struct vnode *mkdir_p_locked(const char *path) {
    if (!path || !g_root) {
        return NULL;
    }
    struct vnode *cur = g_root;
    const char *p = path;
    char comp[VFS_NAME_MAX];

    while (next_component(&p, comp, sizeof(comp))) {
        struct vnode *child = find_child_locked(cur, comp);
        if (!child) {
            child = alloc_vnode(comp, VNODE_DIR, NULL, NULL, 0);
            if (!child) {
                return NULL;
            }
            add_child_locked(cur, child);
        } else if (child->type != VNODE_DIR) {
            return NULL;
        }
        cur = child;
    }
    return cur;
}

/* ---------- Public VFS API ---------- */

void vfs_init(void) {
    g_root = alloc_vnode("", VNODE_DIR, NULL, NULL, 0);
    if (!g_root) {
        return;
    }
    g_root->parent = g_root;

    vfs_mkdir_p("/bin");
    vfs_mkdir_p("/dev");
    vfs_mkdir_p("/etc");
    vfs_mkdir_p("/proc");

    vfs_add_file("/dev/console", VNODE_CHARDEV, &g_console_ops, NULL, 0);
    vfs_add_file("/dev/null",    VNODE_CHARDEV, &g_null_ops,    NULL, 0);
    vfs_add_file("/dev/zero",    VNODE_CHARDEV, &g_zero_ops,    NULL, 0);

    vfs_add_file("/proc/version", VNODE_FILE, &g_proc_version_ops, NULL, 0);
    vfs_add_file("/proc/uptime",  VNODE_FILE, &g_proc_uptime_ops,  NULL, 0);
    vfs_add_file("/proc/meminfo", VNODE_FILE, &g_proc_meminfo_ops, NULL, 0);
}

struct vnode *vfs_lookup(const char *path) {
    spin_lock(&g_vfs_lock);
    struct vnode *vn = lookup_locked(path);
    spin_unlock(&g_vfs_lock);
    return vn;
}

struct vnode *vfs_mkdir_p(const char *path) {
    spin_lock(&g_vfs_lock);
    struct vnode *dir = mkdir_p_locked(path);
    spin_unlock(&g_vfs_lock);
    return dir;
}

struct vnode *vfs_add_file(const char *path, enum vnode_type type,
                           const struct vnode_ops *ops, void *priv, size_t size) {
    if (!path || path[0] == '\0') {
        return NULL;
    }

    char parent_path[VFS_PATH_MAX];
    char leaf[VFS_NAME_MAX];

    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }

    size_t slash = len;
    while (slash > 0 && path[slash - 1] != '/') {
        slash--;
    }

    if (slash == 0) {
        strncpy(parent_path, "/", sizeof(parent_path) - 1);
        parent_path[sizeof(parent_path) - 1] = '\0';
        size_t nlen = len < VFS_NAME_MAX - 1 ? len : VFS_NAME_MAX - 1;
        memcpy(leaf, path, nlen);
        leaf[nlen] = '\0';
    } else {
        size_t plen = slash > 1 ? slash - 1 : 1;
        if (plen >= sizeof(parent_path)) {
            return NULL;
        }
        memcpy(parent_path, path, plen);
        parent_path[plen] = '\0';

        size_t nlen = len - slash;
        if (nlen == 0 || nlen >= sizeof(leaf)) {
            return NULL;
        }
        memcpy(leaf, path + slash, nlen);
        leaf[nlen] = '\0';
    }

    spin_lock(&g_vfs_lock);
    struct vnode *dir = mkdir_p_locked(parent_path);
    if (!dir) {
        spin_unlock(&g_vfs_lock);
        return NULL;
    }

    struct vnode *existing = find_child_locked(dir, leaf);
    if (existing) {
        existing->type = type;
        existing->ops = ops;
        existing->priv = priv;
        existing->size = size;
        spin_unlock(&g_vfs_lock);
        return existing;
    }

    struct vnode *vn = alloc_vnode(leaf, type, ops, priv, size);
    if (!vn) {
        spin_unlock(&g_vfs_lock);
        return NULL;
    }
    add_child_locked(dir, vn);
    spin_unlock(&g_vfs_lock);
    return vn;
}

struct file *vfs_open(const char *path, uint32_t flags) {
    struct vnode *vn = vfs_lookup(path);
    if (!vn) {
        return NULL;
    }

    struct file *f = (struct file *)kmalloc(sizeof(struct file));
    if (!f) {
        return NULL;
    }
    f->vnode = vn;
    f->offset = 0;
    f->flags = flags;
    f->refcount = 1;
    return f;
}

struct file *vfs_file_dup(struct file *f) {
    if (!f) {
        return NULL;
    }
    spin_lock(&g_vfs_lock);
    f->refcount++;
    spin_unlock(&g_vfs_lock);
    return f;
}

void vfs_close(struct file *f) {
    if (!f) {
        return;
    }
    bool should_free = false;
    spin_lock(&g_vfs_lock);
    f->refcount--;
    if (f->refcount <= 0) {
        should_free = true;
    }
    spin_unlock(&g_vfs_lock);

    if (should_free) {
        kfree(f);
    }
}

ssize_t vfs_read(struct file *f, void *buf, size_t count) {
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->read) {
        return -1;
    }
    ssize_t n = f->vnode->ops->read(f->vnode, f->offset, buf, count);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
}

ssize_t vfs_write(struct file *f, const void *buf, size_t count) {
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->write) {
        return -1;
    }
    ssize_t n = f->vnode->ops->write(f->vnode, f->offset, buf, count);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
}

static uint8_t vnode_dtype(enum vnode_type type) {
    switch (type) {
        case VNODE_DIR:     return DT_DIR;
        case VNODE_CHARDEV: return DT_CHR;
        case VNODE_FILE:    return DT_REG;
        default:            return DT_UNKNOWN;
    }
}

ssize_t vfs_getdents64(struct file *f, void *buf, size_t count) {
    if (!f || !f->vnode || f->vnode->type != VNODE_DIR) {
        return -1;
    }

    uint8_t *out = (uint8_t *)buf;
    size_t written = 0;

    spin_lock(&g_vfs_lock);
    struct vnode *dir = f->vnode;

    while (true) {
        uint64_t ino = 0;
        uint8_t dtype = DT_UNKNOWN;
        const char *name = NULL;

        if (f->offset == 0) {
            ino = dir->ino;
            dtype = DT_DIR;
            name = ".";
        } else if (f->offset == 1) {
            ino = dir->parent ? dir->parent->ino : dir->ino;
            dtype = DT_DIR;
            name = "..";
        } else {
            size_t idx = f->offset - 2;
            struct vnode *c = dir->first_child;
            while (c && idx > 0) {
                c = c->next_sibling;
                idx--;
            }
            if (!c) {
                break;
            }
            ino = c->ino;
            dtype = vnode_dtype(c->type);
            name = c->name;
        }

        size_t name_len = strlen(name);
        size_t reclen = (offsetof(struct linux_dirent64, d_name) + name_len + 1U + 7U) & ~7U;
        if (written + reclen > count) {
            break;
        }

        struct linux_dirent64 *ent = (struct linux_dirent64 *)(out + written);
        memset(ent, 0, reclen);
        ent->d_ino = ino;
        ent->d_off = (int64_t)(f->offset + 1);
        ent->d_reclen = (uint16_t)reclen;
        ent->d_type = dtype;
        memcpy(ent->d_name, name, name_len + 1U);

        written += reclen;
        f->offset++;
    }

    spin_unlock(&g_vfs_lock);
    return (ssize_t)written;
}
