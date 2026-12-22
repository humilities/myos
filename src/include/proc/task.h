#ifndef MYOS_PROC_TASK_H
#define MYOS_PROC_TASK_H

#include "lib/spinlock.h"
#include "mm/pmm.h"
#include "types.h"

#define MAX_TASKS          64
#define TASK_NAME_LEN      32
#define TASK_KSTACK_PAGES  2UL
#define TASK_KSTACK_SIZE   (TASK_KSTACK_PAGES * PAGE_SIZE)
#define DEFAULT_TIME_SLICE 1U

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

typedef void (*kthread_fn_t)(void *arg);

struct task_struct {
    int pid;
    int ppid;
    char name[TASK_NAME_LEN];
    enum task_state state;
    int exit_code;

    void *kstack;
    size_t kstack_size;
    uint64_t satp;
    struct task_context context;

    uint32_t time_slice;
    uint64_t total_ticks;
    uint64_t switches;

    void *sleep_chan;
    uint64_t wake_tick;

    kthread_fn_t entry;
    void *entry_arg;

    struct task_struct *parent;
};

void switch_to(struct task_context *prev, struct task_context *next);

void sched_init(void);
bool sched_is_running(void);
struct task_struct *task_current(void);

int kthread_create(const char *name, kthread_fn_t fn, void *arg);
void task_exit(int code) __attribute__((noreturn));
int task_wait(int target_pid, int *exit_code);

void sched_yield(void);
bool sched_on_tick(void);

void task_sleep(void *chan, struct spinlock *lk);
void task_wakeup(void *chan);
void task_sleep_ticks(uint64_t ticks);

void sched_reap_orphans(void);
void sched_idle_loop(void) __attribute__((noreturn));
void sched_print_tasks(void);

#endif /* MYOS_PROC_TASK_H */
