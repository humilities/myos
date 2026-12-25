#include "net/socket.h"
#include "arch/riscv64/trap.h"
#include "drivers/virtio_net.h"
#include "mm/kmalloc.h"
#include "net/net.h"
#include "proc/syscall.h"
#include "proc/task.h"
#include "string.h"

static struct myos_socket g_sockets[MAX_SOCKETS];
static uint16_t g_ephemeral_port = 49152U;

static const struct vnode_ops g_socket_vnode_ops;

void socket_subsystem_init(void) {
    memset(g_sockets, 0, sizeof(g_sockets));
    for (int i = 0; i < MAX_SOCKETS; i++) {
        g_sockets[i].id = i;
        g_sockets[i].parent_id = -1;
    }
}

struct myos_socket *sock_get_slot_locked(int idx) {
    if (idx < 0 || idx >= MAX_SOCKETS) return NULL;
    return &g_sockets[idx];
}

struct myos_socket *sock_alloc_locked(int domain, int type, int proto) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_sockets[i].used) {
            struct myos_socket *sk = &g_sockets[i];
            memset(sk, 0, sizeof(*sk));
            sk->used = true;
            sk->id = i;
            sk->parent_id = -1;
            sk->domain = domain;
            sk->type = type;
            sk->proto = proto;
            sk->tcp_state = TCP_CLOSED;
            return sk;
        }
    }
    return NULL;
}

void sock_free_locked(struct myos_socket *sk) {
    if (!sk || !sk->used) return;
    for (uint32_t i = 0; i < UDP_RX_QUEUE_LEN; i++) {
        if (sk->rxq[i].data) {
            kfree(sk->rxq[i].data);
            sk->rxq[i].data = NULL;
        }
    }
    if (sk->tcp_rx_buf) {
        kfree(sk->tcp_rx_buf);
        sk->tcp_rx_buf = NULL;
    }
    if (sk->tcp_tx_buf) {
        kfree(sk->tcp_tx_buf);
        sk->tcp_tx_buf = NULL;
    }
    sk->used = false;
    sk->tcp_state = TCP_CLOSED;
}

static bool port_in_use_locked(int type, uint16_t port) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (g_sockets[i].used && g_sockets[i].type == type &&
            g_sockets[i].bound && g_sockets[i].local_port == port) {
            return true;
        }
    }
    return false;
}

uint16_t sock_alloc_ephemeral_port_locked(int type) {
    for (uint32_t tries = 0; tries < 16384U; tries++) {
        uint16_t p = g_ephemeral_port++;
        if (g_ephemeral_port < 49152U) g_ephemeral_port = 49152U;
        if (!port_in_use_locked(type, p)) {
            return p;
        }
    }
    return g_ephemeral_port++;
}

/* ---------- Datagram RX push (called under g_net_lock) ---------- */

static void dgram_push_locked(struct myos_socket *sk, uint32_t src_ip,
                              uint16_t src_port, const uint8_t *data, size_t len) {
    if (sk->rxq_count >= UDP_RX_QUEUE_LEN || len > UDP_MAX_DGRAM) {
        return;
    }
    uint8_t *copy = (uint8_t *)kmalloc(len > 0 ? len : 1);
    if (!copy) {
        return;
    }
    if (len > 0) {
        memcpy(copy, data, len);
    }
    struct dgram_pkt *slot = &sk->rxq[sk->rxq_tail];
    slot->src_ip   = src_ip;
    slot->src_port = src_port;
    slot->len      = (uint16_t)len;
    slot->data     = copy;
    sk->rxq_tail   = (sk->rxq_tail + 1U) % UDP_RX_QUEUE_LEN;
    sk->rxq_count++;
}

void sock_icmp_rx_locked(uint32_t src_ip, const uint8_t *icmp_data, size_t len) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct myos_socket *sk = &g_sockets[i];
        if (!sk->used) continue;
        if ((sk->type == SOCK_DGRAM || sk->type == SOCK_RAW) &&
            sk->proto == (int)IPPROTO_ICMP) {
            dgram_push_locked(sk, src_ip, 0, icmp_data, len);
        }
    }
}

void sock_udp_rx_locked(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                        const uint8_t *payload, size_t len) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct myos_socket *sk = &g_sockets[i];
        if (!sk->used || sk->type != SOCK_DGRAM || sk->proto == (int)IPPROTO_ICMP) {
            continue;
        }
        if (sk->bound && sk->local_port == dst_port) {
            dgram_push_locked(sk, src_ip, src_port, payload, len);
        }
    }
}

