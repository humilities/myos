#include "arch/riscv64/cpu.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/sbi.h"
#include "arch/riscv64/trap.h"
#include "drivers/plic.h"
#include "drivers/tty.h"
#include "drivers/uart.h"
#include "drivers/virtio_blk.h"
#include "drivers/virtio_net.h"
#include "fs/bcache.h"
#include "fs/ext2.h"
#include "fs/vfs.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/dtb.h"
#include "mm/kmalloc.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "net/net.h"
#include "proc/task.h"
#include "string.h"
#include "types.h"

extern char _kernel_start[];
extern char _text_start[];
extern char _text_end[];
extern char _rodata_start[];
extern char _rodata_end[];
extern char _data_start[];
extern char _data_end[];
extern char _bss_start[];
extern char _bss_end[];
extern char _kernel_end[];

#define CMD_BUF_SIZE   128U
#define VMM_TEST_VA    0xFFFFFFD000001000UL
#define VMM_TEST_MAGIC 0xDEADBEEFCAFEBABEULL
#define FAULT_TEST_VA  0xFFFFFFDF00000000UL

static struct boot_mem_info g_mem_info;

static void print_banner(uint64_t hartid, uintptr_t dtb_addr) {
    long sbi_ver = sbi_get_spec_version();
    kprintf("\n");
    kprintf("==================================================\n");
    kprintf("   MyOS (RISC-V 64 / Linux-like Kernel)           \n");
    kprintf("   Phase 0-10: SMP + Ext2 + TCP/IP + binary shell \n");
    kprintf("==================================================\n");
    kprintf("[boot] hartid      : %lu\n", hartid);
    kprintf("[boot] dtb address : 0x%016lx\n", (uint64_t)dtb_addr);
    kprintf("[boot] SBI spec    : v%ld.%ld\n", (sbi_ver >> 24) & 0x7FL, sbi_ver & 0xFFFFFFL);
    kprintf("[mem ] kernel      : %p - %p\n", _kernel_start, _kernel_end);
    kprintf("[mem ]   .text     : %p - %p\n", _text_start, _text_end);
    kprintf("[mem ]   .rodata   : %p - %p\n", _rodata_start, _rodata_end);
    kprintf("[mem ]   .data     : %p - %p\n", _data_start, _data_end);
    kprintf("[mem ]   .bss      : %p - %p\n", _bss_start, _bss_end);
}

static void print_mem_status(void) {
    struct pmm_stats pstats;
    struct kmalloc_stats kstats;
    pmm_get_stats(&pstats);
    kmalloc_get_stats(&kstats);

    kprintf("[dtb ] model       : %s (valid=%u)\n",
            g_mem_info.model, g_mem_info.valid ? 1U : 0U);
    kprintf("[dtb ] RAM         : 0x%016lx (%lu MiB)\n",
            g_mem_info.ram_base, g_mem_info.ram_size / (1024UL * 1024UL));
    kprintf("[dtb ] harts       : %u (isa=%s)\n", g_mem_info.num_harts, g_mem_info.isa_str);
    kprintf("[dtb ] timebase    : %lu Hz\n", g_mem_info.timebase_freq);
    kprintf("[dtb ] blob        : 0x%016lx (%lu bytes)\n",
            g_mem_info.dtb_base, g_mem_info.dtb_size);
    kprintf("[pmm ] pages       : total=%lu used=%lu free=%lu (%lu KiB free)\n",
            pstats.total_pages, pstats.used_pages, pstats.free_pages,
            pstats.free_pages * (PAGE_SIZE / 1024UL));
    kprintf("[vmm ] satp        : 0x%016lx (Sv39 root=0x%016lx)\n",
            csr_read(satp), (uint64_t)vmm_kernel_pagetable());
    kprintf("[heap] bytes       : total=%lu used=%lu free=%lu blocks=%lu allocs=%lu frees=%lu\n",
            (uint64_t)kstats.total_bytes, (uint64_t)kstats.used_bytes,
            (uint64_t)kstats.free_bytes, (uint64_t)kstats.block_count,
            (uint64_t)kstats.alloc_count, (uint64_t)kstats.free_count);
}

