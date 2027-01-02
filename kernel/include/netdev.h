#ifndef PROSENJIT_NETDEV_H
#define PROSENJIT_NETDEV_H

#include <stdint.h>

#define PROS_NETDEV_OK       0
#define PROS_NETDEV_EINVAL  -1
#define PROS_NETDEV_ENOSPC  -2
#define PROS_NETDEV_ENODEV  -3
#define PROS_NETDEV_EPERM   -4
#define PROS_NETDEV_EBUSY   -5
#define PROS_NETDEV_EBOUNDS -6
#define PROS_NETDEV_ENOENT  -7

#define PROS_NETDEV_MAX 8u
#define PROS_NETDEV_NAME_MAX 31u
#define PROS_NETDEV_RX_QUEUE_MAX 8u
#define PROS_NETDEV_RX_FRAME_MAX 1518u

struct pros_netdev_stats {
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_errors;
    uint64_t tx_errors;
    uint64_t rx_dropped;
};

struct pros_netdev_ops {
    int (*start)(void *ctx);
    int (*stop)(void *ctx);
    int (*transmit)(void *ctx, const void *frame, uint32_t length);
};

/*
 * Registration input. The manager copies name and ops into registry-owned
 * storage. ctx remains caller-owned and must stay valid until unregister.
 */
struct pros_netdev {
    uint32_t id;
    const char *name;
    void *ctx;
    const struct pros_netdev_ops *ops;
    struct pros_netdev_stats stats;
    uint8_t registered;
    uint8_t running;
};

/* Stable value snapshot; never returns an unpinned pointer into the registry. */
struct pros_netdev_info {
    uint32_t id;
    char name[PROS_NETDEV_NAME_MAX + 1u];
    struct pros_netdev_stats stats;
    uint8_t registered;
    uint8_t running;
    uint8_t transitioning;
};

int pros_netdev_init(void);
int pros_netdev_register(struct pros_netdev *);
int pros_netdev_unregister(uint32_t id);
int pros_netdev_get_info(uint32_t id, struct pros_netdev_info *);
int pros_netdev_start(uint32_t id);
int pros_netdev_stop(uint32_t id);
int pros_netdev_transmit(uint32_t id, const void *frame, uint32_t length);
/*
 * Copy one complete Ethernet frame into the registry-owned bounded RX queue.
 * ENOSPC means the frame was not accepted. Frames are limited to 1518 bytes.
 * Drivers must not retain a pointer to the caller's buffer.
 */
int pros_netdev_receive(uint32_t id, const void *frame, uint32_t length);
/*
 * Dequeue one copied RX frame. EBOUNDS leaves the frame queued so the caller
 * can retry with a sufficiently large buffer; ENOENT means the queue is empty.
 */
int pros_netdev_dequeue(uint32_t id, void *frame, uint32_t capacity,
                       uint32_t *length_out);
int pros_netdev_get_stats(uint32_t id, struct pros_netdev_stats *);
int pros_netdev_selftest(void);

#endif
