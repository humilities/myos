#include "arch/riscv64/csr.h"
#include "arch/riscv64/trap.h"
#include "drivers/virtio_net.h"
#include "mm/kmalloc.h"
#include "net/net.h"
#include "net/socket.h"
#include "proc/syscall.h"
#include "proc/task.h"
#include "string.h"

#define TCP_FLAG_FIN 0x01U
#define TCP_FLAG_SYN 0x02U
#define TCP_FLAG_RST 0x04U
#define TCP_FLAG_PSH 0x08U
#define TCP_FLAG_ACK 0x10U

#define TCP_RTO_TICKS      40ULL  /* 400 ms */
#define TCP_TIMEWAIT_TICKS 200ULL /* 2.0 s */
#define TCP_MAX_RETRIES    6U

struct tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t  data_off;
    uint8_t  flags;
    uint16_t window;
    uint16_t csum;
    uint16_t urg_ptr;
} __attribute__((packed));

static uint32_t g_iss_counter = 0x10203040U;

static uint32_t next_iss_locked(void) {
    g_iss_counter += 64000U + (uint32_t)(rdtime() & 0xFFFFU);
    return g_iss_counter;
}

static size_t tcp_rx_free_locked(const struct myos_socket *sk) {
    if (!sk->tcp_rx_buf) return 0;
    return TCP_RX_BUF_SIZE - sk->tcp_rx_count;
}

static size_t tcp_rx_push_locked(struct myos_socket *sk, const uint8_t *data, size_t len) {
    if (!sk->tcp_rx_buf || len == 0) return 0;
    size_t avail = tcp_rx_free_locked(sk);
    if (len > avail) len = avail;
    for (size_t i = 0; i < len; i++) {
        sk->tcp_rx_buf[sk->tcp_rx_tail] = data[i];
        sk->tcp_rx_tail = (sk->tcp_rx_tail + 1U) % TCP_RX_BUF_SIZE;
    }
    sk->tcp_rx_count += len;
    return len;
}

static size_t tcp_rx_pop_locked(struct myos_socket *sk, uint8_t *dst, size_t len) {
    if (!sk->tcp_rx_buf || sk->tcp_rx_count == 0 || len == 0) return 0;
    if (len > sk->tcp_rx_count) len = sk->tcp_rx_count;
    for (size_t i = 0; i < len; i++) {
        dst[i] = sk->tcp_rx_buf[sk->tcp_rx_head];
        sk->tcp_rx_head = (sk->tcp_rx_head + 1U) % TCP_RX_BUF_SIZE;
    }
    sk->tcp_rx_count -= len;
    return len;
}

static int tcp_send_raw_locked(uint32_t src_ip, uint16_t src_port,
                               uint32_t dst_ip, uint16_t dst_port,
                               uint32_t seq, uint32_t ack, uint8_t flags,
                               uint16_t window, const void *payload, size_t plen) {
    if (sizeof(struct tcp_hdr) + plen > 1480U) {
        return -1;
    }
    if (src_ip == 0) {
        src_ip = (dst_ip == NET_LOOPBACK) ? NET_LOOPBACK : net_local_ip();
    }

    static uint8_t seg[1480];
    struct tcp_hdr *th = (struct tcp_hdr *)seg;
    th->src_port = htons(src_port);
    th->dst_port = htons(dst_port);
    th->seq      = htonl(seq);
    th->ack      = htonl(ack);
    th->data_off = (uint8_t)((sizeof(struct tcp_hdr) / 4U) << 4);
    th->flags    = flags;
    th->window   = htons(window);
    th->csum     = 0U;
    th->urg_ptr  = 0U;

    if (plen > 0) {
        memcpy(seg + sizeof(struct tcp_hdr), payload, plen);
    }
    size_t slen = sizeof(struct tcp_hdr) + plen;
    th->csum = net_l4_checksum(src_ip, dst_ip, IPPROTO_TCP, seg, slen);
    return net_send_ipv4_locked(src_ip, dst_ip, IPPROTO_TCP, seg, slen);
}