static void mm_self_test(void) {
    struct pmm_stats p_before, p_after;
    struct kmalloc_stats k_before, k_after;

    kprintf("[test] running mm self-test...\n");

    /* 1. PMM alloc/free round-trip */
    pmm_get_stats(&p_before);
    void *p1 = pmm_alloc_page();
    void *p2 = pmm_alloc_page();
    void *p3 = pmm_alloc_pages(3);
    if (!p1 || !p2 || !p3 || p1 == p2 || p1 == p3 || p2 == p3) {
        panic("mmtest: PMM allocation failed");
    }
    if (((uintptr_t)p1 & (PAGE_SIZE - 1UL)) != 0 ||
        ((uintptr_t)p2 & (PAGE_SIZE - 1UL)) != 0 ||
        ((uintptr_t)p3 & (PAGE_SIZE - 1UL)) != 0) {
        panic("mmtest: PMM returned unaligned page");
    }
    pmm_free_page(p1);
    pmm_free_page(p2);
    pmm_free_pages(p3, 3);
    pmm_get_stats(&p_after);
    if (p_after.free_pages != p_before.free_pages) {
        panic("mmtest: PMM leak (%lu -> %lu)", p_before.free_pages, p_after.free_pages);
    }

    /* 2. VMM map / translate / direct-map alias / unmap */
    pagetable_t kpt = vmm_kernel_pagetable();
    void *test_pa_ptr = pmm_alloc_page();
    if (!test_pa_ptr) {
        panic("mmtest: VMM test page alloc failed");
    }
    uintptr_t test_pa = (uintptr_t)test_pa_ptr;
    vmm_map_page(kpt, VMM_TEST_VA, test_pa, PTE_R | PTE_W);
    vmm_flush_tlb_page(VMM_TEST_VA);

    uintptr_t translated = vmm_translate(kpt, VMM_TEST_VA);
    if (translated != test_pa) {
        panic("mmtest: VMM translate mismatch 0x%016lx != 0x%016lx",
              (uint64_t)translated, (uint64_t)test_pa);
    }

    volatile uint64_t *va_ptr = (volatile uint64_t *)VMM_TEST_VA;
    volatile uint64_t *dm_ptr = (volatile uint64_t *)(KERNEL_DIRECT_MAP_BASE + test_pa);
    *va_ptr = VMM_TEST_MAGIC;
    if (*va_ptr != VMM_TEST_MAGIC || *dm_ptr != VMM_TEST_MAGIC) {
        panic("mmtest: VMM readback mismatch (va=0x%016lx dm=0x%016lx)",
              *va_ptr, *dm_ptr);
    }

    vmm_unmap_page(kpt, VMM_TEST_VA);
    if (vmm_translate(kpt, VMM_TEST_VA) != 0) {
        panic("mmtest: VMM unmap failed");
    }
    pmm_free_page(test_pa_ptr);

    /* 3. kmalloc / kcalloc / krealloc / kfree / coalescing */
    kmalloc_get_stats(&k_before);
    uint8_t *a = (uint8_t *)kmalloc(24);
    uint64_t *b = (uint64_t *)kcalloc(8, sizeof(uint64_t));
    if (!a || !b) {
        panic("mmtest: kmalloc/kcalloc returned NULL");
    }
    if (((uintptr_t)a & 15UL) != 0 || ((uintptr_t)b & 15UL) != 0) {
        panic("mmtest: heap pointer not 16-byte aligned");
    }
    for (int i = 0; i < 8; i++) {
        if (b[i] != 0ULL) {
            panic("mmtest: kcalloc memory not zeroed");
        }
    }
    for (uint8_t i = 0; i < 24; i++) {
        a[i] = (uint8_t)(0xA0U + i);
    }

    uint8_t *c = (uint8_t *)krealloc(a, 128);
    if (!c) {
        panic("mmtest: krealloc returned NULL");
    }
    for (uint8_t i = 0; i < 24; i++) {
        if (c[i] != (uint8_t)(0xA0U + i)) {
            panic("mmtest: krealloc data mismatch at %u", i);
        }
    }
    kfree(c);
    kfree(b);

    kmalloc_get_stats(&k_after);
    if (k_after.used_bytes != k_before.used_bytes) {
        panic("mmtest: heap leak (%lu -> %lu used)",
              (uint64_t)k_before.used_bytes, (uint64_t)k_after.used_bytes);
    }

    kprintf("[test] mm self-test passed!\n");
}

struct rr_test_ctx {
    struct spinlock lock;
    volatile uint64_t stop_tick;
    volatile uint64_t shared_sum;
    volatile uint64_t a_iters;
    volatile uint64_t b_iters;
};

struct sleep_test_ctx {
    struct spinlock lock;
    int chan;
    volatile int ready;
};

static void rr_worker_a(void *arg) {
    struct rr_test_ctx *ctx = (struct rr_test_ctx *)arg;
    while (timer_get_ticks() < ctx->stop_tick) {
        spin_lock(&ctx->lock);
        ctx->shared_sum++;
        ctx->a_iters++;
        spin_unlock(&ctx->lock);
    }
    task_exit(0);
}

static void rr_worker_b(void *arg) {
    struct rr_test_ctx *ctx = (struct rr_test_ctx *)arg;
    while (timer_get_ticks() < ctx->stop_tick) {
        spin_lock(&ctx->lock);
        ctx->shared_sum++;
        ctx->b_iters++;
        spin_unlock(&ctx->lock);
    }
    task_exit(0);
}

static void sleeper_worker(void *arg) {
    struct sleep_test_ctx *ctx = (struct sleep_test_ctx *)arg;
    spin_lock(&ctx->lock);
    while (!ctx->ready) {
        task_sleep(&ctx->chan, &ctx->lock);
    }
    spin_unlock(&ctx->lock);
    task_exit(42);
}

