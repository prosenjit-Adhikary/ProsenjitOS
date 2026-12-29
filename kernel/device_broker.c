#include "device_broker.h"
#include "ticket_lock.h"

static struct pros_device_grant grants[PROS_DEVICE_BROKER_MAX_GRANTS];
static uint8_t broker_ready;
static struct pros_ticket_lock broker_lock = PROS_TICKET_LOCK_INITIALIZER;

static uint64_t broker_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&broker_lock);
}

static void broker_lock_release(uint64_t irq_flags)
{
    pros_ticket_lock_release(&broker_lock, irq_flags);
}

int pros_device_broker_init(void)
{
    uint64_t irq_flags = broker_lock_acquire();
    /* Boot initialization is idempotent and must never erase live grants. */
    if (broker_ready) {
        broker_lock_release(irq_flags);
        return PROS_DRIVER_OK;
    }
    for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
        grants[i].device_id = 0u;
        grants[i].process_id = 0u;
        grants[i].permissions = 0u;
        grants[i].active = 0u;
    }
    broker_ready = 1u;
    broker_lock_release(irq_flags);
    return PROS_DRIVER_OK;
}

void pros_device_broker_drop_device(uint32_t device_id)
{
    if (device_id == 0u)
        return;

    uint64_t irq_flags = broker_lock_acquire();
    if (broker_ready) {
        for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
            if (grants[i].active && grants[i].device_id == device_id) {
                grants[i].device_id = 0u;
                grants[i].process_id = 0u;
                grants[i].permissions = 0u;
                grants[i].active = 0u;
            }
        }
    }
    broker_lock_release(irq_flags);
}

static int valid_permission(uint32_t permissions)
{
    return permissions != 0u &&
           (permissions & ~(PROS_DEVICE_PERMISSION_READ |
                            PROS_DEVICE_PERMISSION_WRITE |
                            PROS_DEVICE_PERMISSION_CONTROL |
                            PROS_DEVICE_PERMISSION_MAP)) == 0u;
}

int pros_device_grant(uint32_t device_id, uint32_t process_id,
                      uint32_t permissions)
{
    const struct pros_driver_device *device;
    int result = PROS_DRIVER_ENOSPC;

    if (device_id == 0u || process_id == 0u || !valid_permission(permissions))
        return PROS_DRIVER_EINVAL;

    /* Pin the registry entry before locking the grant table; never nest them. */
    device = pros_device_get_ref(device_id);
    if (!device)
        return PROS_DRIVER_ENODEV;
    if (device->state != PROS_DEVICE_BOUND) {
        (void)pros_device_put(device_id, device);
        return PROS_DRIVER_ENODEV;
    }

    uint64_t irq_flags = broker_lock_acquire();
    if (!broker_ready) {
        result = PROS_DRIVER_ENODEV;
    } else {
        for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
            if (grants[i].active && grants[i].device_id == device_id &&
                grants[i].process_id == process_id) {
                grants[i].permissions |= permissions;
                result = PROS_DRIVER_OK;
                break;
            }
        }
        if (result != PROS_DRIVER_OK) {
            for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
                if (!grants[i].active) {
                    grants[i].device_id = device_id;
                    grants[i].process_id = process_id;
                    grants[i].permissions = permissions;
                    grants[i].active = 1u;
                    result = PROS_DRIVER_OK;
                    break;
                }
            }
        }
    }
    broker_lock_release(irq_flags);
    (void)pros_device_put(device_id, device);
    return result;
}

int pros_device_revoke(uint32_t device_id, uint32_t process_id)
{
    if (device_id == 0u || process_id == 0u)
        return PROS_DRIVER_EINVAL;

    const struct pros_driver_device *device = pros_device_get_ref(device_id);
    if (!device)
        return PROS_DRIVER_ENODEV;

    uint64_t irq_flags = broker_lock_acquire();
    int result = PROS_DRIVER_EPERM;
    if (!broker_ready) {
        result = PROS_DRIVER_ENODEV;
    } else {
        for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
            if (grants[i].active && grants[i].device_id == device_id &&
                grants[i].process_id == process_id) {
                grants[i].active = 0u;
                grants[i].permissions = 0u;
                grants[i].device_id = 0u;
                grants[i].process_id = 0u;
                result = PROS_DRIVER_OK;
                break;
            }
        }
    }
    broker_lock_release(irq_flags);
    (void)pros_device_put(device_id, device);
    return result;
}

