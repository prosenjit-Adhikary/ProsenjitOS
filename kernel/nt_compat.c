#include "nt_compat.h"
#include "ticket_lock.h"

static struct pros_nt_compat_image images[PROS_NT_COMPAT_MAX_HANDLES];
static struct pros_nt_compat_dispatch_table dispatch[PROS_NT_COMPAT_MAX_HANDLES];
static struct pros_nt_device_object devices[PROS_NT_COMPAT_MAX_HANDLES];
static struct pros_ticket_lock nt_registry_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint32_t nt_active_callbacks;

static uint64_t nt_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&nt_registry_lock);
}

static void nt_lock_release(uint64_t irq_flags)
{
    pros_ticket_lock_release(&nt_registry_lock, irq_flags);
}

static int nt_compat_validate_capabilities(uint32_t package_id, uint32_t required)
{
    if (package_id == 0 || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    if (images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED)
        return PROS_DRIVER_EPERM;
    if ((images[package_id - 1u].capabilities & required) != required)
        return PROS_DRIVER_ENOTSUP;
    return PROS_DRIVER_OK;
}

static int nt_compat_resource_flags_valid(uint32_t type, uint32_t flags)
{
    /* Bit 0 is the only defined policy bit for now: shareable. */
    if (flags & ~1u)
        return PROS_DRIVER_EINVAL;
    if (type == PROS_NT_RESOURCE_IRQ && flags & 1u)
        return PROS_DRIVER_OK;
    return PROS_DRIVER_OK;
}

static int nt_compat_validate_resources(const struct pros_nt_device_object *device)
{
    uint32_t i, j;
    if (!device || device->resource_count > PROS_NT_COMPAT_MAX_RESOURCES)
        return PROS_DRIVER_EINVAL;
    for (i = 0; i < device->resource_count; ++i) {
        const struct pros_nt_device_resource *a = &device->resources[i];
        uint64_t a_end;
        if (a->type < PROS_NT_RESOURCE_IOPORT || a->type > PROS_NT_RESOURCE_DMA ||
            nt_compat_resource_flags_valid(a->type, a->flags) != PROS_DRIVER_OK ||
            a->length == 0 || a->start > UINT64_MAX - (a->length - 1u))
            return PROS_DRIVER_EINVAL;
        a_end = a->start + a->length - 1u;
        for (j = i + 1u; j < device->resource_count; ++j) {
            const struct pros_nt_device_resource *b = &device->resources[j];
            uint64_t b_end;
            if (a->type != b->type)
                continue;
            if (b->length == 0 || b->start > UINT64_MAX - (b->length - 1u))
                return PROS_DRIVER_EINVAL;
            b_end = b->start + b->length - 1u;
            if (a->start <= b_end && b->start <= a_end)
                return PROS_DRIVER_EBUSY;
        }
    }
    return PROS_DRIVER_OK;
}

static int nt_compat_resource_conflicts(uint32_t package_id,
                                        const struct pros_nt_device_object *device)
{
    uint32_t i, j, k;
    for (i = 0; i < PROS_NT_COMPAT_MAX_HANDLES; ++i) {
        if (i + 1u == package_id || devices[i].package_id == 0 ||
            devices[i].state == PROS_NT_DEVICE_REMOVED)
            continue;
        for (j = 0; j < device->resource_count; ++j) {
            const struct pros_nt_device_resource *a = &device->resources[j];
            for (k = 0; k < devices[i].resource_count; ++k) {
                const struct pros_nt_device_resource *b = &devices[i].resources[k];
                uint64_t a_end = a->start + a->length - 1u;
                uint64_t b_end = b->start + b->length - 1u;
                if (a->type == b->type &&
                    a->start <= b_end && b->start <= a_end) {
                    if (a->type == PROS_NT_RESOURCE_IRQ &&
                        (a->flags & 1u) && (b->flags & 1u))
                        continue;
                    return PROS_DRIVER_EBUSY;
                }
            }
        }
    }
    return PROS_DRIVER_OK;
}

static int nt_compat_test_handler(uint32_t package_id, uint32_t irp_major,
                                   void *context)
{
    struct pros_nt_io_request *request = (struct pros_nt_io_request *)context;
    (void)package_id;
    if (!request || irp_major != PROS_NT_IRP_READ)
        return PROS_DRIVER_EINVAL;
    return PROS_DRIVER_OK;
}

static int nt_compat_pnp_test_handler(uint32_t package_id, uint32_t irp_major,
                                       void *context)
{
    uintptr_t event = (uintptr_t)context;
    (void)package_id;
    if (irp_major != PROS_NT_IRP_PNP || event >= PROS_NT_PNP_MAX)
        return PROS_DRIVER_EINVAL;
    return PROS_DRIVER_OK;
}

int pros_nt_compat_init(void)
{
    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    for (uint32_t i = 0u; i < PROS_NT_COMPAT_MAX_HANDLES; ++i) {
        images[i] = (struct pros_nt_compat_image){0};
        images[i].state = PROS_NT_COMPAT_EMPTY;
        devices[i] = (struct pros_nt_device_object){0};
        devices[i].state = PROS_NT_DEVICE_EMPTY;
        for (uint32_t j = 0u; j < PROS_NT_COMPAT_MAX_RESOURCES; ++j)
            devices[i].resources[j].type = PROS_NT_RESOURCE_NONE;
        for (uint32_t j = 0u; j < PROS_NT_IRP_MAX; ++j)
            dispatch[i].major[j] = 0;
    }
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_inspect(uint32_t package_id,
                           struct pros_nt_compat_image *out)
{
    if (!out || package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (images[package_id - 1u].state == PROS_NT_COMPAT_EMPTY) {
        images[package_id - 1u].package_id = package_id;
        images[package_id - 1u].state = PROS_NT_COMPAT_INSPECTED;
    }
    *out = images[package_id - 1u];
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_inspect_pe(uint32_t package_id, const uint8_t *data,
                              uint32_t size)
{
    struct pros_pe_image_info info;
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        !data || size == 0u)
        return PROS_DRIVER_EINVAL;
    if (pros_pe_inspect(data, size, &info) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;

    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u ||
        images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    images[package_id - 1u].package_id = package_id;
    images[package_id - 1u].state = PROS_NT_COMPAT_INSPECTED;
    images[package_id - 1u].machine = info.machine;
    images[package_id - 1u].pe32_plus = info.is_pe32_plus;
    images[package_id - 1u].has_imports = info.has_imports;
    images[package_id - 1u].image_size = info.image_size;
    images[package_id - 1u].image_entry = info.entry_rva;
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_register_dispatch(uint32_t package_id,
                                      uint32_t irp_major,
                                      pros_nt_dispatch_fn handler)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        irp_major >= PROS_NT_IRP_MAX || !handler)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u ||
        images[package_id - 1u].state == PROS_NT_COMPAT_EMPTY ||
        images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    dispatch[package_id - 1u].major[irp_major] = handler;
    images[package_id - 1u].capabilities |= PROS_NT_CAP_IO_DISPATCH;
    if (irp_major == PROS_NT_IRP_PNP)
        images[package_id - 1u].capabilities |= PROS_NT_CAP_PNP;
    else if (irp_major == PROS_NT_IRP_POWER)
        images[package_id - 1u].capabilities |= PROS_NT_CAP_POWER;
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_dispatch(uint32_t package_id, uint32_t irp_major,
                            void *context)
{
    pros_nt_dispatch_fn fn;
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        irp_major >= PROS_NT_IRP_MAX)
        return PROS_DRIVER_EINVAL;

    uint64_t flags = nt_lock_acquire();
    if (images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EPERM;
    }
    fn = dispatch[package_id - 1u].major[irp_major];
    if (!fn) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENOTSUP;
    }
    ++nt_active_callbacks;
    nt_lock_release(flags);

    /* Never call a compatibility callback while the registry lock is held. */
    int rc = fn(package_id, irp_major, context);

    flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u)
        --nt_active_callbacks;
    nt_lock_release(flags);
    return rc;
}

int pros_nt_compat_stage(uint32_t package_id)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    int rc = images[package_id - 1u].state == PROS_NT_COMPAT_INSPECTED ?
             PROS_DRIVER_ENOTSUP : PROS_DRIVER_EPERM;
    nt_lock_release(flags);
    return rc;
}

