#include "net/net.h"
#include "arch/riscv64/csr.h"
#include "arch/riscv64/trap.h"
#include "drivers/virtio_net.h"
#include "kprintf.h"
#include "net/socket.h"
#include "proc/task.h"
#include "string.h"

#define ARP_CACHE_SIZE 16U
#define LO_RING_SIZE   16U
#define MAX_IPV4_PKT   1500U

#define ARP_HTYPE_ETH  1U
#define ARP_OPER_REQ   1U
#define ARP_OPER_REP   2U

#define ICMP_ECHO_REPLY   0U
#define ICMP_ECHO_REQUEST 8U

struct eth_hdr {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
} __attribute__((packed));

struct arp_pkt {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t oper;
    uint8_t  sha[6];
    uint32_t spa;
    uint8_t  tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct ipv4_hdr {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t csum;
    uint32_t src_ip;
    uint32_t dst_ip;
} __attribute__((packed));

struct icmp_hdr {
    uint8_t  type;
    uint8_t  code;
    uint16_t csum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed));

struct udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t len;
    uint16_t csum;
} __attribute__((packed));

struct arp_entry {
    uint32_t ip;
    uint8_t  mac[6];
    bool     valid;
    uint64_t stamp;
};

struct lo_pkt {
    uint16_t len;
    uint8_t  data[MAX_IPV4_PKT];
};

static struct spinlock g_net_lock = SPINLOCK_INIT("net");
static int g_net_wait_chan;
static bool g_net_ready = false;
static uint8_t g_mac[6];
static uint32_t g_local_ip = NET_LOCAL_IP;
static uint32_t g_netmask  = NET_NETMASK;
static uint32_t g_gateway  = NET_GATEWAY_IP;
static uint32_t g_dns_ip   = NET_DNS_IP;
static uint16_t g_ip_id    = 1U;
static struct net_stats g_stats;

static struct arp_entry g_arp_cache[ARP_CACHE_SIZE];

/* Single pending IPv4 packet awaiting ARP resolution */
static bool g_arp_pending_valid = false;
static uint32_t g_arp_pending_hop = 0;
static size_t g_arp_pending_len = 0;
static uint8_t g_arp_pending_pkt[MAX_IPV4_PKT];

/* Software loopback queue (127.0.0.1 / 10.0.2.15) */
static struct lo_pkt g_lo_ring[LO_RING_SIZE];
static uint32_t g_lo_head = 0;
static uint32_t g_lo_tail = 0;
static uint32_t g_lo_count = 0;

/* Kernel ping waiter state */
static bool g_kping_waiting = false;
static bool g_kping_got = false;
static uint32_t g_kping_ip = 0;
static uint16_t g_kping_id = 0;
static uint16_t g_kping_seq = 0;

struct spinlock *net_lock_ptr(void) {
    return &g_net_lock;
}

void net_lock(void) {
    spin_lock(&g_net_lock);
}

void net_unlock(void) {
    spin_unlock(&g_net_lock);
}

void *net_wait_chan(void) {
    return &g_net_wait_chan;
}

void net_wakeup_waiters(void) {
    task_wakeup(&g_net_wait_chan);
    poll_notify();
}

uint32_t net_local_ip(void) {
    return g_local_ip;
}

bool net_is_ready(void) {
    return g_net_ready;
}

uint32_t net_next_hop(uint32_t dst_ip) {
    if ((dst_ip & g_netmask) == (g_local_ip & g_netmask)) {
        return dst_ip;
    }
    return g_gateway;
}

/* Endian-independent RFC 1071 checksum returning host-order 16-bit value to pass to htons() */
static uint32_t csum_add(uint32_t sum, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 2) {
        sum += ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += ((uint32_t)p[0] << 8);
    }
    return sum;
}

static uint16_t csum_finish(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return htons((uint16_t)(~sum & 0xFFFFU));
}

uint16_t net_checksum(const void *data, size_t len) {
    return csum_finish(csum_add(0, data, len));
}

