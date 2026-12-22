#ifndef MYOS_USER_ULIB_H
#define MYOS_USER_ULIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef int64_t ssize_t;

#define STDIN_FD  0
#define STDOUT_FD 1
#define STDERR_FD 2

#define AT_FDCWD (-100)
#define O_RDONLY 0x0U
#define O_WRONLY 0x1U
#define O_RDWR   0x2U

#define PROT_READ     0x1U
#define PROT_WRITE    0x2U
#define PROT_EXEC     0x4U
#define MAP_PRIVATE   0x02U
#define MAP_ANONYMOUS 0x20U

#define DT_CHR 2U
#define DT_DIR 4U
#define DT_REG 8U

#define WEXITSTATUS(status) (((status) >> 8) & 0xFF)

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

/* Linux RISC-V 64 syscall wrappers */
int sys_openat(int dirfd, const char *path, uint32_t flags);
int sys_close(int fd);
ssize_t sys_read(int fd, void *buf, size_t count);
ssize_t sys_write(int fd, const void *buf, size_t count);
ssize_t sys_getdents64(int fd, void *dirp, size_t count);
void sys_exit(int code) __attribute__((noreturn));
int sys_getpid(void);
int sys_getppid(void);
int sys_fork(void);
int sys_execve(const char *path, char *const argv[], char *const envp[]);
int sys_wait4(int pid, int *wstatus, int options, void *rusage);
void *sys_brk(void *addr);
void *sys_mmap(void *addr, size_t len, uint32_t prot, uint32_t flags, int fd, size_t off);
int sys_munmap(void *addr, size_t len);
int sys_yield(void);

/* Minimal C helpers */
size_t ustrlen(const char *s);
int ustrcmp(const char *a, const char *b);
void uputs(const char *s);
int uprintf(const char *fmt, ...);

#endif /* MYOS_USER_ULIB_H */
