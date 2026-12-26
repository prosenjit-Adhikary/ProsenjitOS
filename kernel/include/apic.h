#ifndef PROSENJIT_APIC_H
#define PROSENJIT_APIC_H

#include <stdint.h>
#include "acpi_madt.h"

#define PROS_APIC_OK 0
#define PROS_APIC_EINVAL -1
#define PROS_APIC_EUNSUPPORTED -2
#define PROS_APIC_EFORMAT -3
#define PROS_APIC_ERANGE -4
#define PROS_APIC_EOVERLAP -5
#define PROS_APIC_ENOTFOUND -6
#define PROS_APIC_EBUSY -7

#define PROS_APIC_BASE_ENABLE (1ULL << 11)
#define PROS_APIC_BASE_X2APIC (1ULL << 10)
#define PROS_APIC_BASE_BSP (1ULL << 8)
#define PROS_APIC_BASE_ADDRESS_MASK 0x000FFFFFFFFFF000ULL

struct pros_apic_base_info {
    uint64_t physical_base;
    uint8_t globally_enabled;
    uint8_t x2apic_enabled;
    uint8_t is_bsp;
};

struct pros_apic_vector_slot {
    uint8_t owner;
    uint8_t handler_registered;
    uint8_t route_active;
};

struct pros_apic_vector_registry {
    struct pros_apic_vector_slot slots[256];
};

#define PROS_APIC_VECTOR_FIRST_EXTERNAL 0x40u
#define PROS_APIC_VECTOR_LAPIC_TIMER 0x40u
#define PROS_APIC_VECTOR_KEYBOARD 0x41u
#define PROS_APIC_VECTOR_LAST_EXTERNAL  0xDFu
#define PROS_APIC_VECTOR_SYSCALL        0x80u
#define PROS_APIC_VECTOR_ERROR          0xFEu
#define PROS_APIC_VECTOR_SPURIOUS       0xFFu
#define PROS_APIC_VECTOR_OWNER_RESERVED 0xFFu
#define PROS_APIC_IOAPIC_MAX_REDIRECTIONS 120u
#define PROS_APIC_IOAPIC_REDIR_MASK (1ULL << 16)

struct pros_apic_ioapic_probe {
    uint64_t virtual_address;
    uint32_t version;
    uint32_t redirection_count;
};

struct pros_apic_lapic_info {
    uint8_t apic_id;
    uint8_t version;
    uint8_t max_lvt_entry;
};

/* Persistent uncached xAPIC MMIO mapping admitted from the read-only
 * IA32_APIC_BASE value and checked against the executing BSP identity. */
struct pros_apic_lapic_probe {
    uint64_t physical_address;
    uint64_t virtual_address;
    struct pros_apic_lapic_info info;
};

struct pros_apic_isa_route {
    uint32_t gsi;
    uint8_t active_low;
    uint8_t level_triggered;
};

/* Resolve an ISA IRQ through MADT Interrupt Source Overrides. ACPI
 * conforming ISA defaults are active-high and edge-triggered. */
int pros_apic_resolve_isa_irq(const struct pros_acpi_madt_info *madt,
                              uint8_t source_irq,
                              struct pros_apic_isa_route *out);

/* Convert a GSI to an IOAPIC pin only when that controller owns the GSI and
 * the pin is within the hardware-reported redirection-entry count. */
int pros_apic_gsi_to_ioapic_pin(const struct pros_acpi_madt_ioapic *ioapic,
                                uint32_t redirection_count, uint32_t gsi,
                                uint32_t *pin_out);

/* Vector allocator contract: exceptions/PIC/system vectors are reserved.
 * A route cannot become active until its owner has installed an IDT handler. */
void pros_apic_vector_registry_init(struct pros_apic_vector_registry *registry);
int pros_apic_vector_allocate(struct pros_apic_vector_registry *registry,
                              uint8_t owner, uint8_t *vector_out);
int pros_apic_vector_register_handler(struct pros_apic_vector_registry *registry,
                                      uint8_t vector, uint8_t owner);
int pros_apic_vector_activate(struct pros_apic_vector_registry *registry,
                              uint8_t vector, uint8_t owner);
int pros_apic_vector_deactivate(struct pros_apic_vector_registry *registry,
                                uint8_t vector, uint8_t owner);
int pros_apic_vector_release(struct pros_apic_vector_registry *registry,
                             uint8_t vector, uint8_t owner);
int pros_apic_vector_can_route(const struct pros_apic_vector_registry *registry,
                               uint8_t vector, uint8_t owner);

