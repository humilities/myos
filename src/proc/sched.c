#include "proc/task.h"
#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/trap.h"
#include "kprintf.h"
#include "mm/kmalloc.h"
#include "mm/vmm.h"
#include "proc/elf.h"
#include "string.h"

extern char _stack_bottom[];
extern char _stack_top[];

static struct task_struct g_idle_tasks[MAX_CPUS];
static struct task_struct *g_tasks[MAX_TASKS];
static struct spinlock g_sched_lock = SPINLOCK_INIT("sched");
static bool g_sched_ready = false;
static int g_next_pid = 1;
static int g_rr_cursor = 0;
static int g_ticks_chan;
static volatile int g_fg_pid = -1;
static struct spinlock g_poll_lock = SPINLOCK_INIT("poll");
static volatile uint64_t g_poll_seq = 0;
static int g_poll_chan;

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

static const char *path_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    return (*base != '\0') ? base : path;
}

static int read_vfs_file_all(const char *path, uint8_t **out_buf, size_t *out_size) {
    struct file *f = vfs_open(path, O_RDONLY);
    if (!f) {
        return -1;
    }
    if (f->vnode->type != VNODE_FILE || f->vnode->size == 0) {
        vfs_close(f);
        return -1;
    }

    size_t sz = f->vnode->size;
    uint8_t *buf = (uint8_t *)kmalloc(sz);
    if (!buf) {
        vfs_close(f);
        return -1;
    }

    size_t total = 0;
    while (total < sz) {
        ssize_t n = vfs_read(f, buf + total, sz - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    vfs_close(f);

    if (total != sz) {
        kfree(buf);
        return -1;
    }
    *out_buf = buf;
    *out_size = sz;
    return 0;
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
    struct cpu *c = mycpu();
    struct task_struct *cur = c->current;
    struct task_struct *idle = c->idle;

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

    if (cur && cur != idle &&
        (cur->state == TASK_RUNNING || cur->state == TASK_RUNNABLE)) {
        return cur;
    }

    return idle;
}

static void schedule_locked(void) {
    if (irq_noff() != 1) {
        panic("schedule_locked: bad lock nesting noff=%d", irq_noff());
    }

    struct cpu *c = mycpu();
    struct task_struct *prev = c->current;
    struct task_struct *next = pick_next_locked();

    if (prev->state == TASK_RUNNING && next != prev) {
        prev->state = TASK_RUNNABLE;
    }
    next->state = TASK_RUNNING;
    next->time_slice = DEFAULT_TIME_SLICE;
    next->last_cpu = c->cpu_id;

    if (next == prev) {
        return;
    }

    next->switches++;
    c->switches++;
    bool saved_intena = irq_get_intena();
    c->current = next;

    /* Lazy-dirty RV64D hardware FPU context switch */
    if (prev->user_pgtbl && prev->trap_frame &&
        (prev->trap_frame->sstatus & SSTATUS_FS_MASK) == SSTATUS_FS_DIRTY) {
        fpu_save(&prev->fpu);
        prev->fpu_used = true;
        prev->trap_frame->sstatus = (prev->trap_frame->sstatus & ~SSTATUS_FS_MASK) | SSTATUS_FS_CLEAN;
    }
    if (next->user_pgtbl && next->fpu_used) {
        fpu_restore(&next->fpu);
    }

    if (next->satp != prev->satp) {
        csr_write(satp, next->satp);
        vmm_flush_tlb_local_all();
    }

    switch_to(&prev->context, &next->context);

    irq_set_intena(saved_intena);
}

static void kthread_bootstrap(void) {
    /* Entered from switch_to() while g_sched_lock is held; start with SIE=1 */
    irq_set_intena(true);
    spin_unlock(&g_sched_lock);

    struct task_struct *cur = mycpu()->current;
    if (cur && cur->entry) {
        cur->entry(cur->entry_arg);
    }
    task_exit(0);
}

static void user_bootstrap(void) {
    /* Entered from switch_to() while g_sched_lock is held; drop to U-Mode via sret */
    irq_set_intena(true);
    spin_unlock(&g_sched_lock);

    struct task_struct *cur = mycpu()->current;
    trap_return_from(cur->trap_frame);
}

static int enqueue_task(struct task_struct *t, bool set_self_pgid) {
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
        return -1;
    }

    struct task_struct *cur = mycpu()->current;
    t->pid = g_next_pid++;
    t->start_tick = timer_get_ticks();
    if (set_self_pgid) {
        t->pgid = t->pid;
    }
    t->parent = cur ? cur : &g_idle_tasks[0];
    t->ppid = t->parent->pid;
    t->last_cpu = cpu_id();
    t->state = TASK_RUNNABLE;
    g_tasks[slot] = t;
    int pid = t->pid;
    spin_unlock(&g_sched_lock);

    smp_send_resched_ipi_others();
    return pid;
}

static void pack_cmdline(struct task_struct *t, int argc, char *const argv[]) {
    t->cmdline[0] = '\0';
    t->cmdline_len = 0;
    if (!argv || argc <= 0) {
        return;
    }
    size_t pos = 0;
    for (int i = 0; i < argc && pos + 1 < sizeof(t->cmdline); i++) {
        if (!argv[i]) {
            continue;
        }
        size_t len = strlen(argv[i]);
        if (pos + len + 1 >= sizeof(t->cmdline)) {
            len = sizeof(t->cmdline) - pos - 1;
        }
        memcpy(t->cmdline + pos, argv[i], len);
        pos += len;
        t->cmdline[pos++] = '\0';
    }
    t->cmdline_len = pos;
}

static void destroy_task_resources(struct task_struct *t) {
    if (!t) {
        return;
    }
    if (t->user_pgtbl) {
        vmm_destroy_user_pagetable(t->user_pgtbl);
        t->user_pgtbl = NULL;
    }
    if (t->kstack) {
        pmm_free_pages(t->kstack, TASK_KSTACK_PAGES);
        t->kstack = NULL;
    }
    kfree(t);
}

int task_fd_alloc(struct task_struct *t, struct file *f) {
    if (!t || !f) {
        return -1;
    }
    for (int fd = 0; fd < MAX_FDS; fd++) {
        if (!t->fds[fd]) {
            t->fds[fd] = f;
            return fd;
        }
    }
    return -1;
}

struct file *task_fd_get(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) {
        return NULL;
    }
    return t->fds[fd];
}

int task_fd_close(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS || !t->fds[fd]) {
        return -1;
    }
    struct file *f = t->fds[fd];
    t->fds[fd] = NULL;
    vfs_close(f);
    return 0;
}

