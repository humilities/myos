#include "drivers/virtio_net.h"
#include "drivers/virtio_blk.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/pmm.h"
#include "net/net.h"
#include "string.h"

/* VirtIO MMIO v2 register offsets */
#define VIRTIO_MMIO_MAGIC_VALUE         0x000U
#define VIRTIO_MMIO_VERSION             0x004U
#define VIRTIO_MMIO_DEVICE_ID           0x008U
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010U
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014U
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020U
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024U
#define VIRTIO_MMIO_QUEUE_SEL           0x030U
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034U
#define VIRTIO_MMIO_QUEUE_NUM           0x038U
#define VIRTIO_MMIO_QUEUE_READY         0x044U
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050U
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060U
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064U
#define VIRTIO_MMIO_STATUS              0x070U
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080U
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084U
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW    0x090U
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH   0x094U
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW    0x0a0U
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH   0x0a4U
#define VIRTIO_MMIO_CONFIG              0x100U

#define VIRTIO_MAGIC    0x74726976U /* "virt" */
#define VIRTIO_DEV_NET  1U

#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER      2U
#define VIRTIO_STATUS_DRIVER_OK   4U
#define VIRTIO_STATUS_FEATURES_OK 8U

#define VIRTIO_NET_F_MAC (1U << 5)

#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

#define NET_QUEUE_SIZE  16U
#define NET_RX_BUF_SIZE 2048U

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[NET_QUEUE_SIZE];
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[NET_QUEUE_SIZE];
} __attribute__((packed));

/* VirtIO 1.2 net header (always 12 bytes with VIRTIO_F_VERSION_1) */
struct virtio_net_hdr {
    uint8_t  flags;
    uint8_t  gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed));

static uintptr_t g_base = 0;
static uint32_t g_irq = 0;
static bool g_ready = false;
static uint8_t g_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

/* Queue 0: RX */
static struct virtq_desc  *g_rx_desc  = NULL;
static struct virtq_avail *g_rx_avail = NULL;
static struct virtq_used  *g_rx_used  = NULL;
static uint16_t g_rx_last_used = 0;
static uint8_t *g_rx_bufs[NET_QUEUE_SIZE];

/* Queue 1: TX */
static struct virtq_desc  *g_tx_desc  = NULL;
static struct virtq_avail *g_tx_avail = NULL;
static struct virtq_used  *g_tx_used  = NULL;
static uint16_t g_tx_last_used = 0;
static struct virtio_net_hdr g_tx_hdr __attribute__((aligned(16)));
static uint8_t g_tx_buf[NET_RX_BUF_SIZE] __attribute__((aligned(16)));

/* Lock discipline: g_vnet_rx_lock is leaf-only; g_net_lock -> g_vnet_tx_lock */
static struct spinlock g_vnet_rx_lock = SPINLOCK_INIT("vnet_rx");
static struct spinlock g_vnet_tx_lock = SPINLOCK_INIT("vnet_tx");

static inline uint32_t mmio_r32(uintptr_t base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline uint8_t mmio_r8(uintptr_t base, uint32_t off) {
    return *(volatile uint8_t *)(base + off);
}

static inline void mmio_w32(uintptr_t base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static inline void mb(void) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

static bool setup_queue(uint32_t qidx, struct virtq_desc **out_desc,
                        struct virtq_avail **out_avail, struct virtq_used **out_used) {
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_SEL, qidx);
    uint32_t max_q = mmio_r32(g_base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (max_q < NET_QUEUE_SIZE) {
        return false;
    }

    struct virtq_desc *d = (struct virtq_desc *)pmm_alloc_page();
    struct virtq_avail *a = (struct virtq_avail *)pmm_alloc_page();
    struct virtq_used *u = (struct virtq_used *)pmm_alloc_page();
    if (!d || !a || !u) {
        if (d) pmm_free_page(d);
        if (a) pmm_free_page(a);
        if (u) pmm_free_page(u);
        return false;
    }

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NUM, NET_QUEUE_SIZE);
    uint64_t dpa = (uint64_t)(uintptr_t)d;
    uint64_t apa = (uint64_t)(uintptr_t)a;
    uint64_t upa = (uint64_t)(uintptr_t)u;

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DESC_LOW,    (uint32_t)(dpa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DESC_HIGH,   (uint32_t)(dpa >> 32));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DRIVER_LOW,  (uint32_t)(apa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DRIVER_HIGH, (uint32_t)(apa >> 32));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DEVICE_LOW,  (uint32_t)(upa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DEVICE_HIGH, (uint32_t)(upa >> 32));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_READY, 1U);

    *out_desc = d;
    *out_avail = a;
    *out_used = u;
    return true;
}

