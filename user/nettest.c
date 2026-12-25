#include "ulib.h"

int main(void) {
    uprintf("[nettest] starting (pid=%d)\n", sys_getpid());

    /* 1. Loopback UDP bind + sendto + recvfrom + ppoll */
    int u_srv = sys_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int u_cli = sys_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u_srv < 0 || u_cli < 0) {
        uputs("[nettest] FAIL: UDP socket\n");
        return 1;
    }

    struct sockaddr_in uaddr;
    umemset(&uaddr, 0, sizeof(uaddr));
    uaddr.sin_family = AF_INET;
    uaddr.sin_port   = uhtons(19001);
    uaddr.sin_addr   = uhtonl(0x7F000001U);
    if (sys_bind(u_srv, &uaddr, sizeof(uaddr)) != 0) {
        uputs("[nettest] FAIL: UDP bind\n");
        return 2;
    }

    const char *umsg = "hello_udp_loopback";
    if (sys_sendto(u_cli, umsg, ustrlen(umsg), 0, &uaddr, sizeof(uaddr)) != (ssize_t)ustrlen(umsg)) {
        uputs("[nettest] FAIL: UDP sendto\n");
        return 3;
    }

    struct linux_pollfd pfd = { u_srv, POLLIN, 0 };
    struct linux_timespec tmo = { 1, 0 };
    if (sys_ppoll(&pfd, 1, &tmo, (void *)0) != 1 || !(pfd.revents & POLLIN)) {
        uputs("[nettest] FAIL: UDP ppoll\n");
        return 4;
    }

    char rbuf[64];
    struct sockaddr_in src;
    uint32_t slen = sizeof(src);
    ssize_t rn = sys_recvfrom(u_srv, rbuf, sizeof(rbuf) - 1, 0, &src, &slen);
    if (rn <= 0) {
        uputs("[nettest] FAIL: UDP recvfrom\n");
        return 5;
    }
    rbuf[rn] = '\0';
    if (ustrcmp(rbuf, umsg) != 0) {
        uprintf("[nettest] FAIL: UDP mismatch '%s'\n", rbuf);
        return 6;
    }
    sys_close(u_cli);
    sys_close(u_srv);

    /* 2. Loopback TCP listen/accept + fork + connect + bidirectional echo + FIN */
    int srv = sys_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv < 0) {
        uputs("[nettest] FAIL: TCP server socket\n");
        return 7;
    }
    struct sockaddr_in taddr;
    umemset(&taddr, 0, sizeof(taddr));
    taddr.sin_family = AF_INET;
    taddr.sin_port   = uhtons(19002);
    taddr.sin_addr   = uhtonl(0x7F000001U);
    if (sys_bind(srv, &taddr, sizeof(taddr)) != 0 || sys_listen(srv, 4) != 0) {
        uputs("[nettest] FAIL: TCP bind/listen\n");
        return 8;
    }

    int pid = sys_fork();
    if (pid < 0) {
        uputs("[nettest] FAIL: fork\n");
        return 9;
    }
    if (pid == 0) {
        sys_close(srv);
        int cfd = sys_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (cfd < 0 || sys_connect(cfd, &taddr, sizeof(taddr)) != 0) {
            sys_exit(10);
        }
        const char *cmsg = "tcp_handshake_and_echo_ok";
        if (sys_write(cfd, cmsg, ustrlen(cmsg)) != (ssize_t)ustrlen(cmsg)) {
            sys_exit(11);
        }
        char ebuf[64];
        ssize_t en = sys_read(cfd, ebuf, sizeof(ebuf) - 1);
        if (en <= 0) sys_exit(12);
        ebuf[en] = '\0';
        sys_close(cfd);
        if (ustrcmp(ebuf, "ECHO:tcp_handshake_and_echo_ok") != 0) {
            sys_exit(13);
        }
        sys_exit(0);
    }

    struct sockaddr_in peer;
    uint32_t plen = sizeof(peer);
    int afd = sys_accept(srv, &peer, &plen);
    if (afd < 0) {
        uputs("[nettest] FAIL: TCP accept\n");
        return 14;
    }
    char sbuf[64];
    ssize_t sn = sys_read(afd, sbuf, sizeof(sbuf) - 1);
    if (sn <= 0) {
        uputs("[nettest] FAIL: TCP server read\n");
        return 15;
    }
    sbuf[sn] = '\0';

    char reply[80];
    umemcpy(reply, "ECHO:", 5);
    umemcpy(reply + 5, sbuf, (size_t)sn + 1);
    if (sys_write(afd, reply, (size_t)sn + 5) != sn + 5) {
        uputs("[nettest] FAIL: TCP server write\n");
        return 16;
    }
    sys_close(afd);
    sys_close(srv);

    int st = 0;
    int wp = sys_wait4(pid, &st, 0, (void *)0);
    if (wp != pid || WEXITSTATUS(st) != 0) {
        uprintf("[nettest] FAIL: TCP client exit=%d\n", WEXITSTATUS(st));
        return 17;
    }

    /* 3. Verify /proc/net readable */
    int pfd_net = sys_openat(AT_FDCWD, "/proc/net", O_RDONLY);
    if (pfd_net < 0) {
        uputs("[nettest] FAIL: open /proc/net\n");
        return 18;
    }
    char pbuf[512];
    ssize_t pn = sys_read(pfd_net, pbuf, sizeof(pbuf) - 1);
    sys_close(pfd_net);
    if (pn <= 0) {
        uputs("[nettest] FAIL: read /proc/net\n");
        return 19;
    }
    pbuf[pn] = '\0';
    if (!ustrstr(pbuf, "10.0.2.15")) {
        uputs("[nettest] FAIL: /proc/net missing 10.0.2.15\n");
        return 20;
    }

    uputs("[user] nettest PASSED!\n");
    return 0;
}