/* Validate the hardware-reported GSI ownership ranges and ensure every
 * MADT ISA override is covered by exactly one IOAPIC. */
int pros_apic_validate_ioapic_gsi_ranges(
    const struct pros_acpi_madt_info *madt,
    const uint32_t *redirection_counts);

/* Decode read-only LAPIC ID/version registers; no MMIO or writes. */
int pros_apic_decode_lapic_registers(uint32_t id_register,
                                     uint32_t version_register,
                                     struct pros_apic_lapic_info *out);
int pros_apic_validate_lapic_admission(
    const struct pros_apic_base_info *base,
    uint64_t madt_lapic_address,
    uint8_t expected_bsp_apic_id,
    const struct pros_apic_lapic_info *lapic);

/* Build a fixed-delivery, physical-destination redirection entry that
 * is always masked. Runtime unmasking is a separate, gated operation. */
int pros_apic_build_masked_redirection(uint8_t vector, uint8_t destination_apic_id,
                                       uint8_t active_low, uint8_t level_triggered,
                                       uint64_t *entry_out);

/* Early-BSP-only, read-only IOAPIC ID/version probe. Caller must keep
 * local interrupts disabled and must not start another CPU. */
int pros_apic_probe_ioapic(const struct pros_acpi_madt_ioapic *entry,
                           struct pros_apic_ioapic_probe *out);
/* Read-only, BSP-only xAPIC probe. A nonzero MADT base is an exact
 * firmware consistency constraint; zero permits the BSP-only fallback. */
int pros_apic_probe_lapic(uint8_t has_msr, uint8_t has_apic,
                          uint8_t physical_address_bits,
                          uint8_t expected_bsp_apic_id,
                          uint64_t madt_lapic_address,
                          struct pros_apic_lapic_probe *out);
void pros_apic_unmap_lapic(struct pros_apic_lapic_probe *probe);
void pros_apic_unmap_ioapic(struct pros_apic_ioapic_probe *probe);

/* Safely read IA32_APIC_BASE (MSR 0x1B). The assembly helper has a
 * narrowly scoped #GP fixup; this never changes APIC mode or enable state. */
int pros_apic_read_base_msr(uint8_t has_msr, uint8_t has_apic,
                            uint64_t *value);

/* Early-boot hardware operations require IF=0 and a single active CPU.
 * LAPIC initialization deliberately leaves SVR software delivery disabled
 * until dedicated APIC IDT handlers and route admission are installed. */

int pros_apic_validate_base_msr_write(uint64_t current, uint64_t value);
int pros_apic_write_base_msr(uint64_t value);
void pros_apic_lapic_disable_delivery(volatile uint32_t *registers,
                                      uint8_t max_lvt_entry);
int pros_apic_lapic_initialize(volatile uint32_t *registers,
                               uint8_t max_lvt_entry,
                               uint8_t spurious_vector,
                               uint8_t error_vector);
void pros_apic_lapic_eoi(volatile uint32_t *registers);
uint32_t pros_apic_lapic_read_clear_esr(volatile uint32_t *registers);
int pros_apic_ioapic_mask_all(struct pros_apic_ioapic_probe *probe);
int pros_apic_ioapic_program_masked(
    struct pros_apic_ioapic_probe *probe, uint32_t pin, uint8_t vector,
    uint8_t destination_apic_id, uint8_t active_low, uint8_t level_triggered);
/* This stage is fail-closed: only masking is supported. Unmasking requires
 * a future API that proves the vector handler and route owner are installed. */
int pros_apic_ioapic_set_mask(struct pros_apic_ioapic_probe *probe,
                              uint32_t pin, uint8_t masked);

/* Pure decoder: does not execute RDMSR/WRMSR or touch hardware. */
int pros_apic_decode_base_msr(uint64_t value, uint8_t has_msr,
                              uint8_t has_apic, uint8_t physical_address_bits,
                              struct pros_apic_base_info *out);

/* Validate that firmware's LAPIC and IOAPIC MMIO windows are well-formed
 * and mutually non-overlapping before any device mapping is attempted. */
int pros_apic_validate_madt_topology(const struct pros_acpi_madt_info *madt,
                                     uint8_t physical_address_bits);

/* Pure LAPIC timer policy helpers. They do not touch MMIO or enable delivery. */
int pros_apic_encode_lapic_timer_lvt(uint8_t periodic, uint8_t masked,
                                     uint32_t *value_out);
int pros_apic_calculate_lapic_timer_count(uint32_t elapsed_counts,
                                          uint32_t reference_ticks,
                                          uint32_t reference_hz,
                                          uint32_t target_hz,
                                          uint32_t *count_out);

#endif