uint16_t net_l4_checksum(uint32_t src_ip_host, uint32_t dst_ip_host,
                         uint8_t proto, const void *payload, size_t len) {
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip_host);
    uint32_t dip = htonl(dst_ip_host);
    memcpy(pseudo + 0, &sip, 4);
    memcpy(pseudo + 4, &dip, 4);
    pseudo[8] = 0;
    pseudo[9] = proto;
    pseudo[10] = (uint8_t)((len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(len & 0xFFU);

    uint32_t sum = csum_add(0, pseudo, sizeof(pseudo));
    sum = csum_add(sum, payload, len);
    return csum_finish(sum);
}

/* ---------- Ethernet & ARP ---------- */

static int eth_send_locked(const uint8_t dst_mac[6], uint16_t ethertype,
                           const void *payload, size_t len) {
    if (!virtio_net_is_ready() || len + sizeof(struct eth_hdr) > VIRTIO_NET_MTU) {
        return -1;
    }
    static uint8_t frame[VIRTIO_NET_MTU];
    struct eth_hdr *eh = (struct eth_hdr *)frame;
    memcpy(eh->dst, dst_mac, 6);
    memcpy(eh->src, g_mac, 6);
    eh->type = htons(ethertype);
    memcpy(frame + sizeof(struct eth_hdr), payload, len);

    size_t flen = sizeof(struct eth_hdr) + len;
    if (flen < 60U) {
        memset(frame + flen, 0, 60U - flen);
        flen = 60U;
    }
    int rc = virtio_net_send(frame, flen);
    if (rc == 0) {
        g_stats.tx_packets++;
        g_stats.tx_bytes += flen;
    }
    return rc;
}

bool net_arp_lookup_locked(uint32_t ip, uint8_t mac_out[6]) {
    for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(mac_out, g_arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
}

static void arp_update_locked(uint32_t ip, const uint8_t mac[6]) {
    if (ip == 0) {
        return;
    }
    int free_idx = -1;
    int oldest_idx = 0;
    uint64_t oldest_stamp = ~0ULL;

    for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(g_arp_cache[i].mac, mac, 6);
            g_arp_cache[i].stamp = timer_get_ticks();
            return;
        }
        if (!g_arp_cache[i].valid && free_idx < 0) {
            free_idx = (int)i;
        }
        if (g_arp_cache[i].valid && g_arp_cache[i].stamp < oldest_stamp) {
            oldest_stamp = g_arp_cache[i].stamp;
            oldest_idx = (int)i;
        }
    }

    int slot = (free_idx >= 0) ? free_idx : oldest_idx;
    g_arp_cache[slot].ip = ip;
    memcpy(g_arp_cache[slot].mac, mac, 6);
    g_arp_cache[slot].valid = true;
    g_arp_cache[slot].stamp = timer_get_ticks();
}

int net_arp_send_request_locked(uint32_t target_ip) {
    struct arp_pkt arp;
    memset(&arp, 0, sizeof(arp));
    arp.htype = htons(ARP_HTYPE_ETH);
    arp.ptype = htons(ETH_P_IP);
    arp.hlen  = 6U;
    arp.plen  = 4U;
    arp.oper  = htons(ARP_OPER_REQ);
    memcpy(arp.sha, g_mac, 6);
    arp.spa   = htonl(g_local_ip);
    arp.tpa   = htonl(target_ip);

    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    g_stats.arp_tx++;
    return eth_send_locked(bcast, ETH_P_ARP, &arp, sizeof(arp));
}