static void demo_bg_thread(void *arg) {
    UNUSED(arg);
    task_sleep_ticks(TIMER_FREQ_HZ);
    task_exit(0);
}

static void sched_self_test(void) {
    struct pmm_stats p_before, p_after;
    struct kmalloc_stats k_before, k_after;

    kprintf("[test] running sched self-test...\n");
    pmm_get_stats(&p_before);
    kmalloc_get_stats(&k_before);

    /* 1. Preemptive Round-Robin + Spinlock mutual exclusion */
    struct rr_test_ctx rr;
    memset(&rr, 0, sizeof(rr));
    spin_init(&rr.lock, "rr_test");
    rr.stop_tick = timer_get_ticks() + 20ULL;

    int pid_a = kthread_create("worker_a", rr_worker_a, &rr);
    int pid_b = kthread_create("worker_b", rr_worker_b, &rr);
    if (pid_a < 0 || pid_b < 0) {
        panic("schedtest: failed to create worker threads");
    }

    int code_a = -1;
    int code_b = -1;
    int wa = task_wait(pid_a, &code_a);
    int wb = task_wait(pid_b, &code_b);
    if (wa != pid_a || wb != pid_b || code_a != 0 || code_b != 0) {
        panic("schedtest: wait failed (wa=%d/%d wb=%d/%d)", wa, code_a, wb, code_b);
    }
    if (rr.a_iters == 0 || rr.b_iters == 0 || (rr.a_iters + rr.b_iters) != rr.shared_sum) {
        panic("schedtest: preemption/lock failed (a=%lu b=%lu sum=%lu)",
              rr.a_iters, rr.b_iters, rr.shared_sum);
    }

    /* 2. Sleep/wakeup + timer sleep + exit code reaping */
    struct sleep_test_ctx sl;
    memset(&sl, 0, sizeof(sl));
    spin_init(&sl.lock, "sleep_test");

    int pid_s = kthread_create("sleeper", sleeper_worker, &sl);
    if (pid_s < 0) {
        panic("schedtest: failed to create sleeper thread");
    }
    task_sleep_ticks(2);

    spin_lock(&sl.lock);
    sl.ready = 1;
    spin_unlock(&sl.lock);
    task_wakeup(&sl.chan);

    int code_s = -1;
    int ws = task_wait(pid_s, &code_s);
    if (ws != pid_s || code_s != 42) {
        panic("schedtest: sleeper wait failed (ws=%d code=%d)", ws, code_s);
    }

    pmm_get_stats(&p_after);
    kmalloc_get_stats(&k_after);
    if (p_after.free_pages != p_before.free_pages) {
        panic("schedtest: PMM leak (%lu -> %lu)", p_before.free_pages, p_after.free_pages);
    }
    if (k_after.used_bytes != k_before.used_bytes) {
        panic("schedtest: heap leak (%lu -> %lu)",
              (uint64_t)k_before.used_bytes, (uint64_t)k_after.used_bytes);
    }

    kprintf("[test] sched self-test passed! (a=%lu b=%lu sum=%lu sleeper_exit=%d)\n",
            rr.a_iters, rr.b_iters, rr.shared_sum, code_s);
}

static void user_self_test(void) {
    struct pmm_stats p_before, p_after;
    struct kmalloc_stats k_before, k_after;
    kprintf("[test] running user self-test (/bin/forktest)...\n");
    pmm_get_stats(&p_before);
    kmalloc_get_stats(&k_before);

    char *argv[] = { "/bin/forktest", NULL };
    int pid = user_spawn("/bin/forktest", 1, argv);
    if (pid < 0) {
        panic("usertest: failed to spawn /bin/forktest");
    }

    int code = -1;
    int wpid = task_wait(pid, &code);
    if (wpid != pid || code != 0) {
        panic("usertest: /bin/forktest failed (wpid=%d code=%d)", wpid, code);
    }

    pmm_get_stats(&p_after);
    kmalloc_get_stats(&k_after);
    if (p_after.free_pages != p_before.free_pages) {
        panic("usertest: PMM page leak (%lu -> %lu)",
              p_before.free_pages, p_after.free_pages);
    }
    if (k_after.used_bytes != k_before.used_bytes) {
        panic("usertest: heap leak (%lu -> %lu)",
              (uint64_t)k_before.used_bytes, (uint64_t)k_after.used_bytes);
    }

    kprintf("[test] user self-test passed! (zero PMM/heap leaks)\n");
}

static void phase5_self_test(void) {
    kprintf("[test] running phase5 self-test (/bin/phase5test)...\n");

    char *argv[] = { "/bin/phase5test", NULL };
    int pid = user_spawn("/bin/phase5test", 1, argv);
    if (pid < 0) {
        panic("phase5test: failed to spawn /bin/phase5test");
    }

    int code = -1;
    int wpid = task_wait(pid, &code);
    if (wpid != pid || code != 0) {
        panic("phase5test: /bin/phase5test failed (wpid=%d code=%d)", wpid, code);
    }

    kprintf("[test] phase5 self-test passed!\n");
}

