#include "driver.h"
#include "health.h"
#include "driver_bundle.h"
#include "device_broker.h"
#include "driver_compat.h"
#include "nt_compat.h"
#include "ticket_lock.h"

#define PROS_DRIVER_STRING_MAX 127u

struct driver_slot {
    const struct pros_driver *registration;
    struct pros_driver descriptor;
    char name[PROS_DRIVER_STRING_MAX + 1u];
    char version[PROS_DRIVER_STRING_MAX + 1u];
    char dependency_names[PROS_DRIVER_MAX_DEPENDENCIES][PROS_DRIVER_STRING_MAX + 1u];
    struct pros_driver_id ids[PROS_DRIVER_MAX_IDS];
    struct pros_driver_ops ops;
    uint32_t references;
    uint8_t used;
};

struct device_slot {
    struct pros_driver_device descriptor;
    struct pros_driver_device *device;
    char name[PROS_DRIVER_STRING_MAX + 1u];
    uint32_t references;
    uint8_t used;
};

static struct driver_slot drivers[PROS_DRIVER_MAX];
static struct device_slot devices[PROS_DEVICE_MAX];
static uint32_t next_device_id;
static uint8_t manager_ready;
/* All registry metadata, state transitions and reference counts share this lock. */
static struct pros_ticket_lock driver_registry_lock = PROS_TICKET_LOCK_INITIALIZER;
/* Mutating registry APIs fail closed while a probe/remove/rollback callback runs. */
static uint32_t driver_callbacks_active;
static struct pros_driver_device pci_bridge_devices[PROS_DEVICE_MAX];

static const struct pros_driver *driver_find_name(const char *name);

static uint64_t driver_registry_acquire(void)
{
    return pros_ticket_lock_acquire(&driver_registry_lock);
}

static void driver_registry_release(uint64_t irq_flags)
{
    pros_ticket_lock_release(&driver_registry_lock, irq_flags);
}

static int driver_string_valid(const char *text)
{
    if (!text || !text[0]) return 0;
    for (uint32_t i = 0u; i < PROS_DRIVER_STRING_MAX; ++i)
        if (text[i] == '\0') return 1;
    return 0;
}

static int driver_string_copy(char *destination, const char *source)
{
    if (!destination || !driver_string_valid(source))
        return 0;
    uint32_t i = 0u;
    for (; i < PROS_DRIVER_STRING_MAX && source[i]; ++i)
        destination[i] = source[i];
    if (source[i] != '\0')
        return 0;
    destination[i] = '\0';
    return 1;
}

static int id_field_match_u16(uint16_t expected, uint16_t actual)
{
    return expected == 0u || expected == 0xFFFFu || expected == actual;
}

static int id_field_match_u8(uint8_t expected, uint8_t actual)
{
    return expected == 0u || expected == 0xFFu || expected == actual;
}

static int driver_id_matches(const struct pros_driver_id *id,
                             const struct pros_driver_id *hwid)
{
    if (!id || !hwid)
        return 0;
    if (id->bus != PROS_DRIVER_BUS_NONE && id->bus != hwid->bus)
        return 0;
    return id_field_match_u16(id->vendor_id, hwid->vendor_id) &&
           id_field_match_u16(id->device_id, hwid->device_id) &&
           id_field_match_u8(id->class_code, hwid->class_code) &&
           id_field_match_u8(id->subclass, hwid->subclass) &&
           id_field_match_u8(id->prog_if, hwid->prog_if);
}

static int driver_string_equal(const char *a, const char *b)
{
    if (!driver_string_valid(a) || !driver_string_valid(b)) return 0;
    uint32_t i = 0u;
    while (i < PROS_DRIVER_STRING_MAX && a[i] && a[i] == b[i]) ++i;
    return i < PROS_DRIVER_STRING_MAX && a[i] == '\0' && b[i] == '\0';
}

static const struct pros_driver *driver_find_name(const char *name)
{
    if (!name) return 0;
    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i)
        if (drivers[i].used && drivers[i].descriptor.name &&
            driver_string_equal(drivers[i].descriptor.name, name))
            return &drivers[i].descriptor;
    return 0;
}

static int driver_dependency_walk(const struct pros_driver *driver,
                                      uint8_t *visiting)
{
    if (!driver || !visiting) return PROS_DRIVER_EINVAL;
    uint32_t index = 0u;
    for (; index < PROS_DRIVER_MAX; ++index)
        if (drivers[index].used && &drivers[index].descriptor == driver)
            break;
    if (index == PROS_DRIVER_MAX) return PROS_DRIVER_ENODEV;
    if (visiting[index]) return PROS_DRIVER_EBUSY;
    visiting[index] = 1u;
    for (uint32_t i = 0u; i < driver->dependency_count; ++i) {
        const struct pros_driver *dep = driver_find_name(driver->dependencies[i]);
        if (!dep) {
            visiting[index] = 0u;
            return PROS_DRIVER_ENODEV;
        }
        int rc = driver_dependency_walk(dep, visiting);
        if (rc != PROS_DRIVER_OK) {
            visiting[index] = 0u;
            return rc;
        }
    }
    visiting[index] = 0u;
    return PROS_DRIVER_OK;
}

static int driver_registered(const struct pros_driver *driver)
{
    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i)
        if (drivers[i].used && (&drivers[i].descriptor == driver || drivers[i].registration == driver))
            return 1;
    return 0;
}

/* Registered dependants hold a logical reference to each named dependency. */
static int driver_has_registered_dependants(const struct pros_driver *driver)
{
    if (!driver || !driver_string_valid(driver->name))
        return 0;
    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
        const struct pros_driver *candidate;
        if (!drivers[i].used)
            continue;
        candidate = &drivers[i].descriptor;
        for (uint32_t j = 0u; j < candidate->dependency_count; ++j)
            if (driver_string_equal(candidate->dependencies[j], driver->name))
                return 1;
    }
    return 0;
}

static int device_id_used(uint32_t id)
{
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i)
        if (devices[i].used && devices[i].device->id == id)
            return 1;
    return 0;
}

static int driver_manager_has_live_entries(void)
{
    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i)
        if (drivers[i].used)
            return 1;
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i)
        if (devices[i].used)
            return 1;
    return 0;
}

