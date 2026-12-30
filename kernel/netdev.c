#include "netdev.h"
#include "ticket_lock.h"

#include <stdint.h>

enum pros_netdev_state {
    PROS_NETDEV_STATE_DOWN = 0,
    PROS_NETDEV_STATE_STARTING,
    PROS_NETDEV_STATE_RUNNING,
    PROS_NETDEV_STATE_STOPPING
};

struct pros_netdev_slot {
    uint32_t id;
    char name[PROS_NETDEV_NAME_MAX + 1u];
    void *ctx;
    struct pros_netdev_ops ops;
    struct pros_netdev_stats stats;
    uint32_t active_callbacks;
    enum pros_netdev_state state;
    uint8_t used;
    uint8_t transmit_busy;
};

static struct pros_netdev_slot devices[PROS_NETDEV_MAX];
static struct pros_ticket_lock netdev_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint32_t next_id = 1u;
static uint8_t ready;

static uint64_t netdev_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&netdev_lock);
}

static void netdev_lock_release(uint64_t irq_flags)
{
    pros_ticket_lock_release(&netdev_lock, irq_flags);
}

static struct pros_netdev_slot *netdev_find_locked(uint32_t id)
{
    if (id == 0u)
        return 0;
    for (uint32_t i = 0u; i < PROS_NETDEV_MAX; ++i)
        if (devices[i].used && devices[i].id == id)
            return &devices[i];
    return 0;
}

static int netdev_id_in_use_locked(uint32_t id)
{
    return netdev_find_locked(id) != 0;
}

static int netdev_allocate_id_locked(uint32_t *id_out)
{
    if (!id_out)
        return PROS_NETDEV_EINVAL;
    /* At most PROS_NETDEV_MAX IDs are occupied, so one extra probe suffices. */
    for (uint32_t attempt = 0u; attempt <= PROS_NETDEV_MAX; ++attempt) {
        uint32_t candidate = next_id++;
        if (next_id == 0u)
            next_id = 1u;
        if (candidate != 0u && !netdev_id_in_use_locked(candidate)) {
            *id_out = candidate;
            return PROS_NETDEV_OK;
        }
    }
    return PROS_NETDEV_ENOSPC;
}

static void netdev_clear_slot(struct pros_netdev_slot *slot)
{
    if (slot)
        *slot = (struct pros_netdev_slot){0};
}

static uint32_t netdev_name_length(const char *name)
{
    uint32_t length = 0u;
    if (!name)
        return 0u;
    while (length <= PROS_NETDEV_NAME_MAX && name[length] != '\0')
        ++length;
    return length;
}

static void netdev_copy_name(char destination[PROS_NETDEV_NAME_MAX + 1u],
                             const char *source, uint32_t length)
{
    for (uint32_t i = 0u; i < length; ++i)
        destination[i] = source[i];
    destination[length] = '\0';
}

int pros_netdev_init(void)
{
    uint64_t flags = netdev_lock_acquire();
    for (uint32_t i = 0u; i < PROS_NETDEV_MAX; ++i) {
        if (devices[i].used || devices[i].active_callbacks != 0u) {
            netdev_lock_release(flags);
            return PROS_NETDEV_EBUSY;
        }
    }
    /* Idempotent: never discard live devices or recycle the identifier epoch. */
    ready = 1u;
    netdev_lock_release(flags);
    return PROS_NETDEV_OK;
}

int pros_netdev_register(struct pros_netdev *device)
{
    struct pros_netdev_slot *free_slot = 0;
    uint32_t name_length;
    uint32_t id = 0u;
    uint64_t flags;

    if (!device || !device->name || !device->ops ||
        !device->ops->start || !device->ops->stop ||
        !device->ops->transmit)
        return PROS_NETDEV_EINVAL;
    name_length = netdev_name_length(device->name);
    if (name_length == 0u || name_length > PROS_NETDEV_NAME_MAX)
        return PROS_NETDEV_EINVAL;

    flags = netdev_lock_acquire();
    if (!ready) {
        netdev_lock_release(flags);
        return PROS_NETDEV_EINVAL;
    }
    for (uint32_t i = 0u; i < PROS_NETDEV_MAX; ++i) {
        if (!devices[i].used) {
            if (!free_slot)
                free_slot = &devices[i];
            continue;
        }
        uint32_t stored_length = netdev_name_length(devices[i].name);
        if (stored_length == name_length) {
            uint32_t j = 0u;
            while (j < name_length && devices[i].name[j] == device->name[j])
                ++j;
            if (j == name_length) {
                netdev_lock_release(flags);
                return PROS_NETDEV_EBUSY;
            }
        }
    }
    if (!free_slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENOSPC;
    }
    if (netdev_allocate_id_locked(&id) != PROS_NETDEV_OK) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENOSPC;
    }

    netdev_clear_slot(free_slot);
    free_slot->id = id;
    netdev_copy_name(free_slot->name, device->name, name_length);
    free_slot->ctx = device->ctx;
    free_slot->ops = *device->ops;
    free_slot->state = PROS_NETDEV_STATE_DOWN;
    free_slot->used = 1u;

    device->id = id;
    device->registered = 1u;
    device->running = 0u;
    device->stats = (struct pros_netdev_stats){0};
    netdev_lock_release(flags);
    return PROS_NETDEV_OK;
}