static void phase9_self_test(void) {
    kprintf("[test] running phase9 self-test (/bin/phase9test)...\n");

    char *argv[] = { "/bin/phase9test", NULL };
    int pid = user_spawn("/bin/phase9test", 1, argv);
    if (pid < 0) {
        panic("phase9test: failed to spawn /bin/phase9test");
    }

    int code = -1;
    int wpid = task_wait(pid, &code);
    if (wpid != pid || code != 0) {
        panic("phase9test: /bin/phase9test failed (wpid=%d code=%d)", wpid, code);
    }

    struct bcache_stats bs;
    bcache_get_stats(&bs);
    if (bs.hits == 0 || bs.evictions == 0 || bs.writebacks == 0 || bs.sync_calls == 0) {
        panic("phase9test: bcache stats unexpected (hits=%lu evict=%lu wb=%lu sync=%lu)",
              bs.hits, bs.evictions, bs.writebacks, bs.sync_calls);
    }

    kprintf("[test] phase9 self-test passed! (bcache hits=%lu misses=%lu evict=%lu wb=%lu)\n",
            bs.hits, bs.misses, bs.evictions, bs.writebacks);
}

static void busybox_self_test(void) {
    kprintf("[test] running busybox self-test (Alpine BusyBox 1.38.0 static-PIE)...\n");

    char *script =
        "uname -a && "
        "seq 1 10 | awk '{s+=$1} END {print \"awk_sum=\" s}' && "
        "echo 'hello myos' | sha256sum && "
        "mkdir /tmp/bbdir && echo bb_tmp > /tmp/bbdir/f && cat /tmp/bbdir/f && rm /tmp/bbdir/f && "
        "echo bb_ext2_ok > /disk/bb.txt && cat /disk/bb.txt && "
        "free";

    char *argv[] = { "/bin/busybox", "ash", "-c", script, NULL };
    int pid = user_spawn("/bin/busybox", 4, argv);
    if (pid < 0) {
        panic("bbtest: failed to spawn /bin/busybox");
    }

    int code = -1;
    int wpid = task_wait(pid, &code);
    if (wpid != pid || code != 0) {
        panic("bbtest: busybox ash self-test failed (wpid=%d code=%d)", wpid, code);
    }

    kprintf("[test] busybox self-test passed!\n");
}

static void tty_self_test(void) {
    kprintf("[test] running tty self-test (/bin/ttytest)...\n");

    char *argv[] = { "/bin/ttytest", NULL };
    int pid = user_spawn("/bin/ttytest", 1, argv);
    if (pid < 0) {
        panic("ttytest: failed to spawn /bin/ttytest");
    }

    tty_attach(pid);
    int code = -1;
    int wpid = task_wait(pid, &code);
    tty_detach();
    if (wpid != pid || code != 0) {
        panic("ttytest: /bin/ttytest failed (wpid=%d code=%d)", wpid, code);
    }

    kprintf("[test] tty self-test passed!\n");
}

static void binary_self_test(void) {
    kprintf("[test] running binary shell self-test (/bin/binary -c)...\n");

    char *script =
        "export X=myos && echo $X > /tmp/bin_t && echo ok >> /tmp/bin_t && "
        "cat /tmp/bin_t | wc && false || echo fallback_$?";
    char *argv[] = { "/bin/binary", "-c", script, NULL };
    int pid = user_spawn("/bin/binary", 3, argv);
    if (pid < 0) {
        panic("bintest: failed to spawn /bin/binary");
    }

    tty_attach(pid);
    int code = -1;
    int wpid = task_wait(pid, &code);
    tty_detach();
    if (wpid != pid || code != 0) {
        panic("bintest: /bin/binary failed (wpid=%d code=%d)", wpid, code);
    }

    kprintf("[test] binary shell self-test passed!\n");
}

struct smp_test_ctx {
    struct spinlock lock;
    volatile uint64_t spin_sum;
    volatile uint64_t atomic_sum;
    volatile uint32_t cpu_seen_mask;
    volatile uint64_t iters_per_worker;
    volatile int active;
};

static void smp_worker(void *arg) {
    struct smp_test_ctx *ctx = (struct smp_test_ctx *)arg;
    uint64_t n = ctx->iters_per_worker;
    uint32_t local_mask = 0U;

    for (uint64_t i = 0; i < n; i++) {
        local_mask |= (1U << cpu_id());
        spin_lock(&ctx->lock);
        ctx->spin_sum++;
        spin_unlock(&ctx->lock);
        __sync_fetch_and_add(&ctx->atomic_sum, 1ULL);
        if ((i & 0x3FFFULL) == 0ULL) {
            sched_yield();
        }
    }
    __sync_fetch_and_or(&ctx->cpu_seen_mask, local_mask);
    __sync_fetch_and_sub(&ctx->active, 1);
    task_exit(0);
}