void sched_init_cpu_idle(int cid, void *kstack, size_t kstack_size) {
    if (cid < 0 || cid >= MAX_CPUS) {
        return;
    }
    struct task_struct *idle = &g_idle_tasks[cid];
    memset(idle, 0, sizeof(*idle));

    idle->pid = 0;
    idle->ppid = 0;
    idle->last_cpu = cid;
    strncpy(idle->name, "idle/0", TASK_NAME_LEN - 1);
    idle->name[5] = (char)('0' + (cid % 10));
    idle->state = TASK_RUNNING;
    idle->kstack = kstack;
    idle->kstack_size = kstack_size;
    idle->satp = vmm_kernel_satp();
    idle->time_slice = DEFAULT_TIME_SLICE;
    idle->parent = &g_idle_tasks[0];
    strncpy(idle->cwd, "/", VFS_PATH_MAX - 1);

    struct cpu *c = smp_cpu(cid);
    if (c) {
        c->idle = idle;
        c->current = idle;
    }
}

void sched_init(void) {
    memset(g_tasks, 0, sizeof(g_tasks));
    memset(g_idle_tasks, 0, sizeof(g_idle_tasks));

    size_t bstack_size = (size_t)((uintptr_t)_stack_top - (uintptr_t)_stack_bottom);
    sched_init_cpu_idle(0, _stack_bottom, bstack_size);

    g_tasks[0] = &g_idle_tasks[0];
    g_next_pid = 1;
    g_rr_cursor = 0;
    g_sched_ready = true;
}

bool sched_is_running(void) {
    return g_sched_ready;
}

struct task_struct *task_current(void) {
    struct cpu *c = mycpu();
    return c ? c->current : NULL;
}

int kthread_create(const char *name, kthread_fn_t fn, void *arg) {
    if (!g_sched_ready || !fn) {
        return -1;
    }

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
    strncpy(t->name, name ? name : "kthread", TASK_NAME_LEN - 1);
    t->kstack = kstack;
    t->kstack_size = TASK_KSTACK_SIZE;
    t->satp = vmm_kernel_satp();
    t->time_slice = DEFAULT_TIME_SLICE;
    t->entry = fn;
    t->entry_arg = arg;
    strncpy(t->cwd, "/", VFS_PATH_MAX - 1);
    t->context.ra = (uint64_t)(uintptr_t)kthread_bootstrap;
    t->context.sp = (uint64_t)((uintptr_t)kstack + TASK_KSTACK_SIZE);

    int pid = enqueue_task(t, true);
    if (pid < 0) {
        destroy_task_resources(t);
        return -1;
    }
    return pid;
}

int user_spawn(const char *path, int argc, char *const argv[]) {
    if (!g_sched_ready || !path) {
        return -1;
    }

    uint8_t *elf_data = NULL;
    size_t elf_size = 0;
    if (read_vfs_file_all(path, &elf_data, &elf_size) != 0) {
        return -1;
    }

    pagetable_t user_pt = vmm_create_user_pagetable();
    if (!user_pt) {
        kfree(elf_data);
        return -1;
    }

    struct elf_load_result res;
    int rc = elf_load(user_pt, elf_data, elf_size, &res);
    kfree(elf_data);
    if (rc != 0) {
        vmm_destroy_user_pagetable(user_pt);
        return -1;
    }

    static const char *const default_env[] = {
        "TERM=xterm-256color",
        "PATH=/bin",
        "HOME=/tmp",
        "LINES=24",
        "COLUMNS=80",
    };

    uintptr_t user_sp = 0;
    uintptr_t argv_uptr = 0;
    if (elf_setup_user_stack(user_pt, argc, argv,
                             (int)ARRAY_SIZE(default_env), (char *const *)default_env,
                             &res, path, &user_sp, &argv_uptr) != 0) {
        vmm_destroy_user_pagetable(user_pt);
        return -1;
    }

    struct task_struct *t = (struct task_struct *)kmalloc(sizeof(struct task_struct));
    if (!t) {
        vmm_destroy_user_pagetable(user_pt);
        return -1;
    }
    void *kstack = pmm_alloc_pages(TASK_KSTACK_PAGES);
    if (!kstack) {
        kfree(t);
        vmm_destroy_user_pagetable(user_pt);
        return -1;
    }

    memset(t, 0, sizeof(*t));
    strncpy(t->name, path_basename(path), TASK_NAME_LEN - 1);
    strncpy(t->exec_path, path, VFS_PATH_MAX - 1);
    pack_cmdline(t, argc, argv);
    t->umask = 0022U;
    t->kstack = kstack;
    t->kstack_size = TASK_KSTACK_SIZE;
    t->user_pgtbl = user_pt;
    t->satp = vmm_make_satp(user_pt);
    t->brk_start = res.brk_start;
    t->brk_cur = res.brk_start;
    t->mmap_next = USER_MMAP_BASE;
    t->time_slice = DEFAULT_TIME_SLICE;
    strncpy(t->cwd, "/", VFS_PATH_MAX - 1);

    /* Open stdin (0), stdout (1), stderr (2) on /dev/console */
    struct file *con = vfs_open("/dev/console", O_RDWR);
    if (con) {
        t->fds[0] = con;
        t->fds[1] = vfs_file_dup(con);
        t->fds[2] = vfs_file_dup(con);
    }

    uintptr_t kstack_top = (uintptr_t)kstack + TASK_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    memset(tf, 0, sizeof(*tf));
    tf->sepc = (uint64_t)res.entry;
    tf->sp = (uint64_t)user_sp;
    tf->a0 = (uint64_t)argc;
    tf->a1 = (uint64_t)argv_uptr;
    tf->sstatus = SSTATUS_SPIE | SSTATUS_FS_INITIAL;

    t->trap_frame = tf;
    t->context.ra = (uint64_t)(uintptr_t)user_bootstrap;
    t->context.sp = (uint64_t)(uintptr_t)tf;

    int pid = enqueue_task(t, true);
    if (pid < 0) {
        for (int i = 0; i < MAX_FDS; i++) {
            task_fd_close(t, i);
        }
        destroy_task_resources(t);
        return -1;
    }
    return pid;
}

