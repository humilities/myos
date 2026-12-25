#include "proc/syscall.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/trap.h"
#include "drivers/tty.h"
#include "fs/ext2.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "kprintf.h"
#include "mm/kmalloc.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "net/socket.h"
#include "proc/task.h"
#include "string.h"

#define MAX_EXEC_ARGS   32
#define MAX_EXEC_ENVS   32
#define MAX_EXEC_ARGLEN 256
#define PTE2PA(pte)     ((((uint64_t)(pte)) >> 10) << PAGE_SHIFT)

/* Linux fcntl / open / at flags */
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_DUPFD_CLOEXEC 1030

#define AT_REMOVEDIR  0x200U
#define AT_EMPTY_PATH 0x1000U

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define WNOHANG 1

#define CLONE_SETTLS 0x00080000UL

struct kernel_sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

/* Linux RISC-V64 struct stat (asm-generic/stat.h, 128 bytes) */
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime;
    int64_t  st_atime_nsec;
    int64_t  st_mtime;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};

struct linux_iovec {
    uintptr_t iov_base;
    size_t    iov_len;
};

struct linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct linux_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

struct linux_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint8_t  _f[4];
};

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct linux_rlimit64 {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

static uint64_t prot_to_pte(uint32_t prot) {
    uint64_t flags = PTE_U;
    if (prot & PROT_READ)  flags |= PTE_R;
    if (prot & PROT_WRITE) flags |= PTE_W;
    if (prot & PROT_EXEC)  flags |= PTE_X;
    return flags;
}

static void fill_stat(const struct vnode *vn, struct linux_stat *st) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = vn->ino ? vn->ino : 1;
    st->st_blksize = (int32_t)PAGE_SIZE;
    st->st_nlink = (vn->type == VNODE_DIR) ? 2U : 1U;
    st->st_size = (int64_t)vn->size;
    st->st_blocks = (int64_t)((vn->size + 511UL) / 512UL);

    switch (vn->type) {
        case VNODE_DIR:     st->st_mode = 0040755U; break;
        case VNODE_CHARDEV: st->st_mode = 0020666U; st->st_rdev = 0x0501; break;
        case VNODE_PIPE:    st->st_mode = 0010600U; break;
        case VNODE_SOCKET:  st->st_mode = 0140755U; break;
        default:            st->st_mode = 0100755U; break;
    }
}

static int64_t sys_openat(int dirfd, uintptr_t path_uptr, uint32_t flags) {
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    if (dirfd != AT_FDCWD && path[0] != '/') {
        return -EINVAL;
    }

    struct file *f = vfs_open_at(cur->cwd, path, flags);
    if (!f) {
        return -ENOENT;
    }
    int fd = task_fd_alloc(cur, f);
    if (fd < 0) {
        vfs_close(f);
        return -EMFILE;
    }
    return (int64_t)fd;
}

static int64_t sys_getcwd(uintptr_t buf_uptr, size_t size) {
    struct task_struct *cur = task_current();
    size_t len = strlen(cur->cwd) + 1;
    if (size < len) {
        return -ERANGE;
    }
    if (copy_to_user(cur->user_pgtbl, buf_uptr, cur->cwd, len) != 0) {
        return -EFAULT;
    }
    return (int64_t)buf_uptr;
}

static int64_t sys_chdir(uintptr_t path_uptr) {
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    char resolved[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    if (vfs_resolve_path(cur->cwd, path, resolved, sizeof(resolved)) != 0) {
        return -EINVAL;
    }
    struct vnode *vn = vfs_lookup(resolved);
    if (!vn) {
        return -ENOENT;
    }
    bool is_dir = (vn->type == VNODE_DIR);
    vnode_put(vn);
    if (!is_dir) {
        return -ENOTDIR;
    }
    strncpy(cur->cwd, resolved, VFS_PATH_MAX - 1);
    cur->cwd[VFS_PATH_MAX - 1] = '\0';
    return 0;
}

static int64_t sys_fchdir(int fd) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    /* Reconstruct path from vnode parent chain */
    char parts[32][VFS_NAME_MAX];
    int depth = 0;
    struct vnode *vn = f->vnode;
    while (vn && vn->parent && vn->parent != vn && depth < 32) {
        strncpy(parts[depth++], vn->name, VFS_NAME_MAX - 1);
        parts[depth - 1][VFS_NAME_MAX - 1] = '\0';
        vn = vn->parent;
    }
    if (depth == 0) {
        cur->cwd[0] = '/';
        cur->cwd[1] = '\0';
        return 0;
    }
    size_t pos = 0;
    for (int i = depth - 1; i >= 0; i--) {
        size_t clen = strlen(parts[i]);
        if (pos + 1 + clen >= VFS_PATH_MAX) {
            return -EINVAL;
        }
        cur->cwd[pos++] = '/';
        memcpy(cur->cwd + pos, parts[i], clen);
        pos += clen;
    }
    cur->cwd[pos] = '\0';
    return 0;
}

static int64_t sys_dup(int oldfd) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, oldfd);
    if (!f) {
        return -EBADF;
    }
    int newfd = task_fd_alloc(cur, f);
    if (newfd < 0) {
        return -EMFILE;
    }
    vfs_file_dup(f);
    return (int64_t)newfd;
}

static int64_t sys_dup3(int oldfd, int newfd) {
    struct task_struct *cur = task_current();
    if (oldfd < 0 || oldfd >= MAX_FDS || newfd < 0 || newfd >= MAX_FDS) {
        return -EBADF;
    }
    struct file *f = task_fd_get(cur, oldfd);
    if (!f) {
        return -EBADF;
    }
    if (oldfd == newfd) {
        return (int64_t)newfd;
    }
    if (cur->fds[newfd]) {
        task_fd_close(cur, newfd);
    }
    cur->fds[newfd] = vfs_file_dup(f);
    return (int64_t)newfd;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    switch (cmd) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC: {
            int start = (int)arg;
            if (start < 0) start = 0;
            for (int i = start; i < MAX_FDS; i++) {
                if (!cur->fds[i]) {
                    cur->fds[i] = vfs_file_dup(f);
                    return (int64_t)i;
                }
            }
            return -EMFILE;
        }
        case F_GETFD:
        case F_SETFD:
            return 0;
        case F_GETFL:
            return (int64_t)f->flags;
        case F_SETFL:
            f->flags = (f->flags & 0x3U) | ((uint32_t)arg & ~0x3U);
            return 0;
        default:
            return -EINVAL;
    }
}

static int64_t sys_ioctl(int fd, uint64_t req, uintptr_t argp) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type != VNODE_CHARDEV || f->vnode->ops != tty_vfs_ops()) {
        return -ENOTTY;
    }
    return (int64_t)tty_ioctl(req, argp, cur->user_pgtbl, cur->pgid);
}