int pros_driver_manager_init(void)
{
    uint64_t irq_flags = driver_registry_acquire();
    if (driver_callbacks_active != 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }
    /*
     * Initialization is not a reset API. Once published entries exist,
     * callers must unregister them through their lifecycle paths first.
     * This also preserves device-broker grants and PCI bridge ownership.
     */
    if (manager_ready && driver_manager_has_live_entries()) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }
    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
        drivers[i].registration = 0;
        drivers[i].descriptor.name = 0;
        drivers[i].descriptor.version = 0;
        drivers[i].descriptor.ids = 0;
        drivers[i].descriptor.ops = 0;
        drivers[i].references = 0u;
        drivers[i].used = 0u;
    }
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        devices[i].device = 0;
        devices[i].descriptor.name = 0;
        devices[i].descriptor.driver = 0;
        devices[i].descriptor.driver_data = 0;
        devices[i].descriptor.bus_data = 0;
        devices[i].references = 0u;
        devices[i].used = 0u;
    }
    next_device_id = 1u;
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i)
        pci_bridge_devices[i].state = PROS_DEVICE_REMOVED;
    manager_ready = 1u;
    driver_registry_release(irq_flags);
    return PROS_DRIVER_OK;
}

static int driver_register_locked(const struct pros_driver *driver)
{
    if (!manager_ready || !driver || !driver_string_valid(driver->name) ||
        !driver_string_valid(driver->version) ||
        driver->abi_version != PROS_DRIVER_ABI_VERSION ||
        !driver->ids || driver->id_count == 0u ||
        driver->id_count > PROS_DRIVER_MAX_IDS ||
        driver->dependency_count > PROS_DRIVER_MAX_DEPENDENCIES ||
        !driver->ops || !driver->ops->probe) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                 0u, PROS_DRIVER_HEALTH_REGISTER_FAILURE,
                                 PROS_DRIVER_EINVAL);
        return PROS_DRIVER_EINVAL;
    }

    if (driver->dependency_count != 0u) {
        for (uint32_t i = 0u; i < driver->dependency_count; ++i) {
            if (!driver_string_valid(driver->dependencies[i]) ||
                driver_string_equal(driver->dependencies[i], driver->name)) {
                (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, 0u,
                                         PROS_DRIVER_HEALTH_REGISTER_FAILURE,
                                         PROS_DRIVER_EINVAL);
                return PROS_DRIVER_EINVAL;
            }
        }
    }
    if (driver->origin == PROS_DRIVER_ORIGIN_NATIVE &&
        (driver->flags & PROS_DRIVER_FLAG_NATIVE) == 0u) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, 0u,
                                 PROS_DRIVER_HEALTH_REGISTER_FAILURE,
                                 PROS_DRIVER_EPERM);
        return PROS_DRIVER_EPERM;
    }
    if (driver->origin == PROS_DRIVER_ORIGIN_COMPAT &&
        (driver->flags & PROS_DRIVER_FLAG_COMPAT) == 0u) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, 0u,
                                 PROS_DRIVER_HEALTH_REGISTER_FAILURE,
                                 PROS_DRIVER_EPERM);
        return PROS_DRIVER_EPERM;
    }
    if (driver_registered(driver)) {
        (void)pros_health_record(PROS_HEALTH_WARN, PROS_HEALTH_DRIVER, 0u, PROS_DRIVER_HEALTH_REGISTER_FAILURE, PROS_DRIVER_EBUSY);
        return PROS_DRIVER_EBUSY;
    }
    if (driver_find_name(driver->name)) {
        (void)pros_health_record(PROS_HEALTH_WARN, PROS_HEALTH_DRIVER, 0u,
                                 PROS_DRIVER_HEALTH_REGISTER_FAILURE,
                                 PROS_DRIVER_EBUSY);
        return PROS_DRIVER_EBUSY;
    }

    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
        if (!drivers[i].used) {
            struct driver_slot *slot = &drivers[i];
            if (!driver_string_copy(slot->name, driver->name) ||
                !driver_string_copy(slot->version, driver->version))
                return PROS_DRIVER_EINVAL;
            slot->descriptor = *driver;
            for (uint32_t j = 0u; j < PROS_DRIVER_MAX_DEPENDENCIES; ++j)
                slot->descriptor.dependencies[j] = 0;
            slot->descriptor.name = slot->name;
            slot->descriptor.version = slot->version;
            for (uint32_t j = 0u; j < driver->id_count; ++j)
                slot->ids[j] = driver->ids[j];
            slot->descriptor.ids = slot->ids;
            slot->ops = *driver->ops;
            slot->descriptor.ops = &slot->ops;
            for (uint32_t j = 0u; j < driver->dependency_count; ++j) {
                if (!driver_string_copy(slot->dependency_names[j],
                                        driver->dependencies[j]))
                    return PROS_DRIVER_EINVAL;
                slot->descriptor.dependencies[j] = slot->dependency_names[j];
            }
            slot->registration = driver;
            slot->references = 0u;
            slot->used = 1u;
            return PROS_DRIVER_OK;
        }
    }
    (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, 0u, PROS_DRIVER_HEALTH_REGISTRY_EXHAUSTED, PROS_DRIVER_MAX);
    return PROS_DRIVER_ENOSPC;
}

int pros_driver_register(const struct pros_driver *driver)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = driver_callbacks_active != 0u ? PROS_DRIVER_EBUSY :
             driver_register_locked(driver);
    driver_registry_release(irq_flags);
    return rc;
}

static int driver_unregister_locked(const struct pros_driver *driver)
{
    if (!manager_ready || !driver)
        return PROS_DRIVER_EINVAL;

    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
        if (!drivers[i].used || drivers[i].registration != driver)
            continue;
        if (drivers[i].references != 0u)
            return PROS_DRIVER_EBUSY;
        for (uint32_t j = 0u; j < PROS_DEVICE_MAX; ++j)
            if (devices[j].used &&
                (devices[j].device->driver == &drivers[i].descriptor ||
                 devices[j].device->state == PROS_DEVICE_BINDING ||
                 devices[j].device->state == PROS_DEVICE_UNBINDING))
                return PROS_DRIVER_EBUSY;
        if (driver_has_registered_dependants(&drivers[i].descriptor))
            return PROS_DRIVER_EBUSY;
        drivers[i].registration = 0;
        drivers[i].descriptor.name = 0;
        drivers[i].descriptor.version = 0;
        drivers[i].descriptor.ids = 0;
        drivers[i].descriptor.ops = 0;
        drivers[i].references = 0u;
        drivers[i].used = 0u;
        return PROS_DRIVER_OK;
    }
    return PROS_DRIVER_ENODEV;
}