int task_fork(struct trap_frame *parent_tf, uintptr_t child_stack) {
    struct task_struct *parent = mycpu()->current;
    if (!parent || !parent->user_pgtbl || !parent_tf) {
        return -1;
    }

    /* Flush parent's dirty FPU registers before copying state to child */
    if ((parent_tf->sstatus & SSTATUS_FS_MASK) == SSTATUS_FS_DIRTY) {
        fpu_save(&parent->fpu);
        parent->fpu_used = true;
        parent_tf->sstatus = (parent_tf->sstatus & ~SSTATUS_FS_MASK) | SSTATUS_FS_CLEAN;
    }

    pagetable_t child_pt = vmm_clone_user_pagetable(parent->user_pgtbl);
    if (!child_pt) {
        return -1;
    }

    struct task_struct *child = (struct task_struct *)kmalloc(sizeof(struct task_struct));
    if (!child) {
        vmm_destroy_user_pagetable(child_pt);
        return -1;
    }
    void *kstack = pmm_alloc_pages(TASK_KSTACK_PAGES);
    if (!kstack) {
        kfree(child);
        vmm_destroy_user_pagetable(child_pt);
        return -1;
    }

    memset(child, 0, sizeof(*child));
    strncpy(child->name, parent->name, TASK_NAME_LEN - 1);
    strncpy(child->exec_path, parent->exec_path, VFS_PATH_MAX - 1);
    memcpy(child->cmdline, parent->cmdline, sizeof(child->cmdline));
    child->cmdline_len = parent->cmdline_len;
    child->pgid = parent->pgid;
    child->umask = parent->umask;
    child->sig_mask = parent->sig_mask;
    child->fpu = parent->fpu;
    child->fpu_used = parent->fpu_used;
    child->kstack = kstack;
    child->kstack_size = TASK_KSTACK_SIZE;
    child->user_pgtbl = child_pt;
    child->satp = vmm_make_satp(child_pt);
    child->brk_start = parent->brk_start;
    child->brk_cur = parent->brk_cur;
    child->mmap_next = parent->mmap_next;
    child->time_slice = DEFAULT_TIME_SLICE;
    strncpy(child->cwd, parent->cwd, VFS_PATH_MAX - 1);
    child->cwd[VFS_PATH_MAX - 1] = '\0';
    memcpy(child->sig_handlers, parent->sig_handlers, sizeof(child->sig_handlers));

    for (int i = 0; i < MAX_FDS; i++) {
        if (parent->fds[i]) {
            child->fds[i] = vfs_file_dup(parent->fds[i]);
        }
    }

    uintptr_t kstack_top = (uintptr_t)kstack + TASK_KSTACK_SIZE;
    struct trap_frame *child_tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    *child_tf = *parent_tf;
    child_tf->a0 = 0; /* fork() returns 0 in child */
    if (child_stack != 0) {
        child_tf->sp = (uint64_t)child_stack;
    }
    child_tf->sstatus = (parent_tf->sstatus & ~(SSTATUS_SPP | SSTATUS_SIE)) | SSTATUS_SPIE;

    child->trap_frame = child_tf;
    child->context.ra = (uint64_t)(uintptr_t)user_bootstrap;
    child->context.sp = (uint64_t)(uintptr_t)child_tf;

    int pid = enqueue_task(child, false);
    if (pid < 0) {
        for (int i = 0; i < MAX_FDS; i++) {
            task_fd_close(child, i);
        }
        destroy_task_resources(child);
        return -1;
    }
    return pid;
}

int task_execve(struct trap_frame *tf, const char *path, int argc, char *const argv[],
                int envc, char *const envp[]) {
    struct task_struct *cur = mycpu()->current;
    if (!cur || !tf || !path) {
        return -1;
    }

    char resolved[VFS_PATH_MAX];
    if (vfs_resolve_path(cur->cwd, path, resolved, sizeof(resolved)) != 0) {
        return -1;
    }

    uint8_t *elf_data = NULL;
    size_t elf_size = 0;
    if (read_vfs_file_all(resolved, &elf_data, &elf_size) != 0) {
        return -1;
    }

    pagetable_t new_pt = vmm_create_user_pagetable();
    if (!new_pt) {
        kfree(elf_data);
        return -1;
    }

    struct elf_load_result res;
    int rc = elf_load(new_pt, elf_data, elf_size, &res);
    kfree(elf_data);
    if (rc != 0) {
        vmm_destroy_user_pagetable(new_pt);
        return -1;
    }

    uintptr_t user_sp = 0;
    uintptr_t argv_uptr = 0;
    if (elf_setup_user_stack(new_pt, argc, argv, envc, envp, &res, resolved,
                             &user_sp, &argv_uptr) != 0) {
        vmm_destroy_user_pagetable(new_pt);
        return -1;
    }

    pagetable_t old_pt = cur->user_pgtbl;
    cur->user_pgtbl = new_pt;
    cur->satp = vmm_make_satp(new_pt);
    csr_write(satp, cur->satp);
    vmm_flush_tlb_all();

    cur->brk_start = res.brk_start;
    cur->brk_cur = res.brk_start;
    cur->mmap_next = USER_MMAP_BASE;
    cur->fpu_used = false;
    memset(&cur->fpu, 0, sizeof(cur->fpu));
    for (int i = 0; i < 32; i++) {
        if (cur->sig_handlers[i] != SIG_DFL && cur->sig_handlers[i] != SIG_IGN) {
            cur->sig_handlers[i] = SIG_DFL;
        }
    }
    strncpy(cur->name, path_basename(resolved), TASK_NAME_LEN - 1);
    cur->name[TASK_NAME_LEN - 1] = '\0';
    strncpy(cur->exec_path, resolved, VFS_PATH_MAX - 1);
    cur->exec_path[VFS_PATH_MAX - 1] = '\0';
    pack_cmdline(cur, argc, argv);

    if (old_pt) {
        vmm_destroy_user_pagetable(old_pt);
    }

    memset(tf, 0, sizeof(*tf));
    tf->sepc = (uint64_t)res.entry;
    tf->sp = (uint64_t)user_sp;
    tf->a0 = (uint64_t)argc;
    tf->a1 = (uint64_t)argv_uptr;
    tf->sstatus = SSTATUS_SPIE | SSTATUS_FS_INITIAL;
    return 0;
}

void task_exit(int code) {
    struct task_struct *cur = mycpu()->current;
    if (!cur || cur == mycpu()->idle) {
        panic("task_exit: idle task cannot exit");
    }

    /* Close all open file descriptors before acquiring g_sched_lock */
    for (int i = 0; i < MAX_FDS; i++) {
        task_fd_close(cur, i);
    }

    spin_lock(&g_sched_lock);

    /* Reparent any surviving children to boot idle (PID 0) */
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *c = g_tasks[i];
        if (c && c->parent == cur) {
            c->parent = &g_idle_tasks[0];
            c->ppid = 0;
        }
    }

    cur->exit_code = code;
    cur->state = TASK_ZOMBIE;
    if (cur->parent && cur->parent != &g_idle_tasks[0]) {
        cur->parent->pending_signals |= (1U << SIGCHLD);
        wakeup_locked(cur->parent);
    }

    schedule_locked();
    panic("task_exit: zombie task resumed");
}

int task_wait_flags(int target_pid, int *exit_code, bool nohang) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur) {
        return -1;
    }

    for (;;) {
        spin_lock(&g_sched_lock);
        bool has_matching = false;

        for (int i = 1; i < MAX_TASKS; i++) {
            struct task_struct *c = g_tasks[i];
            if (!c || c->parent != cur) {
                continue;
            }
            if (target_pid > 0 && c->pid != target_pid) {
                continue;
            }
            has_matching = true;

            if (c->state == TASK_ZOMBIE) {
                int cpid = c->pid;
                int ccode = c->exit_code;
                g_tasks[i] = NULL;
                spin_unlock(&g_sched_lock);

                if (exit_code) {
                    *exit_code = ccode;
                }
                destroy_task_resources(c);
                return cpid;
            }
        }

        if (!has_matching) {
            spin_unlock(&g_sched_lock);
            return -1;
        }
        if (nohang) {
            spin_unlock(&g_sched_lock);
            return 0;
        }

        cur->sleep_chan = cur;
        cur->wake_tick = 0;
        cur->state = TASK_SLEEPING;
        schedule_locked();
        cur->sleep_chan = NULL;
        spin_unlock(&g_sched_lock);
    }
}