/* ---------- VFS bridge for socket FDs ---------- */

static ssize_t socket_vfs_read(struct vnode *vn, size_t offset, void *buf, size_t count) {
    UNUSED(offset);
    struct myos_socket *sk = (struct myos_socket *)vn->priv;
    if (!sk) return -EBADF;
    return sock_recvfrom(sk, buf, count, NULL, false);
}

static ssize_t socket_vfs_write(struct vnode *vn, size_t offset, const void *buf, size_t count) {
    UNUSED(offset);
    struct myos_socket *sk = (struct myos_socket *)vn->priv;
    if (!sk) return -EBADF;
    return sock_sendto(sk, buf, count, NULL, false);
}

static short socket_vfs_poll(struct vnode *vn, short events) {
    struct myos_socket *sk = (struct myos_socket *)vn->priv;
    if (!sk) return POLLNVAL;

    virtio_net_poll_rx();
    net_flush_loopback();

    short rev = 0;
    net_lock();
    if (!sk->used) {
        rev = POLLNVAL;
    } else if (sk->type == SOCK_STREAM) {
        rev = tcp_poll_locked(sk, events);
    } else {
        if (sk->rxq_count > 0) rev |= (short)(events & POLLIN);
        rev |= (short)(events & POLLOUT);
    }
    net_unlock();
    return rev;
}

static void socket_vfs_close(struct file *f) {
    if (!f || !f->vnode || !f->vnode->priv) return;
    struct myos_socket *sk = (struct myos_socket *)f->vnode->priv;
    f->vnode->priv = NULL;

    if (sk->type == SOCK_STREAM) {
        tcp_close(sk);
    } else {
        net_lock();
        sock_free_locked(sk);
        net_unlock();
    }
}

static const struct vnode_ops g_socket_vnode_ops = {
    .read  = socket_vfs_read,
    .write = socket_vfs_write,
    .poll  = socket_vfs_poll,
    .close = socket_vfs_close,
};

struct file *sock_wrap_existing(struct myos_socket *sk, uint32_t file_flags) {
    struct vnode *vn = (struct vnode *)kmalloc(sizeof(struct vnode));
    if (!vn) return NULL;
    memset(vn, 0, sizeof(*vn));
    vn->ino = 0x200000ULL + (uint64_t)sk->id;
    strncpy(vn->name, "socket", VFS_NAME_MAX - 1);
    vn->type = VNODE_SOCKET;
    vn->ops = &g_socket_vnode_ops;
    vn->priv = sk;
    vn->is_dynamic = true;
    vn->refcount = 1;

    struct file *f = (struct file *)kmalloc(sizeof(struct file));
    if (!f) {
        kfree(vn);
        return NULL;
    }
    f->vnode = vn;
    f->offset = 0;
    f->flags = O_RDWR | (file_flags & O_NONBLOCK);
    f->refcount = 1;
    return f;
}

struct file *sock_create_file(int domain, int type, int proto, uint32_t file_flags, int *err_out) {
    if (domain != AF_INET) {
        if (err_out) *err_out = -EAFNOSUPPORT;
        return NULL;
    }
    int base_type = type & (int)SOCK_TYPE_MASK;
    if (base_type == SOCK_STREAM) {
        if (proto == 0) proto = (int)IPPROTO_TCP;
        if (proto != (int)IPPROTO_TCP) {
            if (err_out) *err_out = -EPROTONOSUPPORT;
            return NULL;
        }
    } else if (base_type == SOCK_DGRAM) {
        if (proto == 0) proto = (int)IPPROTO_UDP;
        if (proto != (int)IPPROTO_UDP && proto != (int)IPPROTO_ICMP) {
            if (err_out) *err_out = -EPROTONOSUPPORT;
            return NULL;
        }
    } else if (base_type == SOCK_RAW) {
        if (proto != (int)IPPROTO_ICMP) {
            if (err_out) *err_out = -EPROTONOSUPPORT;
            return NULL;
        }
    } else {
        if (err_out) *err_out = -EINVAL;
        return NULL;
    }