int pros_driver_unregister(const struct pros_driver *driver)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = driver_callbacks_active != 0u ? PROS_DRIVER_EBUSY :
             driver_unregister_locked(driver);
    driver_registry_release(irq_flags);
    return rc;
}

static int device_register_locked(struct pros_driver_device *device)
{
    if (!manager_ready || !device || device->state == PROS_DEVICE_REMOVED) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, device ? device->id : 0u,
                                 PROS_DRIVER_HEALTH_DEVICE_REGISTER_FAILURE, PROS_DRIVER_EINVAL);
        return PROS_DRIVER_EINVAL;
    }
    if (device->name && !driver_string_valid(device->name)) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                 device->id,
                                 PROS_DRIVER_HEALTH_DEVICE_REGISTER_FAILURE,
                                 PROS_DRIVER_EINVAL);
        return PROS_DRIVER_EINVAL;
    }
    if (device->id != 0u && device_id_used(device->id)) {
        (void)pros_health_record(PROS_HEALTH_WARN, PROS_HEALTH_DRIVER, device->id,
                                 PROS_DRIVER_HEALTH_DEVICE_REGISTER_FAILURE, PROS_DRIVER_EBUSY);
        return PROS_DRIVER_EBUSY;
    }

    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        if (!devices[i].used) {
            if (device->id == 0u) {
                while (next_device_id != UINT32_MAX &&
                       (next_device_id == 0u || device_id_used(next_device_id)))
                    ++next_device_id;
                if (next_device_id == 0u ||
                    (next_device_id == UINT32_MAX && device_id_used(next_device_id))) {
                    (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                             0u, PROS_DRIVER_HEALTH_REGISTRY_EXHAUSTED,
                                             PROS_DEVICE_MAX);
                    return PROS_DRIVER_ENOSPC;
                }
                device->id = next_device_id;
                if (next_device_id != UINT32_MAX)
                    ++next_device_id;
            }
            if (device->name &&
                !driver_string_copy(devices[i].name, device->name))
                return PROS_DRIVER_EINVAL;
            devices[i].descriptor = *device;
            devices[i].descriptor.state = PROS_DEVICE_DISCOVERED;
            devices[i].descriptor.driver = 0;
            devices[i].descriptor.driver_data = 0;
            devices[i].descriptor.name = device->name ? devices[i].name : 0;
            devices[i].device = &devices[i].descriptor;
            devices[i].references = 0u;
            devices[i].used = 1u;
            /* Preserve the API's assigned-ID output without retaining the caller. */
            device->id = devices[i].descriptor.id;
            return PROS_DRIVER_OK;
        }
    }
    (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, device->id,
                             PROS_DRIVER_HEALTH_REGISTRY_EXHAUSTED, PROS_DEVICE_MAX);
    return PROS_DRIVER_ENOSPC;
}

int pros_device_register(struct pros_driver_device *device)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = driver_callbacks_active != 0u ? PROS_DRIVER_EBUSY :
             device_register_locked(device);
    driver_registry_release(irq_flags);
    return rc;
}

static int driver_register_pci_device_locked(uint8_t bus, uint8_t slot, uint8_t function,
                                    uint16_t vendor_id, uint16_t device_id,
                                    uint8_t class_code, uint8_t subclass,
                                    uint8_t prog_if, void *bus_data,
                                    const char *name, uint32_t *device_id_out)
{
    struct pros_driver_device *device = 0;
    (void)bus;

    if (!manager_ready)
        return PROS_DRIVER_EINVAL;

    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        if (pci_bridge_devices[i].state == PROS_DEVICE_REMOVED) {
            device = &pci_bridge_devices[i];
            break;
        }
    }
    if (!device) {
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER, 0u,
                                 PROS_DRIVER_HEALTH_REGISTRY_EXHAUSTED, PROS_DEVICE_MAX);
        return PROS_DRIVER_ENOSPC;
    }

    device->id = 0u;
    device->bus = PROS_DRIVER_BUS_PCI;
    device->class_id = PROS_DEVICE_CLASS_OTHER;
    device->state = PROS_DEVICE_DISCOVERED;
    device->hwid.bus = PROS_DRIVER_BUS_PCI;
    device->hwid.vendor_id = vendor_id;
    device->hwid.device_id = device_id;
    device->hwid.class_code = class_code;
    device->hwid.subclass = subclass;
    device->hwid.prog_if = prog_if;
    device->name = name;
    device->driver = 0;
    device->driver_data = 0;
    device->bus_data = bus_data;

    /*
     * PCI base-class mapping is deliberately conservative.  A class is
     * identified only when its standard base/subclass combination is known;
     * unsupported/unknown classes remain OTHER and are handled fail-closed.
     */
    if (class_code == 0x01u)
        device->class_id = PROS_DEVICE_CLASS_STORAGE;
    else if (class_code == 0x02u)
        device->class_id = PROS_DEVICE_CLASS_NETWORK;
    else if (class_code == 0x03u)
        device->class_id = PROS_DEVICE_CLASS_DISPLAY;
    else if (class_code == 0x04u)
        device->class_id = PROS_DEVICE_CLASS_AUDIO;
    else if (class_code == 0x07u)
        device->class_id = PROS_DEVICE_CLASS_SERIAL;
    else if (class_code == 0x09u)
        device->class_id = PROS_DEVICE_CLASS_INPUT;
    else if (class_code == 0x0Cu && subclass == 0x03u)
        device->class_id = PROS_DEVICE_CLASS_USB;

    (void)slot;
    (void)function;

    int rc = device_register_locked(device);
    if (rc != PROS_DRIVER_OK) {
        device->state = PROS_DEVICE_REMOVED;
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                 device->id, PROS_DRIVER_HEALTH_DEVICE_REGISTER_FAILURE,
                                 (uint64_t)(uint32_t)(-rc));
        return rc;
    }

    if (device_id_out)
        *device_id_out = device->id;

    if (device->class_id == PROS_DEVICE_CLASS_NETWORK)
        (void)pros_health_record_network(device->id,
                                         PROS_HEALTH_NETWORK_DEVICE_DISCOVERED,
                                         ((uint64_t)vendor_id << 16) | device_id);

    /* The registry owns its copy; release this temporary bridge descriptor slot. */
    device->state = PROS_DEVICE_REMOVED;
    return PROS_DRIVER_OK;
}

