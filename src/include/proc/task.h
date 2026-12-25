#ifndef MYOS_PROC_TASK_H
#define MYOS_PROC_TASK_H

#include "arch/riscv64/trap.h"
#include "fs/vfs.h"
#include "lib/spinlock.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "types.h"

#define MAX_TASKS          64
#define MAX_FDS            16
#define TASK_NAME_LEN      32
#define TASK_KSTACK_PAGES  2UL
#define TASK_KSTACK_SIZE   (TASK_KSTACK_PAGES * PAGE_SIZE)
#define DEFAULT_TIME_SLICE 2U

/* Standard POSIX signal numbers */
#define SIGINT   2
#define SIGQUIT  3
#define SIGKILL  9
#define SIGTERM  15
#define SIGCHLD  17
#define SIGTSTP  20
#define SIGWINCH 28
#define SIG_DFL  0UL
#define SIG_IGN  1UL

enum task_state {
    TASK_UNUSED = 0,
    TASK_RUNNABLE,
    TASK_RUNNING,
    TASK_SLEEPING,
    TASK_ZOMBIE,
};

/* Layout MUST match src/arch/riscv64/switch.S */
struct task_context {
    uint64_t ra;
    uint64_t sp;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
};

/* Layout MUST match src/arch/riscv64/fpu.S */
struct fpu_state {
    uint64_t f[32];
    uint32_t fcsr;
    uint32_t _pad;
};

void fpu_save(struct fpu_state *st);
void fpu_restore(const struct fpu_state *st);

typedef void (*kthread_fn_t)(void *arg);

struct task_struct {
    int pid;
    int ppid;
    int pgid;
    uint32_t umask;
    char name[TASK_NAME_LEN];
    char exec_path[VFS_PATH_MAX];
    char cmdline[128];
    size_t cmdline_len;
    enum task_state state;
    int exit_code;

    void *kstack;
    size_t kstack_size;
    uint64_t satp;
    pagetable_t user_pgtbl;
    struct trap_frame *trap_frame;
    struct task_context context;
    struct fpu_state fpu;
    bool fpu_used;

    uintptr_t brk_start;
    uintptr_t brk_cur;
    uintptr_t mmap_next;
    struct file *fds[MAX_FDS];
    char cwd[VFS_PATH_MAX];

    uint32_t pending_signals;
    uint64_t sig_mask;
    uint64_t sig_handlers[32];
    uintptr_t clear_child_tid;

    uint32_t time_slice;
    int last_cpu;
    uint64_t total_ticks;
    uint64_t utime;
    uint64_t stime;
    uint64_t start_tick;
    uint64_t switches;

    void *sleep_chan;
    uint64_t wake_tick;

    kthread_fn_t entry;
    void *entry_arg;

    struct task_struct *parent;
};

void switch_to(struct task_context *prev, struct task_context *next);

void sched_init(void);
void sched_init_cpu_idle(int cid, void *kstack, size_t kstack_size);
bool sched_is_running(void);
struct task_struct *task_current(void);

int kthread_create(const char *name, kthread_fn_t fn, void *arg);
int user_spawn(const char *path, int argc, char *const argv[]);
int task_fork(struct trap_frame *parent_tf, uintptr_t child_stack);
int task_execve(struct trap_frame *tf, const char *path, int argc, char *const argv[],
                int envc, char *const envp[]);
void task_exit(int code) __attribute__((noreturn));
int task_wait(int target_pid, int *exit_code);
int task_wait_flags(int target_pid, int *exit_code, bool nohang);
uint16_t sched_task_count(void);

int task_fd_alloc(struct task_struct *t, struct file *f);
struct file *task_fd_get(struct task_struct *t, int fd);
int task_fd_close(struct task_struct *t, int fd);

int task_setpgid(int pid, int pgid);
int task_getpgid(int pid);
int task_kill(int pid, int sig);
int task_kill_pgrp(int pgrp, int sig);
bool task_has_pending_signal(const struct task_struct *t);
bool task_should_terminate(const struct task_struct *t);
void task_check_signals(struct trap_frame *tf);
void sched_set_fg_pid(int pid);
int sched_get_fg_pid(void);

void sched_yield(void);
bool sched_on_tick(bool from_user);

void task_sleep(void *chan, struct spinlock *lk);
void task_sleep_timeout(void *chan, struct spinlock *lk, uint64_t deadline_tick);
void task_wakeup(void *chan);
void task_sleep_ticks(uint64_t ticks);

uint64_t poll_get_seq(void);
void poll_notify(void);
void poll_sleep_until(uint64_t expected_seq, uint64_t deadline_tick);

void sched_reap_orphans(void);
void sched_idle_loop(void) __attribute__((noreturn));
size_t sched_format_tasks(char *buf, size_t cap);
void sched_print_tasks(void);

bool sched_task_exists(int pid);
size_t sched_list_pids(int *out, size_t max_count);
size_t sched_format_proc_status(int pid, char *buf, size_t cap);
size_t sched_format_proc_cmdline(int pid, char *buf, size_t cap);
size_t sched_format_proc_stat(int pid, char *buf, size_t cap);
size_t sched_format_proc_maps(int pid, char *buf, size_t cap);
size_t sched_format_system_stat(char *buf, size_t cap);
size_t sched_format_loadavg(char *buf, size_t cap);
size_t sched_format_interrupts(char *buf, size_t cap);
uint64_t sched_total_idle_ticks(void);

#endif /* MYOS_PROC_TASK_H */
