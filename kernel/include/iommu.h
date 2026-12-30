#ifndef PROSENJIT_IOMMU_H
#define PROSENJIT_IOMMU_H

#include <stdint.h>

#define PROS_IOMMU_OK 0
#define PROS_IOMMU_EINVAL -1
#define PROS_IOMMU_ENOSPC -2
#define PROS_IOMMU_ESTATE -3
#define PROS_IOMMU_EIO -4
#define PROS_IOMMU_ENOTSUP -5
#define PROS_IOMMU_EQUARANTINED -6
#define PROS_IOMMU_MAX_DOMAINS 16u
#define PROS_IOMMU_MAX_MAPPINGS 64u
#define PROS_IOMMU_IOVA_MIN 0x1000ULL
#define PROS_IOMMU_IOVA_MAX (1ULL << 48)

#define PROS_IOMMU_READ  1u
#define PROS_IOMMU_WRITE 2u

/*
 * Hardware backends must establish requester isolation before registration
 * succeeds. map/unmap operate on page-aligned, contiguous extents. A failed
 * unmap must leave the translation and allocation pinned.
 */
struct pros_iommu_backend {
    const char *name;
    int (*enable)(void *context);
    int (*attach)(void *context, uint64_t device_id);
    int (*map)(void *context, uint64_t device_id, uint64_t iova,
               uint64_t physical, uint64_t length, uint32_t permissions);
    int (*unmap)(void *context, uint64_t device_id, uint64_t iova,
                 uint64_t physical, uint64_t length);
    void *context;
};

/* Called once after ACPI and PCI admission; backend must fail closed. */
int pros_iommu_register_backend(const struct pros_iommu_backend *backend);
int pros_iommu_isolation_active(void);
uint32_t pros_iommu_domain_count(void);
const char *pros_iommu_backend_name(void);

/* One independent IOVA namespace per requester identity. */
int pros_iommu_map(uint64_t device_id, uint64_t physical, uint64_t length,
                   uint64_t alignment, uint32_t permissions,
                   uint64_t *iova_out);
int pros_iommu_unmap(uint64_t device_id, uint64_t iova,
                     uint64_t physical, uint64_t length);

#endif