static int64_t sys_pipe2(uintptr_t fds_uptr) {
    struct task_struct *cur = task_current();
    struct file *fr = NULL;
    struct file *fw = NULL;
    if (pipe_create(&fr, &fw) != 0) {
        return -ENOMEM;
    }

    int fd0 = task_fd_alloc(cur, fr);
    if (fd0 < 0) {
        vfs_close(fr);
        vfs_close(fw);
        return -EMFILE;
    }
    int fd1 = task_fd_alloc(cur, fw);
    if (fd1 < 0) {
        task_fd_close(cur, fd0);
        vfs_close(fw);
        return -EMFILE;
    }

    int pair[2] = { fd0, fd1 };
    if (copy_to_user(cur->user_pgtbl, fds_uptr, pair, sizeof(pair)) != 0) {
        task_fd_close(cur, fd0);
        task_fd_close(cur, fd1);
        return -EFAULT;
    }
    return 0;
}

static int64_t sys_mkdirat(int dirfd, uintptr_t path_uptr) {
    UNUSED(dirfd);
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    return (int64_t)vfs_mkdir_at(cur->cwd, path);
}

static int64_t sys_unlinkat(int dirfd, uintptr_t path_uptr, uint32_t flags) {
    UNUSED(dirfd);
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    return (int64_t)vfs_unlink_at(cur->cwd, path, (flags & AT_REMOVEDIR) != 0);
}

static int64_t sys_renameat(int olddirfd, uintptr_t old_uptr, int newdirfd, uintptr_t new_uptr) {
    UNUSED(olddirfd);
    UNUSED(newdirfd);
    struct task_struct *cur = task_current();
    char oldp[VFS_PATH_MAX], newp[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, oldp, old_uptr, sizeof(oldp)) != 0 ||
        copy_str_from_user(cur->user_pgtbl, newp, new_uptr, sizeof(newp)) != 0) {
        return -EFAULT;
    }
    return (int64_t)vfs_rename_at(cur->cwd, oldp, newp);
}

static int64_t sys_ftruncate(int fd, int64_t length) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (length < 0) {
        return -EINVAL;
    }
    return (vfs_ftruncate(f->vnode, (size_t)length) == 0) ? 0 : -EINVAL;
}

static int64_t sys_faccessat(int dirfd, uintptr_t path_uptr) {
    UNUSED(dirfd);
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX], resolved[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    if (vfs_resolve_path(cur->cwd, path, resolved, sizeof(resolved)) != 0) {
        return -EINVAL;
    }
    struct vnode *vn = vfs_lookup(resolved);
    if (!vn) {
        return -ENOENT;
    }
    vnode_put(vn);
    return 0;
}

static int64_t sys_readlinkat(int dirfd, uintptr_t path_uptr, uintptr_t buf_uptr, size_t bufsiz) {
    UNUSED(dirfd);
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    if (strcmp(path, "/proc/self/exe") == 0) {
        size_t len = strlen(cur->exec_path);
        if (len > bufsiz) len = bufsiz;
        if (copy_to_user(cur->user_pgtbl, buf_uptr, cur->exec_path, len) != 0) {
            return -EFAULT;
        }
        return (int64_t)len;
    }
    return -EINVAL;
}

static int64_t sys_lseek(int fd, int64_t offset, int whence) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_PIPE || f->vnode->type == VNODE_CHARDEV ||
        f->vnode->type == VNODE_SOCKET) {
        return -ESPIPE;
    }
    int64_t base = 0;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (int64_t)f->offset; break;
        case SEEK_END: base = (int64_t)f->vnode->size; break;
        default: return -EINVAL;
    }
    int64_t next = base + offset;
    if (next < 0) {
        return -EINVAL;
    }
    f->offset = (size_t)next;
    return next;
}

