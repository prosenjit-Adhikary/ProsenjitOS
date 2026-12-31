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
 * When a verified IOMMU backend is active, bus_address is an IOVA in a
 * per-requester domain. Otherwise the allocator uses a validated identity
 * mapping inside the bootstrap 1-GiB physical aperture; this fallback does
 * not provide device isolation.
 */
struct pros_dma_device {
    uint64_t device_id;
    /* Inclusive maximum device-visible DMA address. */
    uint64_t dma_mask;
    /* Zero means no boundary restriction; otherwise the mask must be 2^n-1. */
    uint64_t segment_boundary_mask;
    /* Maximum size of one contiguous DMA segment. */
    uint64_t max_segment_size;
};

/*
 * CPU virtual, physical, and device bus addresses are separate domains. The
 * identity fallback may make the numeric physical and bus addresses equal.
 * allocation_id is a monotonic ownership token: copying this descriptor does
 * not create a second allocation owner. Do not modify descriptor fields.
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

/* Allocates one physically contiguous segment satisfying the device limits. */
int pros_dma_alloc(const struct pros_dma_device *device,
                   uint64_t size, uint64_t alignment,
                   struct pros_dma_buffer *buffer);

/*
 * Pin before publishing bus_address to hardware. Unpin only after a
 * controller-specific completion/quiesce/reset protocol proves that hardware
 * can no longer access the allocation. Pins are reference-counted.
 */
int pros_dma_pin(const struct pros_dma_device *device,
                 struct pros_dma_buffer *buffer);
int pros_dma_unpin(const struct pros_dma_device *device,
                   struct pros_dma_buffer *buffer);

/*
 * Synchronization requires a live pin and validates the requested byte range.
 * Current x86 targets are cache coherent; these calls provide ordering
 * barriers, not non-coherent cache maintenance. Calls are process-context
 * operations, not ISR/NMI-safe.
 *
 * Lock order is DMA registry -> PMM. Never call this API while holding the
 * physical-memory allocator lock.
 */
int pros_dma_sync_for_device(struct pros_dma_buffer *buffer,
                             uint64_t offset, uint64_t length,
                             enum pros_dma_direction direction);
int pros_dma_sync_for_cpu(struct pros_dma_buffer *buffer,
                          uint64_t offset, uint64_t length,
                          enum pros_dma_direction direction);

/* Free fails with EBUSY while any device pin remains. */
int pros_dma_free(struct pros_dma_buffer *buffer);

/* Boot-time allocator, mask, boundary, ownership and synchronization tests. */
int pros_dma_selftest(void);

#endif
