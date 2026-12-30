#ifndef PROSENJIT_USB_DMA_H
#define PROSENJIT_USB_DMA_H

#include <stdint.h>
#include "dma.h"

#define PROS_USB_DMA_OK 0
#define PROS_USB_DMA_EINVAL -1
#define PROS_USB_DMA_ENOMEM -2
#define PROS_USB_DMA_ESTATE -3

/*
 * DMA backing pages are physically contiguous. The CPU virtual address is
 * the kernel direct-map address for cpu_physical_address; bus_address is the
 * device-visible address and may be an IOVA when an IOMMU domain is active.
 * The physical allocator currently limits backing pages to the first 1 GiB.
 * This API does not enable PCI bus mastering. The caller must quiesce the
 * device before freeing a buffer; this allocator is not ISR-safe.
 */
struct pros_usb_dma_buffer {
    /* Legacy physical_address name aliases the device-visible bus address. */
    union {
        uint64_t physical_address;
        uint64_t bus_address;
    };
    uint64_t cpu_physical_address;
    void *virtual_address;
    uint64_t size;
    uint64_t allocation_size;
    uint64_t page_count;
    /* Monotonic ownership token prevents stale copied descriptors freeing reuse. */
    uint64_t allocation_id;
    uint64_t device_id; /* PCI requester identity owning this allocation. */
};

int pros_usb_dma_alloc_for_device(uint64_t device_id, uint64_t size,
                                  uint64_t alignment,
                                  struct pros_usb_dma_buffer *buffer);
/* Test/legacy-only identity; production controller paths must use _for_device. */
int pros_usb_dma_alloc(uint64_t size, uint64_t alignment,
                       struct pros_usb_dma_buffer *buffer);
int pros_usb_dma_free(struct pros_usb_dma_buffer *buffer);
/* Range-checked ownership barriers; require a live pinned allocation. */
int pros_usb_dma_sync_for_device(const struct pros_usb_dma_buffer *buffer,
                                 uint64_t offset, uint64_t length,
                                 enum pros_dma_direction direction);
int pros_usb_dma_sync_for_cpu(const struct pros_usb_dma_buffer *buffer,
                              uint64_t offset, uint64_t length,
                              enum pros_dma_direction direction);
/* One-shot fault injection for deterministic caller cleanup regression tests. */
int pros_usb_dma_test_fail_next_free(const struct pros_usb_dma_buffer *buffer);
int pros_usb_dma_test_fail_alloc_after(uint32_t successful_allocations);
void pros_usb_dma_test_clear_alloc_failure(void);
int pros_usb_dma_selftest(void);

#endif