int task_wait(int target_pid, int *exit_code) {
    return task_wait_flags(target_pid, exit_code, false);
}

uint16_t sched_task_count(void) {
    uint16_t n = (uint16_t)smp_online_count();
    spin_lock(&g_sched_lock);
    for (int i = 1; i < MAX_TASKS; i++) {
        if (g_tasks[i]) {
            n++;
        }
    }
    spin_unlock(&g_sched_lock);
    return n;
}

void sched_yield(void) {
    if (!g_sched_ready) {
        return;
    }
    spin_lock(&g_sched_lock);
    schedule_locked();
    spin_unlock(&g_sched_lock);
}

bool sched_on_tick(bool from_user) {
    struct cpu *c = mycpu();
    if (!g_sched_ready || !c || !c->current) {
        return false;
    }

    spin_lock(&g_sched_lock);
    uint64_t now = timer_get_ticks();

    /* Wake tasks whose tick-based sleep has expired (once per global tick on CPU 0) */
    if (c->cpu_id == 0) {
        for (int i = 1; i < MAX_TASKS; i++) {
            struct task_struct *t = g_tasks[i];
            if (t && t->state == TASK_SLEEPING && t->wake_tick != 0 && now >= t->wake_tick) {
                t->wake_tick = 0;
                t->sleep_chan = NULL;
                t->state = TASK_RUNNABLE;
            }
        }
    }

    struct task_struct *cur = c->current;
    cur->total_ticks++;
    if (cur == c->idle) {
        c->idle_ticks++;
    } else if (from_user) {
        c->user_ticks++;
        cur->utime++;
    } else {
        c->sys_ticks++;
        cur->stime++;
    }
    if (cur->time_slice > 0U) {
        cur->time_slice--;
    }

    bool should_preempt = (cur->time_slice == 0U || cur == c->idle) &&
                          has_runnable_non_idle_locked();
    spin_unlock(&g_sched_lock);

    return should_preempt;
}

void task_sleep_timeout(void *chan, struct spinlock *lk, uint64_t deadline_tick) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur || cur == mycpu()->idle) {
        panic("task_sleep_timeout: invalid caller");
    }

    if (lk != &g_sched_lock) {
        spin_lock(&g_sched_lock);
        if (lk) {
            spin_unlock(lk);
        }
    }

    cur->sleep_chan = chan;
    cur->wake_tick = deadline_tick;
    cur->state = TASK_SLEEPING;
    schedule_locked();
    cur->sleep_chan = NULL;
    cur->wake_tick = 0;

    if (lk != &g_sched_lock) {
        spin_unlock(&g_sched_lock);
        if (lk) {
            spin_lock(lk);
        }
    }
}

void task_sleep(void *chan, struct spinlock *lk) {
    task_sleep_timeout(chan, lk, 0);
}

uint64_t poll_get_seq(void) {
    spin_lock(&g_poll_lock);
    uint64_t seq = g_poll_seq;
    spin_unlock(&g_poll_lock);
    return seq;
}

void poll_notify(void) {
    if (!g_sched_ready) {
        return;
    }
    spin_lock(&g_poll_lock);
    g_poll_seq++;
    spin_unlock(&g_poll_lock);
    task_wakeup(&g_poll_chan);
}

void poll_sleep_until(uint64_t expected_seq, uint64_t deadline_tick) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur || cur == mycpu()->idle) {
        return;
    }
    spin_lock(&g_poll_lock);
    if (g_poll_seq == expected_seq && !task_has_pending_signal(cur)) {
        if (deadline_tick == 0 || timer_get_ticks() < deadline_tick) {
            task_sleep_timeout(&g_poll_chan, &g_poll_lock, deadline_tick);
        }
    }
    spin_unlock(&g_poll_lock);
}

void task_wakeup(void *chan) {
    if (!g_sched_ready || !chan) {
        return;
    }
    spin_lock(&g_sched_lock);
    wakeup_locked(chan);
    spin_unlock(&g_sched_lock);
    smp_send_resched_ipi_others();
}

void task_sleep_ticks(uint64_t ticks) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur || cur == mycpu()->idle) {
        return;
    }
    if (ticks == 0) {
        sched_yield();
        return;
    }

    spin_lock(&g_sched_lock);
    cur->sleep_chan = &g_ticks_chan;
    cur->wake_tick = timer_get_ticks() + ticks;
    cur->state = TASK_SLEEPING;
    schedule_locked();
    cur->sleep_chan = NULL;
    cur->wake_tick = 0;
    spin_unlock(&g_sched_lock);
}

void sched_reap_orphans(void) {
    struct task_struct *reap[MAX_TASKS];
    size_t count = 0;

    spin_lock(&g_sched_lock);
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->state == TASK_ZOMBIE && t->parent == &g_idle_tasks[0]) {
            reap[count++] = t;
            g_tasks[i] = NULL;
        }
    }
    spin_unlock(&g_sched_lock);

    for (size_t i = 0; i < count; i++) {
        destroy_task_resources(reap[i]);
    }
}