static int tcp_send_seg_locked(struct myos_socket *sk, uint32_t seq, uint8_t flags,
                               const void *payload, size_t plen) {
    uint16_t win = (uint16_t)tcp_rx_free_locked(sk);
    return tcp_send_raw_locked(sk->local_ip, sk->local_port,
                               sk->remote_ip, sk->remote_port,
                               seq, sk->rcv_nxt, flags, win, payload, plen);
}

static void tcp_send_txbuf_locked(struct myos_socket *sk) {
    size_t sent = 0;
    while (sent < sk->tcp_tx_len) {
        size_t chunk = sk->tcp_tx_len - sent;
        if (chunk > TCP_MSS) chunk = TCP_MSS;
        uint8_t fl = TCP_FLAG_ACK | ((sent + chunk == sk->tcp_tx_len) ? TCP_FLAG_PSH : 0U);
        tcp_send_seg_locked(sk, sk->snd_una + (uint32_t)sent, fl,
                            sk->tcp_tx_buf + sent, chunk);
        sent += chunk;
    }
    if (sk->tcp_tx_len > 0) {
        sk->tcp_rto_tick = timer_get_ticks() + TCP_RTO_TICKS;
    }
}

static struct myos_socket *tcp_find_socket_locked(uint32_t src_ip, uint16_t src_port,
                                                  uint16_t dst_port) {
    struct myos_socket *listener = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct myos_socket *sk = sock_get_slot_locked(i);
        if (!sk || !sk->used || sk->type != SOCK_STREAM) {
            continue;
        }
        if (sk->tcp_state == TCP_LISTEN) {
            if (sk->local_port == dst_port) {
                listener = sk;
            }
            continue;
        }
        if (sk->tcp_state != TCP_CLOSED &&
            sk->local_port == dst_port &&
            sk->remote_port == src_port &&
            sk->remote_ip == src_ip) {
            return sk;
        }
    }
    return listener;
}

static bool tcp_ensure_bufs_locked(struct myos_socket *sk) {
    if (!sk->tcp_rx_buf) {
        sk->tcp_rx_buf = (uint8_t *)kmalloc(TCP_RX_BUF_SIZE);
        if (!sk->tcp_rx_buf) return false;
    }
    if (!sk->tcp_tx_buf) {
        sk->tcp_tx_buf = (uint8_t *)kmalloc(TCP_TX_BUF_SIZE);
        if (!sk->tcp_tx_buf) return false;
    }
    return true;
}