int pros_netdev_get_info(uint32_t id, struct pros_netdev_info *info)
{
    uint64_t flags;
    struct pros_netdev_slot *slot;
    if (!info || id == 0u)
        return PROS_NETDEV_EINVAL;
    flags = netdev_lock_acquire();
    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENODEV;
    }
    *info = (struct pros_netdev_info){0};
    info->id = slot->id;
    for (uint32_t i = 0u; i <= PROS_NETDEV_NAME_MAX; ++i)
        info->name[i] = slot->name[i];
    info->stats = slot->stats;
    info->registered = 1u;
    info->running = slot->state == PROS_NETDEV_STATE_RUNNING;
    info->transitioning = slot->state == PROS_NETDEV_STATE_STARTING ||
                          slot->state == PROS_NETDEV_STATE_STOPPING;
    netdev_lock_release(flags);
    return PROS_NETDEV_OK;
}

int pros_netdev_start(uint32_t id)
{
    struct pros_netdev_slot *slot;
    int (*start_callback)(void *);
    void *ctx;
    uint64_t flags = netdev_lock_acquire();

    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENODEV;
    }
    if (slot->state == PROS_NETDEV_STATE_RUNNING) {
        netdev_lock_release(flags);
        return PROS_NETDEV_OK;
    }
    if (slot->state != PROS_NETDEV_STATE_DOWN || slot->active_callbacks != 0u) {
        netdev_lock_release(flags);
        return PROS_NETDEV_EBUSY;
    }
    slot->state = PROS_NETDEV_STATE_STARTING;
    ++slot->active_callbacks;
    start_callback = slot->ops.start;
    ctx = slot->ctx;
    netdev_lock_release(flags);

    int rc = start_callback(ctx);

    flags = netdev_lock_acquire();
    slot = netdev_find_locked(id);
    if (slot) {
        if (slot->active_callbacks != 0u)
            --slot->active_callbacks;
        slot->state = rc == PROS_NETDEV_OK ?
                      PROS_NETDEV_STATE_RUNNING : PROS_NETDEV_STATE_DOWN;
    }
    netdev_lock_release(flags);
    return rc;
}

int pros_netdev_stop(uint32_t id)
{
    struct pros_netdev_slot *slot;
    int (*stop_callback)(void *);
    void *ctx;
    uint64_t flags = netdev_lock_acquire();

    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENODEV;
    }
    if (slot->state == PROS_NETDEV_STATE_DOWN) {
        netdev_lock_release(flags);
        return PROS_NETDEV_OK;
    }
    if (slot->state != PROS_NETDEV_STATE_RUNNING ||
        slot->active_callbacks != 0u || slot->transmit_busy) {
        netdev_lock_release(flags);
        return PROS_NETDEV_EBUSY;
    }
    slot->state = PROS_NETDEV_STATE_STOPPING;
    ++slot->active_callbacks;
    stop_callback = slot->ops.stop;
    ctx = slot->ctx;
    netdev_lock_release(flags);

    int rc = stop_callback(ctx);

    flags = netdev_lock_acquire();
    slot = netdev_find_locked(id);
    if (slot) {
        if (slot->active_callbacks != 0u)
            --slot->active_callbacks;
        slot->state = rc == PROS_NETDEV_OK ?
                      PROS_NETDEV_STATE_DOWN : PROS_NETDEV_STATE_RUNNING;
    }
    netdev_lock_release(flags);
    return rc;
}

int pros_netdev_unregister(uint32_t id)
{
    struct pros_netdev_slot *slot;
    int (*stop_callback)(void *) = 0;
    void *ctx = 0;
    uint64_t flags = netdev_lock_acquire();

    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return id == 0u ? PROS_NETDEV_EINVAL : PROS_NETDEV_ENODEV;
    }
    if (slot->state == PROS_NETDEV_STATE_STARTING ||
        slot->state == PROS_NETDEV_STATE_STOPPING ||
        slot->active_callbacks != 0u || slot->transmit_busy) {
        netdev_lock_release(flags);
        return PROS_NETDEV_EBUSY;
    }
    if (slot->state == PROS_NETDEV_STATE_RUNNING) {
        slot->state = PROS_NETDEV_STATE_STOPPING;
        ++slot->active_callbacks;
        stop_callback = slot->ops.stop;
        ctx = slot->ctx;
        netdev_lock_release(flags);

        int rc = stop_callback(ctx);

        flags = netdev_lock_acquire();
        slot = netdev_find_locked(id);
        if (!slot) {
            netdev_lock_release(flags);
            return PROS_NETDEV_ENODEV;
        }
        if (slot->active_callbacks != 0u)
            --slot->active_callbacks;
        if (rc != PROS_NETDEV_OK) {
            slot->state = PROS_NETDEV_STATE_RUNNING;
            netdev_lock_release(flags);
            return rc;
        }
    }
    netdev_clear_slot(slot);
    netdev_lock_release(flags);
    return PROS_NETDEV_OK;
}

