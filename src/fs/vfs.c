#include "fs/vfs.h"
#include "arch/riscv64/cpu.h"
#include "arch/riscv64/trap.h"
#include "drivers/tty.h"
#include "lib/spinlock.h"
#include "mm/kmalloc.h"
#include "mm/pmm.h"
#include "proc/task.h"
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

static const struct vnode_ops g_null_ops = { .read = null_read, .write = null_write };
static const struct vnode_ops g_zero_ops = { .read = zero_read, .write = null_write };

/* ---------- /proc virtual files ---------- */

static ssize_t proc_version_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    static const char version_str[] = "MyOS 0.7.0 (riscv64) SOTA Terminal-First POSIX kernel\n";
    return slice_read(version_str, sizeof(version_str) - 1, offset, buf, count);
}

static ssize_t proc_uptime_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    uint64_t ticks = timer_get_ticks();
    uint64_t frac = ((ticks % TIMER_FREQ_HZ) * 100ULL) / TIMER_FREQ_HZ;
    char tmp[64];
    struct strbuf sb = { .buf = tmp, .cap = sizeof(tmp), .len = 0 };
    sb_append_u64(&sb, ticks / TIMER_FREQ_HZ);
    sb_append_char(&sb, '.');
    if (frac < 10ULL) {
        sb_append_char(&sb, '0');
    }
    sb_append_u64(&sb, frac);
    sb_append_str(&sb, " (ticks=");
    sb_append_u64(&sb, ticks);
    sb_append_str(&sb, ")\n");
    return slice_read(tmp, sb.len, offset, buf, count);
}

static ssize_t proc_tasks_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    char *tmp = (char *)kmalloc(2048);
    if (!tmp) {
        return -1;
    }
    size_t len = sched_format_tasks(tmp, 2048);
    ssize_t n = slice_read(tmp, len, offset, buf, count);
    kfree(tmp);
    return n;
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

static ssize_t proc_cpuinfo_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(vn);
    char *tmp = (char *)kmalloc(2048);
    if (!tmp) {
        return -1;
    }
    size_t len = smp_format_cpuinfo(tmp, 2048);
    ssize_t n = slice_read(tmp, len, offset, buf, count);
    kfree(tmp);
    return n;
}

static const struct vnode_ops g_proc_version_ops = { .read = proc_version_read };
static const struct vnode_ops g_proc_uptime_ops  = { .read = proc_uptime_read };
static const struct vnode_ops g_proc_meminfo_ops = { .read = proc_meminfo_read };
static const struct vnode_ops g_proc_tasks_ops   = { .read = proc_tasks_read };
static const struct vnode_ops g_proc_cpuinfo_ops = { .read = proc_cpuinfo_read };

/* ---------- Writable /tmp (tmpfs) ---------- */

struct tmpfs_data {
    uint8_t *data;
    size_t cap;
};

static ssize_t tmpfs_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    spin_lock(&g_vfs_lock);
    struct tmpfs_data *td = (struct tmpfs_data *)vn->priv;
    if (!td || !td->data || offset >= vn->size || count == 0) {
        spin_unlock(&g_vfs_lock);
        return 0;
    }
    ssize_t n = slice_read((const char *)td->data, vn->size, offset, buf, count);
    spin_unlock(&g_vfs_lock);
    return n;
}

static ssize_t tmpfs_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    spin_lock(&g_vfs_lock);
    struct tmpfs_data *td = (struct tmpfs_data *)vn->priv;
    if (!td) {
        spin_unlock(&g_vfs_lock);
        return -1;
    }
    if (count == 0) {
        spin_unlock(&g_vfs_lock);
        return 0;
    }

    size_t end = offset + count;
    if (end < offset) {
        spin_unlock(&g_vfs_lock);
        return -1;
    }
    if (end > td->cap) {
        size_t new_cap = (td->cap == 0) ? 256UL : td->cap;
        while (new_cap < end) {
            new_cap *= 2UL;
        }
        uint8_t *new_buf = (uint8_t *)krealloc(td->data, new_cap);
        if (!new_buf) {
            spin_unlock(&g_vfs_lock);
            return -1;
        }
        td->data = new_buf;
        td->cap = new_cap;
    }
    if (offset > vn->size) {
        memset(td->data + vn->size, 0, offset - vn->size);
    }
    memcpy(td->data + offset, buf, count);
    if (end > vn->size) {
        vn->size = end;
    }
    spin_unlock(&g_vfs_lock);
    return (ssize_t)count;
}

static int tmpfs_truncate(struct vnode *vn) {
    spin_lock(&g_vfs_lock);
    vn->size = 0;
    spin_unlock(&g_vfs_lock);
    return 0;
}

static const struct vnode_ops g_tmpfs_file_ops = {
    .read = tmpfs_read,
    .write = tmpfs_write,
    .truncate = tmpfs_truncate,
};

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

