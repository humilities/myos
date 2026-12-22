#include "ulib.h"

#define MAX_MON_TASKS 64

struct mon_task {
    int pid;
    int ppid;
    int cpu;
    char state[16];
    uint64_t ticks;
    uint64_t switches;
    char name[32];
};

static struct linux_termios g_orig_tios;
static int g_raw_enabled = 0;

static void enable_raw_mode(void) {
    if (sys_ioctl(STDIN_FD, TCGETS, &g_orig_tios) != 0) {
        return;
    }
    struct linux_termios raw = g_orig_tios;
    raw.c_iflag &= ~(TTY_ICRNL);
    raw.c_lflag &= ~(TTY_ICANON | TTY_ECHO | TTY_ISIG);
    raw.c_cc[TTY_VMIN] = 0;
    raw.c_cc[TTY_VTIME] = 0;
    if (sys_ioctl(STDIN_FD, TCSETS, &raw) == 0) {
        g_raw_enabled = 1;
    }
}

static void restore_term(void) {
    if (g_raw_enabled) {
        sys_ioctl(STDIN_FD, TCSETS, &g_orig_tios);
        g_raw_enabled = 0;
    }
    uputs("\x1b[0m\x1b[?25h\x1b[?1049l");
}

static int read_file_all(const char *path, char *buf, size_t cap) {
    int fd = sys_openat(AT_FDCWD, path, O_RDONLY);
    if (fd < 0) {
        buf[0] = '\0';
        return -1;
    }
    size_t total = 0;
    while (total + 1 < cap) {
        ssize_t n = sys_read(fd, buf + total, cap - 1 - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    sys_close(fd);
    buf[total] = '\0';
    return (int)total;
}

static uint64_t parse_u64(const char **p) {
    const char *s = *p;
    while (*s == ' ' || *s == '\t') s++;
    uint64_t val = 0;
    while (*s >= '0' && *s <= '9') {
        val = val * 10ULL + (uint64_t)(*s - '0');
        s++;
    }
    *p = s;
    return val;
}

static void parse_word(const char **p, char *out, size_t cap) {
    const char *s = *p;
    while (*s == ' ' || *s == '\t') s++;
    size_t i = 0;
    while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') {
        if (i + 1 < cap) {
            out[i++] = *s;
        }
        s++;
    }
    out[i] = '\0';
    *p = s;
}

static int load_tasks(struct mon_task *out, int max_tasks) {
    char buf[2048];
    if (read_file_all("/proc/tasks", buf, sizeof(buf)) <= 0) {
        return 0;
    }
    const char *p = buf;
    /* Skip header line */
    while (*p && *p != '\n') p++;
    if (*p == '\n') p++;

    int count = 0;
    while (*p && count < max_tasks) {
        if (*p == '\n' || *p == '\r') {
            p++;
            continue;
        }
        struct mon_task *t = &out[count];
        t->pid = (int)parse_u64(&p);
        t->ppid = (int)parse_u64(&p);
        t->cpu = (int)parse_u64(&p);
        parse_word(&p, t->state, sizeof(t->state));
        t->ticks = parse_u64(&p);
        t->switches = parse_u64(&p);
        parse_word(&p, t->name, sizeof(t->name));
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
        if (t->name[0] != '\0') {
            count++;
        }
    }
    return count;
}

static void sort_tasks(struct mon_task *tasks, int count, int by_ticks) {
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            int swap = 0;
            if (by_ticks) {
                if (tasks[j].ticks > tasks[i].ticks) swap = 1;
            } else {
                if (tasks[j].pid < tasks[i].pid) swap = 1;
            }
            if (swap) {
                struct mon_task tmp = tasks[i];
                tasks[i] = tasks[j];
                tasks[j] = tmp;
            }
        }
    }
}

static const char *state_color(const char *st) {
    if (ustrcmp(st, "RUNNING") == 0)  return "\x1b[1;32m";
    if (ustrcmp(st, "RUNNABLE") == 0) return "\x1b[1;33m";
    if (ustrcmp(st, "SLEEPING") == 0) return "\x1b[36m";
    if (ustrcmp(st, "ZOMBIE") == 0)   return "\x1b[1;31m";
    return "\x1b[37m";
}