static int64_t sys_fstat(int fd, uintptr_t st_uptr) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    struct linux_stat st;
    fill_stat(f->vnode, &st);
    return (copy_to_user(cur->user_pgtbl, st_uptr, &st, sizeof(st)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_newfstatat(int dirfd, uintptr_t path_uptr, uintptr_t st_uptr, uint32_t flags) {
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX], resolved[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }
    if ((flags & AT_EMPTY_PATH) && path[0] == '\0') {
        return sys_fstat(dirfd, st_uptr);
    }
    if (vfs_resolve_path(cur->cwd, path, resolved, sizeof(resolved)) != 0) {
        return -EINVAL;
    }
    struct vnode *vn = vfs_lookup(resolved);
    if (!vn) {
        return -ENOENT;
    }
    struct linux_stat st;
    fill_stat(vn, &st);
    vnode_put(vn);
    return (copy_to_user(cur->user_pgtbl, st_uptr, &st, sizeof(st)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_close(int fd) {
    return (task_fd_close(task_current(), fd) == 0) ? 0 : -EBADF;
}

static int64_t sys_read(int fd, uintptr_t buf_uptr, size_t count) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (count == 0) {
        return 0;
    }

    if (f->vnode->type == VNODE_SOCKET) {
        struct myos_socket *sk = sock_from_file(f);
        if (!sk) return -EBADF;
        size_t chunk = (count > 1500U) ? 1500U : count;
        uint8_t *kbuf = (uint8_t *)kmalloc(chunk);
        if (!kbuf) return -ENOMEM;
        ssize_t n = sock_recvfrom(sk, kbuf, chunk, NULL, (f->flags & O_NONBLOCK) != 0);
        if (n > 0) {
            if (copy_to_user(cur->user_pgtbl, buf_uptr, kbuf, (size_t)n) != 0) {
                kfree(kbuf);
                return -EFAULT;
            }
        }
        kfree(kbuf);
        return (int64_t)n;
    }

    if ((f->flags & O_NONBLOCK) &&
        (f->vnode->type == VNODE_CHARDEV || f->vnode->type == VNODE_PIPE)) {
        if ((vfs_poll(f, POLLIN) & (POLLIN | POLLHUP)) == 0) {
            return -EAGAIN;
        }
    }

    uint8_t kbuf[256];
    size_t done = 0;

    while (done < count) {
        size_t chunk = count - done;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        ssize_t n = vfs_read(f, kbuf, chunk);
        if (n < 0) {
            return (done > 0) ? (int64_t)done : (int64_t)n;
        }
        if (n == 0) {
            break;
        }
        if (copy_to_user(cur->user_pgtbl, buf_uptr + done, kbuf, (size_t)n) != 0) {
            return -EFAULT;
        }
        done += (size_t)n;
        if ((size_t)n < chunk || f->vnode->type == VNODE_CHARDEV || f->vnode->type == VNODE_PIPE) {
            break;
        }
    }

    return (int64_t)done;
}

static int64_t sys_write(int fd, uintptr_t buf_uptr, size_t count) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (count == 0) {
        return 0;
    }

    if (f->vnode->type == VNODE_SOCKET) {
        struct myos_socket *sk = sock_from_file(f);
        if (!sk) return -EBADF;
        size_t chunk = (count > 4096U) ? 4096U : count;
        uint8_t *kbuf = (uint8_t *)kmalloc(chunk);
        if (!kbuf) return -ENOMEM;
        if (copy_from_user(cur->user_pgtbl, kbuf, buf_uptr, chunk) != 0) {
            kfree(kbuf);
            return -EFAULT;
        }
        ssize_t n = sock_sendto(sk, kbuf, chunk, NULL, (f->flags & O_NONBLOCK) != 0);
        kfree(kbuf);
        return (int64_t)n;
    }

    uint8_t kbuf[256];
    size_t done = 0;

    while (done < count) {
        size_t chunk = count - done;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        if (copy_from_user(cur->user_pgtbl, kbuf, buf_uptr + done, chunk) != 0) {
            return -EFAULT;
        }
        ssize_t n = vfs_write(f, kbuf, chunk);
        if (n < 0) {
            return (done > 0) ? (int64_t)done : (int64_t)n;
        }
        done += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }

    return (int64_t)done;
}

static int64_t sys_readv(int fd, uintptr_t iov_uptr, int iovcnt) {
    struct task_struct *cur = task_current();
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(cur->user_pgtbl, &iov,
                           iov_uptr + (size_t)i * sizeof(iov), sizeof(iov)) != 0) {
            return (total > 0) ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        int64_t n = sys_read(fd, iov.iov_base, iov.iov_len);
        if (n < 0) {
            return (total > 0) ? total : n;
        }
        total += n;
        if ((size_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

static int64_t sys_writev(int fd, uintptr_t iov_uptr, int iovcnt) {
    struct task_struct *cur = task_current();
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    int64_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(cur->user_pgtbl, &iov,
                           iov_uptr + (size_t)i * sizeof(iov), sizeof(iov)) != 0) {
            return (total > 0) ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        int64_t n = sys_write(fd, iov.iov_base, iov.iov_len);
        if (n < 0) {
            return (total > 0) ? total : n;
        }
        total += n;
        if ((size_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

static uint64_t timespec_to_ticks_ceil(const struct linux_timespec *ts) {
    if (ts->tv_sec <= 0 && ts->tv_nsec <= 0) {
        return 0;
    }
    uint64_t ns_per_tick = 1000000000ULL / TIMER_FREQ_HZ;
    uint64_t ticks = (uint64_t)ts->tv_sec * TIMER_FREQ_HZ;
    if (ts->tv_nsec > 0) {
        ticks += ((uint64_t)ts->tv_nsec + ns_per_tick - 1ULL) / ns_per_tick;
    }
    return ticks;
}

static int64_t do_poll(struct linux_pollfd *pfds, size_t nfds,
                       bool has_timeout, uint64_t wait_ticks) {
    struct task_struct *cur = task_current();
    uint64_t deadline = has_timeout ? (timer_get_ticks() + wait_ticks) : 0;

    for (;;) {
        uint64_t seq = poll_get_seq();
        int64_t ready = 0;

        for (size_t i = 0; i < nfds; i++) {
            pfds[i].revents = 0;
            if (pfds[i].fd < 0) {
                continue;
            }
            struct file *f = task_fd_get(cur, pfds[i].fd);
            if (!f) {
                pfds[i].revents = POLLNVAL;
                ready++;
                continue;
            }
            short want = (short)(pfds[i].events | POLLERR | POLLHUP);
            short rev = vfs_poll(f, want);
            pfds[i].revents = rev;
            if (rev != 0) {
                ready++;
            }
        }

        if (ready > 0) {
            return ready;
        }
        if (task_has_pending_signal(cur)) {
            return -EINTR;
        }
        if (has_timeout && (wait_ticks == 0 || timer_get_ticks() >= deadline)) {
            return 0;
        }
        poll_sleep_until(seq, has_timeout ? deadline : 0);
    }
}

static int64_t sys_ppoll(uintptr_t fds_uptr, size_t nfds,
                         uintptr_t tmo_uptr, uintptr_t sigmask_uptr) {
    UNUSED(sigmask_uptr);
    struct task_struct *cur = task_current();
    if (nfds > MAX_FDS) {
        return -EINVAL;
    }

    bool has_timeout = false;
    uint64_t wait_ticks = 0;
    if (tmo_uptr != 0) {
        struct linux_timespec ts;
        if (copy_from_user(cur->user_pgtbl, &ts, tmo_uptr, sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
            return -EINVAL;
        }
        has_timeout = true;
        wait_ticks = timespec_to_ticks_ceil(&ts);
    }

    struct linux_pollfd pfds[MAX_FDS];
    if (nfds > 0) {
        if (copy_from_user(cur->user_pgtbl, pfds, fds_uptr,
                           nfds * sizeof(struct linux_pollfd)) != 0) {
            return -EFAULT;
        }
    }

    int64_t ret = do_poll(pfds, nfds, has_timeout, wait_ticks);
    if (ret >= 0 && nfds > 0) {
        if (copy_to_user(cur->user_pgtbl, fds_uptr, pfds,
                         nfds * sizeof(struct linux_pollfd)) != 0) {
            return -EFAULT;
        }
    }
    return ret;
}

static int64_t sys_pselect6(int nfds, uintptr_t rfds_uptr, uintptr_t wfds_uptr,
                            uintptr_t efds_uptr, uintptr_t tmo_uptr,
                            uintptr_t sigmask_uptr) {
    UNUSED(sigmask_uptr);
    struct task_struct *cur = task_current();
    if (nfds < 0 || nfds > 1024) {
        return -EINVAL;
    }
    int check_fds = (nfds > MAX_FDS) ? MAX_FDS : nfds;
    size_t set_bytes = (size_t)((check_fds + 7) / 8);

    uint64_t rmask = 0, wmask = 0, emask = 0;
    if (set_bytes > 0) {
        if (rfds_uptr && copy_from_user(cur->user_pgtbl, &rmask, rfds_uptr, set_bytes) != 0) {
            return -EFAULT;
        }
        if (wfds_uptr && copy_from_user(cur->user_pgtbl, &wmask, wfds_uptr, set_bytes) != 0) {
            return -EFAULT;
        }
        if (efds_uptr && copy_from_user(cur->user_pgtbl, &emask, efds_uptr, set_bytes) != 0) {
            return -EFAULT;
        }
    }

    bool has_timeout = false;
    uint64_t wait_ticks = 0;
    if (tmo_uptr != 0) {
        struct linux_timespec ts;
        if (copy_from_user(cur->user_pgtbl, &ts, tmo_uptr, sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
            return -EINVAL;
        }
        has_timeout = true;
        wait_ticks = timespec_to_ticks_ceil(&ts);
    }

    struct linux_pollfd pfds[MAX_FDS];
    size_t count = 0;
    for (int fd = 0; fd < check_fds; fd++) {
        uint64_t bit = 1ULL << fd;
        short ev = 0;
        if (rmask & bit) ev |= POLLIN;
        if (wmask & bit) ev |= POLLOUT;
        if (emask & bit) ev |= POLLPRI;
        if (ev != 0) {
            pfds[count].fd = fd;
            pfds[count].events = ev;
            pfds[count].revents = 0;
            count++;
        }
    }

    int64_t ret = do_poll(pfds, count, has_timeout, wait_ticks);
    if (ret < 0) {
        return ret;
    }

    uint64_t out_r = 0, out_w = 0, out_e = 0;
    int64_t total_bits = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t bit = 1ULL << pfds[i].fd;
        short rev = pfds[i].revents;
        if ((pfds[i].events & POLLIN) && (rev & (POLLIN | POLLHUP | POLLERR))) {
            out_r |= bit;
            total_bits++;
        }
        if ((pfds[i].events & POLLOUT) && (rev & (POLLOUT | POLLERR))) {
            out_w |= bit;
            total_bits++;
        }
        if ((pfds[i].events & POLLPRI) && (rev & POLLPRI)) {
            out_e |= bit;
            total_bits++;
        }
    }

    if (set_bytes > 0) {
        if (rfds_uptr && copy_to_user(cur->user_pgtbl, rfds_uptr, &out_r, set_bytes) != 0) {
            return -EFAULT;
        }
        if (wfds_uptr && copy_to_user(cur->user_pgtbl, wfds_uptr, &out_w, set_bytes) != 0) {
            return -EFAULT;
        }
        if (efds_uptr && copy_to_user(cur->user_pgtbl, efds_uptr, &out_e, set_bytes) != 0) {
            return -EFAULT;
        }
    }
    return total_bits;
}

static int64_t sys_getdents64(int fd, uintptr_t dirp_uptr, size_t count) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (count == 0) {
        return 0;
    }

    size_t cap = (count > 4096UL) ? 4096UL : count;
    void *kbuf = kmalloc(cap);
    if (!kbuf) {
        return -ENOMEM;
    }

    ssize_t n = vfs_getdents64(f, kbuf, cap);
    if (n > 0) {
        if (copy_to_user(cur->user_pgtbl, dirp_uptr, kbuf, (size_t)n) != 0) {
            kfree(kbuf);
            return -EFAULT;
        }
    }

    kfree(kbuf);
    return (n < 0) ? -EINVAL : (int64_t)n;
}

static int64_t sys_nanosleep(uintptr_t req_uptr, uintptr_t rem_uptr) {
    struct task_struct *cur = task_current();
    struct linux_timespec req;
    if (copy_from_user(cur->user_pgtbl, &req, req_uptr, sizeof(req)) != 0) {
        return -EFAULT;
    }
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000LL) {
        return -EINVAL;
    }
    uint64_t ticks = (uint64_t)req.tv_sec * TIMER_FREQ_HZ +
                     ((uint64_t)req.tv_nsec * TIMER_FREQ_HZ) / 1000000000ULL;
    if (ticks == 0 && (req.tv_sec > 0 || req.tv_nsec > 0)) {
        ticks = 1;
    }
    task_sleep_ticks(ticks);
    if (rem_uptr != 0) {
        struct linux_timespec zero = { 0, 0 };
        copy_to_user(cur->user_pgtbl, rem_uptr, &zero, sizeof(zero));
    }
    return 0;
}

static int64_t sys_clock_gettime(uintptr_t tp_uptr) {
    struct task_struct *cur = task_current();
    uint64_t now = rdtime();
    struct linux_timespec ts;
    ts.tv_sec = (int64_t)(now / TIMEBASE_HZ);
    ts.tv_nsec = (int64_t)(((now % TIMEBASE_HZ) * 1000000000ULL) / TIMEBASE_HZ);
    return (copy_to_user(cur->user_pgtbl, tp_uptr, &ts, sizeof(ts)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_kill(int pid, int sig) {
    struct task_struct *cur = task_current();
    if (sig <= 0 || sig >= 32) {
        return -EINVAL;
    }
    if (pid > 0) {
        return (task_kill(pid, sig) == 0) ? 0 : -ESRCH;
    }
    if (pid == 0) {
        return (task_kill_pgrp(cur->pgid, sig) == 0) ? 0 : -ESRCH;
    }
    if (pid < -1) {
        return (task_kill_pgrp(-pid, sig) == 0) ? 0 : -ESRCH;
    }
    return -ESRCH;
}

static int64_t sys_rt_sigaction(int sig, uintptr_t act_uptr, uintptr_t oldact_uptr) {
    struct task_struct *cur = task_current();
    if (sig <= 0 || sig >= 32 || sig == SIGKILL) {
        return -EINVAL;
    }
    if (oldact_uptr != 0) {
        struct kernel_sigaction old_sa;
        memset(&old_sa, 0, sizeof(old_sa));
        old_sa.handler = cur->sig_handlers[sig];
        if (copy_to_user(cur->user_pgtbl, oldact_uptr, &old_sa, sizeof(old_sa)) != 0) {
            return -EFAULT;
        }
    }
    if (act_uptr != 0) {
        struct kernel_sigaction new_sa;
        if (copy_from_user(cur->user_pgtbl, &new_sa, act_uptr, sizeof(new_sa)) != 0) {
            return -EFAULT;
        }
        cur->sig_handlers[sig] = new_sa.handler;
    }
    return 0;
}

static int64_t sys_rt_sigprocmask(int how, uintptr_t set_uptr, uintptr_t oldset_uptr) {
    struct task_struct *cur = task_current();
    if (oldset_uptr != 0) {
        if (copy_to_user(cur->user_pgtbl, oldset_uptr, &cur->sig_mask, sizeof(cur->sig_mask)) != 0) {
            return -EFAULT;
        }
    }
    if (set_uptr != 0) {
        uint64_t mask = 0;
        if (copy_from_user(cur->user_pgtbl, &mask, set_uptr, sizeof(mask)) != 0) {
            return -EFAULT;
        }
        if (how == 0) cur->sig_mask |= mask;       /* SIG_BLOCK */
        else if (how == 1) cur->sig_mask &= ~mask; /* SIG_UNBLOCK */
        else if (how == 2) cur->sig_mask = mask;   /* SIG_SETMASK */
    }
    return 0;
}

static int64_t sys_uname(uintptr_t buf_uptr) {
    struct task_struct *cur = task_current();
    struct linux_utsname u;
    memset(&u, 0, sizeof(u));
    strncpy(u.sysname, "Linux", sizeof(u.sysname) - 1);
    strncpy(u.nodename, "myos", sizeof(u.nodename) - 1);
    strncpy(u.release, "6.12.0-myos", sizeof(u.release) - 1);
    strncpy(u.version, "#1 SMP MyOS RISC-V 64", sizeof(u.version) - 1);
    strncpy(u.machine, "riscv64", sizeof(u.machine) - 1);
    strncpy(u.domainname, "(none)", sizeof(u.domainname) - 1);
    return (copy_to_user(cur->user_pgtbl, buf_uptr, &u, sizeof(u)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_sysinfo(uintptr_t info_uptr) {
    struct task_struct *cur = task_current();
    struct pmm_stats pst;
    pmm_get_stats(&pst);

    struct linux_sysinfo si;
    memset(&si, 0, sizeof(si));
    si.uptime = (int64_t)(timer_get_ticks() / TIMER_FREQ_HZ);
    si.totalram = pst.total_pages * PAGE_SIZE;
    si.freeram = pst.free_pages * PAGE_SIZE;
    si.procs = sched_task_count();
    si.mem_unit = 1;
    return (copy_to_user(cur->user_pgtbl, info_uptr, &si, sizeof(si)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_prlimit64(int resource, uintptr_t old_rlim_uptr) {
    struct task_struct *cur = task_current();
    if (old_rlim_uptr == 0) {
        return 0;
    }
    struct linux_rlimit64 rl = { ~0ULL, ~0ULL };
    if (resource == 3) { /* RLIMIT_STACK */
        rl.rlim_cur = USER_STACK_MAX_SIZE;
        rl.rlim_max = USER_STACK_MAX_SIZE;
    } else if (resource == 7) { /* RLIMIT_NOFILE */
        rl.rlim_cur = MAX_FDS;
        rl.rlim_max = MAX_FDS;
    }
    return (copy_to_user(cur->user_pgtbl, old_rlim_uptr, &rl, sizeof(rl)) == 0) ? 0 : -EFAULT;
}

static int64_t sys_getrandom(uintptr_t buf_uptr, size_t buflen) {
    struct task_struct *cur = task_current();
    uint64_t x = rdtime() ^ 0xA5A55A5A12345678ULL ^ (uint64_t)cur->pid;
    uint8_t kbuf[64];
    size_t done = 0;

    while (done < buflen) {
        size_t chunk = buflen - done;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        for (size_t i = 0; i < chunk; i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            kbuf[i] = (uint8_t)(x & 0xFFU);
        }
        if (copy_to_user(cur->user_pgtbl, buf_uptr + done, kbuf, chunk) != 0) {
            return (done > 0) ? (int64_t)done : -EFAULT;
        }
        done += chunk;
    }
    return (int64_t)done;
}

static int64_t sys_socket(int domain, int type, int proto) {
    struct task_struct *cur = task_current();
    int err = 0;
    struct file *f = sock_create_file(domain, type, proto, 0, &err);
    if (!f) {
        return err ? (int64_t)err : -ENOMEM;
    }
    int fd = task_fd_alloc(cur, f);
    if (fd < 0) {
        vfs_close(f);
        return -EMFILE;
    }
    return (int64_t)fd;
}

static int64_t sys_bind(int fd, uintptr_t addr_uptr, size_t addrlen) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    if (addrlen < sizeof(struct linux_sockaddr_in)) return -EINVAL;
    struct linux_sockaddr_in sin;
    if (copy_from_user(cur->user_pgtbl, &sin, addr_uptr, sizeof(sin)) != 0) {
        return -EFAULT;
    }
    return (int64_t)sock_bind(sk, &sin);
}

static int64_t sys_listen(int fd, int backlog) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    return (int64_t)sock_listen(sk, backlog);
}

static int64_t sys_accept4(int fd, uintptr_t addr_uptr, uintptr_t addrlen_uptr, uint32_t flags) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;

    uint32_t fflags = (f->flags & O_NONBLOCK) | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0U);
    struct linux_sockaddr_in peer;
    int err = 0;
    struct file *cf = sock_accept(sk, addr_uptr ? &peer : NULL, fflags, &err);
    if (!cf) return err ? (int64_t)err : -EAGAIN;

    if (addr_uptr && addrlen_uptr) {
        uint32_t ulen = 0;
        if (copy_from_user(cur->user_pgtbl, &ulen, addrlen_uptr, sizeof(ulen)) == 0) {
            uint32_t clen = (ulen < sizeof(peer)) ? ulen : (uint32_t)sizeof(peer);
            copy_to_user(cur->user_pgtbl, addr_uptr, &peer, clen);
            uint32_t actual = (uint32_t)sizeof(peer);
            copy_to_user(cur->user_pgtbl, addrlen_uptr, &actual, sizeof(actual));
        }
    }

    int cfd = task_fd_alloc(cur, cf);
    if (cfd < 0) {
        vfs_close(cf);
        return -EMFILE;
    }
    return (int64_t)cfd;
}

static int64_t sys_connect(int fd, uintptr_t addr_uptr, size_t addrlen) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    if (addrlen < sizeof(struct linux_sockaddr_in)) return -EINVAL;
    struct linux_sockaddr_in sin;
    if (copy_from_user(cur->user_pgtbl, &sin, addr_uptr, sizeof(sin)) != 0) {
        return -EFAULT;
    }
    return (int64_t)sock_connect(sk, &sin, (f->flags & O_NONBLOCK) != 0);
}

static int64_t sys_getsockname(int fd, uintptr_t addr_uptr, uintptr_t addrlen_uptr) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    struct linux_sockaddr_in sin;
    int rc = sock_getsockname(sk, &sin);
    if (rc != 0) return rc;
    uint32_t ulen = 0;
    if (copy_from_user(cur->user_pgtbl, &ulen, addrlen_uptr, sizeof(ulen)) != 0) return -EFAULT;
    uint32_t clen = (ulen < sizeof(sin)) ? ulen : (uint32_t)sizeof(sin);
    if (copy_to_user(cur->user_pgtbl, addr_uptr, &sin, clen) != 0) return -EFAULT;
    uint32_t actual = (uint32_t)sizeof(sin);
    copy_to_user(cur->user_pgtbl, addrlen_uptr, &actual, sizeof(actual));
    return 0;
}

static int64_t sys_getpeername(int fd, uintptr_t addr_uptr, uintptr_t addrlen_uptr) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    struct linux_sockaddr_in sin;
    int rc = sock_getpeername(sk, &sin);
    if (rc != 0) return rc;
    uint32_t ulen = 0;
    if (copy_from_user(cur->user_pgtbl, &ulen, addrlen_uptr, sizeof(ulen)) != 0) return -EFAULT;
    uint32_t clen = (ulen < sizeof(sin)) ? ulen : (uint32_t)sizeof(sin);
    if (copy_to_user(cur->user_pgtbl, addr_uptr, &sin, clen) != 0) return -EFAULT;
    uint32_t actual = (uint32_t)sizeof(sin);
    copy_to_user(cur->user_pgtbl, addrlen_uptr, &actual, sizeof(actual));
    return 0;
}

static int64_t sys_sendto(int fd, uintptr_t buf_uptr, size_t len, uint32_t flags,
                          uintptr_t dest_uptr, size_t addrlen) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    if (len > 4096U) len = 4096U;

    struct linux_sockaddr_in dst;
    bool has_dst = false;
    if (dest_uptr != 0) {
        if (addrlen < sizeof(dst)) return -EINVAL;
        if (copy_from_user(cur->user_pgtbl, &dst, dest_uptr, sizeof(dst)) != 0) {
            return -EFAULT;
        }
        has_dst = true;
    }

    uint8_t *kbuf = (uint8_t *)kmalloc(len > 0 ? len : 1);
    if (!kbuf) return -ENOMEM;
    if (len > 0 && copy_from_user(cur->user_pgtbl, kbuf, buf_uptr, len) != 0) {
        kfree(kbuf);
        return -EFAULT;
    }
    bool nb = ((f->flags & O_NONBLOCK) != 0) || ((flags & 0x40U) != 0); /* MSG_DONTWAIT */
    ssize_t n = sock_sendto(sk, kbuf, len, has_dst ? &dst : NULL, nb);
    kfree(kbuf);
    return (int64_t)n;
}

static int64_t sys_recvfrom(int fd, uintptr_t buf_uptr, size_t len, uint32_t flags,
                            uintptr_t src_uptr, uintptr_t addrlen_uptr) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    if (len > 4096U) len = 4096U;

    uint8_t *kbuf = (uint8_t *)kmalloc(len > 0 ? len : 1);
    if (!kbuf) return -ENOMEM;

    struct linux_sockaddr_in src;
    bool nb = ((f->flags & O_NONBLOCK) != 0) || ((flags & 0x40U) != 0);
    ssize_t n = sock_recvfrom(sk, kbuf, len, src_uptr ? &src : NULL, nb);
    if (n > 0) {
        if (copy_to_user(cur->user_pgtbl, buf_uptr, kbuf, (size_t)n) != 0) {
            kfree(kbuf);
            return -EFAULT;
        }
    }
    kfree(kbuf);

    if (n >= 0 && src_uptr && addrlen_uptr) {
        uint32_t ulen = 0;
        if (copy_from_user(cur->user_pgtbl, &ulen, addrlen_uptr, sizeof(ulen)) == 0) {
            uint32_t clen = (ulen < sizeof(src)) ? ulen : (uint32_t)sizeof(src);
            copy_to_user(cur->user_pgtbl, src_uptr, &src, clen);
            uint32_t actual = (uint32_t)sizeof(src);
            copy_to_user(cur->user_pgtbl, addrlen_uptr, &actual, sizeof(actual));
        }
    }
    return (int64_t)n;
}

static int64_t sys_setsockopt(int fd, int level, int optname,
                              uintptr_t optval_uptr, size_t optlen) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    uint8_t val[32];
    if (optlen > sizeof(val)) optlen = sizeof(val);
    if (optval_uptr && optlen > 0 &&
        copy_from_user(cur->user_pgtbl, val, optval_uptr, optlen) != 0) {
        return -EFAULT;
    }
    return (int64_t)sock_setsockopt(sk, level, optname, optval_uptr ? val : NULL, optlen);
}

static int64_t sys_getsockopt(int fd, int level, int optname,
                              uintptr_t optval_uptr, uintptr_t optlen_uptr) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    uint32_t ulen = 0;
    if (copy_from_user(cur->user_pgtbl, &ulen, optlen_uptr, sizeof(ulen)) != 0) return -EFAULT;
    uint8_t val[32];
    memset(val, 0, sizeof(val));
    size_t klen = (ulen > sizeof(val)) ? sizeof(val) : ulen;
    int rc = sock_getsockopt(sk, level, optname, val, &klen);
    if (rc != 0) return rc;
    if (optval_uptr && klen > 0 &&
        copy_to_user(cur->user_pgtbl, optval_uptr, val, klen) != 0) {
        return -EFAULT;
    }
    uint32_t out_len = (uint32_t)klen;
    copy_to_user(cur->user_pgtbl, optlen_uptr, &out_len, sizeof(out_len));
    return 0;
}

static int64_t sys_shutdown(int fd, int how) {
    struct task_struct *cur = task_current();
    struct file *f = task_fd_get(cur, fd);
    if (!f) return -EBADF;
    struct myos_socket *sk = sock_from_file(f);
    if (!sk) return -ENOTSOCK;
    return (int64_t)sock_shutdown(sk, how);
}

static int64_t sys_brk(uintptr_t addr) {
    struct task_struct *cur = task_current();
    if (addr == 0) {
        return (int64_t)cur->brk_cur;
    }
    if (addr < cur->brk_start || addr >= USER_MMAP_BASE) {
        return (int64_t)cur->brk_cur;
    }

    uintptr_t old_end = PAGE_ALIGN_UP(cur->brk_cur);
    uintptr_t new_end = PAGE_ALIGN_UP(addr);

    if (new_end > old_end) {
        for (uintptr_t va = old_end; va < new_end; va += PAGE_SIZE) {
            void *page = pmm_alloc_page();
            if (!page) {
                for (uintptr_t rb = old_end; rb < va; rb += PAGE_SIZE) {
                    pte_t *pte = vmm_walk(cur->user_pgtbl, rb, false);
                    if (pte && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                        pmm_free_page((void *)PTE2PA(*pte));
                        *pte = 0ULL;
                        vmm_flush_tlb_page(rb);
                    }
                }
                return (int64_t)cur->brk_cur;
            }
            vmm_map_page(cur->user_pgtbl, va, (uintptr_t)page, PTE_U | PTE_R | PTE_W);
        }
    } else if (new_end < old_end) {
        for (uintptr_t va = new_end; va < old_end; va += PAGE_SIZE) {
            pte_t *pte = vmm_walk(cur->user_pgtbl, va, false);
            if (pte && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                pmm_free_page((void *)PTE2PA(*pte));
                *pte = 0ULL;
                vmm_flush_tlb_page(va);
            }
        }
    }

    cur->brk_cur = addr;
    return (int64_t)cur->brk_cur;
}

static int64_t sys_mmap(uintptr_t addr, size_t len, uint32_t prot,
                        uint32_t flags, int fd, size_t offset) {
    struct task_struct *cur = task_current();

    if (len == 0) {
        return -EINVAL;
    }

    struct file *f = NULL;
    if (!(flags & MAP_ANONYMOUS) && fd >= 0) {
        f = task_fd_get(cur, fd);
        if (!f) {
            return -EBADF;
        }
    }

    size_t map_len = PAGE_ALIGN_UP(len);
    uintptr_t limit = USER_STACK_TOP - USER_STACK_MAX_SIZE - PAGE_SIZE;
    uintptr_t base;

    if (flags & MAP_FIXED) {
        if ((addr & (PAGE_SIZE - 1UL)) != 0 || addr < PAGE_SIZE ||
            addr > USER_ADDR_MAX || map_len > USER_ADDR_MAX + 1UL - addr) {
            return -EINVAL;
        }
        base = addr;
        for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
            pte_t *pte = vmm_walk(cur->user_pgtbl, base + off, false);
            if (pte && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                pmm_free_page((void *)PTE2PA(*pte));
                *pte = 0ULL;
                vmm_flush_tlb_page(base + off);
            }
        }
    } else {
        if (cur->mmap_next >= limit || map_len > limit - cur->mmap_next) {
            return -ENOMEM;
        }
        base = cur->mmap_next;
        cur->mmap_next += map_len;
    }

    uint64_t pte_flags = prot_to_pte(prot);
    for (size_t off = 0; off < map_len; off += PAGE_SIZE) {
        void *page = pmm_alloc_page();
        if (!page) {
            for (size_t rb = 0; rb < off; rb += PAGE_SIZE) {
                pte_t *pte = vmm_walk(cur->user_pgtbl, base + rb, false);
                if (pte && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                    pmm_free_page((void *)PTE2PA(*pte));
                    *pte = 0ULL;
                    vmm_flush_tlb_page(base + rb);
                }
            }
            return -ENOMEM;
        }
        if (f && f->vnode && f->vnode->ops && f->vnode->ops->read) {
            f->vnode->ops->read(f->vnode, offset + off, page, PAGE_SIZE);
        }
        vmm_map_page(cur->user_pgtbl, base + off, (uintptr_t)page, pte_flags);
    }

    return (int64_t)base;
}

static int64_t sys_munmap(uintptr_t addr, size_t len) {
    struct task_struct *cur = task_current();
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || len == 0 || addr > USER_ADDR_MAX) {
        return -EINVAL;
    }

    uintptr_t end = PAGE_ALIGN_UP(addr + len);
    if (end < addr || end > USER_ADDR_MAX + 1UL) {
        return -EINVAL;
    }

    for (uintptr_t va = addr; va < end; va += PAGE_SIZE) {
        pte_t *pte = vmm_walk(cur->user_pgtbl, va, false);
        if (pte && (*pte & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
            pmm_free_page((void *)PTE2PA(*pte));
            *pte = 0ULL;
            vmm_flush_tlb_page(va);
        }
    }
    return 0;
}

static int copy_str_array(pagetable_t pt, uintptr_t arr_uptr, char *out[], int max_items) {
    int count = 0;
    if (arr_uptr == 0) {
        return 0;
    }
    while (count < max_items) {
        uint64_t item_uptr = 0;
        if (copy_from_user(pt, &item_uptr, arr_uptr + (size_t)count * sizeof(uint64_t),
                           sizeof(uint64_t)) != 0) {
            for (int i = 0; i < count; i++) kfree(out[i]);
            return -EFAULT;
        }
        if (item_uptr == 0) {
            break;
        }
        char *s = (char *)kmalloc(MAX_EXEC_ARGLEN);
        if (!s) {
            for (int i = 0; i < count; i++) kfree(out[i]);
            return -ENOMEM;
        }
        if (copy_str_from_user(pt, s, (uintptr_t)item_uptr, MAX_EXEC_ARGLEN) != 0) {
            kfree(s);
            for (int i = 0; i < count; i++) kfree(out[i]);
            return -EFAULT;
        }
        out[count++] = s;
    }
    return count;
}

static int64_t sys_execve(struct trap_frame *tf, uintptr_t path_uptr,
                          uintptr_t argv_uptr, uintptr_t envp_uptr) {
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }

    char *kargv[MAX_EXEC_ARGS];
    int argc = copy_str_array(cur->user_pgtbl, argv_uptr, kargv, MAX_EXEC_ARGS);
    if (argc < 0) {
        return argc;
    }

    char *kenvp[MAX_EXEC_ENVS];
    int envc = copy_str_array(cur->user_pgtbl, envp_uptr, kenvp, MAX_EXEC_ENVS);
    if (envc < 0) {
        for (int i = 0; i < argc; i++) kfree(kargv[i]);
        return envc;
    }

    int rc = task_execve(tf, path, argc, kargv, envc, kenvp);
    for (int i = 0; i < argc; i++) kfree(kargv[i]);
    for (int i = 0; i < envc; i++) kfree(kenvp[i]);
    return (rc == 0) ? 0 : -ENOENT;
}

static int64_t sys_wait4(int pid, uintptr_t wstatus_uptr, int options) {
    struct task_struct *cur = task_current();
    int code = 0;
    int reaped = task_wait_flags(pid, &code, (options & WNOHANG) != 0);
    if (reaped < 0) {
        return -ECHILD;
    }
    if (reaped == 0) {
        return 0;
    }
    if (wstatus_uptr != 0) {
        int wstatus = (code & 0xFF) << 8;
        if (copy_to_user(cur->user_pgtbl, wstatus_uptr, &wstatus, sizeof(wstatus)) != 0) {
            return -EFAULT;
        }
    }
    return (int64_t)reaped;
}

void syscall_dispatch(struct trap_frame *tf) {
    struct task_struct *cur = task_current();
    uint64_t nr = tf->a7;
    int64_t ret = -ENOSYS;

    switch (nr) {
        case SYS_getcwd:
            ret = sys_getcwd((uintptr_t)tf->a0, (size_t)tf->a1);
            break;
        case SYS_dup:
            ret = sys_dup((int)tf->a0);
            break;
        case SYS_dup3:
            ret = sys_dup3((int)tf->a0, (int)tf->a1);
            break;
        case SYS_fcntl:
            ret = sys_fcntl((int)tf->a0, (int)tf->a1, tf->a2);
            break;
        case SYS_ioctl:
            ret = sys_ioctl((int)tf->a0, tf->a1, (uintptr_t)tf->a2);
            break;
        case SYS_mkdirat:
            ret = sys_mkdirat((int)tf->a0, (uintptr_t)tf->a1);
            break;
        case SYS_unlinkat:
            ret = sys_unlinkat((int)tf->a0, (uintptr_t)tf->a1, (uint32_t)tf->a2);
            break;
        case SYS_renameat:
            ret = sys_renameat((int)tf->a0, (uintptr_t)tf->a1, (int)tf->a2, (uintptr_t)tf->a3);
            break;
        case SYS_renameat2:
            ret = sys_renameat((int)tf->a0, (uintptr_t)tf->a1, (int)tf->a2, (uintptr_t)tf->a3);
            break;
        case SYS_ftruncate:
            ret = sys_ftruncate((int)tf->a0, (int64_t)tf->a1);
            break;
        case SYS_faccessat:
        case SYS_faccessat2:
            ret = sys_faccessat((int)tf->a0, (uintptr_t)tf->a1);
            break;
        case SYS_chdir:
            ret = sys_chdir((uintptr_t)tf->a0);
            break;
        case SYS_fchdir:
            ret = sys_fchdir((int)tf->a0);
            break;
        case SYS_openat:
            ret = sys_openat((int)tf->a0, (uintptr_t)tf->a1, (uint32_t)tf->a2);
            break;
        case SYS_close:
            ret = sys_close((int)tf->a0);
            break;
        case SYS_pipe2:
            ret = sys_pipe2((uintptr_t)tf->a0);
            break;
        case SYS_getdents64:
            ret = sys_getdents64((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_lseek:
            ret = sys_lseek((int)tf->a0, (int64_t)tf->a1, (int)tf->a2);
            break;
        case SYS_read:
            ret = sys_read((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_write:
            ret = sys_write((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_readv:
            ret = sys_readv((int)tf->a0, (uintptr_t)tf->a1, (int)tf->a2);
            break;
        case SYS_writev:
            ret = sys_writev((int)tf->a0, (uintptr_t)tf->a1, (int)tf->a2);
            break;
        case SYS_pselect6:
            ret = sys_pselect6((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2,
                               (uintptr_t)tf->a3, (uintptr_t)tf->a4, (uintptr_t)tf->a5);
            break;
        case SYS_ppoll:
            ret = sys_ppoll((uintptr_t)tf->a0, (size_t)tf->a1,
                            (uintptr_t)tf->a2, (uintptr_t)tf->a3);
            break;
        case SYS_readlinkat:
            ret = sys_readlinkat((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2, (size_t)tf->a3);
            break;
        case SYS_newfstatat:
            ret = sys_newfstatat((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2, (uint32_t)tf->a3);
            break;
        case SYS_fstat:
            ret = sys_fstat((int)tf->a0, (uintptr_t)tf->a1);
            break;
        case SYS_sync:
            ret = (ext2_sync() == 0) ? 0 : -5;
            break;
        case SYS_exit:
        case SYS_exit_group:
            task_exit((int)tf->a0);
            break;
        case SYS_set_tid_address:
            cur->clear_child_tid = (uintptr_t)tf->a0;
            ret = (int64_t)cur->pid;
            break;
        case SYS_set_robust_list:
            ret = 0;
            break;
        case SYS_nanosleep:
            ret = sys_nanosleep((uintptr_t)tf->a0, (uintptr_t)tf->a1);
            break;
        case SYS_clock_gettime:
            ret = sys_clock_gettime((uintptr_t)tf->a1);
            break;
        case SYS_sched_yield:
            sched_yield();
            ret = 0;
            break;
        case SYS_kill:
            ret = sys_kill((int)tf->a0, (int)tf->a1);
            break;
        case SYS_rt_sigaction:
            ret = sys_rt_sigaction((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2);
            break;
        case SYS_rt_sigprocmask:
            ret = sys_rt_sigprocmask((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2);
            break;
        case SYS_setgid:
        case SYS_setuid:
        case SYS_getgroups:
            ret = 0;
            break;
        case SYS_setpgid:
            ret = (task_setpgid((int)tf->a0, (int)tf->a1) == 0) ? 0 : -ESRCH;
            break;
        case SYS_getpgid: {
            int pg = task_getpgid((int)tf->a0);
            ret = (pg >= 0) ? (int64_t)pg : -ESRCH;
            break;
        }
        case SYS_getsid:
            ret = (int64_t)cur->pgid;
            break;
        case SYS_setsid:
            cur->pgid = cur->pid;
            ret = (int64_t)cur->pgid;
            break;
        case SYS_uname:
            ret = sys_uname((uintptr_t)tf->a0);
            break;
        case SYS_umask: {
            uint32_t old = cur->umask;
            cur->umask = (uint32_t)tf->a0 & 0777U;
            ret = (int64_t)old;
            break;
        }
        case SYS_getpid:
        case SYS_gettid:
            ret = (int64_t)cur->pid;
            break;
        case SYS_getppid:
            ret = (int64_t)cur->ppid;
            break;
        case SYS_getuid:
        case SYS_geteuid:
        case SYS_getgid:
        case SYS_getegid:
            ret = 0;
            break;
        case SYS_sysinfo:
            ret = sys_sysinfo((uintptr_t)tf->a0);
            break;
        case SYS_socket:
            ret = sys_socket((int)tf->a0, (int)tf->a1, (int)tf->a2);
            break;
        case SYS_bind:
            ret = sys_bind((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_listen:
            ret = sys_listen((int)tf->a0, (int)tf->a1);
            break;
        case SYS_accept:
            ret = sys_accept4((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2, 0U);
            break;
        case SYS_accept4:
            ret = sys_accept4((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2, (uint32_t)tf->a3);
            break;
        case SYS_connect:
            ret = sys_connect((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_getsockname:
            ret = sys_getsockname((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2);
            break;
        case SYS_getpeername:
            ret = sys_getpeername((int)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2);
            break;
        case SYS_sendto:
            ret = sys_sendto((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2,
                             (uint32_t)tf->a3, (uintptr_t)tf->a4, (size_t)tf->a5);
            break;
        case SYS_recvfrom:
            ret = sys_recvfrom((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2,
                               (uint32_t)tf->a3, (uintptr_t)tf->a4, (uintptr_t)tf->a5);
            break;
        case SYS_setsockopt:
            ret = sys_setsockopt((int)tf->a0, (int)tf->a1, (int)tf->a2,
                                 (uintptr_t)tf->a3, (size_t)tf->a4);
            break;
        case SYS_getsockopt:
            ret = sys_getsockopt((int)tf->a0, (int)tf->a1, (int)tf->a2,
                                 (uintptr_t)tf->a3, (uintptr_t)tf->a4);
            break;
        case SYS_shutdown:
            ret = sys_shutdown((int)tf->a0, (int)tf->a1);
            break;
        case SYS_brk:
            ret = sys_brk((uintptr_t)tf->a0);
            break;
        case SYS_munmap:
            ret = sys_munmap((uintptr_t)tf->a0, (size_t)tf->a1);
            break;
        case SYS_clone: {
            uint64_t cflags = tf->a0;
            uintptr_t cstack = (uintptr_t)tf->a1;
            uint64_t tls = tf->a3;
            int cpid = task_fork(tf, cstack);
            if (cpid >= 0 && (cflags & CLONE_SETTLS)) {
                /* Note: child_tf->tp already inherited unless explicitly overridden */
                UNUSED(tls);
            }
            ret = (cpid >= 0) ? (int64_t)cpid : -ENOMEM;
            break;
        }
        case SYS_execve: {
            int64_t rc = sys_execve(tf, (uintptr_t)tf->a0, (uintptr_t)tf->a1, (uintptr_t)tf->a2);
            if (rc == 0) {
                /* Do NOT overwrite tf->a0: task_execve set it to argc */
                return;
            }
            ret = rc;
            break;
        }
        case SYS_mmap:
            ret = sys_mmap((uintptr_t)tf->a0, (size_t)tf->a1, (uint32_t)tf->a2,
                           (uint32_t)tf->a3, (int)tf->a4, (size_t)tf->a5);
            break;
        case SYS_mprotect:
            ret = (vmm_mprotect(cur->user_pgtbl, (uintptr_t)tf->a0, (size_t)tf->a1,
                                prot_to_pte((uint32_t)tf->a2)) == 0) ? 0 : -EINVAL;
            break;
        case SYS_wait4:
            ret = sys_wait4((int)tf->a0, (uintptr_t)tf->a1, (int)tf->a2);
            break;
        case SYS_prlimit64:
            ret = sys_prlimit64((int)tf->a1, (uintptr_t)tf->a3);
            break;
        case SYS_getrandom:
            ret = sys_getrandom((uintptr_t)tf->a0, (size_t)tf->a1);
            break;
        default:
            kprintf("[syscall] pid=%d (%s): unsupported syscall %lu\n",
                    cur ? cur->pid : -1, cur ? cur->name : "?", nr);
            ret = -ENOSYS;
            break;
    }

    tf->a0 = (uint64_t)ret;
}