void sched_idle_loop(void) {
    for (;;) {
        if (cpu_id() == 0) {
            sched_reap_orphans();
        }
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
    int cpu;
    enum task_state state;
    uint64_t total_ticks;
    uint64_t switches;
    char name[TASK_NAME_LEN];
};

static void fmt_append_char(char *buf, size_t cap, size_t *pos, char c) {
    if (*pos + 1 < cap) {
        buf[(*pos)++] = c;
        buf[*pos] = '\0';
    }
}

static void fmt_append_str(char *buf, size_t cap, size_t *pos, const char *s) {
    while (*s) {
        fmt_append_char(buf, cap, pos, *s++);
    }
}

static void fmt_append_u64(char *buf, size_t cap, size_t *pos, uint64_t val) {
    char tmp[24];
    int i = 0;
    if (val == 0) {
        fmt_append_char(buf, cap, pos, '0');
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (i > 0) {
        fmt_append_char(buf, cap, pos, tmp[--i]);
    }
}

static size_t collect_task_snapshots(struct task_snapshot snaps[MAX_TASKS + MAX_CPUS]) {
    size_t count = 0;
    int ncpus = smp_num_cpus();

    spin_lock(&g_sched_lock);
    for (int cid = 0; cid < ncpus && cid < MAX_CPUS; cid++) {
        struct cpu *c = smp_cpu(cid);
        if (!c || !c->online) {
            continue;
        }
        struct task_struct *t = &g_idle_tasks[cid];
        snaps[count].pid = t->pid;
        snaps[count].ppid = t->ppid;
        snaps[count].cpu = cid;
        snaps[count].state = t->state;
        snaps[count].total_ticks = t->total_ticks;
        snaps[count].switches = t->switches;
        strncpy(snaps[count].name, t->name, TASK_NAME_LEN - 1);
        snaps[count].name[TASK_NAME_LEN - 1] = '\0';
        count++;
    }
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (!t) {
            continue;
        }
        snaps[count].pid = t->pid;
        snaps[count].ppid = t->ppid;
        snaps[count].cpu = t->last_cpu;
        snaps[count].state = t->state;
        snaps[count].total_ticks = t->total_ticks;
        snaps[count].switches = t->switches;
        strncpy(snaps[count].name, t->name, TASK_NAME_LEN - 1);
        snaps[count].name[TASK_NAME_LEN - 1] = '\0';
        count++;
    }
    spin_unlock(&g_sched_lock);
    return count;
}

size_t sched_format_tasks(char *buf, size_t cap) {
    struct task_snapshot snaps[MAX_TASKS + MAX_CPUS];

    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';

    size_t count = collect_task_snapshots(snaps);
    size_t pos = 0;
    fmt_append_str(buf, cap, &pos, "PID PPID CPU STATE TICKS SWITCHES NAME\n");
    for (size_t i = 0; i < count; i++) {
        fmt_append_u64(buf, cap, &pos, (uint64_t)snaps[i].pid);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, (uint64_t)snaps[i].ppid);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, (uint64_t)snaps[i].cpu);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_str(buf, cap, &pos, task_state_name(snaps[i].state));
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, snaps[i].total_ticks);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, snaps[i].switches);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_str(buf, cap, &pos, snaps[i].name);
        fmt_append_char(buf, cap, &pos, '\n');
    }
    return pos;
}

void sched_print_tasks(void) {
    struct task_snapshot snaps[MAX_TASKS + MAX_CPUS];
    size_t count = collect_task_snapshots(snaps);

    kprintf("  PID   PPID  CPU     STATE    TICKS  SWITCHES  NAME\n");
    for (size_t i = 0; i < count; i++) {
        kprintf("%5d  %5d  %3d  %8s  %7lu  %8lu  %s\n",
                snaps[i].pid, snaps[i].ppid, snaps[i].cpu,
                task_state_name(snaps[i].state),
                snaps[i].total_ticks, snaps[i].switches,
                snaps[i].name);
    }
}

void sched_set_fg_pid(int pid) {
    g_fg_pid = pid;
}

int sched_get_fg_pid(void) {
    return g_fg_pid;
}

int task_kill(int pid, int sig) {
    if (!g_sched_ready || sig <= 0 || sig >= 32 || pid <= 0) {
        return -1;
    }

    spin_lock(&g_sched_lock);
    int found = -1;
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->pid == pid && t->state != TASK_ZOMBIE) {
            t->pending_signals |= (1U << sig);
            if (t->state == TASK_SLEEPING && sig != SIGCHLD) {
                t->sleep_chan = NULL;
                t->wake_tick = 0;
                t->state = TASK_RUNNABLE;
            }
            found = 0;
            break;
        }
    }
    spin_unlock(&g_sched_lock);
    if (found == 0) {
        smp_send_resched_ipi_others();
    }
    return found;
}

int task_setpgid(int pid, int pgid) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur) {
        return -1;
    }
    int target = (pid == 0) ? cur->pid : pid;
    if (pgid < 0) {
        return -1;
    }
    int new_pgid = (pgid == 0) ? target : pgid;

    spin_lock(&g_sched_lock);
    int rc = -1;
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->pid == target && t->state != TASK_ZOMBIE) {
            t->pgid = new_pgid;
            rc = 0;
            break;
        }
    }
    spin_unlock(&g_sched_lock);
    return rc;
}

int task_getpgid(int pid) {
    struct task_struct *cur = mycpu()->current;
    if (!g_sched_ready || !cur) {
        return -1;
    }
    if (pid == 0) {
        return cur->pgid;
    }

    spin_lock(&g_sched_lock);
    int pgid = -1;
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->pid == pid && t->state != TASK_ZOMBIE) {
            pgid = t->pgid;
            break;
        }
    }
    spin_unlock(&g_sched_lock);
    return pgid;
}

int task_kill_pgrp(int pgrp, int sig) {
    if (!g_sched_ready || sig <= 0 || sig >= 32 || pgrp <= 0) {
        return -1;
    }

    int count = 0;
    spin_lock(&g_sched_lock);
    for (int i = 1; i < MAX_TASKS; i++) {
        struct task_struct *t = g_tasks[i];
        if (t && t->user_pgtbl && t->state != TASK_ZOMBIE && t->pgid == pgrp) {
            t->pending_signals |= (1U << sig);
            if (t->state == TASK_SLEEPING && sig != SIGCHLD) {
                t->sleep_chan = NULL;
                t->wake_tick = 0;
                t->state = TASK_RUNNABLE;
            }
            count++;
        }
    }
    if (count == 0) {
        for (int i = 1; i < MAX_TASKS; i++) {
            struct task_struct *t = g_tasks[i];
            if (t && t->user_pgtbl && t->state != TASK_ZOMBIE && t->pid == pgrp) {
                t->pending_signals |= (1U << sig);
                if (t->state == TASK_SLEEPING && sig != SIGCHLD) {
                    t->sleep_chan = NULL;
                    t->wake_tick = 0;
                    t->state = TASK_RUNNABLE;
                }
                count++;
                break;
            }
        }
    }
    spin_unlock(&g_sched_lock);
    if (count > 0) {
        smp_send_resched_ipi_others();
    }
    return (count > 0) ? 0 : -1;
}

bool task_has_pending_signal(const struct task_struct *t) {
    if (!t || !t->user_pgtbl) {
        return false;
    }
    uint32_t pend = t->pending_signals;
    if (pend & (1U << SIGKILL)) {
        return true;
    }
    if ((pend & (1U << SIGINT)) && t->sig_handlers[SIGINT] != SIG_IGN) {
        return true;
    }
    if ((pend & (1U << SIGTERM)) && t->sig_handlers[SIGTERM] != SIG_IGN) {
        return true;
    }
    if ((pend & (1U << SIGQUIT)) && t->sig_handlers[SIGQUIT] != SIG_IGN) {
        return true;
    }
    return false;
}

bool task_should_terminate(const struct task_struct *t) {
    if (!t || !t->user_pgtbl) {
        return false;
    }
    uint32_t pend = t->pending_signals;
    if (pend & (1U << SIGKILL)) {
        return true;
    }
    if ((pend & (1U << SIGINT)) && t->sig_handlers[SIGINT] == SIG_DFL) {
        return true;
    }
    if ((pend & (1U << SIGTERM)) && t->sig_handlers[SIGTERM] == SIG_DFL) {
        return true;
    }
    if ((pend & (1U << SIGQUIT)) && t->sig_handlers[SIGQUIT] == SIG_DFL) {
        return true;
    }
    return false;
}

