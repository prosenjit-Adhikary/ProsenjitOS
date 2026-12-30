#include "usb_dma.h"
#include "dma.h"
#include "memory.h"
#include "ticket_lock.h"
#include "iommu.h"

#define USB_DMA_MAX_ALLOCS PROS_DMA_MAX_ALLOCATIONS
#define USB_DMA_PHYS_LIMIT (1ULL << 30)

struct usb_dma_record {
    struct pros_dma_buffer backing;
    struct pros_dma_device device;
    uint8_t active;
};

static struct usb_dma_record usb_dma_records[USB_DMA_MAX_ALLOCS];
static struct pros_ticket_lock usb_dma_lock = PROS_TICKET_LOCK_INITIALIZER;
static const uint64_t usb_dma_test_device_id = 0x5553425445535401ULL;
static uint64_t usb_dma_test_fail_free_id;
static uint32_t usb_dma_test_alloc_fail_after;
static uint8_t usb_dma_test_alloc_failure_armed;

static void usb_dma_clear_descriptor(struct pros_usb_dma_buffer *buffer)
{
    buffer->physical_address = 0u;
    buffer->cpu_physical_address = 0u;
    buffer->virtual_address = 0;
    buffer->size = 0u;
    buffer->allocation_size = 0u;
    buffer->page_count = 0u;
    buffer->allocation_id = 0u;
    buffer->device_id = 0u;
}

static int usb_dma_descriptor_matches(
    const struct pros_usb_dma_buffer *buffer,
    const struct pros_dma_buffer *backing)
{
    return buffer && backing &&
        buffer->physical_address == backing->bus_address &&
        buffer->cpu_physical_address == backing->physical_address &&
        buffer->virtual_address == backing->virtual_address &&
        buffer->size == backing->size &&
        buffer->allocation_size == backing->allocation_size &&
        buffer->page_count == backing->page_count &&
        buffer->allocation_id == backing->allocation_id;
}

static uint32_t usb_dma_find_locked(
    const struct pros_usb_dma_buffer *buffer)
{
    if (!buffer || buffer->physical_address == 0u ||
        !buffer->virtual_address || buffer->size == 0u ||
        buffer->allocation_size == 0u || buffer->page_count == 0u ||
        buffer->allocation_id == 0u)
        return USB_DMA_MAX_ALLOCS;

    for (uint32_t i = 0u; i < USB_DMA_MAX_ALLOCS; ++i) {
        if (usb_dma_records[i].active &&
            buffer->device_id == usb_dma_records[i].device.device_id &&
            usb_dma_descriptor_matches(buffer, &usb_dma_records[i].backing))
            return i;
    }
    return USB_DMA_MAX_ALLOCS;
}

/*
 * Compatibility bridge for the existing xHCI code. Each legacy USB
 * allocation is backed by the generic DMA registry and pinned before its
 * address is returned to a controller. The xHCI teardown path must still
 * stop/quiesce the controller before calling free.
 *
 * Each allocation records its PCI requester identity; the legacy wrapper
 * below is reserved for isolated self-tests and must not be used by a live
 * controller path.
 *
 * Lock order: USB compatibility registry -> generic DMA registry -> PMM.
 */
int pros_usb_dma_alloc_for_device(uint64_t device_id, uint64_t size,
                                  uint64_t alignment,
                                  struct pros_usb_dma_buffer *buffer)
{
    struct pros_dma_buffer backing;
    struct pros_dma_device device = {0};
    uint64_t irq_flags;
    uint32_t slot = USB_DMA_MAX_ALLOCS;
    int rc;

    if (!buffer)
        return PROS_USB_DMA_EINVAL;
    usb_dma_clear_descriptor(buffer);
    if (device_id == 0u || size == 0u || size >= USB_DMA_PHYS_LIMIT ||
        alignment < PROSENJIT_PAGE_SIZE ||
        alignment > USB_DMA_PHYS_LIMIT)
        return PROS_USB_DMA_EINVAL;

    irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    if (usb_dma_test_alloc_failure_armed) {
        if (usb_dma_test_alloc_fail_after == 0u) {
            usb_dma_test_alloc_failure_armed = 0u;
            pros_ticket_lock_release(&usb_dma_lock, irq_flags);
            return PROS_USB_DMA_ENOMEM;
        }
        --usb_dma_test_alloc_fail_after;
    }
    for (uint32_t i = 0u; i < USB_DMA_MAX_ALLOCS; ++i) {
        if (!usb_dma_records[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == USB_DMA_MAX_ALLOCS) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ENOMEM;
    }

    device.device_id = device_id;
    device.dma_mask = USB_DMA_PHYS_LIMIT - 1u;
    device.segment_boundary_mask = 0u;
    device.max_segment_size = USB_DMA_PHYS_LIMIT;
    rc = pros_dma_alloc(&device, size, alignment, &backing);
    if (rc != PROS_DMA_OK) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return rc == PROS_DMA_ENOMEM ? PROS_USB_DMA_ENOMEM :
                                       PROS_USB_DMA_EINVAL;
    }
    /* Pin before exposing a DMA address to any controller. */
    rc = pros_dma_pin(&device, &backing);
    if (rc != PROS_DMA_OK) {
        (void)pros_dma_free(&backing);
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }

    usb_dma_records[slot].backing = backing;
    usb_dma_records[slot].device = device;
    usb_dma_records[slot].active = 1u;
    buffer->physical_address = backing.bus_address;
    buffer->cpu_physical_address = backing.physical_address;
    buffer->virtual_address = backing.virtual_address;
    buffer->size = backing.size;
    buffer->allocation_size = backing.allocation_size;
    buffer->page_count = backing.page_count;
    buffer->allocation_id = backing.allocation_id;
    buffer->device_id = device_id;
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
    return PROS_USB_DMA_OK;
}

int pros_usb_dma_alloc(uint64_t size, uint64_t alignment,
                       struct pros_usb_dma_buffer *buffer)
{
    /* Shared requester identity is restricted to pre-IOMMU software tests. */
    if (pros_iommu_isolation_active())
        return PROS_USB_DMA_ESTATE;
    return pros_usb_dma_alloc_for_device(usb_dma_test_device_id, size,
                                         alignment, buffer);
}

int pros_usb_dma_free(struct pros_usb_dma_buffer *buffer)
{
    uint64_t irq_flags;
    uint32_t slot;
    int rc;

    if (!buffer || buffer->physical_address == 0u ||
        !buffer->virtual_address || buffer->size == 0u ||
        buffer->allocation_size == 0u || buffer->page_count == 0u ||
        buffer->allocation_id == 0u ||
        buffer->page_count > UINT64_MAX / PROSENJIT_PAGE_SIZE ||
        buffer->allocation_size !=
            buffer->page_count * PROSENJIT_PAGE_SIZE ||
        buffer->size > buffer->allocation_size ||
        buffer->cpu_physical_address == 0u ||
        buffer->virtual_address !=
            (void *)(uintptr_t)buffer->cpu_physical_address)
        return PROS_USB_DMA_EINVAL;

    irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    slot = usb_dma_find_locked(buffer);
    if (slot == USB_DMA_MAX_ALLOCS) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    if (__atomic_load_n(&usb_dma_test_fail_free_id, __ATOMIC_ACQUIRE) ==
        buffer->allocation_id) {
        __atomic_store_n(&usb_dma_test_fail_free_id, 0u, __ATOMIC_RELEASE);
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }

    rc = pros_dma_unpin(&usb_dma_records[slot].device,
                        &usb_dma_records[slot].backing);
    if (rc != PROS_DMA_OK) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    rc = pros_dma_free(&usb_dma_records[slot].backing);
    if (rc != PROS_DMA_OK) {
        /* Preserve the legacy retry contract if PMM refuses to return pages. */
        (void)pros_dma_pin(&usb_dma_records[slot].device,
                           &usb_dma_records[slot].backing);
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }

    usb_dma_records[slot].active = 0u;
    usb_dma_records[slot].device = (struct pros_dma_device){0};
    usb_dma_clear_descriptor(buffer);
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
    return PROS_USB_DMA_OK;
}

static int usb_dma_sync(const struct pros_usb_dma_buffer *buffer,
                         uint64_t offset, uint64_t length,
                         enum pros_dma_direction direction, uint8_t for_device)
{
    uint64_t irq_flags;
    uint32_t slot;
    int rc;

