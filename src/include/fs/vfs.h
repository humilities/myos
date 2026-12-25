#ifndef MYOS_FS_VFS_H
#define MYOS_FS_VFS_H

#include "types.h"

#define VFS_NAME_MAX 64
#define VFS_PATH_MAX 256

/* Linux open flags */
#define O_RDONLY 0x0U
#define O_WRONLY 0x1U
#define O_RDWR   0x2U
#define O_CREAT    0x40U
#define O_TRUNC    0x200U
#define O_APPEND   0x400U
#define O_NONBLOCK 0x800U
#define AT_FDCWD   (-100)

/* Linux poll events (include/uapi/asm-generic/poll.h) */
#define POLLIN   0x0001
#define POLLPRI  0x0002
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020

/* Linux dirent64 d_type values */
#define DT_UNKNOWN 0U
#define DT_CHR     2U
#define DT_DIR     4U
#define DT_REG     8U

enum vnode_type {
    VNODE_FILE    = 1,
    VNODE_DIR     = 2,
    VNODE_CHARDEV = 3,
    VNODE_PIPE    = 4,
    VNODE_SOCKET  = 5,
};

struct vnode;
struct file;

struct vnode_ops {
    ssize_t (*read)(struct vnode *vn, size_t offset, void *buf, size_t count);
    ssize_t (*write)(struct vnode *vn, size_t offset, const void *buf, size_t count);
    int (*truncate)(struct vnode *vn);
    int (*truncate_len)(struct vnode *vn, size_t length);
    struct vnode *(*create)(struct vnode *dir, const char *name);
    int (*mkdir)(struct vnode *dir, const char *name, struct vnode **out);
    int (*unlink)(struct vnode *dir, const char *name, struct vnode *target, bool is_dir);
    int (*rename)(struct vnode *old_dir, const char *old_name,
                  struct vnode *new_dir, const char *new_name,
                  struct vnode *src, struct vnode *dst);
    short (*poll)(struct vnode *vn, short events);
    void (*close)(struct file *f);
};

struct vnode {
    uint64_t ino;
    char name[VFS_NAME_MAX];
    enum vnode_type type;
    size_t size;
    const struct vnode_ops *ops;
    void *priv;
    bool is_dynamic;
    int refcount;

    struct vnode *parent;
    struct vnode *first_child;
    struct vnode *next_sibling;
};

struct file {
    struct vnode *vnode;
    size_t offset;
    uint32_t flags;
    int refcount;
};

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

void vfs_init(void);
int vfs_resolve_path(const char *cwd, const char *input, char *out, size_t out_size);
struct vnode *vfs_lookup(const char *path);
void vnode_put(struct vnode *vn);
struct vnode *vfs_mkdir_p(const char *path);
struct vnode *vfs_add_file(const char *path, enum vnode_type type,
                           const struct vnode_ops *ops, void *priv, size_t size);
struct vnode *vfs_attach_child(struct vnode *dir, const char *name, enum vnode_type type,
                               const struct vnode_ops *ops, void *priv, size_t size);
void vfs_detach_and_free_child(struct vnode *dir, struct vnode *child);
void vfs_move_child(struct vnode *old_dir, struct vnode *new_dir,
                    struct vnode *src, const char *new_name, struct vnode *replaced);

struct file *vfs_open(const char *path, uint32_t flags);
struct file *vfs_open_at(const char *cwd, const char *path, uint32_t flags);
int vfs_mkdir_at(const char *cwd, const char *path);
int vfs_unlink_at(const char *cwd, const char *path, bool is_dir);
int vfs_rename_at(const char *cwd, const char *oldp, const char *newp);
int vfs_ftruncate(struct vnode *vn, size_t length);
void vfs_close(struct file *f);
struct file *vfs_file_dup(struct file *f);
ssize_t vfs_read(struct file *f, void *buf, size_t count);
ssize_t vfs_write(struct file *f, const void *buf, size_t count);
short vfs_poll(struct file *f, short events);
ssize_t vfs_getdents64(struct file *f, void *buf, size_t count);

void initramfs_init(void);

#endif /* MYOS_FS_VFS_H */