void tcp_rx_locked(uint32_t src_ip, uint32_t dst_ip, const uint8_t *seg, size_t len) {
    if (len < sizeof(struct tcp_hdr)) {
        return;
    }
    const struct tcp_hdr *th = (const struct tcp_hdr *)seg;
    size_t hdr_len = (size_t)((th->data_off >> 4) & 0xFU) * 4U;
    if (hdr_len < sizeof(struct tcp_hdr) || hdr_len > len) {
        return;
    }

    uint16_t sport = ntohs(th->src_port);
    uint16_t dport = ntohs(th->dst_port);
    uint32_t seq   = ntohl(th->seq);
    uint32_t ack   = ntohl(th->ack);
    uint8_t  flags = th->flags;
    uint16_t win   = ntohs(th->window);
    const uint8_t *payload = seg + hdr_len;
    size_t plen = len - hdr_len;

    struct myos_socket *sk = tcp_find_socket_locked(src_ip, sport, dport);
    if (!sk) {
        if ((flags & TCP_FLAG_RST) == 0U) {
            uint32_t rst_seq = (flags & TCP_FLAG_ACK) ? ack : 0U;
            uint32_t rst_ack = seq + (uint32_t)plen +
                               ((flags & TCP_FLAG_SYN) ? 1U : 0U) +
                               ((flags & TCP_FLAG_FIN) ? 1U : 0U);
            uint8_t rst_fl = (flags & TCP_FLAG_ACK)
                                 ? TCP_FLAG_RST
                                 : (TCP_FLAG_RST | TCP_FLAG_ACK);
            tcp_send_raw_locked(dst_ip, dport, src_ip, sport,
                                rst_seq, rst_ack, rst_fl, 0, NULL, 0);
        }
        return;
    }

    /* Passive open: SYN on listening socket */
    if (sk->tcp_state == TCP_LISTEN) {
        if ((flags & TCP_FLAG_SYN) == 0U || (flags & TCP_FLAG_ACK) != 0U) {
            return;
        }
        if (sk->backlog_count >= TCP_BACKLOG_MAX) {
            return;
        }
        struct myos_socket *child = sock_alloc_locked(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (!child) {
            return;
        }
        if (!tcp_ensure_bufs_locked(child)) {
            sock_free_locked(child);
            return;
        }
        child->local_ip    = dst_ip;
        child->local_port  = sk->local_port;
        child->remote_ip   = src_ip;
        child->remote_port = sport;
        child->bound       = true;
        child->connected   = true;
        child->parent_id   = sk->id;
        child->tcp_state   = TCP_SYN_RCVD;
        child->rcv_nxt     = seq + 1U;
        child->snd_una     = next_iss_locked();
        child->snd_nxt     = child->snd_una + 1U;
        child->snd_wnd     = win;
        child->tcp_rto_tick = timer_get_ticks() + TCP_RTO_TICKS;
        child->tcp_retries  = 0;

        sk->backlog[sk->backlog_count++] = child->id;
        tcp_send_seg_locked(child, child->snd_una, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0);
        return;
    }

    /* Handle RST in any non-LISTEN state */
    if (flags & TCP_FLAG_RST) {
        sk->tcp_reset = true;
        sk->last_error = (sk->tcp_state == TCP_SYN_SENT) ? ECONNREFUSED : ECONNRESET;
        sk->tcp_state = TCP_CLOSED;
        sk->tcp_rto_tick = 0;
        sk->tcp_tx_len = 0;
        return;
    }

    /* Active open: waiting for SYN|ACK */
    if (sk->tcp_state == TCP_SYN_SENT) {
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK) &&
            ack == sk->snd_nxt) {
            sk->snd_una = ack;
            sk->snd_wnd = win;
            sk->rcv_nxt = seq + 1U;
            sk->tcp_state = TCP_ESTABLISHED;
            sk->connected = true;
            sk->tcp_rto_tick = 0;
            sk->tcp_retries = 0;
            tcp_send_seg_locked(sk, sk->snd_nxt, TCP_FLAG_ACK, NULL, 0);
        }
        return;
    }

    /* Passive open: waiting for final ACK of 3-way handshake */
    if (sk->tcp_state == TCP_SYN_RCVD) {
        if ((flags & TCP_FLAG_ACK) && ack == sk->snd_nxt) {
            sk->snd_una = ack;
            sk->snd_wnd = win;
            sk->tcp_state = TCP_ESTABLISHED;
            sk->tcp_rto_tick = 0;
            sk->tcp_retries = 0;
            if (plen > 0 && seq == sk->rcv_nxt) {
                size_t pushed = tcp_rx_push_locked(sk, payload, plen);
                sk->rcv_nxt += (uint32_t)pushed;
                tcp_send_seg_locked(sk, sk->snd_nxt, TCP_FLAG_ACK, NULL, 0);
            }
        }
        return;
    }

    /* Process ACK in ESTABLISHED / FIN_WAIT_* / CLOSE_WAIT / CLOSING / LAST_ACK */
    if (flags & TCP_FLAG_ACK) {
        int32_t diff = (int32_t)(ack - sk->snd_una);
        int32_t max_ack = (int32_t)(sk->snd_nxt - sk->snd_una);
        if (diff > 0 && diff <= max_ack) {
            size_t acked = (size_t)diff;
            if (sk->tcp_tx_len > 0) {
                size_t consume = (acked > sk->tcp_tx_len) ? sk->tcp_tx_len : acked;
                if (consume < sk->tcp_tx_len) {
                    memmove(sk->tcp_tx_buf, sk->tcp_tx_buf + consume, sk->tcp_tx_len - consume);
                }
                sk->tcp_tx_len -= consume;
            }
            sk->snd_una = ack;
            sk->snd_wnd = win;
            sk->tcp_retries = 0;

            if (sk->snd_una == sk->snd_nxt) {
                sk->tcp_rto_tick = 0;
                if (sk->tcp_state == TCP_FIN_WAIT_1) {
                    sk->tcp_state = TCP_FIN_WAIT_2;
                } else if (sk->tcp_state == TCP_CLOSING) {
                    sk->tcp_state = TCP_TIME_WAIT;
                    sk->tcp_tw_tick = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
                } else if (sk->tcp_state == TCP_LAST_ACK) {
                    sk->tcp_state = TCP_CLOSED;
                }
            } else {
                sk->tcp_rto_tick = timer_get_ticks() + TCP_RTO_TICKS;
            }
        } else {
            sk->snd_wnd = win;
        }
    }

    /* Process incoming payload */
    bool need_ack = false;
    if (plen > 0) {
        int32_t offset = (int32_t)(sk->rcv_nxt - seq);
        if (offset >= 0 && (size_t)offset < plen) {
            const uint8_t *new_data = payload + offset;
            size_t new_len = plen - (size_t)offset;
            size_t pushed = tcp_rx_push_locked(sk, new_data, new_len);
            sk->rcv_nxt += (uint32_t)pushed;
            need_ack = true;
        } else {
            /* Duplicate or out-of-order segment: send dup ACK */
            need_ack = true;
        }
    }

    /* Process incoming FIN */
    if (flags & TCP_FLAG_FIN) {
        uint32_t fin_seq = seq + (uint32_t)plen;
        if (fin_seq == sk->rcv_nxt) {
            sk->rcv_nxt++;
            sk->tcp_peer_fin = true;
            need_ack = true;
            if (sk->tcp_state == TCP_ESTABLISHED) {
                sk->tcp_state = TCP_CLOSE_WAIT;
            } else if (sk->tcp_state == TCP_FIN_WAIT_1) {
                sk->tcp_state = TCP_CLOSING;
            } else if (sk->tcp_state == TCP_FIN_WAIT_2) {
                sk->tcp_state = TCP_TIME_WAIT;
                sk->tcp_tw_tick = timer_get_ticks() + TCP_TIMEWAIT_TICKS;
            }
        } else {
            need_ack = true;
        }
    }

    if (need_ack && sk->tcp_state != TCP_CLOSED) {
        tcp_send_seg_locked(sk, sk->snd_nxt, TCP_FLAG_ACK, NULL, 0);
    }
}

