#ifndef MYOS_DRIVERS_VIRTIO_NET_H
#define MYOS_DRIVERS_VIRTIO_NET_H

#include "types.h"

#define VIRTIO_NET_MTU      1518U
#define VIRTIO_NET_HDR_SIZE 12U

bool virtio_net_init(void);
bool virtio_net_is_ready(void);
uint32_t virtio_net_irq(void);
void virtio_net_get_mac(uint8_t mac_out[6]);

int virtio_net_send(const void *frame, size_t len);
size_t virtio_net_poll_rx(void);
void virtio_net_handle_irq(void);

#endif /* MYOS_DRIVERS_VIRTIO_NET_H */
