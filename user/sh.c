#include "ulib.h"

#define MAX_LINE   256
#define MAX_STAGES 8
#define MAX_ARGS   16

struct cmd_stage {
    char *argv[MAX_ARGS];
    int argc;
    const char *in_file;
    const char *out_file;
};

static int read_line(char *buf, size_t max_len) {
    size_t len = 0;
    for (;;) {
        char ch = 0;
        ssize_t n = sys_read(STDIN_FD, &ch, 1);
        if (n <= 0) {
            if (len == 0) {
                return -1;
            }
            break;
        }
        if (ch == '\r' || ch == '\n') {
            uputs("\n");
            break;
        } else if (ch == 0x7f || ch == '\b') {
            if (len > 0) {
                len--;
                uputs("\b \b");
            }
        } else if (ch >= 0x20 && ch < 0x7f) {
            if (len + 1 < max_len) {
                buf[len++] = ch;
                sys_write(STDOUT_FD, &ch, 1);
            }
        }
    }
    buf[len] = '\0';
    return (int)len;
}

static char *next_tok(char **cursor) {
    char *p = *cursor;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '\0') {
        *cursor = p;
        return (char *)0;
    }
    char *start = p;
    while (*p && *p != ' ' && *p != '\t') {
        p++;
    }
    if (*p) {
        *p++ = '\0';
    }
    *cursor = p;
    return start;
}

static int parse_stage(char *segment, struct cmd_stage *st) {
    umemset(st, 0, sizeof(*st));
    char *cur = segment;
    char *tok;
    while ((tok = next_tok(&cur)) != (char *)0) {
        if (ustrcmp(tok, "<") == 0) {
            st->in_file = next_tok(&cur);
            if (!st->in_file) {
                uputs("sh: syntax error near '<'\n");
                return -1;
            }
        } else if (ustrcmp(tok, ">") == 0) {
            st->out_file = next_tok(&cur);
            if (!st->out_file) {
                uputs("sh: syntax error near '>'\n");
                return -1;
            }
        } else if (st->argc + 1 < MAX_ARGS) {
            st->argv[st->argc++] = tok;
        }
    }
    st->argv[st->argc] = (char *)0;
    return 0;
}

static int parse_pipeline(char *line, struct cmd_stage stages[], int max_stages) {
    int count = 0;
    char *seg = line;
    char *p = line;

    while (count < max_stages) {
        if (*p == '|' || *p == '\0') {
            int last = (*p == '\0');
            *p = '\0';
            if (parse_stage(seg, &stages[count]) != 0) {
                return -1;
            }
            if (stages[count].argc > 0) {
                count++;
            }
            if (last) {
                break;
            }
            seg = p + 1;
        }
        p++;
    }
    return count;
}

static void build_exec_path(const char *cmd, char *out, size_t out_size) {
    if (ustrchr(cmd, '/') != (const char *)0) {
        size_t len = ustrlen(cmd);
        if (len >= out_size) len = out_size - 1;
        umemcpy(out, cmd, len);
        out[len] = '\0';
        return;
    }

    const char *prefix = "/bin/";
    size_t plen = ustrlen(prefix);
    size_t clen = ustrlen(cmd);
    if (plen + clen >= out_size) {
        clen = out_size - plen - 1;
    }
    umemcpy(out, prefix, plen);
    umemcpy(out + plen, cmd, clen);
    out[plen + clen] = '\0';
}

