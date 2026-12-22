#include "drivers/virtio_blk.h"
#include "kprintf.h"
#include "lib/spinlock.h"
#include "mm/pmm.h"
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

#define VIRTIO_MAGIC     0x74726976U /* "virt" */
#define VIRTIO_DEV_BLK   2U

#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER      2U
#define VIRTIO_STATUS_DRIVER_OK   4U
#define VIRTIO_STATUS_FEATURES_OK 8U

#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

#define VIRTIO_BLK_T_IN  0U
#define VIRTIO_BLK_T_OUT 1U

#define QUEUE_SIZE 16U

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[QUEUE_SIZE];
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[QUEUE_SIZE];
} __attribute__((packed));

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

static uintptr_t g_base = 0;
static bool g_ready = false;
static uint64_t g_capacity_sectors = 0;
static struct virtq_desc *g_desc = NULL;
static struct virtq_avail *g_avail = NULL;
static struct virtq_used *g_used = NULL;
static uint16_t g_last_used_idx = 0;
static struct spinlock g_blk_lock = SPINLOCK_INIT("virtio_blk");

/* Static DMA-safe request staging buffers (identity-mapped in all satps) */
static struct virtio_blk_req g_req_hdr __attribute__((aligned(16)));
static uint8_t g_req_data[VIRTIO_SECTOR_SIZE] __attribute__((aligned(16)));
static volatile uint8_t g_req_status __attribute__((aligned(16)));

static inline uint32_t mmio_r32(uintptr_t base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void mmio_w32(uintptr_t base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static inline void mb(void) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

bool virtio_blk_init(void) {
    g_ready = false;
    g_base = 0;
    g_capacity_sectors = 0;

    for (uint32_t slot = 0; slot < VIRTIO_MMIO_SLOTS; slot++) {
        uintptr_t base = VIRTIO_MMIO_BASE + (uintptr_t)slot * VIRTIO_MMIO_STRIDE;
        uint32_t magic = mmio_r32(base, VIRTIO_MMIO_MAGIC_VALUE);
        uint32_t ver   = mmio_r32(base, VIRTIO_MMIO_VERSION);
        uint32_t devid = mmio_r32(base, VIRTIO_MMIO_DEVICE_ID);
        if (magic == VIRTIO_MAGIC && ver == 2U && devid == VIRTIO_DEV_BLK) {
            g_base = base;
            break;
        }
    }

    if (g_base == 0) {
        kprintf("[init] virtio-blk: no modern (v2) block device found\n");
        return false;
    }

    /* Reset device */
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, 0U);
    mb();

    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);

    status |= VIRTIO_STATUS_DRIVER;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);

    /* Negotiate only VIRTIO_F_VERSION_1 (bit 32) */
    mmio_w32(g_base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0U);
    (void)mmio_r32(g_base, VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0U);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES, 0U);

    mmio_w32(g_base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1U);
    uint32_t feat_hi = mmio_r32(g_base, VIRTIO_MMIO_DEVICE_FEATURES);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1U);
    mmio_w32(g_base, VIRTIO_MMIO_DRIVER_FEATURES, feat_hi & 1U);

    status |= VIRTIO_STATUS_FEATURES_OK;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);
    if ((mmio_r32(g_base, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
        kprintf("[init] virtio-blk: FEATURES_OK rejected\n");
        return false;
    }

    /* Configure virtqueue 0 */
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_SEL, 0U);
    uint32_t max_q = mmio_r32(g_base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (max_q < QUEUE_SIZE) {
        kprintf("[init] virtio-blk: queue size too small (%u)\n", max_q);
        return false;
    }

    g_desc  = (struct virtq_desc *)pmm_alloc_page();
    g_avail = (struct virtq_avail *)pmm_alloc_page();
    g_used  = (struct virtq_used *)pmm_alloc_page();
    if (!g_desc || !g_avail || !g_used) {
        kprintf("[init] virtio-blk: out of memory for virtqueue\n");
        return false;
    }

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NUM, QUEUE_SIZE);

    uint64_t desc_pa  = (uint64_t)(uintptr_t)g_desc;
    uint64_t avail_pa = (uint64_t)(uintptr_t)g_avail;
    uint64_t used_pa  = (uint64_t)(uintptr_t)g_used;

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DESC_LOW,    (uint32_t)(desc_pa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DESC_HIGH,   (uint32_t)(desc_pa >> 32));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DRIVER_LOW,  (uint32_t)(avail_pa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DRIVER_HIGH, (uint32_t)(avail_pa >> 32));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DEVICE_LOW,  (uint32_t)(used_pa & 0xFFFFFFFFULL));
    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_DEVICE_HIGH, (uint32_t)(used_pa >> 32));

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_READY, 1U);

    status |= VIRTIO_STATUS_DRIVER_OK;
    mmio_w32(g_base, VIRTIO_MMIO_STATUS, status);
    mb();

    uint32_t cap_lo = mmio_r32(g_base, VIRTIO_MMIO_CONFIG);
    uint32_t cap_hi = mmio_r32(g_base, VIRTIO_MMIO_CONFIG + 4U);
    g_capacity_sectors = ((uint64_t)cap_hi << 32) | (uint64_t)cap_lo;
    g_last_used_idx = 0;
    g_ready = true;

    kprintf("[init] virtio-blk ready at 0x%016lx (%lu sectors, %lu KiB)\n",
            (uint64_t)g_base, g_capacity_sectors,
            (g_capacity_sectors * VIRTIO_SECTOR_SIZE) / 1024UL);
    return true;
}