bool virtio_net_init(void) {
    g_ready = false;
    g_base = 0;
    g_irq = 0;

    for (uint32_t slot = 0; slot < VIRTIO_MMIO_SLOTS; slot++) {
        uintptr_t base = VIRTIO_MMIO_BASE + (uintptr_t)slot * VIRTIO_MMIO_STRIDE;
        uint32_t magic = mmio_r32(base, VIRTIO_MMIO_MAGIC_VALUE);
        uint32_t ver   = mmio_r32(base, VIRTIO_MMIO_VERSION);
        uint32_t devid = mmio_r32(base, VIRTIO_MMIO_DEVICE_ID);
        if (magic == VIRTIO_MAGIC && ver == 2U && devid == VIRTIO_DEV_NET) {
            g_base = base;
            g_irq = 1U + slot;
            break;
        }
    }

    if (g_base == 0) {
        kprintf("[init] virtio-net: no modern (v2) network device found\n");
        return false;
    }

    /* Reset device */
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, 0U);
    mb();

    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);

    status |= VIRTIO_STATUS_DRIVER;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);

    /* Negotiate VIRTIO_NET_F_MAC (low) and VIRTIO_F_VERSION_1 (high bit 0) */
    mmio_w32(g_base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0U);
    uint32_t feat_lo = mmio_r32(g_base, VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES, feat_lo & VIRTIO_NET_F_MAC);

    mmio_w32(g_base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
    uint32_t feat_hi = mmio_r32(g_base, VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1U);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES, feat_hi & 1U);

    status |= VIRTIO_STATUS_FEATURES_OK;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);
    if ((mmio_r32(g_base, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
        kprintf("[init] virtio-net: FEATURES_OK rejected\n");
        return false;
    }

    if ((feat_lo & VIRTIO_NET_F_MAC) != 0U) {
        for (uint32_t i = 0; i < 6U; i++) {
            g_mac[i] = mmio_r8(g_base, VIRTIO_MMIO_CONFIG + i);
        }
    }

    if (!setup_queue(0U, &g_rx_desc, &g_rx_avail, &g_rx_used) ||
        !setup_queue(1U, &g_tx_desc, &g_tx_avail, &g_tx_used)) {
        kprintf("[init] virtio-net: failed to initialize virtqueues\n");
        return false;
    }

    /* Allocate 16 x 2 KiB DMA RX buffers (8 PMM pages) and post them to rxq */
    for (uint32_t i = 0; i < NET_QUEUE_SIZE; i += 2U) {
        uint8_t *page = (uint8_t *)pmm_alloc_page();
        if (!page) {
            kprintf("[init] virtio-net: out of memory for RX buffers\n");
            return false;
        }
        g_rx_bufs[i] = page;
        g_rx_bufs[i + 1U] = page + NET_RX_BUF_SIZE;
    }

    for (uint32_t i = 0; i < NET_QUEUE_SIZE; i++) {
        g_rx_desc[i].addr  = (uint64_t)(uintptr_t)g_rx_bufs[i];
        g_rx_desc[i].len   = NET_RX_BUF_SIZE;
        g_rx_desc[i].flags = VIRTQ_DESC_F_WRITE;
        g_rx_desc[i].next  = 0U;
        g_rx_avail->ring[i] = (uint16_t)i;
    }
    mb();
    g_rx_avail->idx = NET_QUEUE_SIZE;
    g_rx_last_used = 0;
    g_tx_last_used = 0;
    mb();

    status |= VIRTIO_STATUS_DRIVER_OK;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);
    mb();

    /* Notify device that RX descriptors are available */
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
    g_ready = true;

    kprintf("[init] virtio-net ready at 0x%016lx (irq=%u mac=%02x:%02x:%02x:%02x:%02x:%02x)\n",
            (uint64_t)g_base, g_irq,
            g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5]);
    return true;
}

