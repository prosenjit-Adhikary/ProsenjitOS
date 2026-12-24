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
/*
 * The SeaBIOS malloc_high pool is exported as generic E820 reserved even
 * though it is carved from the highest usable low-4-GiB RAM extent. Keep this
 * separate from the ordinary ACPI RAM allowlist and bound it tightly.
 */
#define PROS_ACPI_MEMORY_FIRMWARE_TAIL_MAX_BYTES (256u * 1024u)
#define PROS_ACPI_MEMORY_FIRMWARE_TAIL_MIN_USABLE (64ULL * 1024ULL * 1024ULL)
#define PROS_ACPI_MEMORY_FIRMWARE_TAIL_LIMIT (1ULL << 32)


struct pros_acpi_memory_range {
    uint64_t base;
    uint64_t length;
};

/* Sorted, non-overlapping union of usable RAM and ACPI reclaim/NVS memory. */
struct pros_acpi_memory_map {
    uint32_t count;
    struct pros_acpi_memory_range ranges[PROS_ACPI_MEMORY_MAX_RANGES];
    uint8_t firmware_table_tail_valid;
    uint8_t reserved[7];
    struct pros_acpi_memory_range firmware_table_tail;
};

int pros_acpi_memory_map_from_boot_v1(
    const struct pros_boot_v1_view *view,
    struct pros_acpi_memory_map *out);

int pros_acpi_memory_range_allowed(const struct pros_acpi_memory_map *map,
                                   uint64_t physical, uint64_t length);
/*
 * Allows only page-rounded table spans wholly inside the narrowly-derived
 * RAM-backed SeaBIOS firmware-table tail. Generic E820 type-2 remains denied.
 */
int pros_acpi_memory_firmware_tail_range_allowed(
    const struct pros_acpi_memory_map *map,
    uint64_t physical, uint64_t length);

#endif
