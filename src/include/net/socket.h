#ifndef MYOS_NET_SOCKET_H
#define MYOS_NET_SOCKET_H

#include "fs/vfs.h"
#include "types.h"

/* Linux socket domains, types, flags */
#define AF_INET  2

#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOCK_RAW      3
#define SOCK_TYPE_MASK 0xFFU
#define SOCK_NONBLOCK 0x800U
#define SOCK_CLOEXEC  0x80000U

#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2

#define SOL_SOCKET    1
#define SO_REUSEADDR  2
#define SO_ERROR      4
#define SO_KEEPALIVE  9
#define SO_RCVTIMEO   20
#define SO_SNDTIMEO   21

#define MAX_SOCKETS      32
#define UDP_RX_QUEUE_LEN 8
#define UDP_MAX_DGRAM    1500
#define TCP_RX_BUF_SIZE  16384U
#define TCP_TX_BUF_SIZE  8192U
#define TCP_BACKLOG_MAX  4
#define TCP_MSS          1460U

struct linux_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;   /* network byte order */
    uint32_t sin_addr;   /* network byte order */
    uint8_t  sin_zero[8];
} __attribute__((packed));

enum tcp_state {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT,
};

struct dgram_pkt {
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t len;
    uint8_t *data;
};

struct myos_socket {
    bool used;
    int id;
    int domain;
    int type;
    int proto;
    bool closed_by_user;
    bool bound;
    bool connected;
    int last_error;
    uint64_t rcv_timeout_ticks;

    uint32_t local_ip;    /* host byte order; 0 = INADDR_ANY */
    uint16_t local_port;  /* host byte order */
    uint32_t remote_ip;   /* host byte order */
    uint16_t remote_port; /* host byte order */

    /* UDP / ICMP datagram receive queue */
    struct dgram_pkt rxq[UDP_RX_QUEUE_LEN];
    uint32_t rxq_head;
    uint32_t rxq_tail;
    uint32_t rxq_count;

    /* TCP state machine */
    enum tcp_state tcp_state;
    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t snd_wnd;
    uint32_t rcv_nxt;

    uint8_t *tcp_rx_buf;
    size_t tcp_rx_head;
    size_t tcp_rx_tail;
    size_t tcp_rx_count;

    uint8_t *tcp_tx_buf;
    size_t tcp_tx_len;
    bool tcp_fin_sent;
    bool tcp_peer_fin;
    bool tcp_reset;
    uint64_t tcp_rto_tick;
    uint64_t tcp_tw_tick;
    uint8_t tcp_retries;

    int backlog[TCP_BACKLOG_MAX];
    int backlog_count;
    int parent_id;
};

/* Socket pool accessors for tcp.c (caller holds g_net_lock) */
struct myos_socket *sock_get_slot_locked(int idx);
struct myos_socket *sock_alloc_locked(int domain, int type, int proto);
void sock_free_locked(struct myos_socket *sk);
uint16_t sock_alloc_ephemeral_port_locked(int type);

/* TCP internal operations (called from socket.c) */
int tcp_connect(struct myos_socket *sk, uint32_t dst_ip, uint16_t dst_port, bool nonblock);
int tcp_listen(struct myos_socket *sk, int backlog);
struct myos_socket *tcp_accept(struct myos_socket *sk, bool nonblock, int *err_out);
ssize_t tcp_send(struct myos_socket *sk, const void *buf, size_t len, bool nonblock);
ssize_t tcp_recv(struct myos_socket *sk, void *buf, size_t len, bool nonblock);
int tcp_shutdown_wr(struct myos_socket *sk);
void tcp_close(struct myos_socket *sk);
short tcp_poll_locked(const struct myos_socket *sk, short events);

/* VFS / Syscall socket API */
void socket_subsystem_init(void);
struct file *sock_create_file(int domain, int type, int proto, uint32_t file_flags, int *err_out);
struct file *sock_wrap_existing(struct myos_socket *sk, uint32_t file_flags);
struct myos_socket *sock_from_file(struct file *f);

int sock_bind(struct myos_socket *sk, const struct linux_sockaddr_in *addr);
int sock_listen(struct myos_socket *sk, int backlog);
struct file *sock_accept(struct myos_socket *sk, struct linux_sockaddr_in *addr_out,
                         uint32_t file_flags, int *err_out);
int sock_connect(struct myos_socket *sk, const struct linux_sockaddr_in *addr, bool nonblock);
ssize_t sock_sendto(struct myos_socket *sk, const void *buf, size_t len,
                    const struct linux_sockaddr_in *dst, bool nonblock);
ssize_t sock_recvfrom(struct myos_socket *sk, void *buf, size_t len,
                      struct linux_sockaddr_in *src_out, bool nonblock);
int sock_getsockname(struct myos_socket *sk, struct linux_sockaddr_in *out);
int sock_getpeername(struct myos_socket *sk, struct linux_sockaddr_in *out);
int sock_setsockopt(struct myos_socket *sk, int level, int optname,
                    const void *optval, size_t optlen);
int sock_getsockopt(struct myos_socket *sk, int level, int optname,
                    void *optval, size_t *optlen);
int sock_shutdown(struct myos_socket *sk, int how);
size_t sock_format_proc(char *buf, size_t cap);

#endif /* MYOS_NET_SOCKET_H */