static void arp_rx_locked(const uint8_t *data, size_t len) {
    if (len < sizeof(struct arp_pkt)) {
        g_stats.dropped++;
        return;
    }
    const struct arp_pkt *arp = (const struct arp_pkt *)data;
    if (ntohs(arp->htype) != ARP_HTYPE_ETH || ntohs(arp->ptype) != ETH_P_IP ||
        arp->hlen != 6U || arp->plen != 4U) {
        return;
    }

    g_stats.arp_rx++;
    uint32_t spa = ntohl(arp->spa);
    uint32_t tpa = ntohl(arp->tpa);
    uint16_t oper = ntohs(arp->oper);

    arp_update_locked(spa, arp->sha);

    if (oper == ARP_OPER_REQ && tpa == g_local_ip) {
        struct arp_pkt rep;
        rep.htype = htons(ARP_HTYPE_ETH);
        rep.ptype = htons(ETH_P_IP);
        rep.hlen  = 6U;
        rep.plen  = 4U;
        rep.oper  = htons(ARP_OPER_REP);
        memcpy(rep.sha, g_mac, 6);
        rep.spa   = htonl(g_local_ip);
        memcpy(rep.tha, arp->sha, 6);
        rep.tpa   = arp->spa;
        g_stats.arp_tx++;
        eth_send_locked(arp->sha, ETH_P_ARP, &rep, sizeof(rep));
    }

    /* Flush any packet parked waiting for this next-hop MAC */
    if (g_arp_pending_valid && g_arp_pending_hop == spa) {
        g_arp_pending_valid = false;
        eth_send_locked(arp->sha, ETH_P_IP, g_arp_pending_pkt, g_arp_pending_len);
    }
}

/* ---------- IPv4 / ICMP / UDP ---------- */

int net_send_ipv4_locked(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                         const void *payload, size_t payload_len) {
    if (sizeof(struct ipv4_hdr) + payload_len > MAX_IPV4_PKT) {
        return -1;
    }
    if (src_ip == 0) {
        src_ip = (dst_ip == NET_LOOPBACK) ? NET_LOOPBACK : g_local_ip;
    }

    static uint8_t pkt[MAX_IPV4_PKT];
    struct ipv4_hdr *ip = (struct ipv4_hdr *)pkt;
    size_t tot_len = sizeof(struct ipv4_hdr) + payload_len;

    ip->ver_ihl  = 0x45U;
    ip->tos      = 0U;
    ip->tot_len  = htons((uint16_t)tot_len);
    ip->id       = htons(g_ip_id++);
    ip->frag_off = htons(0x4000U); /* DF */
    ip->ttl      = 64U;
    ip->proto    = proto;
    ip->csum     = 0U;
    ip->src_ip   = htonl(src_ip);
    ip->dst_ip   = htonl(dst_ip);
    ip->csum     = net_checksum(ip, sizeof(struct ipv4_hdr));

    if (payload_len > 0) {
        memcpy(pkt + sizeof(struct ipv4_hdr), payload, payload_len);
    }

    if (proto == IPPROTO_ICMP) g_stats.icmp_tx++;
    else if (proto == IPPROTO_UDP) g_stats.udp_tx++;
    else if (proto == IPPROTO_TCP) g_stats.tcp_tx++;

    /* Software loopback shortcut (never recursively calls ipv4_rx under lock) */
    if (dst_ip == NET_LOOPBACK || dst_ip == g_local_ip) {
        if (g_lo_count < LO_RING_SIZE) {
            struct lo_pkt *slot = &g_lo_ring[g_lo_tail];
            slot->len = (uint16_t)tot_len;
            memcpy(slot->data, pkt, tot_len);
            g_lo_tail = (g_lo_tail + 1U) % LO_RING_SIZE;
            g_lo_count++;
            g_stats.tx_packets++;
            g_stats.tx_bytes += tot_len;
            return 0;
        }
        g_stats.dropped++;
        return -1;
    }

    uint32_t hop = net_next_hop(dst_ip);
    uint8_t dst_mac[6];
    if (!net_arp_lookup_locked(hop, dst_mac)) {
        g_arp_pending_hop = hop;
        g_arp_pending_len = tot_len;
        memcpy(g_arp_pending_pkt, pkt, tot_len);
        g_arp_pending_valid = true;
        net_arp_send_request_locked(hop);
        return 0;
    }

    return eth_send_locked(dst_mac, ETH_P_IP, pkt, tot_len);
}

