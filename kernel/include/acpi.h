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

int pros_acpi_parse_rsdp(const void *data, uint32_t available,
                         struct pros_acpi_rsdp *out);

struct pros_acpi_root {
    uint32_t entry_count;
    uint8_t is_xsdt;
    uint64_t entries[PROS_ACPI_MAX_ROOT_ENTRIES];
};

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

int pros_acpi_resolve_isa_irq(const struct pros_acpi_madt *madt,
                              uint8_t irq,
                              struct pros_acpi_isa_irq_route *out);

#define PROS_ACPI_GSI_ENOTFOUND -3

struct pros_acpi_gsi_route {
    uint32_t gsi;
    uint16_t pin;
    uint8_t ioapic_index;
};

int pros_acpi_resolve_gsi(const struct pros_acpi_madt *madt,
                          const uint8_t *max_redirection_entries,
                          uint32_t entry_count, uint32_t gsi,
                          struct pros_acpi_gsi_route *out);

int pros_acpi_parse_madt(const void *table, uint32_t available,
                         struct pros_acpi_madt *out);

#define PROS_ACPI_IOAPIC_OK 0
#define PROS_ACPI_IOAPIC_EINVAL -1
#define PROS_ACPI_IOAPIC_ERESERVED -2
#define PROS_ACPI_IOAPIC_EMAP -3
#define PROS_ACPI_IOAPIC_EFORMAT -4
#define PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE 0x20u
#define PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE 0x1000u
#define PROS_ACPI_IOAPIC_REG_VERSION 0x01u
#define PROS_ACPI_IOAPIC_VERSION_RESERVED_MASK 0xFF00FF00u

struct pros_acpi_ioapic_mmio_ops {
    void *context;
    int (*is_reserved)(void *context, uint64_t physical, uint64_t length);
    int (*map_uncached)(void *context, uint64_t physical, uint64_t length,
                        volatile uint32_t **registers);
    void (*unmap)(void *context, volatile uint32_t *registers,
                  uint64_t length);
    /* Indirect IOREGSEL/IOWIN access; callbacks keep hardware and tests apart. */
    int (*read_register)(void *context, volatile uint32_t *registers,
                         uint8_t index, uint32_t *value);
    int (*write_register)(void *context, volatile uint32_t *registers,
                          uint8_t index, uint32_t value);
    /* Serialize the selector/data pair and complete multi-register updates. */
    uint64_t (*lock)(void *context);
    void (*unlock)(void *context, uint64_t state);
};

/* The APIC IRQ contract owns 0x40..0x7E; the decoder further rejects
 * PIC, syscall, LAPIC timer/error, spurious, and unassigned vectors. */
#define PROS_ACPI_IOAPIC_REDIR_VECTOR_MIN 0x40u
#define PROS_ACPI_IOAPIC_REDIR_VECTOR_MAX 0x7Eu
#define PROS_ACPI_IOAPIC_REDIR_POLARITY_LOW (1u << 13)
#define PROS_ACPI_IOAPIC_REDIR_TRIGGER_LEVEL (1u << 15)
#define PROS_ACPI_IOAPIC_REDIR_MASKED (1u << 16)

/* Build a redirection entry without touching hardware. Masked by default
 * at call sites; the caller must explicitly request an unmasked entry. */
int pros_acpi_ioapic_build_redirection(uint8_t vector,
                                       uint8_t destination_apic_id,
                                       uint8_t active_low,
                                       uint8_t level_triggered,
                                       uint8_t masked,
                                       uint64_t *entry);

/* Reads IOAPICVER after reserved-range validation and uncached mapping.
 * Always unmaps a successful mapping; never changes redirection entries. */
int pros_acpi_ioapic_read_version(
    const struct pros_acpi_ioapic *ioapic,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    uint32_t *version_register);

#define PROS_ACPI_IOAPIC_EIO -5
#define PROS_ACPI_IOAPIC_EUNSUPPORTED -6
/* Program one resolved GSI. This milestone is mask-only: unmasking is rejected
 * until vector-handler, owner, and source-quiescence admission are integrated. */
int pros_acpi_ioapic_program_redirection(
    const struct pros_acpi_madt *madt,
    const struct pros_acpi_gsi_route *route,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    uint8_t vector, uint8_t destination_apic_id,
    uint8_t active_low, uint8_t level_triggered, uint8_t masked);

/* Decode IOAPICVER's max-redirection-entry field. Reserved bits are rejected
 * so malformed MMIO data cannot silently produce an incorrect GSI range. */
int pros_acpi_ioapic_decode_version(uint32_t version_register,
                                    uint8_t *max_redirection_entry);

#define PROS_ACPI_LAPIC_OK 0
#define PROS_ACPI_LAPIC_EINVAL -1
#define PROS_ACPI_LAPIC_ERESERVED -2
#define PROS_ACPI_LAPIC_EMAP -3
#define PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE 0x34u
#define PROS_ACPI_LAPIC_MAX_LVT 6u
struct pros_acpi_lapic_metadata {
    uint8_t apic_id;
    uint8_t version;
    uint8_t max_lvt;
};
int pros_acpi_lapic_read_metadata(
    uint64_t physical_address,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    struct pros_acpi_lapic_metadata *metadata);

#define PROS_ACPI_LAPIC_EIO -4
#define PROS_ACPI_LAPIC_EFORMAT -5
#define PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE 0x400u
#define PROS_ACPI_LAPIC_REG_EOI 0x0B0u
/* Leaves the local APIC software-disabled with every implemented LVT masked.
 * Caller must verify CPUID and IA32_APIC_BASE xAPIC mode/base, and quiesce
 * legacy PIC delivery first: masking LINT0 can disable virtual-wire ExtINT. */
int pros_acpi_lapic_prepare_disabled(
    uint64_t physical_address,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    const struct pros_acpi_lapic_metadata *metadata);

/* Acknowledge one xAPIC interrupt through an already-mapped, uncached LAPIC
 * MMIO window. The caller owns mapping lifetime and must call only after a
 * valid APIC vector has been dispatched; EOI is write-only (no readback). */
int pros_acpi_lapic_write_eoi(volatile uint32_t *registers);
#endif