void tcp_timer_step_locked(void) {
    uint64_t now = timer_get_ticks();

    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct myos_socket *sk = sock_get_slot_locked(i);
        if (!sk || !sk->used || sk->type != SOCK_STREAM) {
            continue;
        }

        if (sk->tcp_state == TCP_TIME_WAIT && now >= sk->tcp_tw_tick) {
            sk->tcp_state = TCP_CLOSED;
        }

        if (sk->tcp_state == TCP_CLOSED && sk->closed_by_user) {
            sock_free_locked(sk);
            continue;
        }

        if (sk->tcp_rto_tick == 0 || now < sk->tcp_rto_tick) {
            continue;
        }

        if (++sk->tcp_retries > TCP_MAX_RETRIES) {
            sk->last_error = ETIMEDOUT;
            sk->tcp_reset = true;
            sk->tcp_state = TCP_CLOSED;
            sk->tcp_rto_tick = 0;
            sk->tcp_tx_len = 0;
            if (sk->closed_by_user) {
                sock_free_locked(sk);
            }
            continue;
        }

        sk->tcp_rto_tick = now + (TCP_RTO_TICKS << (sk->tcp_retries > 3 ? 3 : sk->tcp_retries));
        if (sk->tcp_state == TCP_SYN_SENT) {
            tcp_send_seg_locked(sk, sk->snd_una, TCP_FLAG_SYN, NULL, 0);
        } else if (sk->tcp_state == TCP_SYN_RCVD) {
            tcp_send_seg_locked(sk, sk->snd_una, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0);
        } else if (sk->tcp_tx_len > 0) {
            tcp_send_txbuf_locked(sk);
        } else if (sk->tcp_fin_sent &&
                   (sk->tcp_state == TCP_FIN_WAIT_1 || sk->tcp_state == TCP_LAST_ACK)) {
            tcp_send_seg_locked(sk, sk->snd_nxt - 1U, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
        }
    }
}