    if (!buffer || length == 0u || offset > buffer->size ||
        length > buffer->size - offset)
        return PROS_USB_DMA_EINVAL;
    irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    slot = usb_dma_find_locked(buffer);
    if (slot == USB_DMA_MAX_ALLOCS) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    /* Preserve lock order: USB registry -> generic DMA registry -> PMM. */
    rc = for_device ?
        pros_dma_sync_for_device(&usb_dma_records[slot].backing,
                                 offset, length, direction) :
        pros_dma_sync_for_cpu(&usb_dma_records[slot].backing,
                              offset, length, direction);
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
    if (rc == PROS_DMA_OK) return PROS_USB_DMA_OK;
    return rc == PROS_DMA_EINVAL ? PROS_USB_DMA_EINVAL : PROS_USB_DMA_ESTATE;
}

int pros_usb_dma_sync_for_device(const struct pros_usb_dma_buffer *buffer,
                                 uint64_t offset, uint64_t length,
                                 enum pros_dma_direction direction)
{
    return usb_dma_sync(buffer, offset, length, direction, 1u);
}

int pros_usb_dma_sync_for_cpu(const struct pros_usb_dma_buffer *buffer,
                              uint64_t offset, uint64_t length,
                              enum pros_dma_direction direction)
{
    return usb_dma_sync(buffer, offset, length, direction, 0u);
}

int pros_usb_dma_test_fail_next_free(
    const struct pros_usb_dma_buffer *buffer)
{
    uint64_t irq_flags;
    uint32_t slot;

    if (!buffer || buffer->physical_address == 0u ||
        buffer->allocation_id == 0u)
        return PROS_USB_DMA_EINVAL;

    irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    if (__atomic_load_n(&usb_dma_test_fail_free_id, __ATOMIC_ACQUIRE) != 0u) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    slot = usb_dma_find_locked(buffer);
    if (slot == USB_DMA_MAX_ALLOCS) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    __atomic_store_n(&usb_dma_test_fail_free_id, buffer->allocation_id,
                     __ATOMIC_RELEASE);
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
    return PROS_USB_DMA_OK;
}

int pros_usb_dma_test_fail_alloc_after(uint32_t successful_allocations)
{
    uint64_t irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    if (usb_dma_test_alloc_failure_armed) {
        pros_ticket_lock_release(&usb_dma_lock, irq_flags);
        return PROS_USB_DMA_ESTATE;
    }
    usb_dma_test_alloc_fail_after = successful_allocations;
    usb_dma_test_alloc_failure_armed = 1u;
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
    return PROS_USB_DMA_OK;
}

void pros_usb_dma_test_clear_alloc_failure(void)
{
    uint64_t irq_flags = pros_ticket_lock_acquire(&usb_dma_lock);
    usb_dma_test_alloc_fail_after = 0u;
    usb_dma_test_alloc_failure_armed = 0u;
    pros_ticket_lock_release(&usb_dma_lock, irq_flags);
}

