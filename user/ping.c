#include "ulib.h"

static int parse_int(const char *s) {
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static uint64_t now_ms(void) {
    struct linux_timespec ts;
    sys_clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000LL);
}

int main(int argc, char **argv) {
    int count = 4;
    const char *host = (const char *)0;
    uint32_t dns_ip = 0;

    for (int i = 1; i < argc; i++) {
        if (ustrcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            count = parse_int(argv[++i]);
            if (count <= 0) count = 1;
        } else if (ustrcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            net_parse_ipv4(argv[++i], &dns_ip);
        } else if (argv[i][0] != '-') {
            host = argv[i];
        }
    }

    if (!host) {
        uputs("usage: ping [-c count] [-d dns_ip] <host|ip>\n");
        return 1;
    }

    uint32_t dst_ip = 0;
    if (net_dns_resolve(host, dns_ip, &dst_ip) != 0) {
        uprintf("ping: cannot resolve '%s'\n", host);
        return 1;
    }

    char ip_str[32];
    net_format_ipv4(dst_ip, ip_str, sizeof(ip_str));
    uprintf("PING %s (%s): 32 data bytes\n", host, ip_str);

    int fd = sys_socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) {
        uputs("ping: socket(ICMP) failed\n");
        return 1;
    }

    int64_t tv[2] = { 2, 0 };
    sys_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, tv, sizeof(tv));

    struct sockaddr_in dst;
    umemset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr   = dst_ip;

    uint16_t id = (uint16_t)(sys_getpid() & 0xFFFF);
    int tx = 0, rx = 0;

    for (int seq = 1; seq <= count; seq++) {
        uint8_t pkt[40];
        umemset(pkt, 0, sizeof(pkt));
        pkt[0] = 8; /* ICMP Echo Request */
        pkt[1] = 0;
        pkt[4] = (uint8_t)(id >> 8);
        pkt[5] = (uint8_t)(id & 0xFFU);
        pkt[6] = (uint8_t)(seq >> 8);
        pkt[7] = (uint8_t)(seq & 0xFFU);
        for (int j = 8; j < 40; j++) pkt[j] = (uint8_t)('a' + (j % 26));

        uint64_t t0 = now_ms();
        if (sys_sendto(fd, pkt, sizeof(pkt), 0, &dst, sizeof(dst)) < 0) {
            uprintf("ping: sendto failed (seq=%d)\n", seq);
            continue;
        }
        tx++;

        uint8_t rbuf[128];
        struct sockaddr_in src;
        uint32_t slen = sizeof(src);
        ssize_t n = sys_recvfrom(fd, rbuf, sizeof(rbuf), 0, &src, &slen);
        uint64_t rtt = now_ms() - t0;

        if (n >= 8 && rbuf[0] == 0) {
            uint16_t rseq = (uint16_t)(((uint16_t)rbuf[6] << 8) | rbuf[7]);
            char src_str[32];
            net_format_ipv4(src.sin_addr, src_str, sizeof(src_str));
            uprintf("%d bytes from %s: icmp_seq=%u time=%lu ms\n",
                    (int)n, src_str, (unsigned)rseq, rtt);
            rx++;
        } else {
            uprintf("Request timeout for icmp_seq=%d\n", seq);
        }

        if (seq < count) {
            struct linux_timespec sl = { 0, 200000000LL }; /* 200 ms interval */
            sys_nanosleep(&sl, (struct linux_timespec *)0);
        }
    }

    sys_close(fd);
    uprintf("--- %s ping statistics ---\n", host);
    uprintf("%d packets transmitted, %d received\n", tx, rx);
    return (rx > 0) ? 0 : 1;
}