static struct vnode *tmpfs_dir_create(struct vnode *dir, const char *name) {
    struct tmpfs_data *td = (struct tmpfs_data *)kmalloc(sizeof(struct tmpfs_data));
    if (!td) {
        return NULL;
    }
    td->data = NULL;
    td->cap = 0;

    struct vnode *vn = alloc_vnode(name, VNODE_FILE, &g_tmpfs_file_ops, td, 0);
    if (!vn) {
        kfree(td);
        return NULL;
    }
    spin_lock(&g_vfs_lock);
    add_child_locked(dir, vn);
    spin_unlock(&g_vfs_lock);
    return vn;
}

static const struct vnode_ops g_tmpfs_dir_ops = {
    .create = tmpfs_dir_create,
};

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

static int split_parent_leaf(const char *path, char *parent_out, size_t p_cap,
                             char *leaf_out, size_t l_cap) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }

    size_t slash = len;
    while (slash > 0 && path[slash - 1] != '/') {
        slash--;
    }

    if (slash == 0) {
        if (p_cap < 2 || len >= l_cap) {
            return -1;
        }
        parent_out[0] = '/';
        parent_out[1] = '\0';
        memcpy(leaf_out, path, len);
        leaf_out[len] = '\0';
    } else {
        size_t plen = (slash > 1) ? (slash - 1) : 1;
        size_t nlen = len - slash;
        if (plen >= p_cap || nlen == 0 || nlen >= l_cap) {
            return -1;
        }
        memcpy(parent_out, path, plen);
        parent_out[plen] = '\0';
        memcpy(leaf_out, path + slash, nlen);
        leaf_out[nlen] = '\0';
    }
    return 0;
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
    struct vnode *tmp_dir = vfs_mkdir_p("/tmp");
    if (tmp_dir) {
        tmp_dir->ops = &g_tmpfs_dir_ops;
    }

    tty_init();
    vfs_add_file("/dev/console", VNODE_CHARDEV, tty_vfs_ops(), NULL, 0);
    vfs_add_file("/dev/tty",     VNODE_CHARDEV, tty_vfs_ops(), NULL, 0);
    vfs_add_file("/dev/ttyS0",   VNODE_CHARDEV, tty_vfs_ops(), NULL, 0);
    vfs_add_file("/dev/null",    VNODE_CHARDEV, &g_null_ops,   NULL, 0);
    vfs_add_file("/dev/zero",    VNODE_CHARDEV, &g_zero_ops,   NULL, 0);

    vfs_add_file("/proc/version", VNODE_FILE, &g_proc_version_ops, NULL, 0);
    vfs_add_file("/proc/uptime",  VNODE_FILE, &g_proc_uptime_ops,  NULL, 0);
    vfs_add_file("/proc/meminfo", VNODE_FILE, &g_proc_meminfo_ops, NULL, 0);
    vfs_add_file("/proc/tasks",   VNODE_FILE, &g_proc_tasks_ops,   NULL, 0);
    vfs_add_file("/proc/cpuinfo", VNODE_FILE, &g_proc_cpuinfo_ops, NULL, 0);
}