int pros_driver_register_pci_device(uint8_t bus, uint8_t slot, uint8_t function,
                                    uint16_t vendor_id, uint16_t device_id,
                                    uint8_t class_code, uint8_t subclass,
                                    uint8_t prog_if, void *bus_data,
                                    const char *name, uint32_t *device_id_out)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = driver_callbacks_active != 0u ? PROS_DRIVER_EBUSY :
        driver_register_pci_device_locked(bus, slot, function, vendor_id,
                                          device_id, class_code, subclass,
                                          prog_if, bus_data, name, device_id_out);
    driver_registry_release(irq_flags);
    return rc;
}

static int device_unregister_locked(uint32_t id)
{
    if (!manager_ready || id == 0u)
        return PROS_DRIVER_EINVAL;

    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        if (!devices[i].used || devices[i].device->id != id)
            continue;
        if (devices[i].device->driver ||
            devices[i].device->state == PROS_DEVICE_BINDING ||
            devices[i].device->state == PROS_DEVICE_UNBINDING ||
            devices[i].references != 0u)
            return PROS_DRIVER_EBUSY;
        pros_device_broker_drop_device(id);
        if (devices[i].device->class_id == PROS_DEVICE_CLASS_NETWORK)
            (void)pros_health_record_network(id,
                                             PROS_HEALTH_NETWORK_DEVICE_REMOVED,
                                             0u);
        devices[i].device->state = PROS_DEVICE_REMOVED;
        devices[i].device->name = 0;
        devices[i].device->driver = 0;
        devices[i].device->driver_data = 0;
        devices[i].device->bus_data = 0;
        devices[i].device = 0;
        devices[i].name[0] = '\0';
        devices[i].used = 0u;
        return PROS_DRIVER_OK;
    }
    return PROS_DRIVER_ENODEV;
}

int pros_device_unregister(uint32_t id)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = driver_callbacks_active != 0u ? PROS_DRIVER_EBUSY :
             device_unregister_locked(id);
    driver_registry_release(irq_flags);
    return rc;
}

static int driver_match_score(const struct pros_driver *driver,
                              const struct pros_driver_id *id,
                              const struct pros_driver_id *hwid,
                              enum pros_device_class class_id)
{
    int score = 0;

    if (!driver || !id || !hwid || !driver_id_matches(id, hwid))
        return -1;

    if (class_id == PROS_DEVICE_CLASS_STORAGE &&
        id->class_code != 0u && id->class_code != 0xFFu &&
        id->class_code != 0x01u)
        return -1;
    if (class_id == PROS_DEVICE_CLASS_NETWORK &&
        id->class_code != 0u && id->class_code != 0xFFu &&
        id->class_code != 0x02u)
        return -1;
    if (class_id == PROS_DEVICE_CLASS_DISPLAY &&
        id->class_code != 0u && id->class_code != 0xFFu &&
        id->class_code != 0x03u)
        return -1;
    if (class_id == PROS_DEVICE_CLASS_USB &&
        id->class_code != 0u && id->class_code != 0xFFu &&
        id->class_code != 0x0Cu)
        return -1;

    if (id->vendor_id != 0u && id->vendor_id != 0xFFFFu)
        score += 64;
    if (id->device_id != 0u && id->device_id != 0xFFFFu)
        score += 64;
    if (id->class_code != 0u && id->class_code != 0xFFu)
        score += 16;
    if (id->subclass != 0u && id->subclass != 0xFFu)
        score += 8;
    if (id->prog_if != 0u && id->prog_if != 0xFFu)
        score += 4;
    if (id->bus != PROS_DRIVER_BUS_NONE)
        score += 2;
    if (driver->origin == PROS_DRIVER_ORIGIN_NATIVE)
        score += 1;

    return score;
}

static const struct pros_driver *driver_find_locked(const struct pros_driver_id *hwid,
                                                        enum pros_device_class class_id)
{
    const struct pros_driver *best = 0;
    int best_score = -1;

    if (!manager_ready || !hwid)
        return 0;

    for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
        if (!drivers[i].used)
            continue;

        for (uint32_t j = 0u; j < drivers[i].descriptor.id_count; ++j) {
            int score = driver_match_score(&drivers[i].descriptor,
                                           &drivers[i].ids[j],
                                           hwid, class_id);
            if (score > best_score) {
                best = &drivers[i].descriptor;
                best_score = score;
            }
        }
    }

    return best;
}

const struct pros_driver *pros_driver_find(const struct pros_driver_id *hwid,
                                           enum pros_device_class class_id)
{
    uint64_t irq_flags = driver_registry_acquire();
    const struct pros_driver *driver = driver_find_locked(hwid, class_id);
    driver_registry_release(irq_flags);
    return driver; /* borrowed; use pros_driver_find_ref() across concurrent teardown */
}

const struct pros_driver *pros_driver_find_ref(const struct pros_driver_id *hwid,
                                               enum pros_device_class class_id)
{
    uint64_t irq_flags = driver_registry_acquire();
    const struct pros_driver *driver = driver_find_locked(hwid, class_id);
    if (driver) {
        for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
            if (drivers[i].used && &drivers[i].descriptor == driver) {
                if (drivers[i].references == UINT32_MAX)
                    driver = 0;
                else
                    ++drivers[i].references;
                break;
            }
        }
    }
    driver_registry_release(irq_flags);
    return driver;
}

int pros_driver_put_ref(const struct pros_driver *driver)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = PROS_DRIVER_ENODEV;
    if (driver) {
        for (uint32_t i = 0u; i < PROS_DRIVER_MAX; ++i) {
            if (drivers[i].used && &drivers[i].descriptor == driver) {
                if (drivers[i].references == 0u)
                    rc = PROS_DRIVER_EINVAL;
                else {
                    --drivers[i].references;
                    rc = PROS_DRIVER_OK;
                }
                break;
            }
        }
    } else {
        rc = PROS_DRIVER_EINVAL;
    }
    driver_registry_release(irq_flags);
    return rc;
}