int pros_usb_dma_selftest(void)
{
    struct pros_usb_dma_buffer buffer, stale, replacement, retry;
    volatile uint8_t *bytes;
    uint64_t free_before = physical_memory_free_pages();

    if (pros_usb_dma_alloc(6000u, 8192u, &buffer) != PROS_USB_DMA_OK)
        return -1;
    if (buffer.physical_address == 0u ||
        buffer.physical_address >= USB_DMA_PHYS_LIMIT ||
        (buffer.physical_address & 8191u) != 0u ||
        buffer.size != 6000u || buffer.allocation_size != 8192u ||
        buffer.page_count != 2u || buffer.allocation_id == 0u ||
        buffer.virtual_address != (void *)(uintptr_t)buffer.cpu_physical_address ||
        (pros_iommu_isolation_active() ?
            buffer.physical_address == buffer.cpu_physical_address :
            buffer.physical_address != buffer.cpu_physical_address))
        return -2;

    bytes = (volatile uint8_t *)buffer.virtual_address;
    for (uint64_t i = 0u; i < buffer.allocation_size; ++i) {
        if (bytes[i] != 0u)
            return -3;
    }
    bytes[0] = 0xA5u;
    bytes[buffer.size - 1u] = 0x5Au;
    if (bytes[0] != 0xA5u || bytes[buffer.size - 1u] != 0x5Au)
        return -4;

    if (pros_usb_dma_sync_for_device(&buffer, 0u, buffer.size,
            PROS_DMA_TO_DEVICE) != PROS_USB_DMA_OK ||
        pros_usb_dma_sync_for_cpu(&buffer, 0u, buffer.size,
            PROS_DMA_FROM_DEVICE) != PROS_USB_DMA_OK ||
        pros_usb_dma_sync_for_device(&buffer, buffer.size - 1u, 2u,
            PROS_DMA_TO_DEVICE) != PROS_USB_DMA_EINVAL ||
        pros_usb_dma_sync_for_cpu(&buffer, 0u, 1u,
            (enum pros_dma_direction)0) != PROS_USB_DMA_EINVAL)
        return -17;

    stale = buffer;
    if (pros_usb_dma_free(&buffer) != PROS_USB_DMA_OK ||
        buffer.physical_address != 0u || buffer.virtual_address != 0 ||
        buffer.cpu_physical_address != 0u || buffer.page_count != 0u || buffer.allocation_id != 0u ||
        physical_memory_free_pages() != free_before)
        return -5;
    if (((volatile uint8_t *)(uintptr_t)stale.cpu_physical_address)[0] != 0u)
        return -6;
    if (pros_usb_dma_alloc(4096u, 4096u, &replacement) != PROS_USB_DMA_OK)
        return -7;
    if (pros_usb_dma_sync_for_cpu(&stale, 0u, 1u,
            PROS_DMA_FROM_DEVICE) != PROS_USB_DMA_ESTATE ||
        pros_usb_dma_free(&stale) != PROS_USB_DMA_ESTATE)
        return -8;
    if (pros_usb_dma_free(&replacement) != PROS_USB_DMA_OK)
        return -9;
    if (pros_usb_dma_free(&buffer) != PROS_USB_DMA_EINVAL)
        return -10;

    {
        struct pros_usb_dma_buffer controller_a, controller_b, forged;
        const uint64_t id_a = 0x5848434900010001ULL;
        const uint64_t id_b = 0x5848434900010002ULL;
        if (pros_usb_dma_alloc_for_device(id_a, 4096u, 4096u,
                                          &controller_a) != PROS_USB_DMA_OK ||
            pros_usb_dma_alloc_for_device(id_b, 4096u, 4096u,
                                          &controller_b) != PROS_USB_DMA_OK ||
            controller_a.device_id != id_a ||
            controller_b.device_id != id_b ||
            controller_a.device_id == controller_b.device_id)
            return -18;
        forged = controller_a;
        forged.device_id = id_b;
        if (pros_usb_dma_free(&forged) != PROS_USB_DMA_ESTATE ||
            pros_usb_dma_free(&controller_a) != PROS_USB_DMA_OK ||
            pros_usb_dma_free(&controller_b) != PROS_USB_DMA_OK)
            return -19;
    }

    if (pros_usb_dma_alloc(0u, 4096u, &buffer) != PROS_USB_DMA_EINVAL ||
        pros_usb_dma_alloc(4096u, 3000u, &buffer) != PROS_USB_DMA_EINVAL ||
        pros_usb_dma_alloc(UINT64_MAX, 4096u, &buffer) != PROS_USB_DMA_EINVAL)
        return -11;

    if (pros_usb_dma_alloc(4096u, 4096u, &retry) != PROS_USB_DMA_OK)
        return -12;
    if (pros_usb_dma_test_fail_next_free(&retry) != PROS_USB_DMA_OK ||
        pros_usb_dma_free(&retry) != PROS_USB_DMA_ESTATE ||
        retry.physical_address == 0u || retry.allocation_id == 0u)
        return -13;
    if (pros_usb_dma_free(&retry) != PROS_USB_DMA_OK ||
        retry.physical_address != 0u || retry.allocation_id != 0u)
        return -14;

    if (pros_usb_dma_test_fail_alloc_after(0u) != PROS_USB_DMA_OK ||
        pros_usb_dma_alloc(4096u, 4096u, &retry) != PROS_USB_DMA_ENOMEM ||
        retry.physical_address != 0u)
        return -15;
    pros_usb_dma_test_clear_alloc_failure();

    return physical_memory_free_pages() == free_before ?
           PROS_USB_DMA_OK : -16;
}