int pros_nt_compat_submit_io(uint32_t package_id,
                             struct pros_nt_io_request *request)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES || !request)
        return PROS_DRIVER_EINVAL;
    if (request->size < sizeof(*request) || request->major >= PROS_NT_IRP_MAX)
        return PROS_DRIVER_EINVAL;
    if (request->buffer_size > PROS_NT_IO_MAX_BUFFER)
        return PROS_DRIVER_ENOSPC;

    uint64_t flags = nt_lock_acquire();
    int state = images[package_id - 1u].state;
    nt_lock_release(flags);
    if (state == PROS_NT_COMPAT_QUARANTINED)
        return PROS_DRIVER_EPERM;
    if ((request->major == PROS_NT_IRP_READ && request->type != PROS_NT_IO_READ) ||
        (request->major == PROS_NT_IRP_WRITE && request->type != PROS_NT_IO_WRITE) ||
        (request->major == PROS_NT_IRP_DEVICE_CONTROL &&
         request->type != PROS_NT_IO_DEVICE_CONTROL))
        return PROS_DRIVER_EINVAL;

    request->status = pros_nt_compat_dispatch(package_id, request->major, request);
    if (request->status == PROS_DRIVER_OK)
        request->information = request->buffer_size;
    return request->status;
}

int pros_nt_compat_set_device(uint32_t package_id,
                              const struct pros_nt_device_object *device)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        !device || device->size < sizeof(*device) ||
        device->resource_count > PROS_NT_COMPAT_MAX_RESOURCES)
        return PROS_DRIVER_EINVAL;
    int rc = nt_compat_validate_resources(device);
    if (rc != PROS_DRIVER_OK)
        return rc;

    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u ||
        images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    rc = nt_compat_resource_conflicts(package_id, device);
    if (rc != PROS_DRIVER_OK) {
        nt_lock_release(flags);
        return rc;
    }
    devices[package_id - 1u] = *device;
    devices[package_id - 1u].package_id = package_id;
    devices[package_id - 1u].state = PROS_NT_DEVICE_PRESENT;
    for (uint32_t i = device->resource_count;
         i < PROS_NT_COMPAT_MAX_RESOURCES; ++i) {
        devices[package_id - 1u].resources[i].type = PROS_NT_RESOURCE_NONE;
        devices[package_id - 1u].resources[i].flags = 0u;
        devices[package_id - 1u].resources[i].start = 0u;
        devices[package_id - 1u].resources[i].length = 0u;
    }
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_get_device(uint32_t package_id,
                              struct pros_nt_device_object *device)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        !device || device->size < sizeof(*device))
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EPERM;
    }
    if (devices[package_id - 1u].package_id != package_id) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENODEV;
    }
    *device = devices[package_id - 1u];
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_pnp(uint32_t package_id, uint32_t event)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        event >= PROS_NT_PNP_MAX)
        return PROS_DRIVER_EINVAL;

    uint64_t flags = nt_lock_acquire();
    enum pros_nt_compat_state state = images[package_id - 1u].state;
    uint32_t device_state = devices[package_id - 1u].state;
    pros_nt_dispatch_fn fn = dispatch[package_id - 1u].major[PROS_NT_IRP_PNP];
    if (nt_active_callbacks != 0u) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    if (state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EPERM;
    }
    if (event == PROS_NT_PNP_START &&
        nt_compat_validate_capabilities(package_id, PROS_NT_CAP_PNP) != PROS_DRIVER_OK) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENOTSUP;
    }
    if (device_state == PROS_NT_DEVICE_EMPTY || device_state == PROS_NT_DEVICE_REMOVED) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENODEV;
    }
    if ((event == PROS_NT_PNP_START &&
         (state != PROS_NT_COMPAT_STAGED && state != PROS_NT_COMPAT_HEALTHY)) ||
        (event == PROS_NT_PNP_START &&
         device_state != PROS_NT_DEVICE_PRESENT && device_state != PROS_NT_DEVICE_STOPPED) ||
        (event == PROS_NT_PNP_QUERY_REMOVE && device_state != PROS_NT_DEVICE_STARTED) ||
        (event == PROS_NT_PNP_STOP &&
         device_state != PROS_NT_DEVICE_STARTED &&
         device_state != PROS_NT_DEVICE_QUERY_REMOVE) ||
        ((event == PROS_NT_PNP_REMOVE || event == PROS_NT_PNP_SURPRISE_REMOVE) &&
         device_state != PROS_NT_DEVICE_STOPPED &&
         device_state != PROS_NT_DEVICE_QUERY_REMOVE &&
         device_state != PROS_NT_DEVICE_STARTED)) {
        nt_lock_release(flags);
        return PROS_DRIVER_EPERM;
    }
    if (!fn) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENOTSUP;
    }
    ++nt_active_callbacks;
    nt_lock_release(flags);

    int rc = fn(package_id, PROS_NT_IRP_PNP, (void *)(uintptr_t)event);

    flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u)
        --nt_active_callbacks;
    if (rc == PROS_DRIVER_OK) {
        if (event == PROS_NT_PNP_START)
            devices[package_id - 1u].state = PROS_NT_DEVICE_STARTED;
        else if (event == PROS_NT_PNP_QUERY_REMOVE)
            devices[package_id - 1u].state = PROS_NT_DEVICE_QUERY_REMOVE;
        else if (event == PROS_NT_PNP_STOP)
            devices[package_id - 1u].state = PROS_NT_DEVICE_STOPPED;
        else
            devices[package_id - 1u].state = PROS_NT_DEVICE_REMOVED;
    }
    nt_lock_release(flags);
    return rc;
}