static void run_pipeline(struct cmd_stage stages[], int nstages) {
    int pipes[MAX_STAGES - 1][2];
    int pids[MAX_STAGES];

    for (int i = 0; i < nstages - 1; i++) {
        if (sys_pipe2(pipes[i], 0) != 0) {
            uputs("sh: pipe2 failed\n");
            for (int j = 0; j < i; j++) {
                sys_close(pipes[j][0]);
                sys_close(pipes[j][1]);
            }
            return;
        }
    }

    for (int i = 0; i < nstages; i++) {
        int pid = sys_fork();
        if (pid < 0) {
            uputs("sh: fork failed\n");
            pids[i] = -1;
            continue;
        }
        if (pid == 0) {
            /* Child restores default SIGINT behavior */
            sys_sigaction(SIGINT, SIG_DFL);

            if (i > 0) {
                sys_dup3(pipes[i - 1][0], STDIN_FD, 0);
            }
            if (i < nstages - 1) {
                sys_dup3(pipes[i][1], STDOUT_FD, 0);
            }
            for (int j = 0; j < nstages - 1; j++) {
                sys_close(pipes[j][0]);
                sys_close(pipes[j][1]);
            }

            if (stages[i].in_file) {
                int fd = sys_openat(AT_FDCWD, stages[i].in_file, O_RDONLY);
                if (fd < 0) {
                    uprintf("sh: cannot open '%s'\n", stages[i].in_file);
                    sys_exit(1);
                }
                sys_dup3(fd, STDIN_FD, 0);
                sys_close(fd);
            }
            if (stages[i].out_file) {
                int fd = sys_openat(AT_FDCWD, stages[i].out_file,
                                    O_WRONLY | O_CREAT | O_TRUNC);
                if (fd < 0) {
                    uprintf("sh: cannot create '%s'\n", stages[i].out_file);
                    sys_exit(1);
                }
                sys_dup3(fd, STDOUT_FD, 0);
                sys_close(fd);
            }

            char path[128];
            build_exec_path(stages[i].argv[0], path, sizeof(path));
            sys_execve(path, stages[i].argv, (char *const *)0);
            uprintf("sh: command not found: %s\n", stages[i].argv[0]);
            sys_exit(127);
        }
        pids[i] = pid;
    }

    /* Parent MUST close all pipe ends so readers observe EOF */
    for (int j = 0; j < nstages - 1; j++) {
        sys_close(pipes[j][0]);
        sys_close(pipes[j][1]);
    }

    for (int i = 0; i < nstages; i++) {
        if (pids[i] > 0) {
            int status = 0;
            sys_wait4(pids[i], &status, 0, (void *)0);
        }
    }
}

int main(void) {
    char line[MAX_LINE];
    char cwd[128];
    struct cmd_stage stages[MAX_STAGES];

    /* Shell ignores SIGINT itself so Ctrl-C doesn't kill the shell */
    sys_sigaction(SIGINT, SIG_IGN);

    uputs("MyOS Unix Shell (/bin/sh) - type 'help' or 'exit'\n");

    for (;;) {
        if (!sys_getcwd(cwd, sizeof(cwd))) {
            cwd[0] = '/';
            cwd[1] = '\0';
        }
        uprintf("myos:%s$ ", cwd);

        if (read_line(line, sizeof(line)) < 0) {
            break;
        }

        int nstages = parse_pipeline(line, stages, MAX_STAGES);
        if (nstages <= 0) {
            continue;
        }

        if (nstages == 1 && !stages[0].in_file && !stages[0].out_file) {
            const char *cmd = stages[0].argv[0];
            if (ustrcmp(cmd, "exit") == 0) {
                break;
            } else if (ustrcmp(cmd, "pwd") == 0) {
                if (sys_getcwd(cwd, sizeof(cwd))) {
                    uprintf("%s\n", cwd);
                }
                continue;
            } else if (ustrcmp(cmd, "cd") == 0) {
                const char *target = (stages[0].argc > 1) ? stages[0].argv[1] : "/";
                if (sys_chdir(target) != 0) {
                    uprintf("cd: cannot change directory to '%s'\n", target);
                }
                continue;
            } else if (ustrcmp(cmd, "help") == 0) {
                uputs("Builtins: cd [dir], pwd, exit, help\n");
                uputs("Supports: pipes (cmd1 | cmd2), redirection (< in, > out)\n");
                uputs("Programs: ls, cat, echo, wc, grep, hello, forktest, phase5test\n");
                continue;
            }
        }

        run_pipeline(stages, nstages);
    }

    return 0;
}
