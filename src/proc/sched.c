#include "proc/task.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/trap.h"
#include "kprintf.h"
#include "mm/kmalloc.h"
#include "mm/vmm.h"
#include "string.h"

extern char _stack_bottom[];
extern char _stack_top[];

static struct task_struct g_idle_task;
static struct task_struct *g_tasks[MAX_TASKS];
static struct task_struct *g_current = NULL;
static struct spinlock g_sched_lock = SPINLOCK_INIT("sched");
static bool g_sched_ready = false;
static int g_next_pid = 1;
static int g_rr_cursor = 0;
static int g_ticks_chan;

static const char *task_state_name(enum task_state st) {
    switch (st) {
        case TASK_UNUSED:   return "UNUSED";
        case TASK_RUNNABLE: return "RUNNABLE";
        case TASK_RUNNING:  return "RUNNING";
        case TASK_SLEEPING: return "SLEEPING";
        case TASK_ZOMBIE:   return "ZOMBIE";
        default:            return "UNKNOWN";
    }
}

static bool has_runnable_non_idle_locked(void) {
    for (int i = 1; i < MAX_TASKS; i++) {
        if (g_tasks[i] && g_tasks[i]->state == TASK_RUNNABLE) {
            return true;
        }
    }
    return false;
}

static void wakeup_locked(void *chan) {
    if (!chan) {
        return;
    }
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->state == TASK_SLEEPING && t->sleep_chan == chan) {
            t->sleep_chan = NULL;
            t->wake_tick = 0;
            t->state = TASK_RUNNABLE;
        }
    }
}

static struct task_struct *pick_next_locked(void) {
    for (int offset = 1; offset <= MAX_TASKS; offset++) {
        int idx = (g_rr_cursor + offset) % MAX_TASKS;
        if (idx == 0) {
            continue;
        }
        struct task_struct *t = g_tasks[idx];
        if (t && t->state == TASK_RUNNABLE) {
            g_rr_cursor = idx;
            return t;
        }
    }

    if (g_current && g_current != &g_idle_task &&
        (g_current->state == TASK_RUNNING || g_current->state == TASK_RUNNABLE)) {
        return g_current;
    }

    return &g_idle_task;
}

static void schedule_locked(void) {
    if (irq_noff() != 1) {
        panic("schedule_locked: bad lock nesting noff=%d", irq_noff());
    }

    struct task_struct *prev = g_current;
    struct task_struct *next = pick_next_locked();

    if (prev->state == TASK_RUNNING && next != prev) {
        prev->state = TASK_RUNNABLE;
    }
    next->state = TASK_RUNNING;
    next->time_slice = DEFAULT_TIME_SLICE;

    if (next == prev) {
        return;
    }

    next->switches++;
    bool saved_intena = irq_get_intena();
    g_current = next;

    if (next->satp != prev->satp) {
        csr_write(satp, next->satp);
        vmm_flush_tlb_all();
    }

    switch_to(&prev->context, &next->context);

    irq_set_intena(saved_intena);
}

static void kthread_bootstrap(void) {
    /* Entered from switch_to() while g_sched_lock is held; start with SIE=1 */
    irq_set_intena(true);
    spin_unlock(&g_sched_lock);

    struct task_struct *cur = g_current;
    if (cur && cur->entry) {
        cur->entry(cur->entry_arg);
    }
    task_exit(0);
}

void sched_init(void) {
    memset(g_tasks, 0, sizeof(g_tasks));
    memset(&g_idle_task, 0, sizeof(g_idle_task));

    g_idle_task.pid = 0;
    g_idle_task.ppid = 0;
    strncpy(g_idle_task.name, "idle", TASK_NAME_LEN - 1);
    g_idle_task.state = TASK_RUNNING;
    g_idle_task.kstack = _stack_bottom;
    g_idle_task.kstack_size = (size_t)((uintptr_t)_stack_top - (uintptr_t)_stack_bottom);
    g_idle_task.satp = csr_read(satp);
    g_idle_task.time_slice = DEFAULT_TIME_SLICE;
    g_idle_task.parent = &g_idle_task;

    g_tasks[0] = &g_idle_task;
    g_current = &g_idle_task;
    g_next_pid = 1;
    g_rr_cursor = 0;
    g_sched_ready = true;
}

