#ifndef PROSENJIT_UEFI_LOADER_H
#define PROSENJIT_UEFI_LOADER_H

#include <stddef.h>
#include <stdint.h>
#include "../../include/abi/boot.h"

#define PROS_EFI_MEMORY_DESCRIPTOR_VERSION 1u
#define PROS_EFI_MEMORY_DESCRIPTOR_MIN_SIZE 40u
#define PROS_EFI_MEMORY_DESCRIPTOR_MAX_COUNT 4096u
#define PROS_EFI_RESERVED_RANGE_MAX_COUNT 256u
#define PROS_EFI_PAGE_SIZE 4096u
#define PROS_EFI_MEMORY_RUNTIME_ATTRIBUTE (1ULL << 63)

#define PROS_EFI_MEMORY_RESERVED 0u
#define PROS_EFI_MEMORY_LOADER_CODE 1u
#define PROS_EFI_MEMORY_LOADER_DATA 2u
#define PROS_EFI_MEMORY_BOOT_SERVICES_CODE 3u
#define PROS_EFI_MEMORY_BOOT_SERVICES_DATA 4u
#define PROS_EFI_MEMORY_RUNTIME_SERVICES_CODE 5u
#define PROS_EFI_MEMORY_RUNTIME_SERVICES_DATA 6u
#define PROS_EFI_MEMORY_CONVENTIONAL 7u
#define PROS_EFI_MEMORY_UNUSABLE 8u
#define PROS_EFI_MEMORY_ACPI_RECLAIM 9u
#define PROS_EFI_MEMORY_ACPI_NVS 10u
#define PROS_EFI_MEMORY_MMIO 11u
#define PROS_EFI_MEMORY_MMIO_PORT 12u
#define PROS_EFI_MEMORY_PAL_CODE 13u
#define PROS_EFI_MEMORY_PERSISTENT 14u
#define PROS_EFI_MEMORY_UNACCEPTED 15u

struct pros_efi_memory_descriptor_v1 {
    uint32_t type;
    uint32_t pad;
    uint64_t physical_start;
    uint64_t virtual_start;
    uint64_t number_of_pages;
    uint64_t attribute;
};

struct pros_efi_reserved_range {
    uint64_t base;
    uint64_t length;
};

/*
 * Convert a firmware GetMemoryMap() byte array to canonical Boot Protocol v1
 * memory-map records. Input descriptor stride is firmware-supplied; the first
 * 40 bytes are the EFI 2.x descriptor prefix. Source descriptors are sorted
 * here, but overlapping, zero-page, truncated, or unrepresentable descriptors
 * reject rather than being guessed. Reserved loader/kernel/handoff allocations
 * are carved from otherwise-usable descriptors. Output entries are disjoint,
 * ascending, and use attributes=0.
 */
int pros_efi_memory_map_normalize(
    const void *raw_map, size_t raw_map_bytes,
    size_t descriptor_size, uint32_t descriptor_version,
    uint64_t physical_limit,
    const struct pros_efi_reserved_range *reserved, size_t reserved_count,
    struct pros_boot_v1_mmap_entry *output, size_t output_capacity,
    size_t *output_count);

/* Validate one bounded, single-instance UEFI device path and produce UEP1. */
int pros_efi_device_path_encode(
    const void *device_path, size_t device_path_bytes,
    void *output, size_t output_capacity, size_t *output_bytes);

#endif