void task_check_signals(struct trap_frame *tf) {
    UNUSED(tf);
    struct task_struct *cur = mycpu()->current;
    if (!cur || !cur->user_pgtbl) {
        return;
    }

    int fatal_sig = 0;
    spin_lock(&g_sched_lock);
    cur->pending_signals &= ~(1U << SIGCHLD);

    if (cur->pending_signals & (1U << SIGKILL)) {
        cur->pending_signals &= ~(1U << SIGKILL);
        fatal_sig = SIGKILL;
    } else if (cur->pending_signals & (1U << SIGINT)) {
        cur->pending_signals &= ~(1U << SIGINT);
        if (cur->sig_handlers[SIGINT] == SIG_DFL) {
            fatal_sig = SIGINT;
        }
        /* SIG_IGN or user handler: consume without killing; syscall returns -EINTR */
    } else if (cur->pending_signals & (1U << SIGQUIT)) {
        cur->pending_signals &= ~(1U << SIGQUIT);
        if (cur->sig_handlers[SIGQUIT] == SIG_DFL) {
            fatal_sig = SIGQUIT;
        }
    } else if (cur->pending_signals & (1U << SIGTERM)) {
        cur->pending_signals &= ~(1U << SIGTERM);
        if (cur->sig_handlers[SIGTERM] == SIG_DFL) {
            fatal_sig = SIGTERM;
        }
    }
    spin_unlock(&g_sched_lock);

    if (fatal_sig > 0) {
        task_exit(128 + fatal_sig);
    }
}

/* ---------- Phase 9: dynamic /proc formatters ---------- */

static void fmt_append_hex(char *buf, size_t cap, size_t *pos, uint64_t val, int min_digits) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int i = 0;
    if (val == 0) {
        tmp[i++] = '0';
    } else {
        while (val > 0 && i < 16) {
            tmp[i++] = hex[val & 0xFU];
            val >>= 4;
        }
    }
    while (i < min_digits && i < 16) {
        tmp[i++] = '0';
    }
    while (i > 0) {
        fmt_append_char(buf, cap, pos, tmp[--i]);
    }
}

static char task_state_linux_char(enum task_state st) {
    switch (st) {
        case TASK_RUNNING:  return 'R';
        case TASK_RUNNABLE: return 'R';
        case TASK_SLEEPING: return 'S';
        case TASK_ZOMBIE:   return 'Z';
        default:            return 'S';
    }
}

static const char *task_state_linux_str(enum task_state st) {
    switch (st) {
        case TASK_RUNNING:  return "R (running)";
        case TASK_RUNNABLE: return "R (running)";
        case TASK_SLEEPING: return "S (sleeping)";
        case TASK_ZOMBIE:   return "Z (zombie)";
        default:            return "S (sleeping)";
    }
}

static struct task_struct *find_task_by_pid_locked(int pid) {
    if (pid == 0) {
        return &g_idle_tasks[0];
    }
    for (int i = 1; i < MAX_TASKS; i++) {
        if (g_tasks[i] && g_tasks[i]->pid == pid) {
            return g_tasks[i];
        }
    }
    return NULL;
}

static uint64_t count_user_pages_locked(pagetable_t pt) {
    if (!pt) {
        return 0;
    }
    uint64_t pages = 0;
    for (uint64_t i2 = 0; i2 < 2; i2++) {
        pte_t pte2 = pt[i2];
        if (!(pte2 & PTE_V) || (pte2 & (PTE_R | PTE_W | PTE_X))) {
            continue;
        }
        pagetable_t l1 = (pagetable_t)(((pte2 >> 10) << PAGE_SHIFT));
        for (uint64_t i1 = 0; i1 < 512; i1++) {
            pte_t pte1 = l1[i1];
            if (!(pte1 & PTE_V) || (pte1 & (PTE_R | PTE_W | PTE_X))) {
                continue;
            }
            pagetable_t l0 = (pagetable_t)(((pte1 >> 10) << PAGE_SHIFT));
            for (uint64_t i0 = 0; i0 < 512; i0++) {
                pte_t pte0 = l0[i0];
                if ((pte0 & (PTE_V | PTE_U)) == (PTE_V | PTE_U)) {
                    pages++;
                }
            }
        }
    }
    return pages;
}

static const char *classify_user_va(const struct task_struct *t, uintptr_t va) {
    if (va >= USER_STACK_TOP - USER_STACK_MAX_SIZE && va < USER_STACK_TOP) {
        return "[stack]";
    }
    if (t->brk_start != 0 && va >= t->brk_start && va < PAGE_ALIGN_UP(t->brk_cur)) {
        return "[heap]";
    }
    if (va >= USER_MMAP_BASE && va < USER_STACK_TOP - USER_STACK_MAX_SIZE) {
        return "[anon]";
    }
    if (t->exec_path[0] != '\0') {
        return t->exec_path;
    }
    return "[anon]";
}

bool sched_task_exists(int pid) {
    spin_lock(&g_sched_lock);
    bool exists = (find_task_by_pid_locked(pid) != NULL);
    spin_unlock(&g_sched_lock);
    return exists;
}

size_t sched_list_pids(int *out, size_t max_count) {
    size_t n = 0;
    spin_lock(&g_sched_lock);
    if (n < max_count) {
        out[n++] = 0;
    }
    for (int i = 1; i < MAX_TASKS && n < max_count; i++) {
        if (g_tasks[i]) {
            out[n++] = g_tasks[i]->pid;
        }
    }
    spin_unlock(&g_sched_lock);
    return n;
}