    net_lock();
    struct myos_socket *sk = sock_alloc_locked(domain, base_type, proto);
    net_unlock();
    if (!sk) {
        if (err_out) *err_out = -ENOBUFS;
        return NULL;
    }

    uint32_t fflags = file_flags;
    if ((uint32_t)type & SOCK_NONBLOCK) fflags |= O_NONBLOCK;
    struct file *f = sock_wrap_existing(sk, fflags);
    if (!f) {
        net_lock();
        sock_free_locked(sk);
        net_unlock();
        if (err_out) *err_out = -ENOMEM;
        return NULL;
    }
    return f;
}

struct myos_socket *sock_from_file(struct file *f) {
    if (!f || !f->vnode || f->vnode->type != VNODE_SOCKET) return NULL;
    return (struct myos_socket *)f->vnode->priv;
}

/* ---------- POSIX Socket operations ---------- */

int sock_bind(struct myos_socket *sk, const struct linux_sockaddr_in *addr) {
    if (!sk || !addr || addr->sin_family != AF_INET) return -EINVAL;
    uint16_t port = ntohs(addr->sin_port);
    uint32_t ip   = ntohl(addr->sin_addr);

    net_lock();
    if (port == 0) {
        port = sock_alloc_ephemeral_port_locked(sk->type);
    } else if (port_in_use_locked(sk->type, port)) {
        net_unlock();
        return -EADDRINUSE;
    }
    sk->local_ip = ip;
    sk->local_port = port;
    sk->bound = true;
    net_unlock();
    return 0;
}

int sock_listen(struct myos_socket *sk, int backlog) {
    if (!sk || sk->type != SOCK_STREAM) return -EOPNOTSUPP;
    return tcp_listen(sk, backlog);
}

struct file *sock_accept(struct myos_socket *sk, struct linux_sockaddr_in *addr_out,
                         uint32_t file_flags, int *err_out) {
    if (!sk || sk->type != SOCK_STREAM) {
        if (err_out) *err_out = -EOPNOTSUPP;
        return NULL;
    }
    struct myos_socket *child = tcp_accept(sk, (file_flags & O_NONBLOCK) != 0, err_out);
    if (!child) return NULL;

    if (addr_out) {
        memset(addr_out, 0, sizeof(*addr_out));
        addr_out->sin_family = AF_INET;
        addr_out->sin_port   = htons(child->remote_port);
        addr_out->sin_addr   = htonl(child->remote_ip);
    }
    struct file *f = sock_wrap_existing(child, file_flags);
    if (!f) {
        tcp_close(child);
        if (err_out) *err_out = -ENOMEM;
    }
    return f;
}

int sock_connect(struct myos_socket *sk, const struct linux_sockaddr_in *addr, bool nonblock) {
    if (!sk || !addr || addr->sin_family != AF_INET) return -EINVAL;
    uint32_t dst_ip = ntohl(addr->sin_addr);
    uint16_t dst_port = ntohs(addr->sin_port);

    if (sk->type == SOCK_STREAM) {
        return tcp_connect(sk, dst_ip, dst_port, nonblock);
    }
    net_lock();
    sk->remote_ip = dst_ip;
    sk->remote_port = dst_port;
    sk->connected = true;
    if (!sk->bound && sk->proto == (int)IPPROTO_UDP) {
        sk->local_port = sock_alloc_ephemeral_port_locked(SOCK_DGRAM);
        sk->bound = true;
    }
    net_unlock();
    return 0;
}

