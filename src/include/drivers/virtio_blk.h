#ifndef MYOS_DRIVERS_VIRTIO_BLK_H
#define MYOS_DRIVERS_VIRTIO_BLK_H

#include "types.h"

#define VIRTIO_MMIO_BASE   0x10001000UL
#define VIRTIO_MMIO_STRIDE 0x1000UL
#define VIRTIO_MMIO_SLOTS  8U
#define VIRTIO_SECTOR_SIZE 512UL

bool virtio_blk_init(void);
bool virtio_blk_is_ready(void);
uint64_t virtio_blk_capacity_sectors(void);

int virtio_blk_read_sector(uint64_t sector, void *buf);
int virtio_blk_write_sector(uint64_t sector, const void *buf);

int virtio_blk_read_block(uint64_t block_idx, uint32_t block_size, void *buf);
int virtio_blk_write_block(uint64_t block_idx, uint32_t block_size, const void *buf);

#endif /* MYOS_DRIVERS_VIRTIO_BLK_H */