size_t sched_format_proc_status(int pid, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';

    spin_lock(&g_sched_lock);
    struct task_struct *t = find_task_by_pid_locked(pid);
    if (!t) {
        spin_unlock(&g_sched_lock);
        return 0;
    }
    uint64_t rss_pages = count_user_pages_locked(t->user_pgtbl);
    uint64_t rss_kb = rss_pages * (PAGE_SIZE / 1024UL);
    char name[TASK_NAME_LEN];
    strncpy(name, t->name, TASK_NAME_LEN - 1);
    name[TASK_NAME_LEN - 1] = '\0';
    enum task_state st = t->state;
    int tpid = t->pid;
    int ppid = t->ppid;
    int pgid = t->pgid;
    uint32_t umask = t->umask;
    uint64_t ctxt = t->switches;
    spin_unlock(&g_sched_lock);

    size_t pos = 0;
    fmt_append_str(buf, cap, &pos, "Name:\t");
    fmt_append_str(buf, cap, &pos, name);
    fmt_append_str(buf, cap, &pos, "\nUmask:\t0");
    fmt_append_u64(buf, cap, &pos, (uint64_t)((umask >> 6) & 7U));
    fmt_append_u64(buf, cap, &pos, (uint64_t)((umask >> 3) & 7U));
    fmt_append_u64(buf, cap, &pos, (uint64_t)(umask & 7U));
    fmt_append_str(buf, cap, &pos, "\nState:\t");
    fmt_append_str(buf, cap, &pos, task_state_linux_str(st));
    fmt_append_str(buf, cap, &pos, "\nTgid:\t");
    fmt_append_u64(buf, cap, &pos, (uint64_t)tpid);
    fmt_append_str(buf, cap, &pos, "\nPid:\t");
    fmt_append_u64(buf, cap, &pos, (uint64_t)tpid);
    fmt_append_str(buf, cap, &pos, "\nPPid:\t");
    fmt_append_u64(buf, cap, &pos, (uint64_t)ppid);
    fmt_append_str(buf, cap, &pos, "\nPgid:\t");
    fmt_append_u64(buf, cap, &pos, (uint64_t)pgid);
    fmt_append_str(buf, cap, &pos, "\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nThreads:\t1\nVmSize:\t");
    fmt_append_u64(buf, cap, &pos, rss_kb);
    fmt_append_str(buf, cap, &pos, " kB\nVmRSS:\t");
    fmt_append_u64(buf, cap, &pos, rss_kb);
    fmt_append_str(buf, cap, &pos, " kB\nvoluntary_ctxt_switches:\t");
    fmt_append_u64(buf, cap, &pos, ctxt);
    fmt_append_char(buf, cap, &pos, '\n');
    return pos;
}

size_t sched_format_proc_cmdline(int pid, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    spin_lock(&g_sched_lock);
    struct task_struct *t = find_task_by_pid_locked(pid);
    if (!t || t->cmdline_len == 0) {
        spin_unlock(&g_sched_lock);
        return 0;
    }
    size_t n = t->cmdline_len;
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, t->cmdline, n);
    spin_unlock(&g_sched_lock);
    return n;
}

size_t sched_format_proc_stat(int pid, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';

    spin_lock(&g_sched_lock);
    struct task_struct *t = find_task_by_pid_locked(pid);
    if (!t) {
        spin_unlock(&g_sched_lock);
        return 0;
    }
    uint64_t rss_pages = count_user_pages_locked(t->user_pgtbl);
    uint64_t vsize = rss_pages * PAGE_SIZE;
    int tpid = t->pid;
    int ppid = t->ppid;
    int pgid = t->pgid;
    int lcpu = t->last_cpu;
    char state_c = task_state_linux_char(t->state);
    uint64_t utime = t->utime;
    uint64_t stime = t->stime + (t->user_pgtbl ? 0 : t->total_ticks);
    uint64_t start = t->start_tick;
    char name[TASK_NAME_LEN];
    strncpy(name, t->name, TASK_NAME_LEN - 1);
    name[TASK_NAME_LEN - 1] = '\0';
    spin_unlock(&g_sched_lock);

    size_t pos = 0;
    fmt_append_u64(buf, cap, &pos, (uint64_t)tpid);
    fmt_append_str(buf, cap, &pos, " (");
    fmt_append_str(buf, cap, &pos, name);
    fmt_append_str(buf, cap, &pos, ") ");
    fmt_append_char(buf, cap, &pos, state_c);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, (uint64_t)ppid);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, (uint64_t)pgid);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, (uint64_t)pgid);
    /* tty_nr tpgid flags minflt cminflt majflt cmajflt */
    fmt_append_str(buf, cap, &pos, " 0 ");
    fmt_append_u64(buf, cap, &pos, (uint64_t)(g_fg_pid > 0 ? g_fg_pid : 0));
    fmt_append_str(buf, cap, &pos, " 0 0 0 0 0 ");
    fmt_append_u64(buf, cap, &pos, utime);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, stime);
    /* cutime cstime priority nice num_threads itrealvalue starttime vsize rss */
    fmt_append_str(buf, cap, &pos, " 0 0 20 0 1 0 ");
    fmt_append_u64(buf, cap, &pos, start);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, vsize);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, rss_pages);
    /* Fields 25..39: rsslim..processor (field 39 = last_cpu) */
    fmt_append_str(buf, cap, &pos, " 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 0 ");
    fmt_append_u64(buf, cap, &pos, (uint64_t)lcpu);
    fmt_append_char(buf, cap, &pos, '\n');
    return pos;
}

static void emit_map_line(char *buf, size_t cap, size_t *pos,
                          uintptr_t start, uintptr_t end,
                          uint64_t perm, const char *label) {
    fmt_append_hex(buf, cap, pos, (uint64_t)start, 8);
    fmt_append_char(buf, cap, pos, '-');
    fmt_append_hex(buf, cap, pos, (uint64_t)end, 8);
    fmt_append_char(buf, cap, pos, ' ');
    fmt_append_char(buf, cap, pos, (perm & PTE_R) ? 'r' : '-');
    fmt_append_char(buf, cap, pos, (perm & (PTE_W | PTE_COW)) ? 'w' : '-');
    fmt_append_char(buf, cap, pos, (perm & PTE_X) ? 'x' : '-');
    fmt_append_str(buf, cap, pos, "p 00000000 00:00 0  ");
    fmt_append_str(buf, cap, pos, label);
    fmt_append_char(buf, cap, pos, '\n');
}

size_t sched_format_proc_maps(int pid, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    size_t pos = 0;

    spin_lock(&g_sched_lock);
    struct task_struct *t = find_task_by_pid_locked(pid);
    if (!t || !t->user_pgtbl) {
        spin_unlock(&g_sched_lock);
        return 0;
    }

    pagetable_t pt = t->user_pgtbl;
    bool in_run = false;
    uintptr_t run_start = 0, run_end = 0;
    uint64_t run_perm = 0;
    const char *run_label = "";

    for (uint64_t i2 = 0; i2 < 2; i2++) {
        pte_t pte2 = pt[i2];
        if (!(pte2 & PTE_V) || (pte2 & (PTE_R | PTE_W | PTE_X))) {
            continue;
        }
        pagetable_t l1 = (pagetable_t)(((pte2 >> 10) << PAGE_SHIFT));
        for (uint64_t i1 = 0; i1 < 512; i1++) {
            pte_t pte1 = l1[i1];
            if (!(pte1 & PTE_V) || (pte1 & (PTE_R | PTE_W | PTE_X))) {
                continue;
            }
            pagetable_t l0 = (pagetable_t)(((pte1 >> 10) << PAGE_SHIFT));
            for (uint64_t i0 = 0; i0 < 512; i0++) {
                pte_t pte0 = l0[i0];
                if ((pte0 & (PTE_V | PTE_U)) != (PTE_V | PTE_U)) {
                    continue;
                }
                uintptr_t va = (uintptr_t)((i2 << 30) | (i1 << 21) | (i0 << 12));
                uint64_t perm = pte0 & (PTE_R | PTE_W | PTE_X | PTE_COW);
                const char *lbl = classify_user_va(t, va);
                if (in_run && va == run_end && perm == run_perm && lbl == run_label) {
                    run_end += PAGE_SIZE;
                } else {
                    if (in_run) {
                        emit_map_line(buf, cap, &pos, run_start, run_end, run_perm, run_label);
                    }
                    in_run = true;
                    run_start = va;
                    run_end = va + PAGE_SIZE;
                    run_perm = perm;
                    run_label = lbl;
                }
            }
        }
    }
    if (in_run) {
        emit_map_line(buf, cap, &pos, run_start, run_end, run_perm, run_label);
    }
    spin_unlock(&g_sched_lock);
    return pos;
}