ssize_t sock_sendto(struct myos_socket *sk, const void *buf, size_t len,
                    const struct linux_sockaddr_in *dst, bool nonblock) {
    if (!sk) return -EBADF;
    if (sk->type == SOCK_STREAM) {
        return tcp_send(sk, buf, len, nonblock);
    }

    uint32_t dst_ip = sk->remote_ip;
    uint16_t dst_port = sk->remote_port;
    if (dst) {
        if (dst->sin_family != AF_INET) return -EAFNOSUPPORT;
        dst_ip = ntohl(dst->sin_addr);
        dst_port = ntohs(dst->sin_port);
    } else if (!sk->connected) {
        return -EDESTADDRREQ;
    }

    if (len > UDP_MAX_DGRAM) {
        return -EINVAL;
    }

    /* Pre-resolve ARP outside g_net_lock so first packet never drops */
    net_resolve_arp(dst_ip, 50ULL);

    net_lock();
    int rc;
    if (sk->proto == (int)IPPROTO_ICMP) {
        /* Recompute ICMP checksum on outgoing echo request */
        uint8_t icmp_buf[UDP_MAX_DGRAM];
        memcpy(icmp_buf, buf, len);
        if (len >= 8U) {
            icmp_buf[2] = 0;
            icmp_buf[3] = 0;
            uint16_t cs = net_checksum(icmp_buf, len);
            memcpy(icmp_buf + 2, &cs, 2);
        }
        rc = net_send_ipv4_locked(sk->local_ip, dst_ip, IPPROTO_ICMP, icmp_buf, len);
    } else {
        if (!sk->bound) {
            sk->local_port = sock_alloc_ephemeral_port_locked(SOCK_DGRAM);
            sk->bound = true;
        }
        rc = net_send_udp_locked(sk->local_ip, sk->local_port, dst_ip, dst_port, buf, len);
    }
    net_unlock();

    net_flush_loopback();
    return (rc == 0) ? (ssize_t)len : -ENETUNREACH;
}

ssize_t sock_recvfrom(struct myos_socket *sk, void *buf, size_t len,
                      struct linux_sockaddr_in *src_out, bool nonblock) {
    if (!sk) return -EBADF;
    if (sk->type == SOCK_STREAM) {
        ssize_t n = tcp_recv(sk, buf, len, nonblock);
        if (n >= 0 && src_out) {
            memset(src_out, 0, sizeof(*src_out));
            src_out->sin_family = AF_INET;
            src_out->sin_port   = htons(sk->remote_port);
            src_out->sin_addr   = htonl(sk->remote_ip);
        }
        return n;
    }

    net_flush_loopback();
    virtio_net_poll_rx();

    net_lock();
    uint64_t deadline = sk->rcv_timeout_ticks
                            ? (timer_get_ticks() + sk->rcv_timeout_ticks)
                            : 0ULL;

    while (sk->rxq_count == 0) {
        if (nonblock) {
            net_unlock();
            return -EAGAIN;
        }
        if (task_has_pending_signal(task_current())) {
            net_unlock();
            return -EINTR;
        }
        if (deadline != 0 && timer_get_ticks() >= deadline) {
            net_unlock();
            return -EAGAIN;
        }
        uint64_t step = timer_get_ticks() + 5ULL;
        if (deadline != 0 && step > deadline) step = deadline;
        task_sleep_timeout(net_wait_chan(), net_lock_ptr(), step);
        net_unlock();
        net_flush_loopback();
        virtio_net_poll_rx();
        net_lock();
    }

    struct dgram_pkt pkt = sk->rxq[sk->rxq_head];
    sk->rxq[sk->rxq_head].data = NULL;
    sk->rxq_head = (sk->rxq_head + 1U) % UDP_RX_QUEUE_LEN;
    sk->rxq_count--;
    net_unlock();

    size_t copy_len = (pkt.len > len) ? len : pkt.len;
    if (copy_len > 0 && pkt.data) {
        memcpy(buf, pkt.data, copy_len);
    }
    if (pkt.data) {
        kfree(pkt.data);
    }
    if (src_out) {
        memset(src_out, 0, sizeof(*src_out));
        src_out->sin_family = AF_INET;
        src_out->sin_port   = htons(pkt.src_port);
        src_out->sin_addr   = htonl(pkt.src_ip);
    }
    return (ssize_t)copy_len;
}

int sock_getsockname(struct myos_socket *sk, struct linux_sockaddr_in *out) {
    if (!sk || !out) return -EINVAL;
    net_lock();
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port   = htons(sk->local_port);
    out->sin_addr   = htonl(sk->local_ip ? sk->local_ip : net_local_ip());
    net_unlock();
    return 0;
}

int sock_getpeername(struct myos_socket *sk, struct linux_sockaddr_in *out) {
    if (!sk || !out) return -EINVAL;
    net_lock();
    if (!sk->connected) {
        net_unlock();
        return -ENOTCONN;
    }
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port   = htons(sk->remote_port);
    out->sin_addr   = htonl(sk->remote_ip);
    net_unlock();
    return 0;
}