int pros_nt_compat_power(uint32_t package_id, uint32_t event)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES ||
        event >= PROS_NT_POWER_MAX)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    if (images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED) {
        nt_lock_release(flags);
        return PROS_DRIVER_EPERM;
    }
    pros_nt_dispatch_fn fn = dispatch[package_id - 1u].major[PROS_NT_IRP_POWER];
    if (!fn) {
        nt_lock_release(flags);
        return PROS_DRIVER_ENOTSUP;
    }
    ++nt_active_callbacks;
    nt_lock_release(flags);
    int rc = fn(package_id, PROS_NT_IRP_POWER, (void *)(uintptr_t)event);
    flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u)
        --nt_active_callbacks;
    nt_lock_release(flags);
    return rc;
}

int pros_nt_compat_health_check(uint32_t package_id)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    int rc = images[package_id - 1u].state == PROS_NT_COMPAT_QUARANTINED ?
             PROS_DRIVER_EPERM : PROS_DRIVER_ENOTSUP;
    nt_lock_release(flags);
    return rc;
}

int pros_nt_compat_quarantine(uint32_t package_id)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    images[package_id - 1u].package_id = package_id;
    images[package_id - 1u].state = PROS_NT_COMPAT_QUARANTINED;
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_rollback(uint32_t package_id)
{
    if (package_id == 0u || package_id > PROS_NT_COMPAT_MAX_HANDLES)
        return PROS_DRIVER_EINVAL;
    uint64_t flags = nt_lock_acquire();
    if (nt_active_callbacks != 0u) {
        nt_lock_release(flags);
        return PROS_DRIVER_EBUSY;
    }
    images[package_id - 1u] = (struct pros_nt_compat_image){0};
    images[package_id - 1u].state = PROS_NT_COMPAT_EMPTY;
    devices[package_id - 1u] = (struct pros_nt_device_object){0};
    devices[package_id - 1u].state = PROS_NT_DEVICE_EMPTY;
    for (uint32_t i = 0u; i < PROS_NT_COMPAT_MAX_RESOURCES; ++i)
        devices[package_id - 1u].resources[i].type = PROS_NT_RESOURCE_NONE;
    for (uint32_t i = 0u; i < PROS_NT_IRP_MAX; ++i)
        dispatch[package_id - 1u].major[i] = 0;
    nt_lock_release(flags);
    return PROS_DRIVER_OK;
}