size_t sched_format_system_stat(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    size_t pos = 0;
    int ncpus = smp_num_cpus();

    uint64_t sum_user = 0, sum_sys = 0, sum_idle = 0, sum_ctxt = 0, sum_intr = 0;
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        sum_user += c->user_ticks;
        sum_sys  += c->sys_ticks;
        sum_idle += c->idle_ticks;
        sum_ctxt += c->switches;
        sum_intr += c->ticks + c->ext_irqs + c->ipis;
    }

    fmt_append_str(buf, cap, &pos, "cpu  ");
    fmt_append_u64(buf, cap, &pos, sum_user);
    fmt_append_str(buf, cap, &pos, " 0 ");
    fmt_append_u64(buf, cap, &pos, sum_sys);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, sum_idle);
    fmt_append_str(buf, cap, &pos, " 0 0 0 0 0 0\n");

    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_str(buf, cap, &pos, "cpu");
        fmt_append_u64(buf, cap, &pos, (uint64_t)c->cpu_id);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, c->user_ticks);
        fmt_append_str(buf, cap, &pos, " 0 ");
        fmt_append_u64(buf, cap, &pos, c->sys_ticks);
        fmt_append_char(buf, cap, &pos, ' ');
        fmt_append_u64(buf, cap, &pos, c->idle_ticks);
        fmt_append_str(buf, cap, &pos, " 0 0 0 0 0 0\n");
    }

    uint64_t running = 0, blocked = 0, total_procs = 0;
    spin_lock(&g_sched_lock);
    total_procs = (uint64_t)g_next_pid;
    for (int i = 1; i < MAX_TASKS; i++) {
        if (!g_tasks[i]) continue;
        if (g_tasks[i]->state == TASK_RUNNING || g_tasks[i]->state == TASK_RUNNABLE) {
            running++;
        } else if (g_tasks[i]->state == TASK_SLEEPING) {
            blocked++;
        }
    }
    spin_unlock(&g_sched_lock);

    fmt_append_str(buf, cap, &pos, "intr ");
    fmt_append_u64(buf, cap, &pos, sum_intr);
    fmt_append_str(buf, cap, &pos, "\nctxt ");
    fmt_append_u64(buf, cap, &pos, sum_ctxt);
    fmt_append_str(buf, cap, &pos, "\nbtime 0\nprocesses ");
    fmt_append_u64(buf, cap, &pos, total_procs);
    fmt_append_str(buf, cap, &pos, "\nprocs_running ");
    fmt_append_u64(buf, cap, &pos, (running > 0) ? running : 1ULL);
    fmt_append_str(buf, cap, &pos, "\nprocs_blocked ");
    fmt_append_u64(buf, cap, &pos, blocked);
    fmt_append_char(buf, cap, &pos, '\n');
    return pos;
}

size_t sched_format_loadavg(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    uint64_t running = 0, total = (uint64_t)smp_online_count();
    int last_pid = 0;

    spin_lock(&g_sched_lock);
    last_pid = (g_next_pid > 0) ? (g_next_pid - 1) : 0;
    for (int i = 1; i < MAX_TASKS; i++) {
        if (!g_tasks[i]) continue;
        total++;
        if (g_tasks[i]->state == TASK_RUNNING || g_tasks[i]->state == TASK_RUNNABLE) {
            running++;
        }
    }
    spin_unlock(&g_sched_lock);

    size_t pos = 0;
    fmt_append_str(buf, cap, &pos, "0.00 0.00 0.00 ");
    fmt_append_u64(buf, cap, &pos, running);
    fmt_append_char(buf, cap, &pos, '/');
    fmt_append_u64(buf, cap, &pos, total);
    fmt_append_char(buf, cap, &pos, ' ');
    fmt_append_u64(buf, cap, &pos, (uint64_t)last_pid);
    fmt_append_char(buf, cap, &pos, '\n');
    return pos;
}

size_t sched_format_interrupts(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    size_t pos = 0;
    int ncpus = smp_num_cpus();

    fmt_append_str(buf, cap, &pos, "      ");
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_str(buf, cap, &pos, "CPU");
        fmt_append_u64(buf, cap, &pos, (uint64_t)c->cpu_id);
        fmt_append_str(buf, cap, &pos, "      ");
    }
    fmt_append_char(buf, cap, &pos, '\n');

    /* Row 1: S-Mode Timer (IRQ 5) */
    fmt_append_str(buf, cap, &pos, "  5:  ");
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_u64(buf, cap, &pos, c->ticks);
        fmt_append_str(buf, cap, &pos, "  ");
    }
    fmt_append_str(buf, cap, &pos, " SBI-timer\n");

    /* Row 2: UART0 PLIC external IRQ 10 */
    fmt_append_str(buf, cap, &pos, " 10:  ");
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_u64(buf, cap, &pos, c->uart_irqs);
        fmt_append_str(buf, cap, &pos, "  ");
    }
    fmt_append_str(buf, cap, &pos, " PLIC-uart0\n");

    /* Row 2b: VirtIO-Net PLIC external IRQ */
    fmt_append_str(buf, cap, &pos, "NET:  ");
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_u64(buf, cap, &pos, c->net_irqs);
        fmt_append_str(buf, cap, &pos, "  ");
    }
    fmt_append_str(buf, cap, &pos, " PLIC-virtio-net\n");

    /* Row 3: S-Mode IPI (IRQ 1) */
    fmt_append_str(buf, cap, &pos, "IPI:  ");
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (!c || !c->online) continue;
        fmt_append_u64(buf, cap, &pos, c->ipis);
        fmt_append_str(buf, cap, &pos, "  ");
    }
    fmt_append_str(buf, cap, &pos, " SBI-IPI resched\n");

    /* Row 4: Remote TLB shootdowns */
    fmt_append_str(buf, cap, &pos, "TLB:  ");
    fmt_append_u64(buf, cap, &pos, smp_tlb_shootdown_count());
    fmt_append_str(buf, cap, &pos, "  SBI-RFNC sfence.vma\n");
    return pos;
}

uint64_t sched_total_idle_ticks(void) {
    uint64_t sum = 0;
    int ncpus = smp_num_cpus();
    for (int i = 0; i < ncpus && i < MAX_CPUS; i++) {
        struct cpu *c = smp_cpu(i);
        if (c && c->online) {
            sum += c->idle_ticks;
        }
    }
    return sum;
}