static void print_ram_bar(uint64_t used_kb, uint64_t total_kb, int width) {
    uint64_t pct = (total_kb > 0) ? (used_kb * 100ULL) / total_kb : 0;
    int filled = (total_kb > 0) ? (int)((used_kb * (uint64_t)width) / total_kb) : 0;
    if (filled > width) filled = width;

    const char *bar_col = (pct >= 80) ? "\x1b[31m" : ((pct >= 50) ? "\x1b[33m" : "\x1b[32m");
    uputs("[");
    uputs(bar_col);
    for (int i = 0; i < filled; i++) uputs("#");
    uputs("\x1b[90m");
    for (int i = filled; i < width; i++) uputs("-");
    uputs("\x1b[0m] ");
    uprintf("%lu%% (%lu/%lu KiB)", pct, used_kb, total_kb);
}

static void print_u64_right(uint64_t val, int width) {
    char tmp[24];
    int n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (val % 10ULL));
            val /= 10ULL;
        }
    }
    for (int p = n; p < width; p++) {
        uputs(" ");
    }
    while (n > 0) {
        sys_write(STDOUT_FD, &tmp[--n], 1);
    }
}

static int count_cpus(void) {
    char buf[2048];
    if (read_file_all("/proc/cpuinfo", buf, sizeof(buf)) <= 0) {
        return 1;
    }
    int n = 0;
    const char *p = buf;
    while ((p = ustrstr(p, "processor")) != (const char *)0) {
        n++;
        p += 9;
    }
    return (n > 0) ? n : 1;
}

static void render_frame(int once, int sort_by_ticks, int selected) {
    struct linux_utsname uts;
    struct linux_sysinfo si;
    struct linux_winsize ws = { 24, 80, 0, 0 };
    umemset(&uts, 0, sizeof(uts));
    umemset(&si, 0, sizeof(si));
    sys_uname(&uts);
    sys_sysinfo(&si);
    sys_ioctl(STDOUT_FD, TIOCGWINSZ, &ws);

    uint64_t total_kb = si.totalram / 1024ULL;
    uint64_t free_kb = si.freeram / 1024ULL;
    uint64_t used_kb = (total_kb >= free_kb) ? (total_kb - free_kb) : 0;

    int ncpus = count_cpus();
    struct mon_task tasks[MAX_MON_TASKS];
    int ntasks = load_tasks(tasks, MAX_MON_TASKS);
    sort_tasks(tasks, ntasks, sort_by_ticks);
    if (selected >= ntasks && ntasks > 0) selected = ntasks - 1;
    if (selected < 0) selected = 0;

    if (!once) {
        uputs("\x1b[H\x1b[2J");
    }

    uputs("\x1b[1;36m  __  __        ___  ____  \x1b[0m  \x1b[1;37mMyOS\x1b[0m (\x1b[33m");
    uprintf("%s\x1b[0m)  \x1b[90m%s %s\x1b[0m\n", uts.machine, uts.sysname, uts.release);
    uputs("\x1b[1;36m |  \\/  |_   _ / _ \\/ ___| \x1b[0m  ");
    uprintf("TTY: \x1b[32m%ux%u\x1b[0m  CPUs: \x1b[1;36m%d\x1b[0m  Uptime: \x1b[35m%lus\x1b[0m  Tasks: \x1b[1;33m%u\x1b[0m\n",
            (unsigned)ws.ws_col, (unsigned)ws.ws_row, ncpus,
            (unsigned long)si.uptime, (unsigned)si.procs);
    uputs("\x1b[1;36m | |\\/| | | | | | | \\___ \\ \x1b[0m  Shell: /bin/binary (self-built SOTA)\n");
    uputs("\x1b[1;36m | |  | | |_| | |_| |___) |\x1b[0m  Sort:  \x1b[1;36m");
    uputs(sort_by_ticks ? "TICKS" : "PID");
    uputs("\x1b[0m  Keys: \x1b[90m[q]uit [p]id [t]icks [r]efresh [Up/Dn]\x1b[0m\n");
    uputs("\x1b[1;36m |_|  |_|\\__, |\\___/|____/ \x1b[0m  RAM:   ");
    print_ram_bar(used_kb, total_kb, 22);
    uputs("\n\x1b[1;36m         |___/             \x1b[0m\n");

    uputs("\x1b[7m  PID  PPID  CPU  STATE      TICKS  SWITCHES  COMMAND                   \x1b[0m\n");

    int max_rows = once ? ntasks : ((int)ws.ws_row - 9);
    if (max_rows < 3) max_rows = 3;
    if (max_rows > ntasks) max_rows = ntasks;

    for (int i = 0; i < max_rows; i++) {
        struct mon_task *t = &tasks[i];
        int is_sel = (!once && i == selected);
        if (is_sel) {
            uputs("\x1b[44;1;37m");
        }
        print_u64_right((uint64_t)t->pid, 5);
        uputs(" ");
        print_u64_right((uint64_t)t->ppid, 5);
        uputs(" ");
        print_u64_right((uint64_t)t->cpu, 4);
        uputs("  ");
        if (!is_sel) {
            uputs(state_color(t->state));
        }
        uprintf("%s", t->state);
        size_t slen = ustrlen(t->state);
        for (size_t pad = slen; pad < 9; pad++) uputs(" ");
        if (!is_sel) {
            uputs("\x1b[0m");
        }
        uputs(" ");
        print_u64_right(t->ticks, 6);
        uputs("  ");
        print_u64_right(t->switches, 8);
        uprintf("  %s\x1b[0m\n", t->name);
    }

    if (!once) {
        uputs("\x1b[90m-- MyOS Terminal Dashboard (Phase 8 SMP / ppoll 500ms) --\x1b[0m");
    }
}