int net_send_udp_locked(uint32_t src_ip, uint16_t src_port,
                        uint32_t dst_ip, uint16_t dst_port,
                        const void *payload, size_t payload_len) {
    if (sizeof(struct udp_hdr) + payload_len > MAX_IPV4_PKT - sizeof(struct ipv4_hdr)) {
        return -1;
    }
    if (src_ip == 0) {
        src_ip = (dst_ip == NET_LOOPBACK) ? NET_LOOPBACK : g_local_ip;
    }

    static uint8_t ubuf[MAX_IPV4_PKT];
    struct udp_hdr *uh = (struct udp_hdr *)ubuf;
    size_t ulen = sizeof(struct udp_hdr) + payload_len;
    uh->src_port = htons(src_port);
    uh->dst_port = htons(dst_port);
    uh->len      = htons((uint16_t)ulen);
    uh->csum     = 0U;
    if (payload_len > 0) {
        memcpy(ubuf + sizeof(struct udp_hdr), payload, payload_len);
    }
    uint16_t cs = net_l4_checksum(src_ip, dst_ip, IPPROTO_UDP, ubuf, ulen);
    uh->csum = (cs == 0U) ? 0xFFFFU : cs;

    return net_send_ipv4_locked(src_ip, dst_ip, IPPROTO_UDP, ubuf, ulen);
}

static void icmp_rx_locked(uint32_t src_ip, uint32_t dst_ip,
                           const uint8_t *data, size_t len) {
    if (len < sizeof(struct icmp_hdr)) {
        g_stats.dropped++;
        return;
    }
    g_stats.icmp_rx++;

    const struct icmp_hdr *ih = (const struct icmp_hdr *)data;
    if (ih->type == ICMP_ECHO_REQUEST && ih->code == 0) {
        static uint8_t reply[MAX_IPV4_PKT];
        if (len <= sizeof(reply) - sizeof(struct ipv4_hdr)) {
            memcpy(reply, data, len);
            struct icmp_hdr *rh = (struct icmp_hdr *)reply;
            rh->type = ICMP_ECHO_REPLY;
            rh->csum = 0U;
            rh->csum = net_checksum(reply, len);
            net_send_ipv4_locked(dst_ip, src_ip, IPPROTO_ICMP, reply, len);
        }
        return;
    }

    if (ih->type == ICMP_ECHO_REPLY) {
        if (g_kping_waiting && src_ip == g_kping_ip &&
            ntohs(ih->id) == g_kping_id && ntohs(ih->seq) == g_kping_seq) {
            g_kping_got = true;
        }
    }

    sock_icmp_rx_locked(src_ip, data, len);
}

static void udp_rx_locked(uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t *data, size_t len) {
    UNUSED(dst_ip);
    if (len < sizeof(struct udp_hdr)) {
        g_stats.dropped++;
        return;
    }
    const struct udp_hdr *uh = (const struct udp_hdr *)data;
    uint16_t ulen = ntohs(uh->len);
    if (ulen < sizeof(struct udp_hdr) || ulen > len) {
        g_stats.dropped++;
        return;
    }
    g_stats.udp_rx++;

    uint16_t sport = ntohs(uh->src_port);
    uint16_t dport = ntohs(uh->dst_port);
    sock_udp_rx_locked(src_ip, sport, dport, data + sizeof(struct udp_hdr),
                       ulen - sizeof(struct udp_hdr));
}

static void ipv4_rx_locked(const uint8_t *data, size_t len) {
    if (len < sizeof(struct ipv4_hdr)) {
        g_stats.dropped++;
        return;
    }
    const struct ipv4_hdr *ip = (const struct ipv4_hdr *)data;
    uint8_t ver = (ip->ver_ihl >> 4) & 0xFU;
    size_t ihl = (size_t)(ip->ver_ihl & 0xFU) * 4U;
    if (ver != 4U || ihl < sizeof(struct ipv4_hdr) || ihl > len) {
        g_stats.dropped++;
        return;
    }
    uint16_t tot_len = ntohs(ip->tot_len);
    if (tot_len < ihl || tot_len > len) {
        g_stats.dropped++;
        return;
    }

    uint32_t src_ip = ntohl(ip->src_ip);
    uint32_t dst_ip = ntohl(ip->dst_ip);
    if (dst_ip != g_local_ip && dst_ip != NET_LOOPBACK && dst_ip != 0xFFFFFFFFU) {
        return;
    }

    const uint8_t *payload = data + ihl;
    size_t plen = tot_len - ihl;

    switch (ip->proto) {
        case IPPROTO_ICMP:
            icmp_rx_locked(src_ip, dst_ip, payload, plen);
            break;
        case IPPROTO_UDP:
            udp_rx_locked(src_ip, dst_ip, payload, plen);
            break;
        case IPPROTO_TCP:
            g_stats.tcp_rx++;
            tcp_rx_locked(src_ip, dst_ip, payload, plen);
            break;
        default:
            break;
    }
}