static int count_bits32(uint32_t x) {
    int c = 0;
    while (x) {
        c += (int)(x & 1U);
        x >>= 1;
    }
    return c;
}

static void net_self_test(void) {
    kprintf("[test] running net self-test (/bin/nettest)...\n");

    if (net_is_ready()) {
        uint64_t rtt = 0;
        if (net_ping_ipv4(NET_GATEWAY_IP, 1, 2000, &rtt) != 0) {
            panic("nettest: kernel ICMP ping to gateway 10.0.2.2 failed");
        }
        kprintf("[test] kernel ping 10.0.2.2 OK (rtt=%lu ms)\n", rtt);
    }

    char *argv[] = { "/bin/nettest", NULL };
    int pid = user_spawn("/bin/nettest", 1, argv);
    if (pid < 0) {
        panic("nettest: failed to spawn /bin/nettest");
    }
    int code = -1;
    int wpid = task_wait(pid, &code);
    if (wpid != pid || code != 0) {
        panic("nettest: /bin/nettest failed (wpid=%d code=%d)", wpid, code);
    }

    kprintf("[test] net self-test passed!\n");
}

static void smp_self_test(void) {
    struct pmm_stats p_before, p_after;
    struct kmalloc_stats k_before, k_after;

    kprintf("[test] running SMP self-test (online=%d harts)...\n", smp_online_count());
    pmm_get_stats(&p_before);
    kmalloc_get_stats(&k_before);

    struct smp_test_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    spin_init(&ctx.lock, "smp_test");
    ctx.iters_per_worker = 50000ULL;
    ctx.active = 4;

    int pids[4];
    for (int i = 0; i < 4; i++) {
        pids[i] = kthread_create("smp_work", smp_worker, &ctx);
        if (pids[i] < 0) {
            panic("smptest: failed to create worker %d", i);
        }
    }
    for (int i = 0; i < 4; i++) {
        int code = -1;
        int wp = task_wait(pids[i], &code);
        if (wp != pids[i] || code != 0) {
            panic("smptest: worker %d wait failed (wp=%d code=%d)", i, wp, code);
        }
    }

    uint64_t expected = 4ULL * ctx.iters_per_worker;
    if (ctx.spin_sum != expected || ctx.atomic_sum != expected) {
        panic("smptest: sum mismatch (spin=%lu atomic=%lu expected=%lu)",
              ctx.spin_sum, ctx.atomic_sum, expected);
    }
    int distinct = count_bits32(ctx.cpu_seen_mask);
    if (smp_online_count() > 1 && distinct < 2) {
        panic("smptest: workers only ran on %d CPU(s) (mask=0x%x)", distinct, ctx.cpu_seen_mask);
    }

    uint64_t total_ipis = 0;
    for (int i = 0; i < smp_num_cpus(); i++) {
        struct cpu *c = smp_cpu(i);
        if (c) total_ipis += c->ipis;
    }
    uint64_t shootdowns = smp_tlb_shootdown_count();
    if (smp_online_count() > 1 && total_ipis == 0) {
        panic("smptest: expected IPIs > 0 across secondary harts");
    }

    /* User-space parallel CoW/mmap test */
    char *uargv[] = { "/bin/smptest", NULL };
    int upid = user_spawn("/bin/smptest", 1, uargv);
    if (upid < 0) {
        panic("smptest: failed to spawn /bin/smptest");
    }
    int ucode = -1;
    int uwp = task_wait(upid, &ucode);
    if (uwp != upid || ucode != 0) {
        panic("smptest: /bin/smptest failed (wp=%d code=%d)", uwp, ucode);
    }

    uint64_t shootdowns_after = smp_tlb_shootdown_count();
    if (smp_online_count() > 1 && shootdowns_after == 0) {
        panic("smptest: expected remote TLB shootdowns > 0");
    }

    pmm_get_stats(&p_after);
    kmalloc_get_stats(&k_after);
    if (p_after.free_pages != p_before.free_pages) {
        panic("smptest: PMM leak (%lu -> %lu)", p_before.free_pages, p_after.free_pages);
    }
    if (k_after.used_bytes != k_before.used_bytes) {
        panic("smptest: heap leak (%lu -> %lu)",
              (uint64_t)k_before.used_bytes, (uint64_t)k_after.used_bytes);
    }

    kprintf("[test] SMP self-test passed! (cpus=%d mask=0x%x sum=%lu ipis=%lu tlb_rfnc=%lu->%lu)\n",
            distinct, ctx.cpu_seen_mask, ctx.spin_sum, total_ipis, shootdowns, shootdowns_after);
}

static int split_args(char *line, char *argv[], int max_args) {
    int argc = 0;
    char *p = line;
    while (*p && argc < max_args) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p) {
            *p++ = '\0';
        }
    }
    return argc;
}