bool sched_is_running(void) {
    return g_sched_ready;
}

struct task_struct *task_current(void) {
    return g_current;
}

int kthread_create(const char *name, kthread_fn_t fn, void *arg) {
    if (!g_sched_ready || !fn) {
        return -1;
    }

    /* Allocate outside g_sched_lock to keep g_sched_lock a leaf lock */
    struct task_struct *t = (struct task_struct *)kmalloc(sizeof(struct task_struct));
    if (!t) {
        return -1;
    }
    void *kstack = pmm_alloc_pages(TASK_KSTACK_PAGES);
    if (!kstack) {
        kfree(t);
        return -1;
    }

    memset(t, 0, sizeof(*t));
    if (name) {
        strncpy(t->name, name, TASK_NAME_LEN - 1);
    } else {
        strncpy(t->name, "kthread", TASK_NAME_LEN - 1);
    }
    t->kstack = kstack;
    t->kstack_size = TASK_KSTACK_SIZE;
    t->satp = csr_read(satp);
    t->time_slice = DEFAULT_TIME_SLICE;
    t->entry = fn;
    t->entry_arg = arg;
    t->context.ra = (uint64_t)(uintptr_t)kthread_bootstrap;
    t->context.sp = (uint64_t)((uintptr_t)kstack + TASK_KSTACK_SIZE);

    spin_lock(&g_sched_lock);
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++) {
        if (!g_tasks[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock(&g_sched_lock);
        pmm_free_pages(kstack, TASK_KSTACK_PAGES);
        kfree(t);
        return -1;
    }

    t->pid = g_next_pid++;
    t->parent = g_current ? g_current : &g_idle_task;
    t->ppid = t->parent->pid;
    t->state = TASK_RUNNABLE;
    g_tasks[slot] = t;
    int pid = t->pid;
    spin_unlock(&g_sched_lock);

    return pid;
}

void task_exit(int code) {
    if (!g_current || g_current == &g_idle_task) {
        panic("task_exit: idle task cannot exit");
    }

    spin_lock(&g_sched_lock);

    /* Reparent any surviving children to idle (PID 0) */
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *c = g_tasks[i];
        if (c && c->parent == g_current) {
            c->parent = &g_idle_task;
            c->ppid = 0;
        }
    }

    g_current->exit_code = code;
    g_current->state = TASK_ZOMBIE;
    if (g_current->parent && g_current->parent != &g_idle_task) {
        wakeup_locked(g_current->parent);
    }

    schedule_locked();
    panic("task_exit: zombie task resumed");
}

int task_wait(int target_pid, int *exit_code) {
    if (!g_sched_ready || !g_current) {
        return -1;
    }

    for (;;) {
        spin_lock(&g_sched_lock);
        bool has_matching = false;

        for (int i = 1; i < MAX_TASKS; i++) {
            struct task_struct *c = g_tasks[i];
            if (!c || c->parent != g_current) {
                continue;
            }
            if (target_pid > 0 && c->pid != target_pid) {
                continue;
            }
            has_matching = true;

            if (c->state == TASK_ZOMBIE) {
                int cpid = c->pid;
                int ccode = c->exit_code;
                void *kstack = c->kstack;
                g_tasks[i] = NULL;
                spin_unlock(&g_sched_lock);

                if (exit_code) {
                    *exit_code = ccode;
                }
                pmm_free_pages(kstack, TASK_KSTACK_PAGES);
                kfree(c);
                return cpid;
            }
        }

        if (!has_matching) {
            spin_unlock(&g_sched_lock);
            return -1;
        }

        g_current->sleep_chan = g_current;
        g_current->wake_tick = 0;
        g_current->state = TASK_SLEEPING;
        schedule_locked();
        g_current->sleep_chan = NULL;
        spin_unlock(&g_sched_lock);
    }
}

void sched_yield(void) {
    if (!g_sched_ready) {
        return;
    }
    spin_lock(&g_sched_lock);
    schedule_locked();
    spin_unlock(&g_sched_lock);
}

