#ifndef PROSENJIT_ACPI_H
#define PROSENJIT_ACPI_H

#include <stdint.h>

#define PROS_ACPI_OK 0
#define PROS_ACPI_EINVAL -1
#define PROS_ACPI_EFORMAT -2
#define PROS_ACPI_ECHECKSUM -3
#define PROS_ACPI_EBOUNDS -4
#define PROS_ACPI_ENOSPC -5

#define PROS_ACPI_MAX_PROCESSORS 64u
#define PROS_ACPI_MAX_IOAPICS 8u
#define PROS_ACPI_MAX_OVERRIDES 16u
#define PROS_ACPI_MAX_ROOT_ENTRIES 256u
#define PROS_ACPI_MAX_RSDP_LENGTH 4096u

struct pros_acpi_rsdp {
    uint64_t root_address;
    uint8_t revision;
    uint8_t is_xsdt;
};

/* Parse an in-memory RSDP copy only. The selected physical root-table
 * address is returned as data; callers must safely map/copy it before use. */
int pros_acpi_parse_rsdp(const void *data, uint32_t available,
                         struct pros_acpi_rsdp *out);

struct pros_acpi_root {
    uint32_t entry_count;
    uint8_t is_xsdt;
    uint64_t entries[PROS_ACPI_MAX_ROOT_ENTRIES];
};

/* Parse a checksum-validated RSDT/XSDT byte range. Physical table addresses
 * are returned as data only; callers must validate/map each address before
 * dereferencing it. No firmware physical pointer is followed here. */
int pros_acpi_parse_root(const void *table, uint32_t available,
                         uint8_t expect_xsdt,
                         struct pros_acpi_root *out);

struct pros_acpi_processor {
    uint32_t uid;
    uint32_t apic_id;
    uint32_t flags;
};

struct pros_acpi_ioapic {
    uint8_t id;
    uint32_t address;
    uint32_t gsi_base;
};

struct pros_acpi_interrupt_override {
    uint8_t bus;
    uint8_t source;
    uint32_t gsi;
    uint16_t flags;
};

struct pros_acpi_madt {
    uint64_t local_apic_address;
    uint32_t flags;
    uint32_t processor_count;
    uint32_t ioapic_count;
    uint32_t override_count;
    struct pros_acpi_processor processors[PROS_ACPI_MAX_PROCESSORS];
    struct pros_acpi_ioapic ioapics[PROS_ACPI_MAX_IOAPICS];
    struct pros_acpi_interrupt_override overrides[PROS_ACPI_MAX_OVERRIDES];
};

#define PROS_ACPI_IRQ_OK 0
#define PROS_ACPI_IRQ_EINVAL -1
#define PROS_ACPI_IRQ_EFORMAT -2

struct pros_acpi_isa_irq_route {
    uint32_t gsi;
    uint8_t active_low;
    uint8_t level_triggered;
    uint8_t overridden;
};

/*
 * Resolve an ISA IRQ through the MADT Interrupt Source Override list.
 * The result is routing metadata only: callers must still prove that the
 * GSI belongs to a live I/O APIC before programming any redirection entry.
 */
int pros_acpi_resolve_isa_irq(const struct pros_acpi_madt *madt,
                              uint8_t irq,
                              struct pros_acpi_isa_irq_route *out);

#define PROS_ACPI_GSI_ENOTFOUND -3

struct pros_acpi_gsi_route {
    uint32_t gsi;
    uint16_t pin;
    uint8_t ioapic_index;
};

/*
 * Resolve a GSI using the maximum-redirection-entry values read from each
 * MADT IOAPIC's version register. The supplied array is in MADT IOAPIC order.
 * All ranges are checked for overflow and overlap before any route is returned.
 * This is metadata validation only; it does not map or program IOAPIC MMIO.
 */
int pros_acpi_resolve_gsi(const struct pros_acpi_madt *madt,
                          const uint8_t *max_redirection_entries,
                          uint32_t entry_count, uint32_t gsi,
                          struct pros_acpi_gsi_route *out);

/*
 * Parse an ACPI MADT (APIC) table from a bounded firmware-owned byte range.
 * The parser validates the SDT checksum, every variable-length record,
 * reserved fields, and duplicate processor/IOAPIC/override identities.
 * It performs no MMIO, APIC enablement, interrupt routing, or port I/O.
 */
int pros_acpi_parse_madt(const void *table, uint32_t available,
                         struct pros_acpi_madt *out);

#endif