/* ---------- Socket-facing TCP operations ---------- */

int tcp_connect(struct myos_socket *sk, uint32_t dst_ip, uint16_t dst_port, bool nonblock) {
    if (dst_port == 0) {
        return -EINVAL;
    }
    if (!net_resolve_arp(dst_ip, 50ULL)) {
        return -ENETUNREACH;
    }

    net_lock();
    if (sk->tcp_state != TCP_CLOSED) {
        int err = (sk->tcp_state == TCP_ESTABLISHED) ? -EISCONN : -EINVAL;
        net_unlock();
        return err;
    }
    if (!tcp_ensure_bufs_locked(sk)) {
        net_unlock();
        return -ENOMEM;
    }
    if (!sk->bound) {
        sk->local_port = sock_alloc_ephemeral_port_locked(SOCK_STREAM);
        sk->local_ip = (dst_ip == NET_LOOPBACK) ? NET_LOOPBACK : net_local_ip();
        sk->bound = true;
    }

    sk->remote_ip   = dst_ip;
    sk->remote_port = dst_port;
    sk->snd_una     = next_iss_locked();
    sk->snd_nxt     = sk->snd_una + 1U;
    sk->snd_wnd     = TCP_TX_BUF_SIZE;
    sk->rcv_nxt     = 0;
    sk->tcp_state   = TCP_SYN_SENT;
    sk->tcp_reset   = false;
    sk->tcp_peer_fin = false;
    sk->tcp_fin_sent = false;
    sk->tcp_retries = 0;
    sk->last_error  = 0;
    sk->tcp_rto_tick = timer_get_ticks() + TCP_RTO_TICKS;

    tcp_send_seg_locked(sk, sk->snd_una, TCP_FLAG_SYN, NULL, 0);
    net_unlock();

    net_flush_loopback();
    virtio_net_poll_rx();

    if (nonblock) {
        return -EINPROGRESS;
    }

    uint64_t deadline = timer_get_ticks() + 500ULL; /* 5s connect timeout */
    net_lock();
    while (sk->tcp_state == TCP_SYN_SENT) {
        if (task_has_pending_signal(task_current())) {
            net_unlock();
            return -EINTR;
        }
        if (timer_get_ticks() >= deadline) {
            sk->tcp_state = TCP_CLOSED;
            sk->tcp_rto_tick = 0;
            net_unlock();
            return -ETIMEDOUT;
        }
        uint64_t step = timer_get_ticks() + 5ULL;
        if (step > deadline) step = deadline;
        task_sleep_timeout(net_wait_chan(), net_lock_ptr(), step);
        net_unlock();
        net_flush_loopback();
        virtio_net_poll_rx();
        net_lock();
    }

    int rc = 0;
    if (sk->tcp_state != TCP_ESTABLISHED && sk->tcp_state != TCP_CLOSE_WAIT) {
        rc = sk->last_error ? -sk->last_error : -ECONNREFUSED;
    }
    net_unlock();
    return rc;
}