bool sched_on_tick(void) {
    if (!g_sched_ready || !g_current) {
        return false;
    }

    spin_lock(&g_sched_lock);
    uint64_t now = timer_get_ticks();

    /* Wake tasks whose tick-based sleep has expired */
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->state == TASK_SLEEPING && t->wake_tick != 0 && now >= t->wake_tick) {
            t->wake_tick = 0;
            t->sleep_chan = NULL;
            t->state = TASK_RUNNABLE;
        }
    }

    g_current->total_ticks++;
    if (g_current->time_slice > 0U) {
        g_current->time_slice--;
    }

    bool should_preempt = (g_current->time_slice == 0U || g_current == &g_idle_task) &&
                          has_runnable_non_idle_locked();
    spin_unlock(&g_sched_lock);

    return should_preempt;
}

void task_sleep(void *chan, struct spinlock *lk) {
    if (!g_sched_ready || !g_current || g_current == &g_idle_task) {
        panic("task_sleep: invalid caller");
    }

    if (lk != &g_sched_lock) {
        spin_lock(&g_sched_lock);
        if (lk) {
            spin_unlock(lk);
        }
    }

    g_current->sleep_chan = chan;
    g_current->wake_tick = 0;
    g_current->state = TASK_SLEEPING;
    schedule_locked();
    g_current->sleep_chan = NULL;
    g_current->wake_tick = 0;

    if (lk != &g_sched_lock) {
        spin_unlock(&g_sched_lock);
        if (lk) {
            spin_lock(lk);
        }
    }
}

void task_wakeup(void *chan) {
    if (!g_sched_ready || !chan) {
        return;
    }
    spin_lock(&g_sched_lock);
    wakeup_locked(chan);
    spin_unlock(&g_sched_lock);
}

void task_sleep_ticks(uint64_t ticks) {
    if (!g_sched_ready || !g_current || g_current == &g_idle_task) {
        return;
    }
    if (ticks == 0) {
        sched_yield();
        return;
    }

    spin_lock(&g_sched_lock);
    g_current->sleep_chan = &g_ticks_chan;
    g_current->wake_tick = timer_get_ticks() + ticks;
    g_current->state = TASK_SLEEPING;
    schedule_locked();
    g_current->sleep_chan = NULL;
    g_current->wake_tick = 0;
    spin_unlock(&g_sched_lock);
}

void sched_reap_orphans(void) {
    struct task_struct *reap[MAX_TASKS];
    size_t count = 0;

    spin_lock(&g_sched_lock);
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->state == TASK_ZOMBIE && t->parent == &g_idle_task) {
            reap[count++] = t;
            g_tasks[i] = NULL;
        }
    }
    spin_unlock(&g_sched_lock);

    for (size_t i = 0; i < count; i++) {
        pmm_free_pages(reap[i]->kstack, TASK_KSTACK_PAGES);
        kfree(reap[i]);
    }
}

void sched_idle_loop(void) {
    for (;;) {
        sched_reap_orphans();
        sched_yield();

        csr_clear(sstatus, SSTATUS_SIE);
        bool any_runnable = has_runnable_non_idle_locked();
        if (!any_runnable) {
            __asm__ volatile("wfi");
        }
        csr_set(sstatus, SSTATUS_SIE);
    }
}

struct task_snapshot {
    int pid;
    int ppid;
    enum task_state state;
    uint64_t total_ticks;
    uint64_t switches;
    char name[TASK_NAME_LEN];
};

void sched_print_tasks(void) {
    struct task_snapshot snaps[MAX_TASKS];
    size_t count = 0;

    spin_lock(&g_sched_lock);
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (!t) {
            continue;
        }
        snaps[count].pid = t->pid;
        snaps[count].ppid = t->ppid;
        snaps[count].state = t->state;
        snaps[count].total_ticks = t->total_ticks;
        snaps[count].switches = t->switches;
        strncpy(snaps[count].name, t->name, TASK_NAME_LEN - 1);
        snaps[count].name[TASK_NAME_LEN - 1] = '\0';
        count++;
    }
    spin_unlock(&g_sched_lock);

    kprintf("  PID   PPID     STATE    TICKS  SWITCHES  NAME\n");
    for (size_t i = 0; i < count; i++) {
        kprintf("%5d  %5d  %8s  %7lu  %8lu  %s\n",
                snaps[i].pid, snaps[i].ppid,
                task_state_name(snaps[i].state),
                snaps[i].total_ticks, snaps[i].switches,
                snaps[i].name);
    }
}
