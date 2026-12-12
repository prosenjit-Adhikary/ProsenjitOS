#ifndef PROSENJIT_ACPI_H
#define PROSENJIT_ACPI_H
#include <stddef.h>
#include <stdint.h>
#define PROS_ACPI_MAX_CPUS 64u
#define PROS_ACPI_MAX_IOAPICS 8u
struct pros_acpi_ioapic { uint8_t id; uint32_t gsi_base; uint64_t address; };
struct pros_acpi_madt {
 uint64_t lapic_address; uint32_t flags, cpu_count, ioapic_count;
 uint32_t cpu_apic_ids[PROS_ACPI_MAX_CPUS];
 struct pros_acpi_ioapic ioapics[PROS_ACPI_MAX_IOAPICS];
};
/* Validates one complete MADT; copies bounded topology and retains no firmware pointers.
 * Output is unchanged on every failure. */
int pros_acpi_parse_madt(const void *table, size_t available, struct pros_acpi_madt *out);
/* Discover and validate RSDP -> RSDT/XSDT -> MADT through bounded firmware mappings. */
int pros_acpi_discover_madt(struct pros_acpi_madt *out, uint64_t *root_physical_out);
int pros_acpi_discover_madt_from_rsdp(const void *rsdp, size_t rsdp_size, struct pros_acpi_madt *out);
int pros_acpi_extract_rsdp_from_multiboot2(const void *information, size_t available, void *rsdp_out, size_t capacity, size_t *rsdp_size_out);
int pros_acpi_discover_madt_from_multiboot2(uint64_t info_physical, struct pros_acpi_madt *out);
#endif
