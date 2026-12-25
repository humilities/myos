#include "ulib.h"

static int parse_url(const char *url, char *host, size_t hcap, int *port,
                     char *path, size_t pcap) {
    const char *p = url;
    if (ustrncmp(p, "http://", 7) == 0) {
        p += 7;
    }
    *port = 80;

    size_t hlen = 0;
    while (*p && *p != ':' && *p != '/') {
        if (hlen + 1 < hcap) host[hlen++] = *p;
        p++;
    }
    host[hlen] = '\0';
    if (hlen == 0) return -1;

    if (*p == ':') {
        p++;
        int prt = 0;
        while (*p >= '0' && *p <= '9') {
            prt = prt * 10 + (*p - '0');
            p++;
        }
        if (prt <= 0 || prt > 65535) return -1;
        *port = prt;
    }

    if (*p == '/') {
        size_t plen = ustrlen(p);
        if (plen >= pcap) plen = pcap - 1;
        umemcpy(path, p, plen);
        path[plen] = '\0';
    } else {
        path[0] = '/';
        path[1] = '\0';
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *out_path = (const char *)0;
    const char *url = (const char *)0;

    for (int i = 1; i < argc; i++) {
        if (ustrcmp(argv[i], "-O") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (argv[i][0] != '-') {
            url = argv[i];
        }
    }

    if (!url) {
        uputs("usage: wget [-O <file|->] http://<host>[:port][/path]\n");
        return 1;
    }

    char host[128], path[256];
    int port = 80;
    if (parse_url(url, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        uprintf("wget: invalid URL '%s'\n", url);
        return 1;
    }

    uint32_t ip = 0;
    if (net_dns_resolve(host, 0, &ip) != 0) {
        uprintf("wget: cannot resolve '%s'\n", host);
        return 1;
    }

    char ip_str[32];
    net_format_ipv4(ip, ip_str, sizeof(ip_str));
    uprintf("Connecting to %s (%s:%d)...\n", host, ip_str, port);

    int sfd = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        uputs("wget: socket failed\n");
        return 1;
    }

    struct sockaddr_in dst;
    umemset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = uhtons((uint16_t)port);
    dst.sin_addr   = ip;
    if (sys_connect(sfd, &dst, sizeof(dst)) != 0) {
        uprintf("wget: connect failed (%s:%d)\n", ip_str, port);
        sys_close(sfd);
        return 1;
    }

    char req[512];
    size_t rpos = 0;
    const char *parts[] = {
        "GET ", path, " HTTP/1.0\r\nHost: ", host,
        "\r\nUser-Agent: MyOS-wget/1.0\r\nConnection: close\r\n\r\n"
    };
    for (int i = 0; i < 5; i++) {
        size_t l = ustrlen(parts[i]);
        if (rpos + l >= sizeof(req)) l = sizeof(req) - 1 - rpos;
        umemcpy(req + rpos, parts[i], l);
        rpos += l;
    }
    req[rpos] = '\0';

    if (sys_write(sfd, req, rpos) != (ssize_t)rpos) {
        uputs("wget: failed to send HTTP request\n");
        sys_close(sfd);
        return 1;
    }

    int out_fd = STDOUT_FD;
    if (out_path && ustrcmp(out_path, "-") != 0) {
        out_fd = sys_openat(AT_FDCWD, out_path, O_WRONLY | O_CREAT | O_TRUNC);
        if (out_fd < 0) {
            uprintf("wget: cannot open '%s'\n", out_path);
            sys_close(sfd);
            return 1;
        }
    }

    uint8_t hdr_buf[2048];
    size_t hdr_len = 0;
    int header_done = 0;
    size_t body_bytes = 0;
    uint8_t chunk[1024];

    for (;;) {
        ssize_t n = sys_read(sfd, chunk, sizeof(chunk));
        if (n <= 0) break;

        if (!header_done) {
            size_t take = (size_t)n;
            if (hdr_len + take > sizeof(hdr_buf) - 1) {
                take = sizeof(hdr_buf) - 1 - hdr_len;
            }
            umemcpy(hdr_buf + hdr_len, chunk, take);
            hdr_len += take;
            hdr_buf[hdr_len] = '\0';

            const char *sep = ustrstr((const char *)hdr_buf, "\r\n\r\n");
            if (sep) {
                header_done = 1;
                /* Print HTTP status line */
                const char *eol = ustrstr((const char *)hdr_buf, "\r\n");
                if (eol) {
                    size_t slen = (size_t)(eol - (const char *)hdr_buf);
                    char sline[128];
                    if (slen >= sizeof(sline)) slen = sizeof(sline) - 1;
                    umemcpy(sline, hdr_buf, slen);
                    sline[slen] = '\0';
                    uprintf("HTTP: %s\n", sline);
                }
                size_t body_off = (size_t)((sep + 4) - (const char *)hdr_buf);
                if (hdr_len > body_off) {
                    size_t blen = hdr_len - body_off;
                    sys_write(out_fd, hdr_buf + body_off, blen);
                    body_bytes += blen;
                }
                if ((size_t)n > take) {
                    size_t rem = (size_t)n - take;
                    sys_write(out_fd, chunk + take, rem);
                    body_bytes += rem;
                }
            }
        } else {
            sys_write(out_fd, chunk, (size_t)n);
            body_bytes += (size_t)n;
        }
    }

    if (out_fd != STDOUT_FD) {
        sys_close(out_fd);
        uprintf("Saved %lu bytes to '%s'\n", (uint64_t)body_bytes, out_path);
    }
    sys_close(sfd);
    return header_done ? 0 : 1;
}
