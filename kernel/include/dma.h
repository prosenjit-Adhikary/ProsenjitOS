#ifndef PROSENJIT_DMA_H
#define PROSENJIT_DMA_H

#include <stdint.h>

#define PROS_DMA_OK       0
#define PROS_DMA_EINVAL  -1
#define PROS_DMA_ENOMEM  -2
#define PROS_DMA_ESTATE  -3
#define PROS_DMA_EBUSY   -4

#define PROS_DMA_MAX_ALLOCATIONS 64u

/*
 * Stable per-device identity is supplied by the controller driver (normally
 * an encoded PCI BDF plus a controller instance generation). It is an
 * ownership key, not a security credential.
 *
 * The current x86 implementation has no IOMMU/IOVA layer. DMA bus addresses
 * therefore equal physical addresses and allocations remain below the
 * bootstrap 1-GiB identity-mapped window, even for a 64-bit-capable device.
 */
struct pros_dma_device {
    uint64_t device_id;
    uint64_t dma_mask;
    /* Zero means no boundary restriction; otherwise 2^n-1. */
    uint64_t segment_boundary_mask;
    uint64_t max_segment_size;
};

/*
 * physical_address, bus_address, and virtual_address are intentionally
 * distinct. They happen to describe the same low-memory page range today;
 * future IOMMU/direct-map work must not silently conflate these domains.
 *
 * allocation_id is a monotonic ownership token. Copying this descriptor does
 * not create a second allocation owner.
 */
struct pros_dma_buffer {
    uint64_t physical_address;
    uint64_t bus_address;
    void *virtual_address;
    uint64_t size;
    uint64_t allocation_size;
    uint64_t page_count;
    uint64_t allocation_id;
    uint32_t pin_count;
    uint32_t reserved;
};

enum pros_dma_direction {
    PROS_DMA_TO_DEVICE = 1u,
    PROS_DMA_FROM_DEVICE = 2u,
    PROS_DMA_BIDIRECTIONAL = 3u
};

int pros_dma_alloc(const struct pros_dma_device *device,
                   uint64_t size, uint64_t alignment,
                   struct pros_dma_buffer *buffer);

/*
 * Pin before publishing bus_address to hardware. Unpin only after the device
 * is proven quiescent and can no longer access the allocation.
 */
int pros_dma_pin(const struct pros_dma_device *device,
                 struct pros_dma_buffer *buffer);
int pros_dma_unpin(const struct pros_dma_device *device,
                   struct pros_dma_buffer *buffer);

/* Synchronization requires a live pin and validates the requested byte range.
 * Allocation/pin/sync/free are process-context operations, not ISR-safe.
 * The DMA registry lock does not make the physical-page allocator SMP-safe:
 * callers must externally serialize these operations against all other PMM
 * allocation/free activity until the PMM global synchronization contract is
 * implemented. Do not use concurrently from multiple CPUs yet. */
int pros_dma_sync_for_device(struct pros_dma_buffer *buffer,
                             uint64_t offset, uint64_t length,
                             enum pros_dma_direction direction);
int pros_dma_sync_for_cpu(struct pros_dma_buffer *buffer,
                          uint64_t offset, uint64_t length,
                          enum pros_dma_direction direction);

/* Free fails with EBUSY while any device pin remains. */
int pros_dma_free(struct pros_dma_buffer *buffer);

/* Boot-time allocator/ownership/synchronization regression. */
int pros_dma_selftest(void);

#endif
