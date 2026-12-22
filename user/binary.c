#include "ulib.h"

#define MAX_LINE     512
#define MAX_HISTORY  64
#define MAX_ENV      32
#define MAX_ENV_LEN  160
#define MAX_ALIASES  16
#define MAX_STAGES   8
#define MAX_ARGS     24
#define MAX_COMPL    64
#define MAX_ASSIGN   8
#define HIST_PATH    "/tmp/.binary_history"

enum chain_op {
    CHAIN_NONE = 0,
    CHAIN_SEMI = 1,
    CHAIN_AND  = 2,
    CHAIN_OR   = 3,
};

enum key_code {
    KEY_NONE = 0,
    KEY_EOF  = -1,
    KEY_ENTER = 1000,
    KEY_BACKSPACE,
    KEY_DELETE,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_UP,
    KEY_DOWN,
    KEY_HOME,
    KEY_END,
    KEY_TAB,
    KEY_CTRL_A,
    KEY_CTRL_C,
    KEY_CTRL_D,
    KEY_CTRL_E,
    KEY_CTRL_F,
    KEY_CTRL_K,
    KEY_CTRL_L,
    KEY_CTRL_U,
    KEY_CTRL_W,
    KEY_ESC,
};

struct env_entry {
    char kv[MAX_ENV_LEN];
};

struct alias_entry {
    char name[32];
    char value[128];
};

struct cmd_stage {
    char *argv[MAX_ARGS];
    int argc;
    char *assigns[MAX_ASSIGN];
    int nassign;
    const char *in_file;
    const char *out_file;
    int out_append;
};

struct compl_item {
    char name[64];
    int is_dir;
};

/* ---------- Global state (placed in .bss to keep user stack compact) ---------- */

static struct linux_termios g_orig_tios;
static int g_is_tty = 0;
static int g_shell_pgid = 0;
static int g_last_status = 0;
static int64_t g_last_ms = 0;

static struct env_entry g_env[MAX_ENV];
static int g_env_count = 0;
static char *g_envp[MAX_ENV + 1];

static struct alias_entry g_aliases[MAX_ALIASES];
static int g_alias_count = 0;

static char g_history[MAX_HISTORY][MAX_LINE];
static int g_hist_count = 0;

static char g_cwd[256];
static char g_oldpwd[256];
static char g_line_buf[MAX_LINE];
static char g_saved_draft[MAX_LINE];
static char g_stage_mem[MAX_STAGES][MAX_LINE];
static char g_tok_pool[MAX_STAGES * 512];
static size_t g_tok_pos = 0;
static struct compl_item g_compl[MAX_COMPL];
static char g_dir_buf[4096];

static const char *const g_builtins[] = {
    "alias", "cd", "clear", "env", "exit", "export",
    "false", "help", "history", "pwd", "status", "true", "unset",
};
#define NUM_BUILTINS ((int)(sizeof(g_builtins) / sizeof(g_builtins[0])))

/* ---------- Basic string / integer helpers ---------- */

static int is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_alnum(char c) {
    return is_alpha(c) || (c >= '0' && c <= '9');
}

static int is_op_char(char c) {
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>';
}