int pros_driver_bind(uint32_t device_id)
{
    struct pros_driver_device *device = 0;
    const struct pros_driver *driver = 0;
    enum pros_device_class device_class = PROS_DEVICE_CLASS_OTHER;
    uint64_t irq_flags = driver_registry_acquire();

    if (!manager_ready || device_id == 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EINVAL;
    }
    if (driver_callbacks_active != 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        if (devices[i].used && devices[i].device->id == device_id) {
            device = devices[i].device;
            device_class = device->class_id;
            break;
        }
    }
    if (!device) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_ENODEV;
    }
    if (device->driver || device->state == PROS_DEVICE_BINDING ||
        device->state == PROS_DEVICE_BOUND ||
        device->state == PROS_DEVICE_UNBINDING) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }
    if (device->state != PROS_DEVICE_DISCOVERED &&
        device->state != PROS_DEVICE_FAILED) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EINVAL;
    }

    driver = driver_find_locked(&device->hwid, device->class_id);
    if (!driver) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_ENODEV;
    }
    {
        uint8_t visiting[PROS_DRIVER_MAX] = {0};
        int dep_rc = driver_dependency_walk(driver, visiting);
        if (dep_rc != PROS_DRIVER_OK) {
            device->state = PROS_DEVICE_FAILED;
            driver_registry_release(irq_flags);
            return dep_rc;
        }
    }

    /* Reserve the device before dropping the lock; callbacks run unlocked. */
    device->state = PROS_DEVICE_BINDING;
    ++driver_callbacks_active;
    driver_registry_release(irq_flags);

    int probe_rc = driver->ops->probe(device);
    if (probe_rc != PROS_DRIVER_OK && driver->ops->probe_abort)
        driver->ops->probe_abort(device);

    irq_flags = driver_registry_acquire();
    if (driver_callbacks_active != 1u || device->state != PROS_DEVICE_BINDING) {
        if (driver_callbacks_active != 0u)
            --driver_callbacks_active;
        device->state = PROS_DEVICE_FAILED;
        device->driver = 0;
        device->driver_data = 0;
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EIO;
    }
    --driver_callbacks_active;
    if (probe_rc != PROS_DRIVER_OK) {
        device->state = PROS_DEVICE_FAILED;
        device->driver = 0;
        device->driver_data = 0;
        driver_registry_release(irq_flags);
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                 device_id, 3u, (uint64_t)device_class);
        if (device_class == PROS_DEVICE_CLASS_NETWORK)
            (void)pros_health_record_network(device_id,
                                             PROS_HEALTH_NETWORK_PROBE_FAILED,
                                             (uint64_t)(uint32_t)PROS_DRIVER_EIO);
        return PROS_DRIVER_EIO;
    }

    device->driver = driver;
    device->state = PROS_DEVICE_BOUND;
    driver_registry_release(irq_flags);
    (void)pros_health_record(PROS_HEALTH_INFO, PROS_HEALTH_DRIVER,
                             device_id, 2u, (uint64_t)device_class);
    if (device_class == PROS_DEVICE_CLASS_NETWORK)
        (void)pros_health_record_network(device_id,
                                         PROS_HEALTH_NETWORK_DRIVER_BOUND, 1u);
    return PROS_DRIVER_OK;
}

int pros_driver_class_is_supported(enum pros_device_class class_id)
{
    switch (class_id) {
    case PROS_DEVICE_CLASS_STORAGE:
        return PROS_DRIVER_OK;
    case PROS_DEVICE_CLASS_INPUT:
    case PROS_DEVICE_CLASS_DISPLAY:
    case PROS_DEVICE_CLASS_NETWORK:
        (void)pros_health_record_network(0u,
                                         PROS_HEALTH_NETWORK_STACK_UNAVAILABLE,
                                         PROS_DRIVER_ENOTSUP);
        return PROS_DRIVER_ENOTSUP;
    case PROS_DEVICE_CLASS_SERIAL:
    case PROS_DEVICE_CLASS_USB:
    case PROS_DEVICE_CLASS_AUDIO:
        return PROS_DRIVER_ENOTSUP;
    case PROS_DEVICE_CLASS_OTHER:
    default:
        (void)pros_health_record(PROS_HEALTH_WARN, PROS_HEALTH_DRIVER, 0u,
                                 PROS_DRIVER_HEALTH_UNSUPPORTED_CLASS,
                                 (uint64_t)class_id);
        return PROS_DRIVER_EINVAL;
    }
}

int pros_driver_bind_all(void)
{
    int failures = 0;
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        uint32_t id = 0u;
        uint64_t irq_flags = driver_registry_acquire();
        if (devices[i].used && !devices[i].device->driver &&
            (devices[i].device->state == PROS_DEVICE_DISCOVERED ||
             devices[i].device->state == PROS_DEVICE_FAILED))
            id = devices[i].device->id;
        driver_registry_release(irq_flags);
        if (id != 0u && pros_driver_bind(id) != PROS_DRIVER_OK)
            ++failures;
    }
    return failures == 0 ? PROS_DRIVER_OK : PROS_DRIVER_ENODEV;
}

int pros_driver_unbind(uint32_t device_id)
{
    struct pros_driver_device *device = 0;
    struct device_slot *slot = 0;
    const struct pros_driver *driver = 0;
    enum pros_device_class device_class = PROS_DEVICE_CLASS_OTHER;
    uint64_t irq_flags = driver_registry_acquire();

    if (!manager_ready || device_id == 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EINVAL;
    }
    if (driver_callbacks_active != 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }
    for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
        if (devices[i].used && devices[i].device->id == device_id) {
            slot = &devices[i];
            device = devices[i].device;
            device_class = device->class_id;
            break;
        }
    }
    if (!device || !slot) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_ENODEV;
    }
    driver = device->driver;
    if (!driver) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_ENODEV;
    }
    if (device->state != PROS_DEVICE_BOUND || slot->references != 0u) {
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EBUSY;
    }

    device->state = PROS_DEVICE_UNBINDING;
    ++driver_callbacks_active;
    driver_registry_release(irq_flags);

    int remove_rc = driver->ops->remove ?
        driver->ops->remove(device) : PROS_DRIVER_OK;
    if (remove_rc == PROS_DRIVER_OK)
        pros_device_broker_drop_device(device_id);

    irq_flags = driver_registry_acquire();
    if (driver_callbacks_active != 1u || device->state != PROS_DEVICE_UNBINDING) {
        if (driver_callbacks_active != 0u)
            --driver_callbacks_active;
        device->state = PROS_DEVICE_BOUND;
        driver_registry_release(irq_flags);
        return PROS_DRIVER_EIO;
    }
    --driver_callbacks_active;
    if (remove_rc != PROS_DRIVER_OK) {
        device->state = PROS_DEVICE_BOUND;
        driver_registry_release(irq_flags);
        (void)pros_health_record(PROS_HEALTH_ERROR, PROS_HEALTH_DRIVER,
                                 device_id, PROS_DRIVER_HEALTH_REMOVE_FAILURE,
                                 (uint64_t)device_class);
        return PROS_DRIVER_EBUSY;
    }

    device->driver = 0;
    device->driver_data = 0;
    device->state = PROS_DEVICE_DISCOVERED;
    driver_registry_release(irq_flags);
    (void)pros_health_record(PROS_HEALTH_INFO, PROS_HEALTH_DRIVER,
                             device_id, 4u, (uint64_t)device_class);
    if (device_class == PROS_DEVICE_CLASS_NETWORK)
        (void)pros_health_record_network(device_id,
                                         PROS_HEALTH_NETWORK_DRIVER_UNBOUND, 0u);
    return PROS_DRIVER_OK;
}