int tcp_listen(struct myos_socket *sk, int backlog) {
    UNUSED(backlog);
    net_lock();
    if (!sk->bound) {
        sk->local_port = sock_alloc_ephemeral_port_locked(SOCK_STREAM);
        sk->bound = true;
    }
    sk->tcp_state = TCP_LISTEN;
    sk->backlog_count = 0;
    net_unlock();
    return 0;
}

struct myos_socket *tcp_accept(struct myos_socket *sk, bool nonblock, int *err_out) {
    net_lock();
    if (sk->tcp_state != TCP_LISTEN) {
        net_unlock();
        if (err_out) *err_out = -EINVAL;
        return NULL;
    }

    for (;;) {
        for (int i = 0; i < sk->backlog_count; i++) {
            struct myos_socket *child = sock_get_slot_locked(sk->backlog[i]);
            if (child && child->used &&
                (child->tcp_state == TCP_ESTABLISHED || child->tcp_state == TCP_CLOSE_WAIT)) {
                for (int j = i; j + 1 < sk->backlog_count; j++) {
                    sk->backlog[j] = sk->backlog[j + 1];
                }
                sk->backlog_count--;
                child->parent_id = -1;
                net_unlock();
                return child;
            }
        }

        if (nonblock) {
            net_unlock();
            if (err_out) *err_out = -EAGAIN;
            return NULL;
        }
        if (task_has_pending_signal(task_current())) {
            net_unlock();
            if (err_out) *err_out = -EINTR;
            return NULL;
        }
        task_sleep_timeout(net_wait_chan(), net_lock_ptr(), timer_get_ticks() + 5ULL);
        net_unlock();
        net_flush_loopback();
        virtio_net_poll_rx();
        net_lock();
    }
}

ssize_t tcp_send(struct myos_socket *sk, const void *buf, size_t len, bool nonblock) {
    if (len == 0) return 0;
    const uint8_t *src = (const uint8_t *)buf;
    size_t total = 0;

    net_lock();
    while (total < len) {
        if (sk->tcp_reset) {
            net_unlock();
            return (total > 0) ? (ssize_t)total : -ECONNRESET;
        }
        if (sk->tcp_state != TCP_ESTABLISHED && sk->tcp_state != TCP_CLOSE_WAIT) {
            net_unlock();
            return (total > 0) ? (ssize_t)total : -EPIPE;
        }
        if (sk->tcp_tx_len > 0) {
            if (nonblock) {
                net_unlock();
                return (total > 0) ? (ssize_t)total : -EAGAIN;
            }
            if (task_has_pending_signal(task_current())) {
                net_unlock();
                return (total > 0) ? (ssize_t)total : -EINTR;
            }
            task_sleep_timeout(net_wait_chan(), net_lock_ptr(), timer_get_ticks() + 5ULL);
            net_unlock();
            net_flush_loopback();
            virtio_net_poll_rx();
            net_lock();
            continue;
        }

        size_t chunk = len - total;
        if (chunk > TCP_TX_BUF_SIZE) chunk = TCP_TX_BUF_SIZE;
        if (sk->snd_wnd > 0 && chunk > sk->snd_wnd) chunk = sk->snd_wnd;
        if (chunk == 0) chunk = 1;

        memcpy(sk->tcp_tx_buf, src + total, chunk);
        sk->tcp_tx_len = chunk;
        sk->snd_nxt += (uint32_t)chunk;
        sk->tcp_retries = 0;
        tcp_send_txbuf_locked(sk);
        total += chunk;

        net_unlock();
        net_flush_loopback();
        virtio_net_poll_rx();
        net_lock();
    }
    net_unlock();
    return (ssize_t)total;
}