void net_rx_frame(const void *frame, size_t len) {
    if (!frame || len < sizeof(struct eth_hdr)) {
        return;
    }
    const struct eth_hdr *eh = (const struct eth_hdr *)frame;
    uint16_t etype = ntohs(eh->type);

    spin_lock(&g_net_lock);
    g_stats.rx_packets++;
    g_stats.rx_bytes += len;

    const uint8_t *payload = (const uint8_t *)frame + sizeof(struct eth_hdr);
    size_t plen = len - sizeof(struct eth_hdr);

    if (etype == ETH_P_ARP) {
        arp_rx_locked(payload, plen);
    } else if (etype == ETH_P_IP) {
        ipv4_rx_locked(payload, plen);
    }
    spin_unlock(&g_net_lock);

    net_wakeup_waiters();
}

void net_flush_loopback(void) {
    bool did_any = false;
    static uint8_t pkt_copy[MAX_IPV4_PKT];

    spin_lock(&g_net_lock);
    for (int iter = 0; iter < 32 && g_lo_count > 0; iter++) {
        struct lo_pkt *slot = &g_lo_ring[g_lo_head];
        size_t plen = slot->len;
        memcpy(pkt_copy, slot->data, plen);
        g_lo_head = (g_lo_head + 1U) % LO_RING_SIZE;
        g_lo_count--;

        g_stats.rx_packets++;
        g_stats.rx_bytes += plen;
        ipv4_rx_locked(pkt_copy, plen);
        did_any = true;
    }
    spin_unlock(&g_net_lock);

    if (did_any) {
        net_wakeup_waiters();
    }
}

bool net_resolve_arp(uint32_t dst_ip, uint64_t timeout_ticks) {
    if (dst_ip == NET_LOOPBACK || dst_ip == g_local_ip) {
        return true;
    }
    uint32_t hop = net_next_hop(dst_ip);
    uint8_t mac[6];

    spin_lock(&g_net_lock);
    if (net_arp_lookup_locked(hop, mac)) {
        spin_unlock(&g_net_lock);
        return true;
    }
    net_arp_send_request_locked(hop);
    uint64_t deadline = timer_get_ticks() + timeout_ticks;
    uint64_t next_retry = timer_get_ticks() + 20ULL;

    while (timer_get_ticks() < deadline) {
        if (net_arp_lookup_locked(hop, mac)) {
            spin_unlock(&g_net_lock);
            return true;
        }
        if (timer_get_ticks() >= next_retry) {
            net_arp_send_request_locked(hop);
            next_retry = timer_get_ticks() + 20ULL;
        }
        uint64_t step = timer_get_ticks() + 5ULL;
        if (step > deadline) step = deadline;
        task_sleep_timeout(&g_net_wait_chan, &g_net_lock, step);
        spin_unlock(&g_net_lock);
        virtio_net_poll_rx();
        spin_lock(&g_net_lock);
    }

    bool ok = net_arp_lookup_locked(hop, mac);
    spin_unlock(&g_net_lock);
    return ok;
}