int vfs_resolve_path(const char *cwd, const char *input, char *out, size_t out_size) {
    if (!input || !out || out_size < 2) {
        return -1;
    }

    const char *base = (input[0] == '/') ? "/" : ((cwd && cwd[0] == '/') ? cwd : "/");
    char parts[32][VFS_NAME_MAX];
    int depth = 0;

    const char *p = base;
    char comp[VFS_NAME_MAX];
    while (next_component(&p, comp, sizeof(comp))) {
        if (strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth < 32) {
            strncpy(parts[depth++], comp, VFS_NAME_MAX - 1);
            parts[depth - 1][VFS_NAME_MAX - 1] = '\0';
        }
    }

    p = input;
    while (next_component(&p, comp, sizeof(comp))) {
        if (strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth < 32) {
            strncpy(parts[depth++], comp, VFS_NAME_MAX - 1);
            parts[depth - 1][VFS_NAME_MAX - 1] = '\0';
        }
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        size_t clen = strlen(parts[i]);
        if (pos + 1 + clen >= out_size) {
            return -1;
        }
        out[pos++] = '/';
        memcpy(out + pos, parts[i], clen);
        pos += clen;
    }
    out[pos] = '\0';
    return 0;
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
    if (split_parent_leaf(path, parent_path, sizeof(parent_path), leaf, sizeof(leaf)) != 0) {
        return NULL;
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

struct file *vfs_open_at(const char *cwd, const char *path, uint32_t flags) {
    char resolved[VFS_PATH_MAX];
    if (vfs_resolve_path(cwd, path, resolved, sizeof(resolved)) != 0) {
        return NULL;
    }

    struct vnode *vn = vfs_lookup(resolved);
    if (!vn && (flags & O_CREAT)) {
        char parent_path[VFS_PATH_MAX];
        char leaf[VFS_NAME_MAX];
        if (split_parent_leaf(resolved, parent_path, sizeof(parent_path), leaf, sizeof(leaf)) != 0) {
            return NULL;
        }
        struct vnode *dir = vfs_lookup(parent_path);
        if (!dir || dir->type != VNODE_DIR || !dir->ops || !dir->ops->create) {
            return NULL;
        }
        vn = dir->ops->create(dir, leaf);
    }
    if (!vn) {
        return NULL;
    }

    if ((flags & O_TRUNC) && vn->type == VNODE_FILE && vn->ops && vn->ops->truncate) {
        if (vn->ops->truncate(vn) != 0) {
            return NULL;
        }
    }

    struct file *f = (struct file *)kmalloc(sizeof(struct file));
    if (!f) {
        return NULL;
    }
    f->vnode = vn;
    f->offset = (flags & O_APPEND) ? vn->size : 0;
    f->flags = flags;
    f->refcount = 1;
    return f;
}

struct file *vfs_open(const char *path, uint32_t flags) {
    return vfs_open_at("/", path, flags);
}

static bool is_tmpfs_dir(const struct vnode *vn) {
    return vn && vn->type == VNODE_DIR && vn->ops == &g_tmpfs_dir_ops;
}

static struct vnode *detach_child_locked(struct vnode *dir, const char *name) {
    struct vnode *prev = NULL;
    struct vnode *cur = dir->first_child;
    while (cur) {
        if (strcmp(cur->name, name) == 0) {
            if (prev) {
                prev->next_sibling = cur->next_sibling;
            } else {
                dir->first_child = cur->next_sibling;
            }
            cur->next_sibling = NULL;
            cur->parent = NULL;
            return cur;
        }
        prev = cur;
        cur = cur->next_sibling;
    }
    return NULL;
}

int vfs_mkdir_at(const char *cwd, const char *path) {
    char resolved[VFS_PATH_MAX];
    char parent_path[VFS_PATH_MAX];
    char leaf[VFS_NAME_MAX];

    if (vfs_resolve_path(cwd, path, resolved, sizeof(resolved)) != 0 ||
        split_parent_leaf(resolved, parent_path, sizeof(parent_path), leaf, sizeof(leaf)) != 0) {
        return -22; /* -EINVAL */
    }

    spin_lock(&g_vfs_lock);
    struct vnode *parent = lookup_locked(parent_path);
    if (!parent) {
        spin_unlock(&g_vfs_lock);
        return -2; /* -ENOENT */
    }
    if (find_child_locked(parent, leaf)) {
        spin_unlock(&g_vfs_lock);
        return -17; /* -EEXIST */
    }
    if (!is_tmpfs_dir(parent)) {
        spin_unlock(&g_vfs_lock);
        return -30; /* -EROFS */
    }
    struct vnode *nd = alloc_vnode(leaf, VNODE_DIR, &g_tmpfs_dir_ops, NULL, 0);
    if (!nd) {
        spin_unlock(&g_vfs_lock);
        return -12; /* -ENOMEM */
    }
    add_child_locked(parent, nd);
    spin_unlock(&g_vfs_lock);
    return 0;
}

int vfs_unlink_at(const char *cwd, const char *path, bool is_dir) {
    char resolved[VFS_PATH_MAX];
    char parent_path[VFS_PATH_MAX];
    char leaf[VFS_NAME_MAX];

    if (vfs_resolve_path(cwd, path, resolved, sizeof(resolved)) != 0 ||
        strcmp(resolved, "/") == 0 ||
        split_parent_leaf(resolved, parent_path, sizeof(parent_path), leaf, sizeof(leaf)) != 0) {
        return -22; /* -EINVAL */
    }

    spin_lock(&g_vfs_lock);
    struct vnode *parent = lookup_locked(parent_path);
    if (!parent) {
        spin_unlock(&g_vfs_lock);
        return -2; /* -ENOENT */
    }
    if (!is_tmpfs_dir(parent)) {
        spin_unlock(&g_vfs_lock);
        return -30; /* -EROFS */
    }
    struct vnode *target = find_child_locked(parent, leaf);
    if (!target) {
        spin_unlock(&g_vfs_lock);
        return -2; /* -ENOENT */
    }
    if (is_dir) {
        if (target->type != VNODE_DIR) {
            spin_unlock(&g_vfs_lock);
            return -20; /* -ENOTDIR */
        }
        if (target->first_child) {
            spin_unlock(&g_vfs_lock);
            return -39; /* -ENOTEMPTY */
        }
    } else if (target->type == VNODE_DIR) {
        spin_unlock(&g_vfs_lock);
        return -21; /* -EISDIR */
    }

    detach_child_locked(parent, leaf);
    spin_unlock(&g_vfs_lock);

    if (target->type == VNODE_FILE && target->ops == &g_tmpfs_file_ops && target->priv) {
        struct tmpfs_data *td = (struct tmpfs_data *)target->priv;
        if (td->data) {
            kfree(td->data);
        }
        kfree(td);
    }
    kfree(target);
    return 0;
}

int vfs_rename_at(const char *cwd, const char *oldp, const char *newp) {
    char old_res[VFS_PATH_MAX], new_res[VFS_PATH_MAX];
    char old_par[VFS_PATH_MAX], old_leaf[VFS_NAME_MAX];
    char new_par[VFS_PATH_MAX], new_leaf[VFS_NAME_MAX];

    if (vfs_resolve_path(cwd, oldp, old_res, sizeof(old_res)) != 0 ||
        vfs_resolve_path(cwd, newp, new_res, sizeof(new_res)) != 0 ||
        split_parent_leaf(old_res, old_par, sizeof(old_par), old_leaf, sizeof(old_leaf)) != 0 ||
        split_parent_leaf(new_res, new_par, sizeof(new_par), new_leaf, sizeof(new_leaf)) != 0) {
        return -22; /* -EINVAL */
    }
    if (strcmp(old_res, new_res) == 0) {
        return 0;
    }

    struct vnode *replaced = NULL;
    spin_lock(&g_vfs_lock);
    struct vnode *od = lookup_locked(old_par);
    struct vnode *nd = lookup_locked(new_par);
    if (!od || !nd) {
        spin_unlock(&g_vfs_lock);
        return -2; /* -ENOENT */
    }
    if (!is_tmpfs_dir(od) || !is_tmpfs_dir(nd)) {
        spin_unlock(&g_vfs_lock);
        return -30; /* -EROFS */
    }
    struct vnode *src = find_child_locked(od, old_leaf);
    if (!src) {
        spin_unlock(&g_vfs_lock);
        return -2; /* -ENOENT */
    }
    struct vnode *dst = find_child_locked(nd, new_leaf);
    if (dst) {
        if (dst->type == VNODE_DIR) {
            spin_unlock(&g_vfs_lock);
            return -21; /* -EISDIR */
        }
        replaced = detach_child_locked(nd, new_leaf);
    }

    detach_child_locked(od, old_leaf);
    strncpy(src->name, new_leaf, VFS_NAME_MAX - 1);
    src->name[VFS_NAME_MAX - 1] = '\0';
    add_child_locked(nd, src);
    spin_unlock(&g_vfs_lock);

    if (replaced) {
        if (replaced->type == VNODE_FILE && replaced->ops == &g_tmpfs_file_ops && replaced->priv) {
            struct tmpfs_data *td = (struct tmpfs_data *)replaced->priv;
            if (td->data) kfree(td->data);
            kfree(td);
        }
        kfree(replaced);
    }
    return 0;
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
        if (f->vnode && f->vnode->ops && f->vnode->ops->close) {
            f->vnode->ops->close(f);
        }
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
    if ((f->flags & O_APPEND) && f->vnode->type == VNODE_FILE) {
        f->offset = f->vnode->size;
    }
    ssize_t n = f->vnode->ops->write(f->vnode, f->offset, buf, count);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
}

int vfs_ftruncate(struct vnode *vn, size_t length) {
    if (!vn || vn->type != VNODE_FILE) {
        return -1;
    }
    if (vn->ops == &g_tmpfs_file_ops) {
        spin_lock(&g_vfs_lock);
        struct tmpfs_data *td = (struct tmpfs_data *)vn->priv;
        if (!td) {
            spin_unlock(&g_vfs_lock);
            return -1;
        }
        if (length > td->cap) {
            size_t new_cap = (td->cap == 0) ? 256UL : td->cap;
            while (new_cap < length) {
                new_cap *= 2UL;
            }
            uint8_t *new_buf = (uint8_t *)krealloc(td->data, new_cap);
            if (!new_buf) {
                spin_unlock(&g_vfs_lock);
                return -1;
            }
            td->data = new_buf;
            td->cap = new_cap;
        }
        if (length > vn->size) {
            memset(td->data + vn->size, 0, length - vn->size);
        }
        vn->size = length;
        spin_unlock(&g_vfs_lock);
        return 0;
    }
    if (length == 0 && vn->ops && vn->ops->truncate) {
        return vn->ops->truncate(vn);
    }
    return -1;
}

short vfs_poll(struct file *f, short events) {
    if (!f || !f->vnode) {
        return POLLNVAL;
    }
    if (f->vnode->ops && f->vnode->ops->poll) {
        return f->vnode->ops->poll(f->vnode, events);
    }
    return (short)(events & (POLLIN | POLLOUT));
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
