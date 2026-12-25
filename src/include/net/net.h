#ifndef MYOS_NET_NET_H
#define MYOS_NET_NET_H

#include "lib/spinlock.h"
#include "types.h"

/* Host-order IPv4 helper */
#define IPV4(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* Default QEMU SLIRP user-mode network configuration */
#define NET_LOCAL_IP   IPV4(10, 0, 2, 15)
#define NET_NETMASK    IPV4(255, 255, 255, 0)
#define NET_GATEWAY_IP IPV4(10, 0, 2, 2)
#define NET_DNS_IP     IPV4(10, 0, 2, 3)
#define NET_LOOPBACK   IPV4(127, 0, 0, 1)

/* Ethernet types */
#define ETH_P_IP  0x0800U
#define ETH_P_ARP 0x0806U

/* IPv4 protocols */
#define IPPROTO_ICMP 1U
#define IPPROTO_TCP  6U
#define IPPROTO_UDP  17U

/* Byte-order conversion (RISC-V is little-endian) */
static inline uint16_t htons(uint16_t x) {
    return (uint16_t)((x << 8) | (x >> 8));
}

static inline uint16_t ntohs(uint16_t x) {
    return htons(x);
}

static inline uint32_t htonl(uint32_t x) {
    return ((x & 0x000000FFU) << 24) |
           ((x & 0x0000FF00U) << 8)  |
           ((x & 0x00FF0000U) >> 8)  |
           ((x & 0xFF000000U) >> 24);
}

static inline uint32_t ntohl(uint32_t x) {
    return htonl(x);
}

struct net_stats {
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t arp_rx;
    uint64_t arp_tx;
    uint64_t icmp_rx;
    uint64_t icmp_tx;
    uint64_t udp_rx;
    uint64_t udp_tx;
    uint64_t tcp_rx;
    uint64_t tcp_tx;
    uint64_t dropped;
};

/* Core network stack lifecycle */
void net_init(void);
void net_start_daemon(void);
bool net_is_ready(void);
void net_rx_frame(const void *frame, size_t len);
void net_flush_loopback(void);

/* Shared network lock & wait channel */
struct spinlock *net_lock_ptr(void);
void net_lock(void);
void net_unlock(void);
void *net_wait_chan(void);
void net_wakeup_waiters(void);

/* Checksum helpers */
uint16_t net_checksum(const void *data, size_t len);
uint16_t net_l4_checksum(uint32_t src_ip_host, uint32_t dst_ip_host,
                         uint8_t proto, const void *payload, size_t len);

/* Layer 2/3 transmit helpers (caller holds g_net_lock) */
uint32_t net_local_ip(void);
uint32_t net_next_hop(uint32_t dst_ip);
bool net_arp_lookup_locked(uint32_t ip, uint8_t mac_out[6]);
int net_arp_send_request_locked(uint32_t target_ip);
int net_send_ipv4_locked(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                         const void *payload, size_t payload_len);
int net_send_udp_locked(uint32_t src_ip, uint16_t src_port,
                        uint32_t dst_ip, uint16_t dst_port,
                        const void *payload, size_t payload_len);

/* Blocking ARP pre-resolution & kernel diagnostics */
bool net_resolve_arp(uint32_t dst_ip, uint64_t timeout_ticks);
int net_ping_ipv4(uint32_t dst_ip, uint16_t seq, uint64_t timeout_ms, uint64_t *rtt_ms_out);
size_t net_format_proc(char *buf, size_t cap);
void net_print_info(void);

/* L4 RX hooks implemented by socket.c / tcp.c (called under g_net_lock) */
void sock_icmp_rx_locked(uint32_t src_ip, const uint8_t *icmp_data, size_t len);
void sock_udp_rx_locked(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                        const uint8_t *payload, size_t len);
void tcp_rx_locked(uint32_t src_ip, uint32_t dst_ip, const uint8_t *seg, size_t len);
void tcp_timer_step_locked(void);

#endif /* MYOS_NET_NET_H */
