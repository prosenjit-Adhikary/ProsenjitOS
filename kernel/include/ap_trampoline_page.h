#ifndef PROSENJIT_AP_TRAMPOLINE_PAGE_H
#define PROSENJIT_AP_TRAMPOLINE_PAGE_H

#include <stdint.h>

#define PROS_AP_TRAMPOLINE_PAGE_SIZE 4096ULL
#define PROS_AP_TRAMPOLINE_FAR_POINTER_OFFSET 0x3E8u
#define PROS_AP_TRAMPOLINE_TRANSITION_ENTRY_OFFSET 0x3F0u
#define PROS_AP_TRAMPOLINE_MAX_MAP_ENTRIES 4096u
#define PROS_AP_TRAMPOLINE_MAX_RESERVED_RANGES 32u
#define PROS_AP_MEMORY_USABLE 1u

/*
 * Conservative low-memory scan bounds for kernels that cannot safely read
 * the BIOS Data Area after paging. The SIPI selector intersects this ceiling
 * with the validated firmware memory map and every known reserved range.
 */
#define PROS_AP_CONSERVATIVE_EBDA_SEGMENT 0x8000u
#define PROS_AP_CONVENTIONAL_SCAN_CEILING_KB 512u

struct pros_ap_memory_range {
    uint64_t base;
    uint64_t length;
    uint32_t type;
};

struct pros_ap_reserved_range {
    uint64_t base;
    uint64_t length;
};

/*
 * Select one 4-KiB SIPI page wholly contained in a single usable firmware
 * range and disjoint from every caller-supplied boot/firmware reservation.
 * The caller may provide validated BDA values or conservative EBDA and
 * conventional-memory bounds. Firmware-map admission remains authoritative;
 * reserve the returned page before any AP startup writes.
 *
 * Returns 0 on success, -1 for invalid input/map, or -2 when no safe page
 * exists. Output is unchanged on every failure.
 */
int pros_ap_conventional_end_from_bda(uint16_t ebda_segment,
                                          uint16_t conventional_kilobytes,
                                          uint64_t *end_out);


struct pros_boot_v1_view;

/* Boot-protocol adapters. Both fail closed and return a page only after
 * translating the firmware map and all known boot-owned ranges. */
int pros_ap_trampoline_page_select_boot_v1(
    const struct pros_boot_v1_view *view,
    uint64_t kernel_base, uint64_t kernel_length,
    uint16_t ebda_segment, uint16_t conventional_kilobytes,
    uint64_t *page_out);

int pros_ap_trampoline_page_select_multiboot2(
    const void *info, uint64_t available_bytes,
    uint64_t kernel_base, uint64_t kernel_length,
    uint16_t ebda_segment, uint16_t conventional_kilobytes,
    uint64_t *page_out);

int pros_ap_trampoline_page_select(
    const struct pros_ap_memory_range *map, uint32_t map_count,
    const struct pros_ap_reserved_range *reserved, uint32_t reserved_count,
    uint64_t conventional_start, uint64_t conventional_end,
    uint64_t *page_out);

#endif