bool virtio_blk_is_ready(void) {
    return g_ready;
}

uint64_t virtio_blk_capacity_sectors(void) {
    return g_capacity_sectors;
}

static int do_sector_io(uint64_t sector, void *buf, bool is_write) {
    if (!g_ready || sector >= g_capacity_sectors) {
        return -1;
    }

    spin_lock(&g_blk_lock);

    g_req_hdr.type = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    g_req_hdr.reserved = 0U;
    g_req_hdr.sector = sector;
    g_req_status = 0xFFU;

    if (is_write) {
        memcpy(g_req_data, buf, VIRTIO_SECTOR_SIZE);
    }

    /* Descriptor 0: request header (device reads) */
    g_desc[0].addr  = (uint64_t)(uintptr_t)&g_req_hdr;
    g_desc[0].len   = sizeof(struct virtio_blk_req);
    g_desc[0].flags = VIRTQ_DESC_F_NEXT;
    g_desc[0].next  = 1U;

    /* Descriptor 1: 512-byte sector buffer */
    g_desc[1].addr  = (uint64_t)(uintptr_t)g_req_data;
    g_desc[1].len   = VIRTIO_SECTOR_SIZE;
    g_desc[1].flags = VIRTQ_DESC_F_NEXT | (is_write ? 0U : VIRTQ_DESC_F_WRITE);
    g_desc[1].next  = 2U;

    /* Descriptor 2: 1-byte status (device writes) */
    g_desc[2].addr  = (uint64_t)(uintptr_t)&g_req_status;
    g_desc[2].len   = 1U;
    g_desc[2].flags = VIRTQ_DESC_F_WRITE;
    g_desc[2].next  = 0U;

    g_avail->ring[g_avail->idx % QUEUE_SIZE] = 0U;
    mb();
    g_avail->idx++;
    mb();

    mmio_w32(g_base, VIRTIO_MMIO_QUEUE_NOTIFY, 0U);

    /* Synchronous poll until device advances used->idx */
    while (*(volatile uint16_t *)&g_used->idx == g_last_used_idx) {
        mb();
    }
    g_last_used_idx++;
    mb();

    uint32_t isr = mmio_r32(g_base, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (isr) {
        mmio_w32(g_base, VIRTIO_MMIO_INTERRUPT_ACK, isr);
    }

    uint8_t st = g_req_status;
    if (!is_write && st == 0U) {
        memcpy(buf, g_req_data, VIRTIO_SECTOR_SIZE);
    }

    spin_unlock(&g_blk_lock);
    return (st == 0U) ? 0 : -1;
}

int virtio_blk_read_sector(uint64_t sector, void *buf) {
    return do_sector_io(sector, buf, false);
}

int virtio_blk_write_sector(uint64_t sector, const void *buf) {
    return do_sector_io(sector, (void *)buf, true);
}

int virtio_blk_read_block(uint64_t block_idx, uint32_t block_size, void *buf) {
    uint32_t spb = block_size / (uint32_t)VIRTIO_SECTOR_SIZE;
    uint8_t *dst = (uint8_t *)buf;
    for (uint32_t i = 0; i < spb; i++) {
        if (virtio_blk_read_sector(block_idx * spb + i, dst + (size_t)i * VIRTIO_SECTOR_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

int virtio_blk_write_block(uint64_t block_idx, uint32_t block_size, const void *buf) {
    uint32_t spb = block_size / (uint32_t)VIRTIO_SECTOR_SIZE;
    const uint8_t *src = (const uint8_t *)buf;
    for (uint32_t i = 0; i < spb; i++) {
        if (virtio_blk_write_sector(block_idx * spb + i, src + (size_t)i * VIRTIO_SECTOR_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}