static void str_copy(char *dst, const char *src, size_t cap) {
    if (cap == 0) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void str_append(char *dst, const char *src, size_t cap) {
    size_t len = ustrlen(dst);
    size_t i = 0;
    while (src[i] && len + 1 < cap) {
        dst[len++] = src[i++];
    }
    dst[len] = '\0';
}

static void u64_to_str(uint64_t val, char *out, size_t cap) {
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
    size_t i = 0;
    while (n > 0 && i + 1 < cap) {
        out[i++] = tmp[--n];
    }
    out[i] = '\0';
}

static void i32_to_str(int val, char *out, size_t cap) {
    if (val < 0) {
        if (cap < 2) return;
        out[0] = '-';
        u64_to_str((uint64_t)(-(int64_t)val), out + 1, cap - 1);
    } else {
        u64_to_str((uint64_t)val, out, cap);
    }
}

static int64_t now_ms(void) {
    struct linux_timespec ts = { 0, 0 };
    if (sys_clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void write_str(const char *s) {
    sys_write(STDOUT_FD, s, ustrlen(s));
}

static void write_n(const char *s, size_t n) {
    if (n > 0) {
        sys_write(STDOUT_FD, s, n);
    }
}

static void refresh_cwd(void) {
    if (!sys_getcwd(g_cwd, sizeof(g_cwd))) {
        str_copy(g_cwd, "/", sizeof(g_cwd));
    }
}

/* ---------- Environment table ---------- */

static int env_find(const char *name, size_t nlen) {
    for (int i = 0; i < g_env_count; i++) {
        if (ustrncmp(g_env[i].kv, name, nlen) == 0 && g_env[i].kv[nlen] == '=') {
            return i;
        }
    }
    return -1;
}

static const char *env_get_n(const char *name, size_t nlen) {
    int idx = env_find(name, nlen);
    if (idx < 0) return (const char *)0;
    return g_env[idx].kv + nlen + 1;
}

static const char *env_get(const char *name) {
    return env_get_n(name, ustrlen(name));
}

static void env_set(const char *name, const char *val) {
    size_t nlen = ustrlen(name);
    if (nlen == 0) return;
    int idx = env_find(name, nlen);
    if (idx < 0) {
        if (g_env_count >= MAX_ENV) return;
        idx = g_env_count++;
    }
    char *dst = g_env[idx].kv;
    size_t pos = 0;
    for (size_t i = 0; i < nlen && pos + 2 < MAX_ENV_LEN; i++) {
        dst[pos++] = name[i];
    }
    dst[pos++] = '=';
    for (size_t i = 0; val[i] && pos + 1 < MAX_ENV_LEN; i++) {
        dst[pos++] = val[i];
    }
    dst[pos] = '\0';
}

static void env_set_kv(const char *kv) {
    const char *eq = ustrchr(kv, '=');
    if (!eq || eq == kv) return;
    char name[64];
    size_t nlen = (size_t)(eq - kv);
    if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
    umemcpy(name, kv, nlen);
    name[nlen] = '\0';
    env_set(name, eq + 1);
}

static void env_unset(const char *name) {
    int idx = env_find(name, ustrlen(name));
    if (idx < 0) return;
    for (int i = idx; i + 1 < g_env_count; i++) {
        g_env[i] = g_env[i + 1];
    }
    g_env_count--;
}

static char **env_build_envp(void) {
    for (int i = 0; i < g_env_count; i++) {
        g_envp[i] = g_env[i].kv;
    }
    g_envp[g_env_count] = (char *)0;
    return g_envp;
}

static void env_init(char **envp) {
    g_env_count = 0;
    if (envp) {
        for (int i = 0; envp[i] && g_env_count < MAX_ENV; i++) {
            env_set_kv(envp[i]);
        }
    }
    if (!env_get("PATH"))  env_set("PATH", "/bin");
    if (!env_get("HOME"))  env_set("HOME", "/tmp");
    if (!env_get("TERM"))  env_set("TERM", "xterm-256color");
    env_set("SHELL", "/bin/binary");
}

/* ---------- Alias table ---------- */

static const char *alias_get(const char *name) {
    for (int i = 0; i < g_alias_count; i++) {
        if (ustrcmp(g_aliases[i].name, name) == 0) {
            return g_aliases[i].value;
        }
    }
    return (const char *)0;
}

static void alias_set(const char *name, const char *val) {
    if (!name[0]) return;
    for (int i = 0; i < g_alias_count; i++) {
        if (ustrcmp(g_aliases[i].name, name) == 0) {
            str_copy(g_aliases[i].value, val, sizeof(g_aliases[i].value));
            return;
        }
    }
    if (g_alias_count >= MAX_ALIASES) return;
    str_copy(g_aliases[g_alias_count].name, name, sizeof(g_aliases[g_alias_count].name));
    str_copy(g_aliases[g_alias_count].value, val, sizeof(g_aliases[g_alias_count].value));
    g_alias_count++;
}

static void alias_init(void) {
    g_alias_count = 0;
    alias_set("ll", "ls");
    alias_set("cls", "clear");
}

/* ---------- Command lookup & highlighting helpers ---------- */

static int is_builtin(const char *cmd) {
    for (int i = 0; i < NUM_BUILTINS; i++) {
        if (ustrcmp(g_builtins[i], cmd) == 0) {
            return 1;
        }
    }
    return 0;
}

static int resolve_cmd_path(const char *cmd, char *out, size_t cap) {
    if (!cmd || !cmd[0]) return 0;
    if (ustrchr(cmd, '/') != (const char *)0) {
        str_copy(out, cmd, cap);
        return (sys_faccessat(AT_FDCWD, out) == 0);
    }

    const char *path_env = env_get("PATH");
    if (!path_env || !path_env[0]) path_env = "/bin";
    const char *p = path_env;
    while (*p) {
        char dir[128];
        size_t dlen = 0;
        while (*p && *p != ':') {
            if (dlen + 1 < sizeof(dir)) dir[dlen++] = *p;
            p++;
        }
        dir[dlen] = '\0';
        if (*p == ':') p++;
        if (dlen == 0) continue;

        str_copy(out, dir, cap);
        if (out[ustrlen(out) - 1] != '/') str_append(out, "/", cap);
        str_append(out, cmd, cap);
        if (sys_faccessat(AT_FDCWD, out) == 0) {
            return 1;
        }
    }
    str_copy(out, "/bin/", cap);
    str_append(out, cmd, cap);
    return 0;
}

static int command_exists(const char *cmd) {
    if (is_builtin(cmd) || alias_get(cmd)) {
        return 1;
    }
    char resolved[192];
    return resolve_cmd_path(cmd, resolved, sizeof(resolved));
}

static int is_assignment_token(const char *tok) {
    if (!is_alpha(tok[0])) return 0;
    for (size_t i = 1; tok[i]; i++) {
        if (tok[i] == '=') return 1;
        if (!is_alnum(tok[i])) return 0;
    }
    return 0;
}

/* ---------- History with /tmp/.binary_history persistence ---------- */

static void hist_add(const char *line) {
    while (*line && is_space(*line)) line++;
    if (!*line) return;
    if (g_hist_count > 0 && ustrcmp(g_history[g_hist_count - 1], line) == 0) {
        return;
    }
    if (g_hist_count < MAX_HISTORY) {
        str_copy(g_history[g_hist_count++], line, MAX_LINE);
    } else {
        for (int i = 0; i + 1 < MAX_HISTORY; i++) {
            str_copy(g_history[i], g_history[i + 1], MAX_LINE);
        }
        str_copy(g_history[MAX_HISTORY - 1], line, MAX_LINE);
    }
}

static void hist_load(void) {
    int fd = sys_openat(AT_FDCWD, HIST_PATH, O_RDONLY);
    if (fd < 0) return;

    char line[MAX_LINE];
    size_t len = 0;
    char ch = 0;
    while (sys_read(fd, &ch, 1) == 1) {
        if (ch == '\r') continue;
        if (ch == '\n') {
            line[len] = '\0';
            hist_add(line);
            len = 0;
        } else if (len + 1 < MAX_LINE) {
            line[len++] = ch;
        }
    }
    if (len > 0) {
        line[len] = '\0';
        hist_add(line);
    }
    sys_close(fd);
}

static void hist_save(void) {
    int fd = sys_openat(AT_FDCWD, HIST_PATH, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) return;
    for (int i = 0; i < g_hist_count; i++) {
        sys_write(fd, g_history[i], ustrlen(g_history[i]));
        sys_write(fd, "\n", 1);
    }
    sys_close(fd);
}

static const char *hist_suggest(const char *prefix, size_t plen) {
    if (plen == 0) return (const char *)0;
    for (int i = g_hist_count - 1; i >= 0; i--) {
        if (ustrncmp(g_history[i], prefix, plen) == 0 &&
            ustrlen(g_history[i]) > plen) {
            return g_history[i] + plen;
        }
    }
    return (const char *)0;
}

/* ---------- Terminal raw-mode & split-ESC-safe key reader ---------- */

static void term_raw_on(void) {
    if (!g_is_tty) return;
    struct linux_termios raw = g_orig_tios;
    raw.c_iflag &= ~(TTY_ICRNL);
    raw.c_oflag |= (TTY_OPOST | TTY_ONLCR);
    raw.c_lflag &= ~(TTY_ICANON | TTY_ECHO | TTY_ISIG);
    raw.c_cc[TTY_VMIN] = 1;
    raw.c_cc[TTY_VTIME] = 0;
    sys_ioctl(STDIN_FD, TCSETS, &raw);
}

static void term_raw_off(void) {
    if (!g_is_tty) return;
    sys_ioctl(STDIN_FD, TCSETS, &g_orig_tios);
}

static int read_byte_timeout(char *out, int64_t ms) {
    struct linux_pollfd pfd = { .fd = STDIN_FD, .events = POLLIN, .revents = 0 };
    struct linux_timespec tmo = { .tv_sec = ms / 1000LL, .tv_nsec = (ms % 1000LL) * 1000000LL };
    int rc = sys_ppoll(&pfd, 1, &tmo, (void *)0);
    if (rc <= 0 || !(pfd.revents & POLLIN)) {
        return 0;
    }
    return (sys_read(STDIN_FD, out, 1) == 1) ? 1 : 0;
}

static int read_key(char *ch_out) {
    char c = 0;
    ssize_t n = sys_read(STDIN_FD, &c, 1);
    if (n <= 0) {
        return KEY_EOF;
    }

    if (c == '\r' || c == '\n') return KEY_ENTER;
    if (c == 0x7f || c == '\b') return KEY_BACKSPACE;
    if (c == '\t')              return KEY_TAB;
    if (c == 0x01)              return KEY_CTRL_A;
    if (c == 0x03)              return KEY_CTRL_C;
    if (c == 0x04)              return KEY_CTRL_D;
    if (c == 0x05)              return KEY_CTRL_E;
    if (c == 0x06)              return KEY_CTRL_F;
    if (c == 0x0b)              return KEY_CTRL_K;
    if (c == 0x0c)              return KEY_CTRL_L;
    if (c == 0x15)              return KEY_CTRL_U;
    if (c == 0x17)              return KEY_CTRL_W;

    if (c == 0x1b) {
        char seq[4] = { 0 };
        if (!read_byte_timeout(&seq[0], 50)) {
            return KEY_ESC;
        }
        if (seq[0] == '[' || seq[0] == 'O') {
            if (!read_byte_timeout(&seq[1], 50)) {
                return KEY_ESC;
            }
            if (seq[1] == 'A') return KEY_UP;
            if (seq[1] == 'B') return KEY_DOWN;
            if (seq[1] == 'C') return KEY_RIGHT;
            if (seq[1] == 'D') return KEY_LEFT;
            if (seq[1] == 'H') return KEY_HOME;
            if (seq[1] == 'F') return KEY_END;
            if (seq[1] >= '0' && seq[1] <= '9') {
                read_byte_timeout(&seq[2], 50);
                if (seq[1] == '3' && seq[2] == '~') return KEY_DELETE;
                if ((seq[1] == '1' || seq[1] == '7') && seq[2] == '~') return KEY_HOME;
                if ((seq[1] == '4' || seq[1] == '8') && seq[2] == '~') return KEY_END;
            }
        }
        return KEY_NONE;
    }

    if ((unsigned char)c >= 0x20 && (unsigned char)c < 0x7f) {
        *ch_out = c;
        return (int)(unsigned char)c;
    }
    return KEY_NONE;
}

/* ---------- Fish-style real-time syntax highlighter ---------- */

static void render_prompt(void) {
    refresh_cwd();
    write_str("\x1b[1;36mbinary\x1b[0m ");
    write_str("\x1b[1;34m");
    write_str(g_cwd);
    write_str("\x1b[0m ");

    if (g_last_status == 0) {
        write_str("\x1b[1;32mOK\x1b[0m");
    } else {
        char stbuf[16];
        i32_to_str(g_last_status, stbuf, sizeof(stbuf));
        write_str("\x1b[1;31mERR ");
        write_str(stbuf);
        write_str("\x1b[0m");
    }

    if (g_last_ms >= 10) {
        char msbuf[24];
        u64_to_str((uint64_t)g_last_ms, msbuf, sizeof(msbuf));
        write_str(" \x1b[90m(");
        write_str(msbuf);
        write_str("ms)\x1b[0m");
    }

    write_str(" \x1b[1;35m>\x1b[0m ");
}

static void render_highlighted_line(const char *line, size_t len) {
    size_t i = 0;
    int expect_cmd = 1;

    while (i < len) {
        if (is_space(line[i])) {
            size_t s = i;
            while (i < len && is_space(line[i])) i++;
            write_n(line + s, i - s);
            continue;
        }

        if (is_op_char(line[i])) {
            size_t s = i;
            char c = line[i++];
            if (i < len && ((c == '|' && line[i] == '|') ||
                            (c == '&' && line[i] == '&') ||
                            (c == '>' && line[i] == '>'))) {
                i++;
            }
            write_str("\x1b[1;35m");
            write_n(line + s, i - s);
            write_str("\x1b[0m");
            if (c == '|' || c == '&' || c == ';') {
                expect_cmd = 1;
            }
            continue;
        }

        if (line[i] == '\'' || line[i] == '"') {
            char q = line[i];
            size_t s = i++;
            while (i < len && line[i] != q) {
                if (q == '"' && line[i] == '$') {
                    if (i > s) {
                        write_str("\x1b[33m");
                        write_n(line + s, i - s);
                    }
                    size_t vs = i++;
                    if (i < len && line[i] == '?') {
                        i++;
                    } else {
                        while (i < len && is_alnum(line[i])) i++;
                    }
                    write_str("\x1b[36m");
                    write_n(line + vs, i - vs);
                    s = i;
                    continue;
                }
                i++;
            }
            if (i < len && line[i] == q) i++;
            write_str("\x1b[33m");
            write_n(line + s, i - s);
            write_str("\x1b[0m");
            expect_cmd = 0;
            continue;
        }

        /* Regular word */
        size_t s = i;
        while (i < len && !is_space(line[i]) && !is_op_char(line[i]) &&
               line[i] != '\'' && line[i] != '"') {
            i++;
        }
        size_t wlen = i - s;
        char word[MAX_LINE];
        if (wlen >= sizeof(word)) wlen = sizeof(word) - 1;
        umemcpy(word, line + s, wlen);
        word[wlen] = '\0';

        if (expect_cmd) {
            if (is_assignment_token(word)) {
                write_str("\x1b[36m");
                write_n(line + s, i - s);
                write_str("\x1b[0m");
                /* Keep expect_cmd = 1 so `FOO=1 echo hi` highlights echo */
            } else {
                if (command_exists(word)) {
                    write_str("\x1b[1;32m");
                } else {
                    write_str("\x1b[1;31m");
                }
                write_n(line + s, i - s);
                write_str("\x1b[0m");
                expect_cmd = 0;
            }
        } else if (word[0] == '$') {
            write_str("\x1b[36m");
            write_n(line + s, i - s);
            write_str("\x1b[0m");
        } else if (word[0] == '-' && wlen > 1) {
            write_str("\x1b[96m");
            write_n(line + s, i - s);
            write_str("\x1b[0m");
        } else if (sys_faccessat(AT_FDCWD, word) == 0) {
            write_str("\x1b[4m");
            write_n(line + s, i - s);
            write_str("\x1b[0m");
        } else {
            write_n(line + s, i - s);
        }
    }
}

static void redraw_line(const char *line, size_t len, size_t cursor) {
    write_str("\r\x1b[2K");
    render_prompt();
    render_highlighted_line(line, len);

    const char *ghost = hist_suggest(line, len);
    size_t ghost_len = 0;
    if (ghost) {
        ghost_len = ustrlen(ghost);
        write_str("\x1b[90m");
        write_str(ghost);
        write_str("\x1b[0m");
    }

    size_t back = (len - cursor) + ghost_len;
    if (back > 0) {
        char num[16];
        u64_to_str((uint64_t)back, num, sizeof(num));
        write_str("\x1b[");
        write_str(num);
        write_str("D");
    }
}

/* ---------- Smart Tab completion ---------- */

static void add_compl(int *count, const char *name, int is_dir) {
    if (*count >= MAX_COMPL) return;
    for (int i = 0; i < *count; i++) {
        if (ustrcmp(g_compl[i].name, name) == 0) {
            return;
        }
    }
    str_copy(g_compl[*count].name, name, sizeof(g_compl[*count].name));
    g_compl[*count].is_dir = is_dir;
    (*count)++;
}

static void collect_dir_matches(const char *dir, const char *prefix, int *count) {
    size_t plen = ustrlen(prefix);
    int fd = sys_openat(AT_FDCWD, dir, O_RDONLY);
    if (fd < 0) return;

    ssize_t n;
    while ((n = sys_getdents64(fd, g_dir_buf, sizeof(g_dir_buf))) > 0) {
        size_t off = 0;
        while (off < (size_t)n) {
            struct linux_dirent64 *ent = (struct linux_dirent64 *)(g_dir_buf + off);
            if (ent->d_reclen == 0) break;
            const char *name = ent->d_name;
            if (ustrcmp(name, ".") != 0 && ustrcmp(name, "..") != 0 &&
                ustrncmp(name, prefix, plen) == 0) {
                add_compl(count, name, ent->d_type == DT_DIR);
            }
            off += ent->d_reclen;
        }
    }
    sys_close(fd);
}

static int try_complete(char *line, size_t *len_io, size_t *cursor_io) {
    size_t cursor = *cursor_io;
    size_t wstart = cursor;
    while (wstart > 0 && !is_space(line[wstart - 1]) && !is_op_char(line[wstart - 1])) {
        wstart--;
    }

    size_t prev = wstart;
    while (prev > 0 && is_space(line[prev - 1])) prev--;
    int is_cmd = (prev == 0 || line[prev - 1] == '|' ||
                  line[prev - 1] == ';' || line[prev - 1] == '&');

    char word[128];
    size_t wlen = cursor - wstart;
    if (wlen >= sizeof(word)) wlen = sizeof(word) - 1;
    umemcpy(word, line + wstart, wlen);
    word[wlen] = '\0';

    int nmatch = 0;
    const char *insert_prefix = "";
    char dir_part[128];
    dir_part[0] = '\0';

    if (is_cmd && ustrchr(word, '/') == (const char *)0) {
        for (int i = 0; i < NUM_BUILTINS; i++) {
            if (ustrncmp(g_builtins[i], word, wlen) == 0) {
                add_compl(&nmatch, g_builtins[i], 0);
            }
        }
        for (int i = 0; i < g_alias_count; i++) {
            if (ustrncmp(g_aliases[i].name, word, wlen) == 0) {
                add_compl(&nmatch, g_aliases[i].name, 0);
            }
        }
        collect_dir_matches("/bin", word, &nmatch);
    } else {
        const char *slash = (const char *)0;
        for (size_t i = 0; word[i]; i++) {
            if (word[i] == '/') slash = word + i;
        }
        if (slash) {
            size_t dlen = (size_t)(slash - word + 1);
            if (dlen >= sizeof(dir_part)) dlen = sizeof(dir_part) - 1;
            umemcpy(dir_part, word, dlen);
            dir_part[dlen] = '\0';
            insert_prefix = dir_part;
            char lookup_dir[128];
            str_copy(lookup_dir, dir_part, sizeof(lookup_dir));
            if (dlen > 1 && lookup_dir[dlen - 1] == '/') lookup_dir[dlen - 1] = '\0';
            collect_dir_matches(lookup_dir, slash + 1, &nmatch);
        } else {
            collect_dir_matches(".", word, &nmatch);
        }
    }

    if (nmatch == 0) return 0;

    char base_word[128];
    if (insert_prefix[0]) {
        str_copy(base_word, word + ustrlen(insert_prefix), sizeof(base_word));
    } else {
        str_copy(base_word, word, sizeof(base_word));
    }

    /* Compute longest common prefix across all matches */
    size_t lcp = ustrlen(g_compl[0].name);
    for (int i = 1; i < nmatch; i++) {
        size_t j = 0;
        while (j < lcp && g_compl[0].name[j] == g_compl[i].name[j]) j++;
        lcp = j;
    }

    size_t blen = ustrlen(base_word);
    if (lcp > blen || nmatch == 1) {
        char ins[128];
        size_t copy_n = lcp - blen;
        if (copy_n + 2 >= sizeof(ins)) copy_n = sizeof(ins) - 2;
        umemcpy(ins, g_compl[0].name + blen, copy_n);
        size_t ilen = copy_n;
        if (nmatch == 1) {
            ins[ilen++] = g_compl[0].is_dir ? '/' : ' ';
        }
        ins[ilen] = '\0';

        if (*len_io + ilen < MAX_LINE) {
            size_t tail = *len_io - cursor;
            for (size_t i = tail; i > 0; i--) {
                line[cursor + ilen + i - 1] = line[cursor + i - 1];
            }
            umemcpy(line + cursor, ins, ilen);
            *len_io += ilen;
            *cursor_io += ilen;
            line[*len_io] = '\0';
        }
        return 1;
    }

    /* Multiple ambiguous candidates: display colored list */
    write_str("\r\n");
    for (int i = 0; i < nmatch; i++) {
        if (g_compl[i].is_dir) {
            write_str("\x1b[1;34m");
            write_str(g_compl[i].name);
            write_str("/\x1b[0m  ");
        } else {
            write_str("\x1b[32m");
            write_str(g_compl[i].name);
            write_str("\x1b[0m  ");
        }
    }
    write_str("\r\n");
    return 1;
}

/* ---------- Interactive raw-mode editor ---------- */

static int edit_line_interactive(char *buf, size_t max_len) {
    size_t len = 0;
    size_t cursor = 0;
    int hist_idx = g_hist_count;
    buf[0] = '\0';
    g_saved_draft[0] = '\0';

    term_raw_on();
    redraw_line(buf, len, cursor);

    for (;;) {
        char ch = 0;
        int key = read_key(&ch);

        if (key == KEY_EOF) {
            term_raw_off();
            return -1;
        }
        if (key == KEY_ENTER) {
            write_str("\r\n");
            term_raw_off();
            buf[len] = '\0';
            return (int)len;
        }
        if (key == KEY_CTRL_C) {
            write_str("^C\r\n");
            g_last_status = 130;
            g_last_ms = 0;
            term_raw_off();
            buf[0] = '\0';
            return 0;
        }
        if (key == KEY_CTRL_D) {
            if (len == 0) {
                write_str("\r\n");
                term_raw_off();
                return -1;
            }
            if (cursor < len) {
                for (size_t i = cursor; i < len; i++) buf[i] = buf[i + 1];
                len--;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_BACKSPACE) {
            if (cursor > 0) {
                for (size_t i = cursor - 1; i < len; i++) buf[i] = buf[i + 1];
                cursor--;
                len--;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_DELETE) {
            if (cursor < len) {
                for (size_t i = cursor; i < len; i++) buf[i] = buf[i + 1];
                len--;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_LEFT) {
            if (cursor > 0) {
                cursor--;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_RIGHT || key == KEY_CTRL_F) {
            if (cursor < len) {
                cursor++;
                redraw_line(buf, len, cursor);
            } else {
                const char *ghost = hist_suggest(buf, len);
                if (ghost) {
                    size_t glen = ustrlen(ghost);
                    if (len + glen < max_len) {
                        umemcpy(buf + len, ghost, glen);
                        len += glen;
                        cursor = len;
                        buf[len] = '\0';
                        redraw_line(buf, len, cursor);
                    }
                }
            }
            continue;
        }
        if (key == KEY_HOME || key == KEY_CTRL_A) {
            cursor = 0;
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key == KEY_END || key == KEY_CTRL_E) {
            const char *ghost = hist_suggest(buf, len);
            if (cursor == len && ghost) {
                size_t glen = ustrlen(ghost);
                if (len + glen < max_len) {
                    umemcpy(buf + len, ghost, glen);
                    len += glen;
                    buf[len] = '\0';
                }
            }
            cursor = len;
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key == KEY_CTRL_U) {
            size_t tail = len - cursor;
            for (size_t i = 0; i < tail; i++) buf[i] = buf[cursor + i];
            len = tail;
            cursor = 0;
            buf[len] = '\0';
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key == KEY_CTRL_K) {
            len = cursor;
            buf[len] = '\0';
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key == KEY_CTRL_W) {
            size_t old_cur = cursor;
            while (cursor > 0 && is_space(buf[cursor - 1])) cursor--;
            while (cursor > 0 && !is_space(buf[cursor - 1])) cursor--;
            size_t del = old_cur - cursor;
            if (del > 0) {
                for (size_t i = cursor; i + del <= len; i++) {
                    buf[i] = buf[i + del];
                }
                len -= del;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_CTRL_L) {
            write_str("\x1b[H\x1b[2J");
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key == KEY_UP) {
            if (hist_idx > 0) {
                if (hist_idx == g_hist_count) {
                    str_copy(g_saved_draft, buf, sizeof(g_saved_draft));
                }
                hist_idx--;
                str_copy(buf, g_history[hist_idx], max_len);
                len = ustrlen(buf);
                cursor = len;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_DOWN) {
            if (hist_idx < g_hist_count) {
                hist_idx++;
                if (hist_idx == g_hist_count) {
                    str_copy(buf, g_saved_draft, max_len);
                } else {
                    str_copy(buf, g_history[hist_idx], max_len);
                }
                len = ustrlen(buf);
                cursor = len;
                redraw_line(buf, len, cursor);
            }
            continue;
        }
        if (key == KEY_TAB) {
            try_complete(buf, &len, &cursor);
            redraw_line(buf, len, cursor);
            continue;
        }
        if (key >= 0x20 && key < 0x7f) {
            if (len + 1 < max_len) {
                for (size_t i = len; i > cursor; i--) {
                    buf[i] = buf[i - 1];
                }
                buf[cursor++] = ch;
                len++;
                buf[len] = '\0';
                redraw_line(buf, len, cursor);
            }
        }
    }
}

static int read_line_plain(char *buf, size_t max_len) {
    size_t len = 0;
    for (;;) {
        char ch = 0;
        ssize_t n = sys_read(STDIN_FD, &ch, 1);
        if (n <= 0) {
            if (len == 0) return -1;
            break;
        }
        if (ch == '\r' || ch == '\n') break;
        if (len + 1 < max_len) buf[len++] = ch;
    }
    buf[len] = '\0';
    return (int)len;
}

/* ---------- Lexer, expansion, and execution engine ---------- */

static char *pool_alloc(size_t needed) {
    if (g_tok_pos + needed >= sizeof(g_tok_pool)) {
        return (char *)0;
    }
    char *p = g_tok_pool + g_tok_pos;
    g_tok_pos += needed;
    return p;
}

static int next_expanded_token(const char **cursor, char *out, size_t cap, int *was_op) {
    const char *p = *cursor;
    while (*p && is_space(*p)) p++;
    if (!*p) {
        *cursor = p;
        return 0;
    }

    if (is_op_char(*p)) {
        *was_op = 1;
        size_t o = 0;
        char c = *p++;
        out[o++] = c;
        if ((c == '<' || c == '>') && *p == c && o + 1 < cap) {
            out[o++] = *p++;
        }
        out[o] = '\0';
        *cursor = p;
        return 1;
    }

    *was_op = 0;
    size_t o = 0;
    int in_single = 0;
    int in_double = 0;

    while (*p) {
        if (!in_single && !in_double && (is_space(*p) || is_op_char(*p))) {
            break;
        }
        if (*p == '\'' && !in_double) {
            in_single = !in_single;
            p++;
            continue;
        }
        if (*p == '"' && !in_single) {
            in_double = !in_double;
            p++;
            continue;
        }
        if (*p == '\\' && !in_single && p[1] != '\0') {
            p++;
            if (o + 1 < cap) out[o++] = *p;
            p++;
            continue;
        }
        if (*p == '$' && !in_single) {
            p++;
            if (*p == '?') {
                p++;
                char st[16];
                i32_to_str(g_last_status, st, sizeof(st));
                for (size_t k = 0; st[k] && o + 1 < cap; k++) out[o++] = st[k];
                continue;
            }
            if (is_alpha(*p)) {
                const char *vs = p;
                while (is_alnum(*p)) p++;
                const char *val = env_get_n(vs, (size_t)(p - vs));
                if (val) {
                    for (size_t k = 0; val[k] && o + 1 < cap; k++) out[o++] = val[k];
                }
                continue;
            }
            if (o + 1 < cap) out[o++] = '$';
            continue;
        }
        if (o + 1 < cap) out[o++] = *p;
        p++;
    }
    out[o] = '\0';
    *cursor = p;
    return 1;
}

static char *dup_to_pool(const char *s) {
    size_t n = ustrlen(s) + 1;
    char *d = pool_alloc(n);
    if (!d) return (char *)0;
    umemcpy(d, s, n);
    return d;
}

static int parse_stage(const char *seg, struct cmd_stage *st, int allow_alias) {
    umemset(st, 0, sizeof(*st));
    const char *cur = seg;
    char tok[MAX_LINE];
    int was_op = 0;

    while (next_expanded_token(&cur, tok, sizeof(tok), &was_op)) {
        if (was_op) {
            if (ustrcmp(tok, "<") == 0) {
                char fn[MAX_LINE];
                int fop = 0;
                if (!next_expanded_token(&cur, fn, sizeof(fn), &fop) || fop) {
                    uputs("binary: syntax error near '<'\n");
                    return -1;
                }
                st->in_file = dup_to_pool(fn);
            } else if (ustrcmp(tok, ">") == 0 || ustrcmp(tok, ">>") == 0) {
                int app = (tok[1] == '>');
                char fn[MAX_LINE];
                int fop = 0;
                if (!next_expanded_token(&cur, fn, sizeof(fn), &fop) || fop) {
                    uputs("binary: syntax error near '>'\n");
                    return -1;
                }
                st->out_file = dup_to_pool(fn);
                st->out_append = app;
            }
            continue;
        }

        if (st->argc == 0 && is_assignment_token(tok)) {
            if (st->nassign < MAX_ASSIGN) {
                st->assigns[st->nassign++] = dup_to_pool(tok);
            }
            continue;
        }

        if (st->argc == 0 && allow_alias) {
            const char *al = alias_get(tok);
            if (al) {
                const char *ac = al;
                char atok[128];
                int aop = 0;
                while (next_expanded_token(&ac, atok, sizeof(atok), &aop) &&
                       !aop && st->argc + 1 < MAX_ARGS) {
                    st->argv[st->argc++] = dup_to_pool(atok);
                }
                continue;
            }
        }

        if (st->argc + 1 < MAX_ARGS) {
            st->argv[st->argc++] = dup_to_pool(tok);
        }
    }
    st->argv[st->argc] = (char *)0;
    return 0;
}

static int split_pipeline(const char *cmd, struct cmd_stage stages[], int max_stages) {
    int count = 0;
    const char *p = cmd;
    int in_s = 0, in_d = 0;
    size_t slen = 0;

    g_tok_pos = 0;
    for (;;) {
        char c = *p;
        if (c == '\'' && !in_d) in_s = !in_s;
        else if (c == '"' && !in_s) in_d = !in_d;

        if ((c == '|' && !in_s && !in_d) || c == '\0') {
            if (count >= max_stages) break;
            g_stage_mem[count][slen] = '\0';
            if (parse_stage(g_stage_mem[count], &stages[count], 1) != 0) {
                return -1;
            }
            if (stages[count].argc > 0 || stages[count].nassign > 0) {
                count++;
            }
            slen = 0;
            if (c == '\0') break;
            p++;
            continue;
        }
        if (count < max_stages && slen + 1 < MAX_LINE) {
            g_stage_mem[count][slen++] = c;
        }
        p++;
    }
    return count;
}

static int run_builtin(struct cmd_stage *st, int *should_exit) {
    const char *cmd = st->argv[0];
    *should_exit = 0;

    if (ustrcmp(cmd, "exit") == 0) {
        *should_exit = 1;
        return g_last_status;
    }
    if (ustrcmp(cmd, "true") == 0) return 0;
    if (ustrcmp(cmd, "false") == 0) return 1;
    if (ustrcmp(cmd, "status") == 0) {
        uprintf("%d\n", g_last_status);
        return 0;
    }
    if (ustrcmp(cmd, "pwd") == 0) {
        refresh_cwd();
        uprintf("%s\n", g_cwd);
        return 0;
    }
    if (ustrcmp(cmd, "cd") == 0) {
        const char *target = (st->argc > 1) ? st->argv[1] : env_get("HOME");
        if (!target || !target[0]) target = "/";
        if (ustrcmp(target, "-") == 0) {
            if (!g_oldpwd[0]) {
                uputs("binary: cd: OLDPWD not set\n");
                return 1;
            }
            target = g_oldpwd;
            uprintf("%s\n", target);
        }
        char prev[256];
        refresh_cwd();
        str_copy(prev, g_cwd, sizeof(prev));
        if (sys_chdir(target) != 0) {
            uprintf("binary: cd: cannot change directory to '%s'\n", target);
            return 1;
        }
        str_copy(g_oldpwd, prev, sizeof(g_oldpwd));
        refresh_cwd();
        env_set("PWD", g_cwd);
        env_set("OLDPWD", g_oldpwd);
        return 0;
    }
    if (ustrcmp(cmd, "export") == 0) {
        if (st->argc < 2) {
            for (int i = 0; i < g_env_count; i++) {
                uprintf("export %s\n", g_env[i].kv);
            }
            return 0;
        }
        for (int i = 1; i < st->argc; i++) {
            if (ustrchr(st->argv[i], '=')) {
                env_set_kv(st->argv[i]);
            }
        }
        return 0;
    }
    if (ustrcmp(cmd, "unset") == 0) {
        for (int i = 1; i < st->argc; i++) env_unset(st->argv[i]);
        return 0;
    }
    if (ustrcmp(cmd, "env") == 0) {
        for (int i = 0; i < g_env_count; i++) {
            uprintf("%s\n", g_env[i].kv);
        }
        return 0;
    }
    if (ustrcmp(cmd, "alias") == 0) {
        if (st->argc < 2) {
            for (int i = 0; i < g_alias_count; i++) {
                uprintf("alias %s='%s'\n", g_aliases[i].name, g_aliases[i].value);
            }
            return 0;
        }
        for (int i = 1; i < st->argc; i++) {
            const char *eq = ustrchr(st->argv[i], '=');
            if (eq) {
                char name[32];
                size_t nlen = (size_t)(eq - st->argv[i]);
                if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
                umemcpy(name, st->argv[i], nlen);
                name[nlen] = '\0';
                alias_set(name, eq + 1);
            } else {
                const char *v = alias_get(st->argv[i]);
                if (v) uprintf("alias %s='%s'\n", st->argv[i], v);
            }
        }
        return 0;
    }
    if (ustrcmp(cmd, "history") == 0) {
        for (int i = 0; i < g_hist_count; i++) {
            uprintf("%d  %s\n", i + 1, g_history[i]);
        }
        return 0;
    }
    if (ustrcmp(cmd, "clear") == 0) {
        write_str("\x1b[H\x1b[2J");
        return 0;
    }
    if (ustrcmp(cmd, "help") == 0) {
        uputs("\x1b[1;36mbinary\x1b[0m - MyOS self-built SOTA shell (RISC-V 64)\n");
        uputs("Features: syntax highlighting, ghost autosuggestions, Tab completion,\n");
        uputs("          history (/tmp/.binary_history), pipes (|), chains (;,&&,||),\n");
        uputs("          redirections (<, >, >>), quotes, $VAR/$?, POSIX job control.\n");
        uputs("Builtins: cd [dir|-], pwd, export, unset, env, alias, history,\n");
        uputs("          clear, status, true, false, help, exit.\n");
        return 0;
    }
    return 127;
}

static int run_pipeline(struct cmd_stage stages[], int nstages, int *should_exit) {
    /* Standalone variable assignment(s) with no command */
    if (nstages == 1 && stages[0].argc == 0 && stages[0].nassign > 0) {
        for (int i = 0; i < stages[0].nassign; i++) {
            env_set_kv(stages[0].assigns[i]);
        }
        return 0;
    }

    /* Single builtin without redirections runs in parent process */
    if (nstages == 1 && !stages[0].in_file && !stages[0].out_file &&
        stages[0].argc > 0 && is_builtin(stages[0].argv[0])) {
        return run_builtin(&stages[0], should_exit);
    }

    int pipes[MAX_STAGES - 1][2];
    int pids[MAX_STAGES];
    int pgid = 0;

    for (int i = 0; i < nstages - 1; i++) {
        if (sys_pipe2(pipes[i], 0) != 0) {
            uputs("binary: pipe2 failed\n");
            for (int j = 0; j < i; j++) {
                sys_close(pipes[j][0]);
                sys_close(pipes[j][1]);
            }
            return 1;
        }
    }

    for (int i = 0; i < nstages; i++) {
        int pid = sys_fork();
        if (pid < 0) {
            uputs("binary: fork failed\n");
            pids[i] = -1;
            continue;
        }
        if (pid == 0) {
            int mypid = sys_getpid();
            int target_pgid = (pgid == 0) ? mypid : pgid;
            sys_setpgid(0, target_pgid);
            sys_sigaction(SIGINT, SIG_DFL);

            for (int a = 0; a < stages[i].nassign; a++) {
                env_set_kv(stages[i].assigns[a]);
            }

            if (i > 0) sys_dup3(pipes[i - 1][0], STDIN_FD, 0);
            if (i < nstages - 1) sys_dup3(pipes[i][1], STDOUT_FD, 0);
            for (int j = 0; j < nstages - 1; j++) {
                sys_close(pipes[j][0]);
                sys_close(pipes[j][1]);
            }

            if (stages[i].in_file) {
                int fd = sys_openat(AT_FDCWD, stages[i].in_file, O_RDONLY);
                if (fd < 0) {
                    uprintf("binary: cannot open '%s'\n", stages[i].in_file);
                    sys_exit(1);
                }
                sys_dup3(fd, STDIN_FD, 0);
                sys_close(fd);
            }
            if (stages[i].out_file) {
                uint32_t oflags = O_WRONLY | O_CREAT |
                                  (stages[i].out_append ? O_APPEND : O_TRUNC);
                int fd = sys_openat(AT_FDCWD, stages[i].out_file, oflags);
                if (fd < 0) {
                    uprintf("binary: cannot write '%s'\n", stages[i].out_file);
                    sys_exit(1);
                }
                sys_dup3(fd, STDOUT_FD, 0);
                sys_close(fd);
            }

            if (stages[i].argc == 0) sys_exit(0);
            if (is_builtin(stages[i].argv[0])) {
                int dummy = 0;
                sys_exit(run_builtin(&stages[i], &dummy));
            }

            char path[192];
            resolve_cmd_path(stages[i].argv[0], path, sizeof(path));
            sys_execve(path, stages[i].argv, env_build_envp());
            uprintf("binary: command not found: %s\n", stages[i].argv[0]);
            sys_exit(127);
        }

        pids[i] = pid;
        if (pgid == 0) pgid = pid;
        sys_setpgid(pid, pgid);
    }

    for (int j = 0; j < nstages - 1; j++) {
        sys_close(pipes[j][0]);
        sys_close(pipes[j][1]);
    }

    if (g_is_tty && pgid > 0) {
        sys_ioctl(STDIN_FD, TIOCSPGRP, &pgid);
    }

    int last_code = 0;
    for (int i = 0; i < nstages; i++) {
        if (pids[i] > 0) {
            int wstatus = 0;
            sys_wait4(pids[i], &wstatus, 0, (void *)0);
            last_code = WEXITSTATUS(wstatus);
        }
    }

    if (g_is_tty && g_shell_pgid > 0) {
        sys_ioctl(STDIN_FD, TIOCSPGRP, &g_shell_pgid);
    }
    return last_code;
}

static int exec_line(const char *line, int *should_exit) {
    const char *p = line;
    enum chain_op prev_op = CHAIN_NONE;
    int status = g_last_status;
    int64_t t0 = now_ms();

    while (*p) {
        while (*p && is_space(*p)) p++;
        if (!*p) break;

        char seg[MAX_LINE];
        size_t slen = 0;
        int in_s = 0, in_d = 0;
        enum chain_op next_op = CHAIN_NONE;

        while (*p) {
            char c = *p;
            if (c == '\'' && !in_d) in_s = !in_s;
            else if (c == '"' && !in_s) in_d = !in_d;

            if (!in_s && !in_d) {
                if (c == ';') {
                    next_op = CHAIN_SEMI;
                    p++;
                    break;
                }
                if (c == '&' && p[1] == '&') {
                    next_op = CHAIN_AND;
                    p += 2;
                    break;
                }
                if (c == '|' && p[1] == '|') {
                    next_op = CHAIN_OR;
                    p += 2;
                    break;
                }
            }
            if (slen + 1 < sizeof(seg)) seg[slen++] = c;
            p++;
        }
        seg[slen] = '\0';

        int run_it = 1;
        if (prev_op == CHAIN_AND && status != 0) run_it = 0;
        if (prev_op == CHAIN_OR && status == 0) run_it = 0;

        if (run_it) {
            struct cmd_stage stages[MAX_STAGES];
            int nstages = split_pipeline(seg, stages, MAX_STAGES);
            if (nstages > 0) {
                status = run_pipeline(stages, nstages, should_exit);
                g_last_status = status;
                if (*should_exit) {
                    break;
                }
            }
        }
        prev_op = next_op;
    }

    g_last_ms = now_ms() - t0;
    if (g_last_ms < 0) g_last_ms = 0;
    return status;
}

int main(int argc, char **argv, char **envp) {
    env_init(envp);
    alias_init();
    refresh_cwd();
    str_copy(g_oldpwd, "", sizeof(g_oldpwd));

    /* Non-interactive `-c "<script>"` mode */
    if (argc >= 3 && ustrcmp(argv[1], "-c") == 0) {
        int should_exit = 0;
        return exec_line(argv[2], &should_exit);
    }

    g_shell_pgid = sys_getpid();
    sys_setpgid(0, g_shell_pgid);
    sys_sigaction(SIGINT, SIG_IGN);

    g_is_tty = (sys_ioctl(STDIN_FD, TCGETS, &g_orig_tios) == 0);
    if (g_is_tty) {
        sys_ioctl(STDIN_FD, TIOCSPGRP, &g_shell_pgid);
    }

    hist_load();

    if (g_is_tty) {
        uputs("\x1b[1;36mbinary\x1b[0m shell \x1b[90m(MyOS self-built SOTA shell)\x1b[0m - type 'help' or 'exit'\n");
    }

    for (;;) {
        int n = g_is_tty ? edit_line_interactive(g_line_buf, sizeof(g_line_buf))
                         : read_line_plain(g_line_buf, sizeof(g_line_buf));
        if (n < 0) {
            break;
        }
        if (n == 0) {
            continue;
        }
        hist_add(g_line_buf);
        int should_exit = 0;
        exec_line(g_line_buf, &should_exit);
        if (should_exit) {
            break;
        }
    }

    hist_save();
    if (g_is_tty) {
        term_raw_off();
    }
    return g_last_status;
}