int pros_nt_compat_selftest(void)
{
    struct pros_nt_compat_image image;

    if (pros_nt_compat_init() != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_inspect(1u, &image) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (image.state != PROS_NT_COMPAT_INSPECTED)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_dispatch(1u, PROS_NT_IRP_READ, 0)
        != PROS_DRIVER_ENOTSUP)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_stage(1u) != PROS_DRIVER_ENOTSUP)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_quarantine(1u) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_rollback(1u) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    {
        struct pros_nt_device_object device;
        struct pros_nt_device_object returned;
        device.size = sizeof(device);
        device.package_id = 0;
        device.bus = 0;
        device.location = 0x0100u;
        device.vendor_id = 0x1234u;
        device.device_id = 0x5678u;
        device.class_code = 1u;
        device.subclass = 6u;
        device.prog_if = 1u;
        device.resource_count = 1u;
        device.resources[0].type = PROS_NT_RESOURCE_MMIO;
        device.resources[0].flags = 0;
        device.resources[0].start = 0x100000u;
        device.resources[0].length = 0x1000u;
        if (pros_nt_compat_set_device(1u, &device) != PROS_DRIVER_OK)
            return PROS_DRIVER_EIO;
        {
            struct pros_nt_device_object conflict = device;
            conflict.package_id = 2u;
            conflict.location = 0x0200u;
            if (pros_nt_compat_set_device(2u, &conflict) != PROS_DRIVER_EBUSY)
                return PROS_DRIVER_EIO;
            conflict.resources[0].type = PROS_NT_RESOURCE_IRQ;
            conflict.resources[0].flags = 1u;
            conflict.resources[0].start = 5u;
            conflict.resources[0].length = 1u;
            device.resources[0].type = PROS_NT_RESOURCE_IRQ;
            device.resources[0].flags = 1u;
            device.resources[0].start = 5u;
            device.resources[0].length = 1u;
            if (pros_nt_compat_set_device(1u, &device) != PROS_DRIVER_OK)
                return PROS_DRIVER_EIO;
            if (pros_nt_compat_set_device(2u, &conflict) != PROS_DRIVER_OK)
                return PROS_DRIVER_EIO;
        }
        returned.size = sizeof(returned);
        if (pros_nt_compat_get_device(1u, &returned) != PROS_DRIVER_OK)
            return PROS_DRIVER_EIO;
        if (returned.package_id != 1u ||
            returned.resource_count != 1u ||
            returned.resources[0].type != PROS_NT_RESOURCE_MMIO)
            return PROS_DRIVER_EIO;
    }
    if (pros_nt_compat_register_dispatch(1u, PROS_NT_IRP_READ,
                                               nt_compat_test_handler)
        != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_register_dispatch(1u, PROS_NT_IRP_PNP,
                                               nt_compat_pnp_test_handler)
        != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    images[0].state = PROS_NT_COMPAT_STAGED;
    if (pros_nt_compat_pnp(1u, PROS_NT_PNP_QUERY_REMOVE)
        != PROS_DRIVER_EPERM)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_pnp(1u, PROS_NT_PNP_START) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (devices[0].state != PROS_NT_DEVICE_STARTED)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_pnp(1u, PROS_NT_PNP_QUERY_REMOVE) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (devices[0].state != PROS_NT_DEVICE_QUERY_REMOVE)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_pnp(1u, PROS_NT_PNP_STOP) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (devices[0].state != PROS_NT_DEVICE_STOPPED)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_pnp(1u, PROS_NT_PNP_REMOVE) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (devices[0].state != PROS_NT_DEVICE_REMOVED)
        return PROS_DRIVER_EIO;
    {
        struct pros_nt_io_request request;
        request.size = sizeof(request);
        request.type = PROS_NT_IO_READ;
        request.major = PROS_NT_IRP_READ;
        request.control_code = 0;
        request.buffer_size = 0;
        request.buffer = 0;
        request.status = PROS_DRIVER_EIO;
        request.information = 0;
        if (pros_nt_compat_submit_io(1u, &request) != PROS_DRIVER_OK)
            return PROS_DRIVER_EIO;
    }
    if (pros_nt_compat_quarantine(1u) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_dispatch(1u, PROS_NT_IRP_READ, 0)
        != PROS_DRIVER_EPERM)
        return PROS_DRIVER_EIO;
    if (pros_nt_compat_rollback(1u) != PROS_DRIVER_OK)
        return PROS_DRIVER_EIO;
    if (devices[0].state != PROS_NT_DEVICE_EMPTY ||
        devices[0].package_id != 0 ||
        devices[0].resource_count != 0 ||
        devices[0].resources[0].type != PROS_NT_RESOURCE_NONE ||
        devices[0].resources[0].start != 0 ||
        devices[0].resources[0].length != 0)
        return PROS_DRIVER_EIO;
    {
        struct pros_nt_device_object cleared;
        cleared.size = sizeof(cleared);
        if (pros_nt_compat_get_device(1u, &cleared) != PROS_DRIVER_ENODEV)
            return PROS_DRIVER_EIO;
    }
    if (pros_nt_compat_dispatch(1u, PROS_NT_IRP_READ, 0)
        != PROS_DRIVER_ENOTSUP)
        return PROS_DRIVER_EIO;
    return PROS_DRIVER_OK;
}
