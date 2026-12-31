#include "dma.h"
#include "iommu.h"
#include "memory.h"
#include "ticket_lock.h"

#define DMA_PHYSICAL_LIMIT PROSENJIT_BOOTSTRAP_PHYS_LIMIT

struct dma_allocation_record {
    uint64_t physical_address;
    uint64_t bus_address;
    uint64_t size;
    uint64_t allocation_size;
    uint64_t page_count;
    uint64_t allocation_id;
    uint64_t device_id;
    uint32_t pin_count;
    uint8_t iommu_mapped;
    uint8_t quarantined;
    uint8_t active;
};

static struct dma_allocation_record dma_records[PROS_DMA_MAX_ALLOCATIONS];
static uint64_t dma_next_allocation_id = 1u;
static struct pros_ticket_lock dma_registry_lock = PROS_TICKET_LOCK_INITIALIZER;

/* Lock order is DMA registry -> PMM. Never call DMA while holding the PMM lock. */
static uint64_t dma_lock(void)
{
    return pros_ticket_lock_acquire(&dma_registry_lock);
}

static void dma_unlock(uint64_t irq_flags)
{
    pros_ticket_lock_release(&dma_registry_lock, irq_flags);
}

static int dma_is_power_of_two(uint64_t value)
{
    return value != 0u && (value & (value - 1u)) == 0u;
}

static int dma_device_valid(const struct pros_dma_device *device)
{
    uint64_t boundary;
    if (!device || device->device_id == 0u ||
        device->dma_mask < (PROSENJIT_PAGE_SIZE - 1u) ||
        device->max_segment_size == 0u)
        return 0;
    boundary = device->segment_boundary_mask;
    if (boundary != 0u && boundary != UINT64_MAX &&
        (boundary & (boundary + 1u)) != 0u)
        return 0;
    return 1;
}

static int dma_range_within_mask(uint64_t address, uint64_t size,
                                 uint64_t mask)
{
    if (size == 0u || address > mask)
        return 0;
    return size - 1u <= mask - address;
}

static int dma_range_within_boundary(uint64_t address, uint64_t size,
                                     uint64_t boundary_mask)
{
    uint64_t last;
    if (size == 0u || address > UINT64_MAX - (size - 1u))
        return 0;
    if (boundary_mask == 0u || boundary_mask == UINT64_MAX)
        return 1;
    last = address + size - 1u;
    return (address & ~boundary_mask) == (last & ~boundary_mask);
}

static void dma_zero(void *address, uint64_t length)
{
    volatile uint8_t *bytes = (volatile uint8_t *)address;
    for (uint64_t i = 0u; i < length; ++i)
        bytes[i] = 0u;
}

static void dma_clear_buffer(struct pros_dma_buffer *buffer)
{
    buffer->physical_address = 0u;
    buffer->bus_address = 0u;
    buffer->virtual_address = 0;
    buffer->size = 0u;
    buffer->allocation_size = 0u;
    buffer->page_count = 0u;
    buffer->allocation_id = 0u;
    buffer->pin_count = 0u;
    buffer->reserved = 0u;
}

static uint32_t dma_find_locked(const struct pros_dma_buffer *buffer)
{
    if (!buffer || buffer->physical_address == 0u ||
        buffer->bus_address == 0u || !buffer->virtual_address ||
        buffer->size == 0u || buffer->allocation_size == 0u ||
        buffer->page_count == 0u || buffer->allocation_id == 0u)
        return PROS_DMA_MAX_ALLOCATIONS;

    for (uint32_t i = 0u; i < PROS_DMA_MAX_ALLOCATIONS; ++i) {
        const struct dma_allocation_record *record = &dma_records[i];
        if (record->active &&
            record->physical_address == buffer->physical_address &&
            record->bus_address == buffer->bus_address &&
            record->size == buffer->size &&
            record->allocation_size == buffer->allocation_size &&
            record->page_count == buffer->page_count &&
            record->allocation_id == buffer->allocation_id &&
            buffer->virtual_address ==
                (void *)(uintptr_t)record->physical_address)
            return i;
    }
    return PROS_DMA_MAX_ALLOCATIONS;
}

static void dma_memory_fence(void)
{
    /* x86 DMA is cache coherent; MFENCE orders CPU accesses around ownership. */
    __asm__ volatile ("mfence" ::: "memory");
}

