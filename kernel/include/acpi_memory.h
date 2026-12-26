#ifndef PROSENJIT_ACPI_MEMORY_H
#define PROSENJIT_ACPI_MEMORY_H

#include "abi/boot.h"

#include <stdint.h>

#define PROS_ACPI_MEMORY_OK 0
#define PROS_ACPI_MEMORY_EINVAL -1
#define PROS_ACPI_MEMORY_EFORMAT -2
#define PROS_ACPI_MEMORY_ENOSPC -3
#define PROS_ACPI_MEMORY_ENOTFOUND -4

#define PROS_ACPI_MEMORY_MAX_RANGES PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES
struct pros_acpi_memory_range {
    uint64_t base;
    uint64_t length;
};

/* Sorted, non-overlapping union of usable RAM and ACPI reclaim/NVS memory. */
struct pros_acpi_memory_map {
    uint32_t count;
    struct pros_acpi_memory_range ranges[PROS_ACPI_MEMORY_MAX_RANGES];
};

int pros_acpi_memory_map_from_boot_v1(
    const struct pros_boot_v1_view *view,
    struct pros_acpi_memory_map *out);

int pros_acpi_memory_range_allowed(const struct pros_acpi_memory_map *map,
                                   uint64_t physical, uint64_t length);
/* Require an MMIO window to be disjoint from every admitted RAM/ACPI range. */
int pros_acpi_memory_range_disjoint_from_allowed(
    const struct pros_acpi_memory_map *map,
    uint64_t physical, uint64_t length);

#endif