int net_ping_ipv4(uint32_t dst_ip, uint16_t seq, uint64_t timeout_ms, uint64_t *rtt_ms_out) {
    if (!g_net_ready && dst_ip != NET_LOOPBACK && dst_ip != g_local_ip) {
        return -1;
    }
    uint64_t timeout_ticks = (timeout_ms * TIMER_FREQ_HZ + 999ULL) / 1000ULL;
    if (timeout_ticks < 10ULL) timeout_ticks = 10ULL;

    if (!net_resolve_arp(dst_ip, 50ULL)) {
        return -1;
    }

    uint8_t echo[40];
    memset(echo, 0, sizeof(echo));
    struct icmp_hdr *ih = (struct icmp_hdr *)echo;
    ih->type = ICMP_ECHO_REQUEST;
    ih->code = 0U;
    ih->id   = htons(0x4D59U);
    ih->seq  = htons(seq);
    for (size_t i = sizeof(struct icmp_hdr); i < sizeof(echo); i++) {
        echo[i] = (uint8_t)('A' + (i % 26));
    }
    ih->csum = net_checksum(echo, sizeof(echo));

    uint64_t start_time = rdtime();

    spin_lock(&g_net_lock);
    g_kping_waiting = true;
    g_kping_got = false;
    g_kping_ip = dst_ip;
    g_kping_id = 0x4D59U;
    g_kping_seq = seq;

    int rc = net_send_ipv4_locked(0, dst_ip, IPPROTO_ICMP, echo, sizeof(echo));
    if (rc != 0) {
        g_kping_waiting = false;
        spin_unlock(&g_net_lock);
        return -1;
    }

    uint64_t deadline = timer_get_ticks() + timeout_ticks;
    while (!g_kping_got && timer_get_ticks() < deadline) {
        spin_unlock(&g_net_lock);
        net_flush_loopback();
        virtio_net_poll_rx();
        spin_lock(&g_net_lock);
        if (g_kping_got) break;
        uint64_t step = timer_get_ticks() + 2ULL;
        if (step > deadline) step = deadline;
        task_sleep_timeout(&g_net_wait_chan, &g_net_lock, step);
    }

    bool got = g_kping_got;
    g_kping_waiting = false;
    spin_unlock(&g_net_lock);

    if (got && rtt_ms_out) {
        uint64_t elapsed = rdtime() - start_time;
        *rtt_ms_out = (elapsed * 1000ULL) / TIMEBASE_HZ;
    }
    return got ? 0 : -1;
}

static void net_daemon_thread(void *arg) {
    UNUSED(arg);
    for (;;) {
        virtio_net_poll_rx();
        net_flush_loopback();

        spin_lock(&g_net_lock);
        tcp_timer_step_locked();
        spin_unlock(&g_net_lock);

        net_flush_loopback();
        task_sleep_ticks(5ULL);
    }
}

void net_init(void) {
    memset(&g_stats, 0, sizeof(g_stats));
    memset(g_arp_cache, 0, sizeof(g_arp_cache));
    g_arp_pending_valid = false;
    g_lo_head = g_lo_tail = g_lo_count = 0;

    socket_subsystem_init();

    if (virtio_net_is_ready()) {
        virtio_net_get_mac(g_mac);
        g_net_ready = true;
        kprintf("[init] net stack ready: ip=10.0.2.15/24 gw=10.0.2.2 dns=10.0.2.3\n");
    } else {
        g_net_ready = false;
        kprintf("[init] net stack ready (loopback-only; no virtio-net NIC)\n");
    }
}

void net_start_daemon(void) {
    int pid = kthread_create("netd", net_daemon_thread, NULL);
    if (pid < 0) {
        kprintf("[net ] WARNING: failed to spawn netd\n");
    }
}

/* ---------- /proc/net & netinfo formatting ---------- */

static void nf_char(char *buf, size_t cap, size_t *pos, char c) {
    if (*pos + 1 < cap) {
        buf[(*pos)++] = c;
        buf[*pos] = '\0';
    }
}

static void nf_str(char *buf, size_t cap, size_t *pos, const char *s) {
    while (*s) nf_char(buf, cap, pos, *s++);
}

static void nf_u64(char *buf, size_t cap, size_t *pos, uint64_t val) {
    char tmp[24];
    int i = 0;
    if (val == 0) { nf_char(buf, cap, pos, '0'); return; }
    while (val > 0) { tmp[i++] = (char)('0' + (val % 10ULL)); val /= 10ULL; }
    while (i > 0) nf_char(buf, cap, pos, tmp[--i]);
}

static void nf_hex2(char *buf, size_t cap, size_t *pos, uint8_t v) {
    static const char hex[] = "0123456789abcdef";
    nf_char(buf, cap, pos, hex[(v >> 4) & 0xFU]);
    nf_char(buf, cap, pos, hex[v & 0xFU]);
}