static void run_user_cmd(const char *path, int argc, char *const argv[]) {
    int pid = user_spawn(path, argc, argv);
    if (pid < 0) {
        kprintf("Failed to exec '%s'\n", path);
        return;
    }
    tty_attach(pid);
    int code = 0;
    task_wait(pid, &code);
    tty_detach();
    if (code != 0) {
        kprintf("[%s exited with status %d]\n", path, code);
    }
}

static void print_help(void) {
    kprintf("Available debug commands:\n");
    kprintf("  help                - Show this help message\n");
    kprintf("  ticks               - Show timer tick count and uptime\n");
    kprintf("  regs                - Inspect S-Mode CSR registers\n");
    kprintf("  mem                 - Show DTB, PMM, Sv39, and heap status\n");
    kprintf("  ps                  - List tasks and scheduler statistics\n");
    kprintf("  cpus                - Show per-CPU online status, ticks, IPIs, TLB shootdowns\n");
    kprintf("  spawn               - Spawn a background sleeping demo thread\n");
    kprintf("  binary              - Launch self-built SOTA shell (/bin/binary)\n");
    kprintf("  ash                 - Launch native Alpine BusyBox 1.38.0 ash shell\n");
    kprintf("  busybox [args]      - Run native BusyBox 1.38.0 applet\n");
    kprintf("  sysmon [--once]     - Launch ANSI color system dashboard TUI\n");
    kprintf("  diskinfo            - Show Ext2 /disk and LRU bcache status\n");
    kprintf("  bcache              - Show LRU Block Cache statistics\n");
    kprintf("  sync                - Flush dirty Ext2 blocks via bcache_sync\n");
    kprintf("  netinfo             - Show VirtIO-Net, ARP cache, and socket status\n");
    kprintf("  ping [ip]           - Run /bin/ping in U-Mode\n");
    kprintf("  nettest             - Run TCP/IP & POSIX socket self-test\n");
    kprintf("  ls [path]           - Run /bin/ls in U-Mode\n");
    kprintf("  cat <path>          - Run /bin/cat in U-Mode\n");
    kprintf("  exec <path> [args]  - Run an ELF64 binary in U-Mode\n");
    kprintf("  mmtest              - Run PMM / Sv39 / kmalloc self-test\n");
    kprintf("  schedtest           - Run preemption / spinlock / sleep self-test\n");
    kprintf("  usertest            - Run /bin/forktest (CoW fork/exec/brk/mmap/procfs)\n");
    kprintf("  phase5test          - Run /bin/phase5test (pipe/sig/tmpfs/ext2)\n");
    kprintf("  phase9test          - Run /bin/phase9test (ext2 CRUD/indirect/LRU/procfs)\n");
    kprintf("  bbtest              - Run native BusyBox 1.38.0 ash/awk/sha256sum test\n");
    kprintf("  ttytest             - Run /bin/ttytest (termios/ppoll/pselect6/O_NONBLOCK)\n");
    kprintf("  bintest             - Run /bin/binary -c self-test (env/chain/redir/pipe)\n");
    kprintf("  smptest             - Run 4-core SMP kernel & user CoW/mmap stress test\n");
    kprintf("  ebreak              - Trigger a recoverable ebreak exception\n");
    kprintf("  fault               - Trigger an Sv39 load page fault\n");
    kprintf("  panic               - Trigger a test kernel panic\n");
    kprintf("  halt                - Shut down via OpenSBI\n");
}