int sock_setsockopt(struct myos_socket *sk, int level, int optname,
                    const void *optval, size_t optlen) {
    if (!sk) return -EBADF;
    if (level == SOL_SOCKET && optname == SO_RCVTIMEO && optval && optlen >= 16U) {
        const int64_t *tv = (const int64_t *)optval;
        int64_t sec = tv[0];
        int64_t usec = tv[1];
        if (sec < 0 || usec < 0) return -EINVAL;
        uint64_t ticks = (uint64_t)sec * TIMER_FREQ_HZ +
                         ((uint64_t)usec * TIMER_FREQ_HZ + 999999ULL) / 1000000ULL;
        net_lock();
        sk->rcv_timeout_ticks = ticks;
        net_unlock();
        return 0;
    }
    /* Accept common benign options (SO_REUSEADDR, SO_KEEPALIVE, etc.) */
    return 0;
}

int sock_getsockopt(struct myos_socket *sk, int level, int optname,
                    void *optval, size_t *optlen) {
    if (!sk || !optval || !optlen) return -EINVAL;
    if (level == SOL_SOCKET && optname == SO_ERROR && *optlen >= sizeof(int)) {
        net_lock();
        int err = sk->last_error;
        sk->last_error = 0;
        net_unlock();
        *(int *)optval = err;
        *optlen = sizeof(int);
        return 0;
    }
    if (*optlen >= sizeof(int)) {
        *(int *)optval = 0;
        *optlen = sizeof(int);
    }
    return 0;
}

int sock_shutdown(struct myos_socket *sk, int how) {
    if (!sk) return -EBADF;
    if (sk->type == SOCK_STREAM && (how == SHUT_WR || how == SHUT_RDWR)) {
        return tcp_shutdown_wr(sk);
    }
    return 0;
}

static const char *tcp_state_str(enum tcp_state st) {
    switch (st) {
        case TCP_CLOSED:      return "CLOSED";
        case TCP_LISTEN:      return "LISTEN";
        case TCP_SYN_SENT:    return "SYN_SENT";
        case TCP_SYN_RCVD:    return "SYN_RCVD";
        case TCP_ESTABLISHED: return "ESTABLISHED";
        case TCP_FIN_WAIT_1:  return "FIN_WAIT_1";
        case TCP_FIN_WAIT_2:  return "FIN_WAIT_2";
        case TCP_CLOSE_WAIT:  return "CLOSE_WAIT";
        case TCP_CLOSING:     return "CLOSING";
        case TCP_LAST_ACK:    return "LAST_ACK";
        case TCP_TIME_WAIT:   return "TIME_WAIT";
        default:              return "?";
    }
}

static void sf_str(char *b, size_t c, size_t *p, const char *s) {
    while (*s && *p + 1 < c) { b[(*p)++] = *s++; b[*p] = '\0'; }
}

static void sf_u64(char *b, size_t c, size_t *p, uint64_t v) {
    char tmp[24]; int i = 0;
    if (v == 0) { sf_str(b, c, p, "0"); return; }
    while (v > 0) { tmp[i++] = (char)('0' + (v % 10ULL)); v /= 10ULL; }
    while (i > 0 && *p + 1 < c) { b[(*p)++] = tmp[--i]; b[*p] = '\0'; }
}

size_t sock_format_proc(char *buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    buf[0] = '\0';
    size_t pos = 0;

    sf_str(buf, cap, &pos, "Sockets:\n");
    net_lock();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct myos_socket *sk = &g_sockets[i];
        if (!sk->used) continue;
        sf_str(buf, cap, &pos, "  [");
        sf_u64(buf, cap, &pos, (uint64_t)sk->id);
        sf_str(buf, cap, &pos, "] ");
        if (sk->type == SOCK_STREAM) sf_str(buf, cap, &pos, "TCP ");
        else if (sk->proto == (int)IPPROTO_ICMP) sf_str(buf, cap, &pos, "ICMP ");
        else sf_str(buf, cap, &pos, "UDP ");
        sf_str(buf, cap, &pos, "lport=");
        sf_u64(buf, cap, &pos, sk->local_port);
        sf_str(buf, cap, &pos, " rport=");
        sf_u64(buf, cap, &pos, sk->remote_port);
        if (sk->type == SOCK_STREAM) {
            sf_str(buf, cap, &pos, " ");
            sf_str(buf, cap, &pos, tcp_state_str(sk->tcp_state));
        }
        sf_str(buf, cap, &pos, "\n");
    }
    net_unlock();
    return pos;
}