const struct pros_driver_device *pros_device_get_ref(uint32_t id)
{
    uint64_t irq_flags = driver_registry_acquire();
    const struct pros_driver_device *result = 0;
    if (manager_ready && id != 0u) {
        for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
            if (!devices[i].used || devices[i].device->id != id)
                continue;
            if (devices[i].device->state == PROS_DEVICE_BINDING ||
                devices[i].device->state == PROS_DEVICE_UNBINDING ||
                devices[i].references == UINT32_MAX)
                break;
            ++devices[i].references;
            result = devices[i].device;
            break;
        }
    }
    driver_registry_release(irq_flags);
    return result;
}

int pros_device_put(uint32_t id, const struct pros_driver_device *device)
{
    uint64_t irq_flags = driver_registry_acquire();
    int rc = PROS_DRIVER_ENODEV;
    if (!manager_ready || id == 0u || !device) {
        rc = PROS_DRIVER_EINVAL;
    } else {
        for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
            if (!devices[i].used || devices[i].device->id != id)
                continue;
            if (devices[i].device != device || devices[i].references == 0u)
                rc = PROS_DRIVER_EINVAL;
            else {
                --devices[i].references;
                rc = PROS_DRIVER_OK;
            }
            break;
        }
    }
    driver_registry_release(irq_flags);
    return rc;
}

/* Legacy unpinned lookup. Use get_ref/put across concurrent teardown. */
const struct pros_driver_device *pros_device_get(uint32_t id)
{
    uint64_t irq_flags = driver_registry_acquire();
    const struct pros_driver_device *result = 0;
    if (manager_ready && id != 0u) {
        for (uint32_t i = 0u; i < PROS_DEVICE_MAX; ++i) {
            if (devices[i].used && devices[i].device->id == id &&
                devices[i].device->state != PROS_DEVICE_BINDING &&
                devices[i].device->state != PROS_DEVICE_UNBINDING) {
                result = devices[i].device;
                break;
            }
        }
    }
    driver_registry_release(irq_flags);
    return result;
}

static __attribute__((unused)) int driver_test_probe(struct pros_driver_device *device)
{
    device->driver_data = device->bus_data;
    return PROS_DRIVER_OK;
}