ssize_t tcp_recv(struct myos_socket *sk, void *buf, size_t len, bool nonblock) {
    if (len == 0) return 0;

    net_lock();
    uint64_t deadline = sk->rcv_timeout_ticks
                            ? (timer_get_ticks() + sk->rcv_timeout_ticks)
                            : 0ULL;
    for (;;) {
        if (sk->tcp_rx_count > 0) {
            size_t n = tcp_rx_pop_locked(sk, (uint8_t *)buf, len);
            net_unlock();
            return (ssize_t)n;
        }
        if (sk->tcp_peer_fin || sk->tcp_state == TCP_CLOSE_WAIT ||
            sk->tcp_state == TCP_TIME_WAIT || sk->tcp_state == TCP_LAST_ACK) {
            net_unlock();
            return 0; /* EOF */
        }
        if (sk->tcp_reset) {
            net_unlock();
            return -ECONNRESET;
        }
        if (sk->tcp_state == TCP_CLOSED) {
            net_unlock();
            return 0;
        }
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
}

int tcp_shutdown_wr(struct myos_socket *sk) {
    net_lock();
    if (!sk->tcp_fin_sent &&
        (sk->tcp_state == TCP_ESTABLISHED || sk->tcp_state == TCP_CLOSE_WAIT)) {
        /* Wait briefly if TX buffer has unacked data */
        uint64_t dl = timer_get_ticks() + 100ULL;
        while (sk->tcp_tx_len > 0 && timer_get_ticks() < dl && !sk->tcp_reset) {
            task_sleep_timeout(net_wait_chan(), net_lock_ptr(), timer_get_ticks() + 2ULL);
            net_unlock();
            net_flush_loopback();
            virtio_net_poll_rx();
            net_lock();
        }
        sk->tcp_fin_sent = true;
        uint32_t fin_seq = sk->snd_nxt;
        sk->snd_nxt++;
        sk->tcp_state = (sk->tcp_state == TCP_ESTABLISHED) ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
        sk->tcp_rto_tick = timer_get_ticks() + TCP_RTO_TICKS;
        tcp_send_seg_locked(sk, fin_seq, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    }
    net_unlock();
    net_flush_loopback();
    return 0;
}

void tcp_close(struct myos_socket *sk) {
    tcp_shutdown_wr(sk);

    net_lock();
    sk->closed_by_user = true;
    if (sk->tcp_state == TCP_LISTEN) {
        /* Clean up unaccepted backlog children */
        for (int i = 0; i < sk->backlog_count; i++) {
            struct myos_socket *c = sock_get_slot_locked(sk->backlog[i]);
            if (c && c->used) {
                sock_free_locked(c);
            }
        }
        sk->backlog_count = 0;
        sock_free_locked(sk);
    } else if (sk->tcp_state == TCP_CLOSED || sk->tcp_state == TCP_SYN_SENT) {
        sock_free_locked(sk);
    }
    net_unlock();
    net_flush_loopback();
}

short tcp_poll_locked(const struct myos_socket *sk, short events) {
    short rev = 0;
    if (sk->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < sk->backlog_count; i++) {
            struct myos_socket *c = sock_get_slot_locked(sk->backlog[i]);
            if (c && c->used &&
                (c->tcp_state == TCP_ESTABLISHED || c->tcp_state == TCP_CLOSE_WAIT)) {
                rev |= (short)(events & POLLIN);
                break;
            }
        }
        return rev;
    }

    if (sk->tcp_reset) {
        rev |= POLLERR | POLLHUP;
    }
    if (sk->tcp_rx_count > 0 || sk->tcp_peer_fin || sk->tcp_state == TCP_CLOSE_WAIT) {
        rev |= (short)(events & POLLIN);
    }
    if (sk->tcp_peer_fin) {
        rev |= POLLHUP;
    }
    if ((sk->tcp_state == TCP_ESTABLISHED || sk->tcp_state == TCP_CLOSE_WAIT) &&
        sk->tcp_tx_len == 0) {
        rev |= (short)(events & POLLOUT);
    }
    return rev;
}
