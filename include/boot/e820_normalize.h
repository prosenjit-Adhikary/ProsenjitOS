#ifndef PROSENJITOS_E820_NORMALIZE_H
#define PROSENJITOS_E820_NORMALIZE_H

#include <stddef.h>
#include <stdint.h>

#define E820_NORMALIZE_MAX_INPUT 32u
#define E820_NORMALIZE_MAX_OUTPUT 65u
#define E820_NORMALIZE_MAX_FORCED_RESERVED 1u
#define E820_NORMALIZE_USABLE 1u
#define E820_NORMALIZE_RESERVED 2u

struct e820_normalize_input {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t attributes;
};

struct e820_normalize_range {
    uint64_t base;
    uint64_t length;
};

struct e820_normalize_output {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
};

/*
 * Convert a bounded firmware map to sorted, disjoint, reserved-wins ranges.
 * Gaps are omitted. Every supplied descriptor must have nonzero length and a
 * non-overflowing exclusive end. Attributes use ACPI E820 semantics:
 * bit 0 must be set; bits 2:1 and 31:4 must be clear; bit 3 is accepted but
 * makes a type-1 descriptor unavailable. Forced-reserved ranges are overlaid
 * before classification (for example, the loader-owned handoff allocation).
 *
 * Returns 0 on success, -1 for malformed input/overflow, and -2 if output
 * capacity is insufficient. On every failure *output_count is zero and no
 * partial output is exposed.
 */
int e820_normalize_map(const struct e820_normalize_input *input,
                       size_t input_count,
                       const struct e820_normalize_range *forced_reserved,
                       size_t forced_reserved_count,
                       struct e820_normalize_output *output,
                       size_t output_capacity,
                       size_t *output_count);

#endif
