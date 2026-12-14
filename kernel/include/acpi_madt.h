#ifndef PROSENJIT_ACPI_MADT_H
#define PROSENJIT_ACPI_MADT_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_MADT_OK 0
#define PROS_ACPI_MADT_EINVAL -1
#define PROS_ACPI_MADT_EFORMAT -2
#define PROS_ACPI_MADT_ECHECKSUM -3
#define PROS_ACPI_MADT_EBOUNDS -4
#define PROS_ACPI_MADT_ENOSPC -5
#define PROS_ACPI_MADT_EDUPLICATE -6

#define PROS_ACPI_MADT_MAX_CPUS 64u
#define PROS_ACPI_MADT_MAX_IOAPICS 8u
#define PROS_ACPI_MADT_MAX_ISO 16u
#define PROS_ACPI_MADT_MAX_NMIS 64u
#define PROS_ACPI_MADT_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_MADT_MAX_ENTRIES 4096u

#define PROS_ACPI_MADT_CPU_ENABLED (1u << 0)
#define PROS_ACPI_MADT_CPU_ONLINE_CAPABLE (1u << 1)
#define PROS_ACPI_MADT_FLAG_PCAT_COMPAT (1u << 0)

struct pros_acpi_madt_cpu {
    uint32_t processor_uid;
    uint32_t apic_id;
    uint32_t flags;
    uint8_t x2apic;
};

struct pros_acpi_madt_ioapic {
    uint8_t id;
    uint32_t address;
    uint32_t gsi_base;
};

struct pros_acpi_madt_iso {
    uint8_t bus;
    uint8_t source;
    uint32_t gsi;
    uint16_t flags;
};

struct pros_acpi_madt_nmi {
    uint32_t processor_uid;
    uint16_t flags;
    uint8_t lint;
    uint8_t all_processors;
};

struct pros_acpi_madt_info {
    uint64_t local_apic_address;
    uint32_t flags;
    uint32_t cpu_count;
    uint32_t ioapic_count;
    uint32_t iso_count;
    uint32_t nmi_count;
    struct pros_acpi_madt_cpu cpus[PROS_ACPI_MADT_MAX_CPUS];
    struct pros_acpi_madt_ioapic ioapics[PROS_ACPI_MADT_MAX_IOAPICS];
    struct pros_acpi_madt_iso isos[PROS_ACPI_MADT_MAX_ISO];
    struct pros_acpi_madt_nmi nmis[PROS_ACPI_MADT_MAX_NMIS];
};

/*
 * Parse a copied ACPI MADT table. The caller must first obtain and validate
 * the table through its firmware-memory mapping policy. No MMIO is touched.
 * Unknown MADT entry types are skipped as required for forward compatibility.
 * Output is committed only after the entire table has passed validation.
 */
int pros_acpi_madt_parse(const void *table, size_t available_bytes,
                         struct pros_acpi_madt_info *out);

/* Return nonzero when firmware reserves the given local-APIC LINT input
 * for an NMI on this processor (or for all processors). */
int pros_acpi_madt_has_lint_nmi(const struct pros_acpi_madt_info *info,
                                uint32_t processor_uid, uint8_t lint);
/* Returns 1 for a unique match, 0 if absent, -1 for invalid/ambiguous state. */
int pros_acpi_madt_find_lint_nmi(const struct pros_acpi_madt_info *info,
                                 uint32_t processor_uid, uint8_t lint,
                                 uint16_t *flags_out);

#endif
