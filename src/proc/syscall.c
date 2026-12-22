#include "proc/syscall.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "kprintf.h"
#include "mm/kmalloc.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "proc/task.h"
#include "string.h"

#define MAX_EXEC_ARGS   16
#define MAX_EXEC_ARGLEN 128
#define PTE2PA(pte)     ((((uint64_t)(pte)) >> 10) << PAGE_SHIFT)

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
    if (vn->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    strncpy(cur->cwd, resolved, VFS_PATH_MAX - 1);
    cur->cwd[VFS_PATH_MAX - 1] = '\0';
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

static int64_t sys_kill(int pid, int sig) {
    if (sig <= 0 || sig >= 32) {
        return -EINVAL;
    }
    return (task_kill(pid, sig) == 0) ? 0 : -ESRCH;
}

static int64_t sys_rt_sigaction(int sig, uintptr_t act_uptr, uintptr_t oldact_uptr) {
    struct task_struct *cur = task_current();
    if (sig <= 0 || sig >= 32 || sig == SIGKILL) {
        return -EINVAL;
    }
    if (oldact_uptr != 0) {
        uint64_t old_handler = cur->sig_handlers[sig];
        if (copy_to_user(cur->user_pgtbl, oldact_uptr, &old_handler, sizeof(old_handler)) != 0) {
            return -EFAULT;
        }
    }
    if (act_uptr != 0) {
        uint64_t new_handler = SIG_DFL;
        if (copy_from_user(cur->user_pgtbl, &new_handler, act_uptr, sizeof(new_handler)) != 0) {
            return -EFAULT;
        }
        cur->sig_handlers[sig] = new_handler;
    }
    return 0;
}

static int64_t sys_close(int fd) {
    struct task_struct *cur = task_current();
    return (task_fd_close(cur, fd) == 0) ? 0 : -EBADF;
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

    uint8_t kbuf[256];
    size_t done = 0;

    while (done < count) {
        size_t chunk = count - done;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        ssize_t n = vfs_read(f, kbuf, chunk);
        if (n < 0) {
            return (done > 0) ? (int64_t)done : -EINVAL;
        }
        if (n == 0) {
            break;
        }
        if (copy_to_user(cur->user_pgtbl, buf_uptr + done, kbuf, (size_t)n) != 0) {
            return -EFAULT;
        }
        done += (size_t)n;
        if ((size_t)n < chunk || f->vnode->type == VNODE_CHARDEV) {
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
                /* Roll back newly mapped pages */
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
    UNUSED(addr);
    UNUSED(offset);
    struct task_struct *cur = task_current();

    if (len == 0) {
        return -EINVAL;
    }
    if ((flags & MAP_ANONYMOUS) == 0 && fd != -1) {
        return -EINVAL;
    }

    size_t map_len = PAGE_ALIGN_UP(len);
    uintptr_t limit = USER_STACK_TOP - USER_STACK_SIZE - PAGE_SIZE;
    if (cur->mmap_next >= limit || map_len > limit - cur->mmap_next) {
        return -ENOMEM;
    }

    uint64_t pte_flags = PTE_U;
    if (prot & PROT_READ)  pte_flags |= PTE_R;
    if (prot & PROT_WRITE) pte_flags |= PTE_W;
    if (prot & PROT_EXEC)  pte_flags |= PTE_X;

    uintptr_t base = cur->mmap_next;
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
        vmm_map_page(cur->user_pgtbl, base + off, (uintptr_t)page, pte_flags);
    }

    cur->mmap_next += map_len;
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

static int64_t sys_execve(struct trap_frame *tf, uintptr_t path_uptr, uintptr_t argv_uptr) {
    struct task_struct *cur = task_current();
    char path[VFS_PATH_MAX];
    if (copy_str_from_user(cur->user_pgtbl, path, path_uptr, sizeof(path)) != 0) {
        return -EFAULT;
    }

    char *kargv[MAX_EXEC_ARGS];
    int argc = 0;

    if (argv_uptr != 0) {
        while (argc < MAX_EXEC_ARGS) {
            uint64_t arg_uptr = 0;
            if (copy_from_user(cur->user_pgtbl, &arg_uptr,
                               argv_uptr + (size_t)argc * sizeof(uint64_t),
                               sizeof(uint64_t)) != 0) {
                for (int i = 0; i < argc; i++) {
                    kfree(kargv[i]);
                }
                return -EFAULT;
            }
            if (arg_uptr == 0) {
                break;
            }
            char *arg = (char *)kmalloc(MAX_EXEC_ARGLEN);
            if (!arg) {
                for (int i = 0; i < argc; i++) {
                    kfree(kargv[i]);
                }
                return -ENOMEM;
            }
            if (copy_str_from_user(cur->user_pgtbl, arg, (uintptr_t)arg_uptr, MAX_EXEC_ARGLEN) != 0) {
                kfree(arg);
                for (int i = 0; i < argc; i++) {
                    kfree(kargv[i]);
                }
                return -EFAULT;
            }
            kargv[argc++] = arg;
        }
    }

    int rc = task_execve(tf, path, argc, kargv);
    for (int i = 0; i < argc; i++) {
        kfree(kargv[i]);
    }
    return (rc == 0) ? 0 : -ENOENT;
}

static int64_t sys_wait4(int pid, uintptr_t wstatus_uptr) {
    struct task_struct *cur = task_current();
    int code = 0;
    int reaped = task_wait(pid, &code);
    if (reaped < 0) {
        return -ECHILD;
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
        case SYS_chdir:
            ret = sys_chdir((uintptr_t)tf->a0);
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
        case SYS_read:
            ret = sys_read((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_write:
            ret = sys_write((int)tf->a0, (uintptr_t)tf->a1, (size_t)tf->a2);
            break;
        case SYS_exit:
        case SYS_exit_group:
            task_exit((int)tf->a0);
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
        case SYS_getpid:
            ret = (int64_t)cur->pid;
            break;
        case SYS_getppid:
            ret = (int64_t)cur->ppid;
            break;
        case SYS_brk:
            ret = sys_brk((uintptr_t)tf->a0);
            break;
        case SYS_munmap:
            ret = sys_munmap((uintptr_t)tf->a0, (size_t)tf->a1);
            break;
        case SYS_clone: {
            int cpid = task_fork(tf);
            ret = (cpid >= 0) ? (int64_t)cpid : -ENOMEM;
            break;
        }
        case SYS_execve: {
            int64_t rc = sys_execve(tf, (uintptr_t)tf->a0, (uintptr_t)tf->a1);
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
        case SYS_wait4:
            ret = sys_wait4((int)tf->a0, (uintptr_t)tf->a1);
            break;
        default:
            kprintf("[syscall] pid=%d (%s): unsupported syscall %lu\n",
                    cur ? cur->pid : -1, cur ? cur->name : "?", nr);
            ret = -ENOSYS;
            break;
    }

    tf->a0 = (uint64_t)ret;
}
