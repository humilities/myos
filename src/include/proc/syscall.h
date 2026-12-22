#ifndef MYOS_PROC_SYSCALL_H
#define MYOS_PROC_SYSCALL_H

#include "arch/riscv64/trap.h"

/* Linux RISC-V 64 syscall numbers (include/uapi/asm-generic/unistd.h) */
#define SYS_getcwd       17
#define SYS_dup          23
#define SYS_dup3         24
#define SYS_chdir        49
#define SYS_openat       56
#define SYS_close        57
#define SYS_pipe2        59
#define SYS_getdents64   61
#define SYS_read         63
#define SYS_write        64
#define SYS_exit         93
#define SYS_exit_group   94
#define SYS_sched_yield  124
#define SYS_kill         129
#define SYS_rt_sigaction 134
#define SYS_getpid       172
#define SYS_getppid      173
#define SYS_brk          214
#define SYS_munmap       215
#define SYS_clone        220
#define SYS_execve       221
#define SYS_mmap         222
#define SYS_wait4        260

/* Standard POSIX errno values (returned negated) */
#define ENOENT  2
#define ESRCH   3
#define EBADF   9
#define ECHILD  10
#define ENOMEM  12
#define EFAULT  14
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define EMFILE  24
#define EPIPE   32
#define ERANGE  34
#define ENOSYS  38

/* mmap flags / prot */
#define PROT_READ     0x1U
#define PROT_WRITE    0x2U
#define PROT_EXEC     0x4U
#define MAP_ANONYMOUS 0x20U

void syscall_dispatch(struct trap_frame *tf);

#endif /* MYOS_PROC_SYSCALL_H */
