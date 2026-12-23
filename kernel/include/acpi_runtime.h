#ifndef PROSENJIT_ACPI_RUNTIME_H
#define PROSENJIT_ACPI_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "abi/boot.h"
#include "acpi_madt.h"
#include "acpi_root.h"

#define PROS_ACPI_RUNTIME_OK 0
#define PROS_ACPI_RUNTIME_EINVAL -1
#define PROS_ACPI_RUNTIME_EREAD -2
#define PROS_ACPI_RUNTIME_EROOT -3
#define PROS_ACPI_RUNTIME_EMADT -4

struct pros_acpi_runtime_result {
    struct pros_acpi_root_result root;
    struct pros_acpi_madt_info madt;
};

/* Discover and parse exactly one MADT from a previously validated RSDP.
 * The physical reader owns mapping/reservation policy. Output is committed
 * only after both root-table discovery and complete MADT parsing succeed. */
int pros_acpi_discover_from_rsdp(const void *rsdp, size_t rsdp_size,
                                 pros_acpi_phys_reader reader,
                                 void *reader_context,
                                 struct pros_acpi_runtime_result *out);

/* True only when the complete range is covered by non-usable memory-map
 * entries. Adjacent reserved entries are accepted; gaps and usable RAM fail. */
int pros_acpi_boot_v1_range_reserved(const struct pros_boot_v1_view *view,
                                     uint64_t base, uint64_t length);
int pros_acpi_multiboot2_range_reserved(const void *info,
                                        size_t available_bytes,
                                        uint64_t base, uint64_t length);

#endif