static __attribute__((unused)) int driver_test_remove(struct pros_driver_device *device)
{
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static const struct pros_driver *driver_selftest_probe_owner;
static uint32_t driver_selftest_probe_guard_mask;
static uint32_t driver_selftest_probe_abort_count;
static uint32_t driver_selftest_probe_abort_guard_mask;
static uint8_t driver_selftest_force_probe_failure;

static int driver_selftest_probe(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    if (driver_selftest_probe_owner) {
        if (pros_device_unregister(device->id) == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 1u;
        if (pros_driver_unregister(driver_selftest_probe_owner) == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 2u;
        if (pros_driver_bind(device->id) == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 4u;
        if (pros_driver_manager_init() == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 8u;

        /* Re-entry must be rejected even when it targets unrelated entries. */
        struct pros_driver unrelated_driver = *driver_selftest_probe_owner;
        unrelated_driver.name = "reentrant-unrelated-driver";
        int register_rc = pros_driver_register(&unrelated_driver);
        if (register_rc == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 16u;
        else if (register_rc == PROS_DRIVER_OK)
            (void)pros_driver_unregister(&unrelated_driver);

        struct pros_driver_device unrelated_device = *device;
        unrelated_device.id = 0u;
        unrelated_device.name = "reentrant-unrelated-device";
        unrelated_device.driver = 0;
        unrelated_device.driver_data = 0;
        unrelated_device.state = PROS_DEVICE_DISCOVERED;
        int device_rc = pros_device_register(&unrelated_device);
        if (device_rc == PROS_DRIVER_EBUSY)
            driver_selftest_probe_guard_mask |= 32u;
        else if (device_rc == PROS_DRIVER_OK)
            (void)pros_device_unregister(unrelated_device.id);
    }
    device->driver_data = device->bus_data;
    return driver_selftest_force_probe_failure ? PROS_DRIVER_EIO : PROS_DRIVER_OK;
}

static void driver_selftest_probe_abort(struct pros_driver_device *device)
{
    if (!device)
        return;
    ++driver_selftest_probe_abort_count;
    if (driver_selftest_probe_owner) {
        if (pros_device_unregister(device->id) == PROS_DRIVER_EBUSY)
            driver_selftest_probe_abort_guard_mask |= 1u;
        if (pros_driver_unregister(driver_selftest_probe_owner) == PROS_DRIVER_EBUSY)
            driver_selftest_probe_abort_guard_mask |= 2u;
        if (pros_driver_manager_init() == PROS_DRIVER_EBUSY)
            driver_selftest_probe_abort_guard_mask |= 4u;
    }
    device->driver_data = 0;
}

static uint32_t driver_selftest_remove_guard_mask;
static const struct pros_driver *driver_selftest_remove_owner;

static int driver_selftest_remove(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    if (driver_selftest_remove_owner) {
        if (pros_device_unregister(device->id) == PROS_DRIVER_EBUSY)
            driver_selftest_remove_guard_mask |= 1u;
        if (pros_driver_unregister(driver_selftest_remove_owner) == PROS_DRIVER_EBUSY)
            driver_selftest_remove_guard_mask |= 2u;
        if (pros_driver_manager_init() == PROS_DRIVER_EBUSY)
            driver_selftest_remove_guard_mask |= 4u;
        if (pros_driver_unbind(device->id) == PROS_DRIVER_EBUSY)
            driver_selftest_remove_guard_mask |= 8u;
    }
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static int driver_selftest_device_matches(uint32_t id,
                                            enum pros_device_state state,
                                            const struct pros_driver *driver,
                                            void *driver_data,
                                            void *bus_data)
{
    const struct pros_driver_device *device = pros_device_get_ref(id);
    int matches;

    if (!device)
        return 0;
    matches = device->state == state && device->driver == driver &&
              device->driver_data == driver_data &&
              device->bus_data == bus_data;
    (void)pros_device_put(id, device);
    return matches;
}

int pros_driver_selftest(void)
{
    static const struct pros_driver_id ids[] = {
        { PROS_DRIVER_BUS_VIRTUAL, 0x1234u, 0x5678u, 0x03u, 0u, 0u }
    };
    static const struct pros_driver_ops ops = {
        .probe = driver_selftest_probe,
        .remove = driver_selftest_remove,
        .probe_abort = driver_selftest_probe_abort
    };
    static const struct pros_driver driver = {
        .name = "selftest-display",
        .version = "1.0.0",
        .abi_version = PROS_DRIVER_ABI_VERSION,
        .flags = PROS_DRIVER_FLAG_NATIVE,
        .origin = PROS_DRIVER_ORIGIN_NATIVE,
        .ids = ids,
        .id_count = 1u,
        .ops = &ops,
        .dependency_count = 0u
    };
    char device_name[] = "selftest-device";
    struct pros_driver_device device = {
        .id = 0u,
        .bus = PROS_DRIVER_BUS_VIRTUAL,
        .class_id = PROS_DEVICE_CLASS_DISPLAY,
        .state = PROS_DEVICE_DISCOVERED,
        .hwid = { PROS_DRIVER_BUS_VIRTUAL, 0x1234u, 0x5678u, 0x03u, 0u, 0u },
        .name = device_name,
        .driver = 0,
        .driver_data = 0,
        .bus_data = (void *)(uintptr_t)0xA5u
    };

    if (pros_driver_manager_init() != PROS_DRIVER_OK)
        return -1;
    if (pros_driver_register(0) != PROS_DRIVER_EINVAL)
        return -2;
    if (pros_driver_register(&driver) != PROS_DRIVER_OK)
        return -3;
    if (pros_driver_register(&driver) != PROS_DRIVER_EBUSY)
        return -4;
    if (pros_device_register(&device) != PROS_DRIVER_OK || device.id == 0u)
        return -5;
    /* The registry owns a stable descriptor/name independent of caller memory. */
    device_name[0] = 'X';
    device.hwid.vendor_id = 0u;
    {
        const struct pros_driver_device *stored = pros_device_get_ref(device.id);
        if (!stored || stored == &device ||
            !driver_string_equal(stored->name, "selftest-device") ||
            stored->hwid.vendor_id != 0x1234u ||
            pros_device_put(device.id, stored) != PROS_DRIVER_OK)
            return -27;
    }
    device.hwid.vendor_id = 0x1234u;
    /*
     * Reinitialization must not silently discard a published driver/device.
     * Verify both the EBUSY result and that the registry entries survive.
     */
    if (pros_driver_manager_init() != PROS_DRIVER_EBUSY ||
        !driver_selftest_device_matches(device.id, PROS_DEVICE_DISCOVERED,
                                        0, 0, device.bus_data) ||
        !driver_registered(&driver))
        return -19;
    {
        const struct pros_driver_device *stored = pros_device_get_ref(device.id);
        const struct pros_driver *found;
        int valid;
        if (!stored)
            return -6;
        found = pros_driver_find(&stored->hwid, stored->class_id);
        valid = found && driver_string_equal(found->name, driver.name);
        (void)pros_device_put(device.id, stored);
        if (!valid)
            return -6;
    }
    {
        const struct pros_driver *pinned_driver =
            pros_driver_find_ref(&driver.ids[0], PROS_DEVICE_CLASS_DISPLAY);
        if (!pinned_driver ||
            !driver_string_equal(pinned_driver->name, driver.name) ||
            pros_driver_unregister(&driver) != PROS_DRIVER_EBUSY ||
            pros_driver_put_ref(pinned_driver) != PROS_DRIVER_OK ||
            pros_driver_put_ref(pinned_driver) != PROS_DRIVER_EINVAL)
            return -28;
    }
    {
        const struct pros_driver_device *pinned = pros_device_get_ref(device.id);
        if (!pinned || pinned == &device ||
            pros_device_unregister(device.id) != PROS_DRIVER_EBUSY ||
            pros_device_put(device.id, pinned) != PROS_DRIVER_OK ||
            pros_device_put(device.id, pinned) != PROS_DRIVER_EINVAL)
            return -20;
    }
    driver_selftest_probe_owner = &driver;
    driver_selftest_probe_guard_mask = 0u;
    int initial_bind_rc = pros_driver_bind(device.id);
    driver_selftest_probe_owner = 0;
    if (initial_bind_rc != PROS_DRIVER_OK ||
        driver_selftest_probe_guard_mask != 0x3Fu)
        return -7;
    {
        const struct pros_driver_device *stored = pros_device_get_ref(device.id);
        const struct pros_driver *expected = stored ?
            pros_driver_find(&stored->hwid, stored->class_id) : 0;
        int valid = stored && stored->state == PROS_DEVICE_BOUND &&
                    stored->driver == expected &&
                    stored->driver_data == stored->bus_data;
        if (stored)
            (void)pros_device_put(device.id, stored);
        if (!valid)
            return -7;
    }
    if (pros_driver_bind(device.id) != PROS_DRIVER_EBUSY)
        return -8;
    {
        const struct pros_driver_device *pinned = pros_device_get_ref(device.id);
        if (!pinned || pinned == &device ||
            pros_driver_unbind(device.id) != PROS_DRIVER_EBUSY ||
            pros_device_put(device.id, pinned) != PROS_DRIVER_OK)
            return -21;
    }
    driver_selftest_remove_owner = &driver;
    driver_selftest_remove_guard_mask = 0u;
    int unbind_rc = pros_driver_unbind(device.id);
    driver_selftest_remove_owner = 0;
    if (unbind_rc != PROS_DRIVER_OK ||
        driver_selftest_remove_guard_mask != 0x0Fu ||
        !driver_selftest_device_matches(device.id, PROS_DEVICE_DISCOVERED,
                                        0, 0, device.bus_data))
        return -9;

    /*
     * A failed probe must run probe_abort before driver_data is discarded.
     * The callback is guarded against re-entrant registry teardown.
     */
    driver_selftest_probe_owner = &driver;
    driver_selftest_probe_abort_count = 0u;
    driver_selftest_probe_abort_guard_mask = 0u;
    driver_selftest_force_probe_failure = 1u;
    int failed_probe_rc = pros_driver_bind(device.id);
    driver_selftest_force_probe_failure = 0u;
    driver_selftest_probe_owner = 0;
    if (failed_probe_rc != PROS_DRIVER_EIO ||
        driver_selftest_probe_abort_count != 1u ||
        driver_selftest_probe_abort_guard_mask != 0x07u ||
        !driver_selftest_device_matches(device.id, PROS_DEVICE_FAILED,
                                        0, 0, device.bus_data))
        return -22;

    if (pros_driver_bind(device.id) != PROS_DRIVER_OK ||
        pros_driver_unbind(device.id) != PROS_DRIVER_OK)
        return -23;

    if (pros_driver_unregister(&driver) != PROS_DRIVER_OK)
        return -10;
    if (pros_device_unregister(device.id) != PROS_DRIVER_OK)
        return -11;

    /* Invalid origin/flag combinations must never be admitted. */
    {
        struct pros_driver bad = driver;
        bad.origin = PROS_DRIVER_ORIGIN_COMPAT;
        if (pros_driver_register(&bad) != PROS_DRIVER_EPERM)
            return -12;
    }

    /* Missing dependency is rejected at bind time without probing the device. */
    {
        struct pros_driver dependent = driver;
        struct pros_driver_device dependent_device = device;
        dependent.name = "dependent-driver";
        dependent.dependency_count = 1u;
        dependent.dependencies[0] = "missing-driver";
        dependent_device.id = 0u;
        dependent_device.driver = 0;
        dependent_device.driver_data = 0;
        dependent_device.state = PROS_DEVICE_DISCOVERED;
        dependent_device.name = "dependent-selftest-device";
        if (pros_driver_register(&dependent) != PROS_DRIVER_OK ||
            pros_device_register(&dependent_device) != PROS_DRIVER_OK ||
            pros_driver_bind(dependent_device.id) != PROS_DRIVER_ENODEV ||
            !driver_selftest_device_matches(dependent_device.id,
                                            PROS_DEVICE_FAILED, 0, 0,
                                            dependent_device.bus_data))
            return -13;
        if (pros_device_unregister(dependent_device.id) != PROS_DRIVER_OK ||
            pros_driver_unregister(&dependent) != PROS_DRIVER_OK)
            return -14;
    }

    /* A registered dependant prevents removal of its named dependency. */
    {
        struct pros_driver base = driver;
        struct pros_driver dependant = driver;
        struct pros_driver duplicate = driver;
        base.name = "lifetime-base";
        dependant.name = "lifetime-dependant";
        dependant.dependency_count = 1u;
        dependant.dependencies[0] = "lifetime-base";
        duplicate.name = "lifetime-base";
        if (pros_driver_register(&base) != PROS_DRIVER_OK ||
            pros_driver_register(&dependant) != PROS_DRIVER_OK)
            return -15;
        if (pros_driver_register(&duplicate) != PROS_DRIVER_EBUSY)
            return -16;
        if (pros_driver_unregister(&base) != PROS_DRIVER_EBUSY)
            return -17;
        if (pros_driver_unregister(&dependant) != PROS_DRIVER_OK ||
            pros_driver_unregister(&base) != PROS_DRIVER_OK)
            return -18;
    }

    /*
     * Registry-owned metadata must remain stable if the caller changes or
     * releases its registration descriptor, strings, and ID array.
     */
    {
        char mutable_name[] = "metadata-copy-driver";
        char mutable_version[] = "9.8.7";
        char mutable_base_name[] = "metadata-copy-base";
        char mutable_dependency[] = "metadata-copy-base";
        struct pros_driver_id mutable_id = {
            PROS_DRIVER_BUS_VIRTUAL, 0xCAFEu, 0xBEEFu, 0x03u, 0u, 0u
        };
        struct pros_driver base_copy = driver;
        struct pros_driver mutable_driver = driver;
        struct pros_driver_id lookup_id = mutable_id;
        const struct pros_driver *stored;

        base_copy.name = mutable_base_name;
        mutable_driver.name = mutable_name;
        mutable_driver.version = mutable_version;
        mutable_driver.ids = &mutable_id;
        mutable_driver.id_count = 1u;
        mutable_driver.dependency_count = 1u;
        mutable_driver.dependencies[0] = mutable_dependency;

        if (pros_driver_register(&base_copy) != PROS_DRIVER_OK ||
            pros_driver_register(&mutable_driver) != PROS_DRIVER_OK)
            return -24;

        mutable_name[0] = 'X';
        mutable_version[0] = 'X';
        mutable_base_name[0] = 'X';
        mutable_dependency[0] = 'X';
        mutable_id.vendor_id = 0u;

        stored = pros_driver_find(&lookup_id, PROS_DEVICE_CLASS_DISPLAY);
        if (!stored ||
            !driver_string_equal(stored->name, "metadata-copy-driver") ||
            !driver_string_equal(stored->version, "9.8.7") ||
            !driver_string_equal(stored->dependencies[0], "metadata-copy-base") ||
            stored->ids[0].vendor_id != 0xCAFEu ||
            !stored->ops || stored->ops->probe != driver.ops->probe ||
            pros_driver_unregister(&base_copy) != PROS_DRIVER_EBUSY)
            return -25;

        if (pros_driver_unregister(&mutable_driver) != PROS_DRIVER_OK ||
            pros_driver_unregister(&base_copy) != PROS_DRIVER_OK)
            return -26;
    }
    return PROS_DRIVER_OK;
}