int main(int argc, char **argv) {
    int once = 0;
    for (int i = 1; i < argc; i++) {
        if (ustrcmp(argv[i], "--once") == 0 || ustrcmp(argv[i], "-1") == 0) {
            once = 1;
        }
    }

    if (once) {
        render_frame(1, 0, 0);
        return 0;
    }

    enable_raw_mode();
    uputs("\x1b[?1049h\x1b[?25l");

    int sort_by_ticks = 0;
    int selected = 0;
    int running = 1;

    while (running) {
        render_frame(0, sort_by_ticks, selected);

        struct linux_pollfd pfd = { .fd = STDIN_FD, .events = POLLIN, .revents = 0 };
        struct linux_timespec tmo = { .tv_sec = 0, .tv_nsec = 500000000LL };
        int rc = sys_ppoll(&pfd, 1, &tmo, (void *)0);
        if (rc > 0 && (pfd.revents & POLLIN)) {
            char seq[8];
            ssize_t n = sys_read(STDIN_FD, seq, sizeof(seq));
            if (n > 0) {
                char c = seq[0];
                if (c == 'q' || c == 'Q' || c == 0x03) {
                    running = 0;
                } else if (c == 0x1b) {
                    if (n == 1) {
                        struct linux_timespec esc_tmo = { .tv_sec = 0, .tv_nsec = 80000000LL };
                        if (sys_ppoll(&pfd, 1, &esc_tmo, (void *)0) > 0 && (pfd.revents & POLLIN)) {
                            ssize_t n2 = sys_read(STDIN_FD, seq + 1, sizeof(seq) - 1);
                            if (n2 > 0) n += n2;
                        }
                    }
                    if (n == 2 && seq[1] == '[') {
                        struct linux_timespec esc_tmo = { .tv_sec = 0, .tv_nsec = 80000000LL };
                        if (sys_ppoll(&pfd, 1, &esc_tmo, (void *)0) > 0 && (pfd.revents & POLLIN)) {
                            ssize_t n3 = sys_read(STDIN_FD, seq + 2, sizeof(seq) - 2);
                            if (n3 > 0) n += n3;
                        }
                    }
                    if (n >= 3 && seq[1] == '[') {
                        if (seq[2] == 'A' && selected > 0) selected--;
                        else if (seq[2] == 'B') selected++;
                    } else if (n == 1) {
                        running = 0;
                    }
                } else if (c == 'p' || c == 'P') {
                    sort_by_ticks = 0;
                } else if (c == 't' || c == 'T') {
                    sort_by_ticks = 1;
                } else if (c == 'r' || c == 'R' || c == ' ') {
                    /* trigger immediate redraw */
                }
            }
        }
    }

    restore_term();
    return 0;
}