int pros_device_check(uint32_t device_id, uint32_t process_id,
                      uint32_t permission)
{
    if (device_id == 0u || process_id == 0u ||
        !valid_permission(permission) || (permission & (permission - 1u)) != 0u)
        return PROS_DRIVER_EINVAL;

    const struct pros_driver_device *device = pros_device_get_ref(device_id);
    if (!device)
        return PROS_DRIVER_ENODEV;

    uint64_t irq_flags = broker_lock_acquire();
    int result = PROS_DRIVER_EPERM;
    if (!broker_ready) {
        result = PROS_DRIVER_ENODEV;
    } else {
        for (uint32_t i = 0u; i < PROS_DEVICE_BROKER_MAX_GRANTS; ++i) {
            if (grants[i].active && grants[i].device_id == device_id &&
                grants[i].process_id == process_id &&
                (grants[i].permissions & permission) == permission) {
                result = PROS_DRIVER_OK;
                break;
            }
        }
    }
    broker_lock_release(irq_flags);
    (void)pros_device_put(device_id, device);
    return result;
}

static int broker_test_probe(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    device->driver_data = device->bus_data;
    return PROS_DRIVER_OK;
}

static int broker_test_remove(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

int pros_device_broker_selftest(void)
{
    static const struct pros_driver_id ids[] = {
        { PROS_DRIVER_BUS_VIRTUAL, 0xBEEFu, 0x0001u, 0x01u, 0u, 0u }
    };
    static const struct pros_driver_ops ops = {
        .probe = broker_test_probe,
        .remove = broker_test_remove
    };
    static const struct pros_driver driver = {
        .name = "broker-selftest",
        .version = "1.0.0",
        .abi_version = PROS_DRIVER_ABI_VERSION,
        .flags = PROS_DRIVER_FLAG_NATIVE,
        .origin = PROS_DRIVER_ORIGIN_NATIVE,
        .ids = ids,
        .id_count = 1u,
        .ops = &ops
    };
    struct pros_driver_device device = {
        .id = 0u,
        .bus = PROS_DRIVER_BUS_VIRTUAL,
        .class_id = PROS_DEVICE_CLASS_STORAGE,
        .state = PROS_DEVICE_DISCOVERED,
        .hwid = { PROS_DRIVER_BUS_VIRTUAL, 0xBEEFu, 0x0001u, 0x01u, 0u, 0u },
        .name = "broker-selftest-device",
        .bus_data = (void *)(uintptr_t)0xC0DEu
    };

    if (!broker_ready && pros_device_broker_init() != PROS_DRIVER_OK)
        return -1;
    if (pros_device_grant(1u, 1u, PROS_DEVICE_PERMISSION_READ) !=
        PROS_DRIVER_ENODEV)
        return -2;
    if (pros_driver_register(&driver) != PROS_DRIVER_OK)
        return -3;
    if (pros_device_register(&device) != PROS_DRIVER_OK)
        return -4;
    if (pros_driver_bind(device.id) != PROS_DRIVER_OK)
        return -5;
    if (pros_device_grant(device.id, 42u,
                          PROS_DEVICE_PERMISSION_READ |
                          PROS_DEVICE_PERMISSION_CONTROL) != PROS_DRIVER_OK)
        return -6;
    if (pros_device_check(device.id, 42u, PROS_DEVICE_PERMISSION_READ) !=
        PROS_DRIVER_OK)
        return -7;
    if (pros_device_check(device.id, 42u, PROS_DEVICE_PERMISSION_MAP) !=
        PROS_DRIVER_EPERM)
        return -8;
    if (pros_device_revoke(device.id, 42u) != PROS_DRIVER_OK ||
        pros_device_check(device.id, 42u, PROS_DEVICE_PERMISSION_READ) !=
        PROS_DRIVER_EPERM ||
        pros_device_revoke(device.id, 42u) != PROS_DRIVER_EPERM ||
        pros_device_check(device.id, 42u,
                          PROS_DEVICE_PERMISSION_READ |
                          PROS_DEVICE_PERMISSION_WRITE) != PROS_DRIVER_EINVAL ||
        pros_device_grant(device.id, 42u, 0u) != PROS_DRIVER_EINVAL ||
        pros_device_grant(device.id, 42u, 0x8000u) != PROS_DRIVER_EINVAL)
        return -9;
    if (pros_driver_unbind(device.id) != PROS_DRIVER_OK ||
        pros_device_check(device.id, 42u, PROS_DEVICE_PERMISSION_READ) !=
        PROS_DRIVER_EPERM)
        return -10;
    if (pros_device_grant(device.id, 42u, PROS_DEVICE_PERMISSION_READ) !=
        PROS_DRIVER_ENODEV)
        return -11;
    if (pros_device_unregister(device.id) != PROS_DRIVER_OK ||
        pros_driver_unregister(&driver) != PROS_DRIVER_OK)
        return -12;
    return PROS_DRIVER_OK;
}