static void nf_ip(char *buf, size_t cap, size_t *pos, uint32_t ip) {
    nf_u64(buf, cap, pos, (ip >> 24) & 0xFFU); nf_char(buf, cap, pos, '.');
    nf_u64(buf, cap, pos, (ip >> 16) & 0xFFU); nf_char(buf, cap, pos, '.');
    nf_u64(buf, cap, pos, (ip >>  8) & 0xFFU); nf_char(buf, cap, pos, '.');
    nf_u64(buf, cap, pos, ip & 0xFFU);
}

size_t net_format_proc(char *buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    buf[0] = '\0';
    size_t pos = 0;

    spin_lock(&g_net_lock);
    struct net_stats st = g_stats;
    struct arp_entry arp_copy[ARP_CACHE_SIZE];
    memcpy(arp_copy, g_arp_cache, sizeof(arp_copy));
    spin_unlock(&g_net_lock);

    nf_str(buf, cap, &pos, "Interface: eth0 (virtio-net MMIO v2)\nMAC:       ");
    for (int i = 0; i < 6; i++) {
        if (i > 0) nf_char(buf, cap, &pos, ':');
        nf_hex2(buf, cap, &pos, g_mac[i]);
    }
    nf_str(buf, cap, &pos, "\nIPv4:      "); nf_ip(buf, cap, &pos, g_local_ip);
    nf_str(buf, cap, &pos, "/24\nGateway:   "); nf_ip(buf, cap, &pos, g_gateway);
    nf_str(buf, cap, &pos, "\nDNS:       "); nf_ip(buf, cap, &pos, g_dns_ip);
    nf_str(buf, cap, &pos, "\nRX:        "); nf_u64(buf, cap, &pos, st.rx_packets);
    nf_str(buf, cap, &pos, " pkts ("); nf_u64(buf, cap, &pos, st.rx_bytes);
    nf_str(buf, cap, &pos, " B)\nTX:        "); nf_u64(buf, cap, &pos, st.tx_packets);
    nf_str(buf, cap, &pos, " pkts ("); nf_u64(buf, cap, &pos, st.tx_bytes);
    nf_str(buf, cap, &pos, " B)\nProtos:    arp="); nf_u64(buf, cap, &pos, st.arp_rx);
    nf_char(buf, cap, &pos, '/'); nf_u64(buf, cap, &pos, st.arp_tx);
    nf_str(buf, cap, &pos, " icmp="); nf_u64(buf, cap, &pos, st.icmp_rx);
    nf_char(buf, cap, &pos, '/'); nf_u64(buf, cap, &pos, st.icmp_tx);
    nf_str(buf, cap, &pos, " udp="); nf_u64(buf, cap, &pos, st.udp_rx);
    nf_char(buf, cap, &pos, '/'); nf_u64(buf, cap, &pos, st.udp_tx);
    nf_str(buf, cap, &pos, " tcp="); nf_u64(buf, cap, &pos, st.tcp_rx);
    nf_char(buf, cap, &pos, '/'); nf_u64(buf, cap, &pos, st.tcp_tx);
    nf_str(buf, cap, &pos, " drop="); nf_u64(buf, cap, &pos, st.dropped);
    nf_str(buf, cap, &pos, "\nARP Cache:\n");

    for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!arp_copy[i].valid) continue;
        nf_str(buf, cap, &pos, "  ");
        nf_ip(buf, cap, &pos, arp_copy[i].ip);
        nf_str(buf, cap, &pos, " -> ");
        for (int j = 0; j < 6; j++) {
            if (j > 0) nf_char(buf, cap, &pos, ':');
            nf_hex2(buf, cap, &pos, arp_copy[i].mac[j]);
        }
        nf_char(buf, cap, &pos, '\n');
    }

    if (pos + 1 < cap) {
        pos += sock_format_proc(buf + pos, cap - pos);
    }
    return pos;
}

void net_print_info(void) {
    char buf[1536];
    net_format_proc(buf, sizeof(buf));
    kprintf("%s", buf);
}