int pros_dma_alloc(const struct pros_dma_device *device,
                   uint64_t size, uint64_t alignment,
                   struct pros_dma_buffer *buffer)
{
    uint64_t page_count, alignment_pages, allocation_size, physical, bus;
    uint64_t limit, boundary_size, id, irq_flags;
    uint8_t iommu_mapped = 0u;
    uint32_t slot = PROS_DMA_MAX_ALLOCATIONS;

    if (!buffer)
        return PROS_DMA_EINVAL;
    dma_clear_buffer(buffer);

    if (!dma_device_valid(device) || size == 0u ||
        size > device->max_segment_size ||
        alignment < PROSENJIT_PAGE_SIZE ||
        !dma_is_power_of_two(alignment) ||
        (alignment & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        alignment > DMA_PHYSICAL_LIMIT ||
        size > UINT64_MAX - (PROSENJIT_PAGE_SIZE - 1u))
        return PROS_DMA_EINVAL;

    page_count = (size + PROSENJIT_PAGE_SIZE - 1u) /
                 PROSENJIT_PAGE_SIZE;
    alignment_pages = alignment / PROSENJIT_PAGE_SIZE;
    if (device->segment_boundary_mask != 0u &&
        device->segment_boundary_mask != UINT64_MAX) {
        boundary_size = device->segment_boundary_mask + 1u;
        if (size > boundary_size)
            return PROS_DMA_EINVAL;
        /*
         * Align the allocation to the segment window when that window is
         * page-sized and fits the low-memory DMA aperture. This avoids a
         * needless allocation failure when a valid aligned window exists.
         */
        if (boundary_size > PROSENJIT_PAGE_SIZE &&
            boundary_size <= DMA_PHYSICAL_LIMIT) {
            uint64_t boundary_pages = boundary_size / PROSENJIT_PAGE_SIZE;
            if (alignment_pages < boundary_pages)
                alignment_pages = boundary_pages;
        }
    }
    if (page_count == 0u ||
        page_count > DMA_PHYSICAL_LIMIT / PROSENJIT_PAGE_SIZE ||
        page_count > UINT64_MAX / PROSENJIT_PAGE_SIZE)
        return PROS_DMA_EINVAL;
    allocation_size = page_count * PROSENJIT_PAGE_SIZE;

    limit = DMA_PHYSICAL_LIMIT;
    if (!pros_iommu_isolation_active() &&
        device->dma_mask < DMA_PHYSICAL_LIMIT - 1u)
        limit = device->dma_mask + 1u;
    if (allocation_size > limit)
        return PROS_DMA_ENOMEM;

    irq_flags = dma_lock();
    for (uint32_t i = 0u; i < PROS_DMA_MAX_ALLOCATIONS; ++i) {
        if (!dma_records[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_DMA_MAX_ALLOCATIONS) {
        dma_unlock(irq_flags);
        return PROS_DMA_ENOMEM;
    }

    physical = physical_page_alloc_contiguous_below(
        page_count, alignment_pages, limit);
    if (physical == 0u) {
        dma_unlock(irq_flags);
        return PROS_DMA_ENOMEM;
    }

    bus = physical;
    if (pros_iommu_isolation_active()) {
        uint64_t iova_alignment = alignment_pages * PROSENJIT_PAGE_SIZE;
        int iommu_rc = pros_iommu_map(
            device->device_id, physical, allocation_size, iova_alignment,
            PROS_IOMMU_READ | PROS_IOMMU_WRITE, &bus);
        if (iommu_rc == PROS_IOMMU_EQUARANTINED) {
            dma_records[slot].physical_address = physical;
            dma_records[slot].bus_address = bus;
            dma_records[slot].size = size;
            dma_records[slot].allocation_size = allocation_size;
            dma_records[slot].page_count = page_count;
            dma_records[slot].allocation_id = 0u;
            dma_records[slot].device_id = device->device_id;
            dma_records[slot].pin_count = 1u;
            dma_records[slot].iommu_mapped = 1u;
            dma_records[slot].quarantined = 1u;
            dma_records[slot].active = 1u;
            dma_unlock(irq_flags);
            return PROS_DMA_ESTATE;
        }
        if (iommu_rc != PROS_IOMMU_OK) {
            (void)physical_page_free_contiguous(physical, page_count);
            dma_unlock(irq_flags);
            return PROS_DMA_ENOMEM;
        }
        iommu_mapped = 1u;
    }
    if (!dma_range_within_mask(bus, allocation_size, device->dma_mask) ||
        !dma_range_within_boundary(bus, size,
                                   device->segment_boundary_mask)) {
        if (iommu_mapped &&
            pros_iommu_unmap(device->device_id, bus, physical,
                             allocation_size) != PROS_IOMMU_OK) {
            /* Hardware may retain a translation: quarantine the pages and
             * IOVA permanently rather than returning live DMA memory to PMM. */
            dma_records[slot].physical_address = physical;
            dma_records[slot].bus_address = bus;
            dma_records[slot].size = size;
            dma_records[slot].allocation_size = allocation_size;
            dma_records[slot].page_count = page_count;
            dma_records[slot].allocation_id = 0u;
            dma_records[slot].device_id = device->device_id;
            dma_records[slot].pin_count = 1u;
            dma_records[slot].iommu_mapped = 1u;
            dma_records[slot].quarantined = 1u;
            dma_records[slot].active = 1u;
            dma_unlock(irq_flags);
            return PROS_DMA_ESTATE;
        }
        (void)physical_page_free_contiguous(physical, page_count);
        dma_unlock(irq_flags);
        return PROS_DMA_ENOMEM;
    }

    dma_zero((void *)(uintptr_t)physical, allocation_size);
    id = dma_next_allocation_id;
    if (id == 0u) {
        if (iommu_mapped &&
            pros_iommu_unmap(device->device_id, bus, physical,
                             allocation_size) != PROS_IOMMU_OK) {
            dma_records[slot].physical_address = physical;
            dma_records[slot].bus_address = bus;
            dma_records[slot].size = size;
            dma_records[slot].allocation_size = allocation_size;
            dma_records[slot].page_count = page_count;
            dma_records[slot].allocation_id = 0u;
            dma_records[slot].device_id = device->device_id;
            dma_records[slot].pin_count = 1u;
            dma_records[slot].iommu_mapped = 1u;
            dma_records[slot].quarantined = 1u;
            dma_records[slot].active = 1u;
            dma_unlock(irq_flags);
            return PROS_DMA_ESTATE;
        }
        (void)physical_page_free_contiguous(physical, page_count);
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    dma_next_allocation_id = (id == UINT64_MAX) ? 0u : id + 1u;

    dma_records[slot].physical_address = physical;
    dma_records[slot].bus_address = bus;
    dma_records[slot].size = size;
    dma_records[slot].allocation_size = allocation_size;
    dma_records[slot].page_count = page_count;
    dma_records[slot].allocation_id = id;
    dma_records[slot].device_id = device->device_id;
    dma_records[slot].pin_count = 0u;
    dma_records[slot].iommu_mapped = iommu_mapped;
    dma_records[slot].quarantined = 0u;
    dma_records[slot].active = 1u;

    buffer->physical_address = physical;
    buffer->bus_address = bus;
    buffer->virtual_address = (void *)(uintptr_t)physical;
    buffer->size = size;
    buffer->allocation_size = allocation_size;
    buffer->page_count = page_count;
    buffer->allocation_id = id;
    buffer->pin_count = 0u;
    buffer->reserved = 0u;
    dma_unlock(irq_flags);
    return PROS_DMA_OK;
}

int pros_dma_pin(const struct pros_dma_device *device,
                 struct pros_dma_buffer *buffer)
{
    uint32_t slot;
    uint64_t irq_flags;
    if (!dma_device_valid(device) || !buffer)
        return PROS_DMA_EINVAL;

    irq_flags = dma_lock();
    slot = dma_find_locked(buffer);
    if (slot == PROS_DMA_MAX_ALLOCATIONS ||
        dma_records[slot].device_id != device->device_id) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    if (buffer->size > device->max_segment_size ||
        !dma_range_within_mask(buffer->bus_address, buffer->size,
                               device->dma_mask) ||
        !dma_range_within_boundary(buffer->bus_address, buffer->size,
                                   device->segment_boundary_mask)) {
        dma_unlock(irq_flags);
        return PROS_DMA_EINVAL;
    }
    if (dma_records[slot].pin_count == UINT32_MAX) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    ++dma_records[slot].pin_count;
    buffer->pin_count = dma_records[slot].pin_count;
    dma_unlock(irq_flags);
    return PROS_DMA_OK;
}

int pros_dma_unpin(const struct pros_dma_device *device,
                   struct pros_dma_buffer *buffer)
{
    uint32_t slot;
    uint64_t irq_flags;
    if (!dma_device_valid(device) || !buffer)
        return PROS_DMA_EINVAL;

    irq_flags = dma_lock();
    slot = dma_find_locked(buffer);
    if (slot == PROS_DMA_MAX_ALLOCATIONS ||
        dma_records[slot].device_id != device->device_id ||
        dma_records[slot].pin_count == 0u) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    --dma_records[slot].pin_count;
    buffer->pin_count = dma_records[slot].pin_count;
    dma_unlock(irq_flags);
    return PROS_DMA_OK;
}

static int dma_sync(struct pros_dma_buffer *buffer, uint64_t offset,
                    uint64_t length, enum pros_dma_direction direction)
{
    uint32_t slot;
    uint64_t irq_flags;
    if (!buffer || length == 0u ||
        (direction != PROS_DMA_TO_DEVICE &&
         direction != PROS_DMA_FROM_DEVICE &&
         direction != PROS_DMA_BIDIRECTIONAL) ||
        offset > buffer->size || length > buffer->size - offset)
        return PROS_DMA_EINVAL;

    irq_flags = dma_lock();
    slot = dma_find_locked(buffer);
    if (slot == PROS_DMA_MAX_ALLOCATIONS ||
        dma_records[slot].pin_count == 0u) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    /* Keep the pin stable until the ordering barrier has completed. */
    dma_memory_fence();
    dma_unlock(irq_flags);
    return PROS_DMA_OK;
}

int pros_dma_sync_for_device(struct pros_dma_buffer *buffer,
                             uint64_t offset, uint64_t length,
                             enum pros_dma_direction direction)
{
    return dma_sync(buffer, offset, length, direction);
}

int pros_dma_sync_for_cpu(struct pros_dma_buffer *buffer,
                          uint64_t offset, uint64_t length,
                          enum pros_dma_direction direction)
{
    return dma_sync(buffer, offset, length, direction);
}

int pros_dma_free(struct pros_dma_buffer *buffer)
{
    uint32_t slot;
    uint64_t irq_flags;
    if (!buffer)
        return PROS_DMA_EINVAL;

    irq_flags = dma_lock();
    slot = dma_find_locked(buffer);
    if (slot == PROS_DMA_MAX_ALLOCATIONS) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    if (dma_records[slot].pin_count != 0u) {
        dma_unlock(irq_flags);
        return PROS_DMA_EBUSY;
    }

    if (dma_records[slot].iommu_mapped) {
        if (pros_iommu_unmap(dma_records[slot].device_id,
                             dma_records[slot].bus_address,
                             dma_records[slot].physical_address,
                             dma_records[slot].allocation_size) != PROS_IOMMU_OK) {
            dma_unlock(irq_flags);
            return PROS_DMA_ESTATE;
        }
        dma_records[slot].iommu_mapped = 0u;
    }
    dma_zero(buffer->virtual_address, buffer->allocation_size);
    if (physical_page_free_contiguous(buffer->physical_address,
                                      buffer->page_count) != 0) {
        dma_unlock(irq_flags);
        return PROS_DMA_ESTATE;
    }
    dma_records[slot].active = 0u;
    dma_records[slot].physical_address = 0u;
    dma_records[slot].bus_address = 0u;
    dma_records[slot].size = 0u;
    dma_records[slot].allocation_size = 0u;
    dma_records[slot].page_count = 0u;
    dma_records[slot].allocation_id = 0u;
    dma_records[slot].device_id = 0u;
    dma_records[slot].pin_count = 0u;
    dma_records[slot].iommu_mapped = 0u;
    dma_clear_buffer(buffer);
    dma_unlock(irq_flags);
    return PROS_DMA_OK;
}

int pros_dma_selftest(void)
{
    struct pros_dma_device device32 = {
        0x444D4132u, 0xFFFFFFFFu, 0u, 0x10000u
    };
    struct pros_dma_device device64 = {
        0x444D4136u, UINT64_MAX, 0u, 0x10000u
    };
    struct pros_dma_device wrong_device = {
        0x444D4142u, UINT64_MAX, 0u, 0x10000u
    };
    struct pros_dma_device boundary_device = {
        0x444D4143u, 0xFFFFFFFFu, 0xFFFFu, 0x10000u
    };
    struct pros_dma_buffer buffer, stale, wide, bounded;
    uint64_t free_before = physical_memory_free_pages();
    volatile uint8_t *bytes;

    if (pros_dma_alloc(&device32, 6000u, 8192u, &buffer) != PROS_DMA_OK)
        return -1;
    if (buffer.physical_address == 0u ||
        buffer.physical_address >= DMA_PHYSICAL_LIMIT ||
        (pros_iommu_isolation_active() ?
            buffer.bus_address == buffer.physical_address :
            buffer.bus_address != buffer.physical_address) ||
        buffer.bus_address > device32.dma_mask ||
        (buffer.physical_address & 8191u) != 0u ||
        buffer.size != 6000u || buffer.allocation_size != 8192u ||
        buffer.page_count != 2u || buffer.allocation_id == 0u ||
        buffer.pin_count != 0u ||
        buffer.virtual_address != (void *)(uintptr_t)buffer.physical_address)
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

    stale = buffer;
    if (pros_dma_pin(&wrong_device, &buffer) != PROS_DMA_ESTATE ||
        pros_dma_pin(&device32, &buffer) != PROS_DMA_OK ||
        buffer.pin_count != 1u ||
        pros_dma_sync_for_device(&buffer, 0u, buffer.size,
                                 PROS_DMA_TO_DEVICE) != PROS_DMA_OK ||
        pros_dma_sync_for_cpu(&buffer, 0u, buffer.size,
                              PROS_DMA_FROM_DEVICE) != PROS_DMA_OK ||
        pros_dma_sync_for_cpu(&buffer, buffer.size - 1u, 2u,
                              PROS_DMA_BIDIRECTIONAL) != PROS_DMA_EINVAL ||
        pros_dma_free(&buffer) != PROS_DMA_EBUSY ||
        pros_dma_unpin(&device32, &buffer) != PROS_DMA_OK ||
        buffer.pin_count != 0u ||
        pros_dma_unpin(&device32, &buffer) != PROS_DMA_ESTATE)
        return -5;

    if (pros_dma_free(&buffer) != PROS_DMA_OK ||
        buffer.physical_address != 0u || buffer.bus_address != 0u ||
        buffer.virtual_address != 0 || buffer.page_count != 0u ||
        buffer.allocation_id != 0u || buffer.pin_count != 0u ||
        pros_dma_free(&stale) != PROS_DMA_ESTATE)
        return -6;

    if (pros_dma_alloc(&device64, 4096u, 4096u, &wide) != PROS_DMA_OK ||
        wide.bus_address > device64.dma_mask ||
        wide.bus_address != wide.physical_address ||
        pros_dma_pin(&device64, &wide) != PROS_DMA_OK ||
        pros_dma_unpin(&device64, &wide) != PROS_DMA_OK ||
        pros_dma_free(&wide) != PROS_DMA_OK)
        return -7;

    if (pros_dma_alloc(&boundary_device, 6000u, 4096u, &bounded) !=
            PROS_DMA_OK ||
        (bounded.bus_address & ~boundary_device.segment_boundary_mask) !=
            ((bounded.bus_address + bounded.size - 1u) &
             ~boundary_device.segment_boundary_mask) ||
        (bounded.bus_address & 0xFFFFu) != 0u ||
        pros_dma_pin(&boundary_device, &bounded) != PROS_DMA_OK ||
        pros_dma_unpin(&boundary_device, &bounded) != PROS_DMA_OK ||
        pros_dma_free(&bounded) != PROS_DMA_OK)
        return -8;

    {
        struct pros_dma_device invalid = device32;
        invalid.segment_boundary_mask = 0xFFFEu;
        if (pros_dma_alloc(&invalid, 4096u, 4096u, &wide) !=
                PROS_DMA_EINVAL || wide.allocation_id != 0u)
            return -9;
        invalid = device32;
        invalid.max_segment_size = 1024u;
        if (pros_dma_alloc(&invalid, 2048u, 4096u, &wide) !=
                PROS_DMA_EINVAL || wide.allocation_id != 0u)
            return -10;
        invalid = boundary_device;
        if (pros_dma_alloc(&invalid, 65537u, 4096u, &wide) !=
                PROS_DMA_EINVAL || wide.allocation_id != 0u)
            return -11;
    }

    return physical_memory_free_pages() == free_before ?
           PROS_DMA_OK : -12;
}