static void run_command(const char *cmd) {
    char buf[CMD_BUF_SIZE];
    char *argv[16];
    strncpy(buf, cmd, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int argc = split_args(buf, argv, 16);
    if (argc == 0) {
        return;
    }

    if (strcmp(argv[0], "help") == 0) {
        print_help();
    } else if (strcmp(argv[0], "ticks") == 0) {
        uint64_t ticks = timer_get_ticks();
        kprintf("ticks = %lu (uptime = %lu.%02lu s, freq = %lu Hz)\n",
                ticks, ticks / TIMER_FREQ_HZ,
                ((ticks % TIMER_FREQ_HZ) * 100ULL) / TIMER_FREQ_HZ,
                TIMER_FREQ_HZ);
    } else if (strcmp(argv[0], "regs") == 0) {
        kprintf("sstatus = 0x%016lx\n", csr_read(sstatus));
        kprintf("sie     = 0x%016lx\n", csr_read(sie));
        kprintf("stvec   = 0x%016lx\n", csr_read(stvec));
        kprintf("satp    = 0x%016lx\n", csr_read(satp));
        kprintf("time    = %lu\n", rdtime());
    } else if (strcmp(argv[0], "mem") == 0) {
        print_mem_status();
    } else if (strcmp(argv[0], "ps") == 0) {
        sched_print_tasks();
    } else if (strcmp(argv[0], "cpus") == 0) {
        smp_print_cpus();
    } else if (strcmp(argv[0], "spawn") == 0) {
        int pid = kthread_create("demo_bg", demo_bg_thread, NULL);
        if (pid < 0) {
            kprintf("Failed to spawn demo_bg\n");
        } else {
            kprintf("Spawned demo_bg (pid=%d, sleeps 1s)\n", pid);
        }
    } else if (strcmp(argv[0], "binary") == 0) {
        char *uargv[] = { "/bin/binary", NULL };
        run_user_cmd("/bin/binary", 1, uargv);
    } else if (strcmp(argv[0], "ash") == 0) {
        char *uargv[] = { "/bin/ash", NULL };
        int pid = user_spawn("/bin/busybox", 1, uargv);
        if (pid < 0) {
            kprintf("Failed to launch BusyBox ash\n");
        } else {
            tty_attach(pid);
            int code = 0;
            task_wait(pid, &code);
            tty_detach();
        }
    } else if (strcmp(argv[0], "busybox") == 0) {
        argv[0] = "/bin/busybox";
        run_user_cmd("/bin/busybox", argc, argv);
    } else if (strcmp(argv[0], "sysmon") == 0) {
        char *uargv[] = { "/bin/sysmon", (argc > 1) ? argv[1] : NULL, NULL };
        run_user_cmd("/bin/sysmon", (argc > 1) ? 2 : 1, uargv);
    } else if (strcmp(argv[0], "diskinfo") == 0) {
        ext2_print_info();
    } else if (strcmp(argv[0], "bcache") == 0) {
        char buf[512];
        bcache_format_stats(buf, sizeof(buf));
        kprintf("%s", buf);
    } else if (strcmp(argv[0], "sync") == 0) {
        int rc = ext2_sync();
        kprintf("sync: %s\n", (rc == 0) ? "ok" : "failed");
    } else if (strcmp(argv[0], "netinfo") == 0) {
        net_print_info();
    } else if (strcmp(argv[0], "ping") == 0) {
        argv[0] = "/bin/ping";
        if (argc == 1) {
            char *uargv[] = { "/bin/ping", "10.0.2.2", NULL };
            run_user_cmd("/bin/ping", 2, uargv);
        } else {
            run_user_cmd("/bin/ping", argc, argv);
        }
    } else if (strcmp(argv[0], "nettest") == 0) {
        net_self_test();
    } else if (strcmp(argv[0], "ls") == 0) {
        char *uargv[] = { "/bin/ls", (argc > 1) ? argv[1] : "/", NULL };
        run_user_cmd("/bin/ls", (argc > 1) ? 2 : 1, uargv);
    } else if (strcmp(argv[0], "cat") == 0) {
        if (argc < 2) {
            kprintf("usage: cat <path>\n");
        } else {
            char *uargv[] = { "/bin/cat", argv[1], NULL };
            run_user_cmd("/bin/cat", 2, uargv);
        }
    } else if (strcmp(argv[0], "exec") == 0) {
        if (argc < 2) {
            kprintf("usage: exec <path> [args...]\n");
        } else {
            run_user_cmd(argv[1], argc - 1, &argv[1]);
        }
    } else if (strcmp(argv[0], "mmtest") == 0) {
        mm_self_test();
    } else if (strcmp(argv[0], "schedtest") == 0) {
        sched_self_test();
    } else if (strcmp(argv[0], "usertest") == 0) {
        user_self_test();
    } else if (strcmp(argv[0], "phase5test") == 0) {
        phase5_self_test();
    } else if (strcmp(argv[0], "phase9test") == 0) {
        phase9_self_test();
    } else if (strcmp(argv[0], "bbtest") == 0) {
        busybox_self_test();
    } else if (strcmp(argv[0], "ttytest") == 0) {
        tty_self_test();
    } else if (strcmp(argv[0], "bintest") == 0) {
        binary_self_test();
    } else if (strcmp(argv[0], "smptest") == 0) {
        smp_self_test();
    } else if (strcmp(argv[0], "ebreak") == 0) {
        __asm__ volatile("ebreak");
        kprintf("[test] returned cleanly from ebreak!\n");
    } else if (strcmp(argv[0], "fault") == 0) {
        kprintf("[test] reading unmapped address 0x%016lx...\n", FAULT_TEST_VA);
        volatile uint64_t val = *(volatile uint64_t *)FAULT_TEST_VA;
        UNUSED(val);
    } else if (strcmp(argv[0], "panic") == 0) {
        panic("Manual panic triggered from debug console");
    } else if (strcmp(argv[0], "halt") == 0 || strcmp(argv[0], "poweroff") == 0) {
        ext2_sync();
        kprintf("Shutting down via OpenSBI...\n");
        sbi_shutdown();
    } else {
        kprintf("Unknown command: '%s' (type 'help')\n", argv[0]);
    }
}

static void debug_console_loop(void) {
    char cmd[CMD_BUF_SIZE];
    size_t len = 0;

    kprintf("\nType 'help' for debug commands.\n");
    kprintf("myos> ");

    for (;;) {
        int ch = tty_kconsole_getc();

        if (ch == '\r' || ch == '\n') {
            kprintf("\n");
            cmd[len] = '\0';
            run_command(cmd);
            len = 0;
            kprintf("myos> ");
        } else if (ch == 0x7f || ch == '\b') {
            if (len > 0) {
                len--;
                uart_puts("\b \b");
            }
        } else if (ch >= 0x20 && ch < 0x7f) {
            if (len + 1 < CMD_BUF_SIZE) {
                cmd[len++] = (char)ch;
                uart_putc((char)ch);
            }
        }
    }
}

static void kconsole_thread(void *arg) {
    UNUSED(arg);

    /* Boot self-tests run in thread context with scheduler active */
    kprintf("[test] triggering ebreak self-test...\n");
    __asm__ volatile("ebreak");
    kprintf("[test] ebreak self-test passed!\n");

    mm_self_test();
    sched_self_test();
    user_self_test();
    phase5_self_test();
    phase9_self_test();
    busybox_self_test();
    tty_self_test();
    binary_self_test();
    smp_self_test();
    net_self_test();

    debug_console_loop();
}

void kmain(uint64_t hartid, uintptr_t dtb_addr) {
    /* Initialize Per-CPU tp pointer BEFORE any spinlock, trap, or kprintf */
    cpu_init_boot(hartid);

    /* Phase 0: Serial console and early boot diagnostics */
    uart_init();
    print_banner(hartid, dtb_addr);

    /* Install trap vector early so any fault during paging enable is reported */
    trap_init(hartid);
    kprintf("[init] trap vector installed (stvec=0x%016lx)\n", csr_read(stvec));

    /* Phase 2: DTB discovery, PMM, Sv39 paging, and kernel heap */
    dtb_parse(dtb_addr, &g_mem_info);
    kprintf("[init] DTB parsed: model='%s' ram=0x%016lx (%lu MiB) harts=%u dtb=%lu B valid=%u\n",
            g_mem_info.model, g_mem_info.ram_base,
            g_mem_info.ram_size / (1024UL * 1024UL),
            g_mem_info.num_harts, g_mem_info.dtb_size, g_mem_info.valid ? 1U : 0U);

    pmm_init(&g_mem_info);
    struct pmm_stats pstats;
    pmm_get_stats(&pstats);
    kprintf("[init] PMM ready: %lu/%lu pages free (%lu KiB)\n",
            pstats.free_pages, pstats.total_pages,
            pstats.free_pages * (PAGE_SIZE / 1024UL));

    vmm_init(&g_mem_info);
    kprintf("[init] Sv39 paging enabled (satp=0x%016lx)\n", csr_read(satp));

    kmalloc_init();
    struct kmalloc_stats kstats;
    kmalloc_get_stats(&kstats);
    kprintf("[init] kernel heap ready (%lu bytes available)\n", (uint64_t)kstats.free_bytes);

    /* Phase 4: VFS, /dev, /proc, /tmp, and embedded USTAR initramfs */
    vfs_init();
    initramfs_init();

    /* Phase 5: VirtIO-Blk MMIO 1.0 driver and Ext2 root disk at /disk */
    if (virtio_blk_init()) {
        ext2_mount("/disk");
    }

    /* Phase 10: VirtIO-Net MMIO v2 driver and TCP/IP stack */
    virtio_net_init();
    net_init();

    /* Phase 1: PLIC external IRQ and SBI timer IRQ (+ Phase 8 SSIE for IPI) */
    plic_init();
    plic_init_hart(hartid);
    plic_enable_irq(hartid, UART0_IRQ, 1U);
    if (virtio_net_is_ready()) {
        plic_enable_irq(hartid, virtio_net_irq(), 1U);
    }
    csr_set(sie, SIE_SEIE | SIE_SSIE);
    kprintf("[init] PLIC configured (UART0 IRQ=%u%s)\n",
            UART0_IRQ, virtio_net_is_ready() ? " + VirtIO-Net IRQ enabled" : "");

    timer_init();
    kprintf("[init] SBI timer armed (%lu Hz)\n", TIMER_FREQ_HZ);

    /* Phase 3 & 8: Scheduler, secondary hart HSM bring-up, and console thread */
    sched_init();
    smp_boot_secondaries(&g_mem_info);
    net_start_daemon();

    int kcon_pid = kthread_create("kconsole", kconsole_thread, NULL);
    if (kcon_pid < 0) {
        panic("kmain: failed to create kconsole thread");
    }
    kprintf("[init] scheduler started (%d cpus, kconsole=%d)\n",
            smp_online_count(), kcon_pid);

    /* Enable global S-Mode interrupts */
    csr_set(sstatus, SSTATUS_SIE);
    kprintf("[init] S-Mode interrupts enabled (sstatus=0x%016lx, sie=0x%016lx)\n",
            csr_read(sstatus), csr_read(sie));

    sched_idle_loop();
}
