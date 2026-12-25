#include "ulib.h"

static int parse_int(const char *s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

int main(int argc, char **argv) {
    int use_udp = 0;
    int listen_mode = 0;
    int port = 0;
    const char *host = (const char *)0;

    for (int i = 1; i < argc; i++) {
        if (ustrcmp(argv[i], "-u") == 0) {
            use_udp = 1;
        } else if (ustrcmp(argv[i], "-l") == 0) {
            listen_mode = 1;
        } else if (ustrcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = parse_int(argv[++i]);
        } else if (!host && !listen_mode) {
            host = argv[i];
        } else if (port == 0) {
            port = parse_int(argv[i]);
        }
    }

    if (port <= 0 || port > 65535 || (!listen_mode && !host)) {
        uputs("usage: nc [-u] <host> <port>  |  nc -l -p <port>\n");
        return 1;
    }

    int fd = sys_socket(AF_INET, use_udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (fd < 0) {
        uputs("nc: socket failed\n");
        return 1;
    }

    if (listen_mode) {
        struct sockaddr_in sin;
        umemset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port   = uhtons((uint16_t)port);
        sin.sin_addr   = 0;
        if (sys_bind(fd, &sin, sizeof(sin)) != 0) {
            uputs("nc: bind failed\n");
            sys_close(fd);
            return 1;
        }
        if (!use_udp) {
            if (sys_listen(fd, 4) != 0) {
                uputs("nc: listen failed\n");
                sys_close(fd);
                return 1;
            }
            struct sockaddr_in peer;
            uint32_t plen = sizeof(peer);
            int cfd = sys_accept(fd, &peer, &plen);
            sys_close(fd);
            if (cfd < 0) {
                uputs("nc: accept failed\n");
                return 1;
            }
            fd = cfd;
        }
    } else {
        uint32_t ip = 0;
        if (net_dns_resolve(host, 0, &ip) != 0) {
            uprintf("nc: cannot resolve '%s'\n", host);
            sys_close(fd);
            return 1;
        }
        struct sockaddr_in dst;
        umemset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port   = uhtons((uint16_t)port);
        dst.sin_addr   = ip;
        if (sys_connect(fd, &dst, sizeof(dst)) != 0) {
            uprintf("nc: connect to %s:%d failed\n", host, port);
            sys_close(fd);
            return 1;
        }
    }

    /* Multiplex STDIN_FD and socket fd using ppoll */
    int stdin_eof = 0;
    uint8_t buf[1024];

    for (;;) {
        struct linux_pollfd pfds[2];
        size_t nfds = 0;
        pfds[nfds].fd = fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        if (!stdin_eof) {
            pfds[nfds].fd = STDIN_FD;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        struct linux_timespec tmo = { 5, 0 };
        int pr = sys_ppoll(pfds, nfds, &tmo, (void *)0);
        if (pr < 0) break;
        if (pr == 0) {
            if (stdin_eof) break;
            continue;
        }

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = sys_read(fd, buf, sizeof(buf));
            if (n <= 0) break;
            sys_write(STDOUT_FD, buf, (size_t)n);
        }
        if (!stdin_eof && nfds > 1 && (pfds[1].revents & (POLLIN | POLLHUP))) {
            ssize_t n = sys_read(STDIN_FD, buf, sizeof(buf));
            if (n <= 0) {
                stdin_eof = 1;
                if (!use_udp) {
                    sys_shutdown(fd, SHUT_WR);
                }
            } else {
                if (sys_write(fd, buf, (size_t)n) < 0) break;
            }
        }
    }

    sys_close(fd);
    return 0;
}