int pros_netdev_transmit(uint32_t id, const void *frame, uint32_t length)
{
    struct pros_netdev_slot *slot;
    int (*transmit_callback)(void *, const void *, uint32_t);
    void *ctx;
    uint64_t flags;

    if (!frame || length == 0u || id == 0u)
        return PROS_NETDEV_EINVAL;
    flags = netdev_lock_acquire();
    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENODEV;
    }
    if (slot->state != PROS_NETDEV_STATE_RUNNING) {
        int rc = slot->state == PROS_NETDEV_STATE_STARTING ||
                 slot->state == PROS_NETDEV_STATE_STOPPING ?
                 PROS_NETDEV_EBUSY : PROS_NETDEV_EPERM;
        netdev_lock_release(flags);
        return rc;
    }
    /* Serialize one driver's transmit callback; it may touch one DMA queue. */
    if (slot->transmit_busy) {
        netdev_lock_release(flags);
        return PROS_NETDEV_EBUSY;
    }
    slot->transmit_busy = 1u;
    ++slot->active_callbacks;
    transmit_callback = slot->ops.transmit;
    ctx = slot->ctx;
    netdev_lock_release(flags);

    int rc = transmit_callback(ctx, frame, length);

    flags = netdev_lock_acquire();
    slot = netdev_find_locked(id);
    if (slot) {
        if (slot->active_callbacks != 0u)
            --slot->active_callbacks;
        slot->transmit_busy = 0u;
        if (rc == PROS_NETDEV_OK) {
            ++slot->stats.tx_packets;
            if (UINT64_MAX - slot->stats.tx_bytes < length)
                slot->stats.tx_bytes = UINT64_MAX;
            else
                slot->stats.tx_bytes += length;
        } else {
            ++slot->stats.tx_errors;
        }
    }
    netdev_lock_release(flags);
    return rc;
}

int pros_netdev_get_stats(uint32_t id, struct pros_netdev_stats *stats)
{
    struct pros_netdev_slot *slot;
    uint64_t flags;
    if (!stats || id == 0u)
        return PROS_NETDEV_EINVAL;
    flags = netdev_lock_acquire();
    slot = ready ? netdev_find_locked(id) : 0;
    if (!slot) {
        netdev_lock_release(flags);
        return PROS_NETDEV_ENODEV;
    }
    *stats = slot->stats;
    netdev_lock_release(flags);
    return PROS_NETDEV_OK;
}

static uint32_t test_start_count;
static uint32_t test_stop_count;
static uint32_t test_tx_count;

static int test_start(void *ctx) { (void)ctx; ++test_start_count; return PROS_NETDEV_OK; }
static int test_stop(void *ctx) { (void)ctx; ++test_stop_count; return PROS_NETDEV_OK; }
static int test_transmit(void *ctx, const void *frame, uint32_t length)
{
    (void)ctx;
    (void)frame;
    if (!length) return PROS_NETDEV_EINVAL;
    ++test_tx_count;
    return PROS_NETDEV_OK;
}

int pros_netdev_selftest(void)
{
    static const struct pros_netdev_ops ops = {
        test_start, test_stop, test_transmit
    };
    static const uint8_t frame[64] = {0};
    struct pros_netdev device = {
        .name = "selftest-net", .ctx = 0, .ops = &ops
    };
    struct pros_netdev duplicate = {
        .name = "selftest-net", .ctx = 0, .ops = &ops
    };
    struct pros_netdev_info info;
    struct pros_netdev_stats stats;

    test_start_count = test_stop_count = test_tx_count = 0u;
    if (pros_netdev_init() != PROS_NETDEV_OK) return -1;
    if (pros_netdev_register(&device) != PROS_NETDEV_OK || device.id == 0u) return -2;
    if (pros_netdev_register(&duplicate) != PROS_NETDEV_EBUSY) return -3;
    if (pros_netdev_init() != PROS_NETDEV_EBUSY) return -4;
    if (pros_netdev_get_info(device.id, &info) != PROS_NETDEV_OK ||
        info.id != device.id || !info.registered || info.running ||
        info.transitioning || info.name[0] != 's') return -5;
    if (pros_netdev_transmit(device.id, frame, sizeof(frame)) != PROS_NETDEV_EPERM) return -6;
    if (pros_netdev_start(device.id) != PROS_NETDEV_OK) return -7;
    if (pros_netdev_transmit(device.id, frame, sizeof(frame)) != PROS_NETDEV_OK) return -8;
    if (pros_netdev_get_stats(device.id, &stats) != PROS_NETDEV_OK ||
        stats.tx_packets != 1u || stats.tx_bytes != sizeof(frame)) return -9;
    if (pros_netdev_stop(device.id) != PROS_NETDEV_OK) return -10;
    if (test_start_count != 1u || test_stop_count != 1u || test_tx_count != 1u) return -11;
    if (pros_netdev_unregister(device.id) != PROS_NETDEV_OK) return -12;
    if (pros_netdev_get_info(device.id, &info) != PROS_NETDEV_ENODEV) return -13;
    return 0;
}