bool virtio_net_is_ready(void) {
    return g_ready;
}

uint32_t virtio_net_irq(void) {
    return g_irq;
}

void virtio_net_get_mac(uint8_t mac_out[6]) {
    memcpy(mac_out, g_mac, 6);
}

int virtio_net_send(const void *frame, size_t len) {
    if (!g_ready || !frame || len == 0 || len > VIRTIO_NET_MTU) {
        return -1;
    }

    spin_lock(&g_vnet_tx_lock);

    memset(&g_tx_hdr, 0, sizeof(g_tx_hdr));
    memcpy(g_tx_buf, frame, len);

    /* Descriptor 0: 12-byte VirtIO net header */
    g_tx_desc[0].addr  = (uint64_t)(uintptr_t)&g_tx_hdr;
    g_tx_desc[0].len   = sizeof(struct virtio_net_hdr);
    g_tx_desc[0].flags = VIRTQ_DESC_F_NEXT;
    g_tx_desc[0].next  = 1U;

    /* Descriptor 1: raw Ethernet frame */
    g_tx_desc[1].addr  = (uint64_t)(uintptr_t)g_tx_buf;
    g_tx_desc[1].len   = (uint32_t)len;
    g_tx_desc[1].flags = 0U;
    g_tx_desc[1].next  = 0U;

    g_tx_avail->ring[g_tx_avail->idx % NET_QUEUE_SIZE] = 0U;
    mb();
    g_tx_avail->idx++;
    mb();

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NOTIFY, 1U);

    uint64_t spins = 0;
    while (*(volatile uint16_t *)&g_tx_used->idx == g_tx_last_used) {
        mb();
        if (++spins > 50000000ULL) {
            spin_unlock(&g_vnet_tx_lock);
            return -1;
        }
    }
    g_tx_last_used++;
    mb();

    spin_unlock(&g_vnet_tx_lock);
    return 0;
}

size_t virtio_net_poll_rx(void) {
    if (!g_ready) {
        return 0;
    }

    size_t processed = 0;
    uint8_t frame_copy[VIRTIO_NET_MTU];

    for (;;) {
        size_t frame_len = 0;

        spin_lock(&g_vnet_rx_lock);
        uint32_t isr = mmio_r32(g_base, VIRTIO_MMIO_INTERRUPT_STATUS);
        if (isr) {
            mmio_w32(g_base, VIRTIO_MMIO_INTERRUPT_ACK, isr);
        }

        mb();
        uint16_t used_idx = *(volatile uint16_t *)&g_rx_used->idx;
        if (g_rx_last_used == used_idx) {
            spin_unlock(&g_vnet_rx_lock);
            break;
        }

        struct virtq_used_elem elem = g_rx_used->ring[g_rx_last_used % NET_QUEUE_SIZE];
        g_rx_last_used++;

        uint16_t desc_id = (uint16_t)(elem.id % NET_QUEUE_SIZE);
        uint32_t total_len = elem.len;
        if (total_len > VIRTIO_NET_HDR_SIZE) {
            frame_len = total_len - VIRTIO_NET_HDR_SIZE;
            if (frame_len > sizeof(frame_copy)) {
                frame_len = sizeof(frame_copy);
            }
            memcpy(frame_copy, g_rx_bufs[desc_id] + VIRTIO_NET_HDR_SIZE, frame_len);
        }

        /* Repost RX descriptor back to avail ring */
        g_rx_desc[desc_id].addr  = (uint64_t)(uintptr_t)g_rx_bufs[desc_id];
        g_rx_desc[desc_id].len   = NET_RX_BUF_SIZE;
        g_rx_desc[desc_id].flags = VIRTQ_DESC_F_WRITE;
        g_rx_desc[desc_id].next  = 0U;
        g_rx_avail->ring[g_rx_avail->idx % NET_QUEUE_SIZE] = desc_id;
        mb();
        g_rx_avail->idx++;
        mb();
        mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
        spin_unlock(&g_vnet_rx_lock);

        if (frame_len > 0) {
            net_rx_frame(frame_copy, frame_len);
        }
        processed++;
    }

    return processed;
}

void virtio_net_handle_irq(void) {
    virtio_net_poll_rx();
}
