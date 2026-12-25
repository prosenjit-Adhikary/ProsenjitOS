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
#define PROS_APIC_BASE_ADDRESS_MASK 0x0000000FFFFFF000ULL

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
#define PROS_APIC_VECTOR_OWNER_LAPIC_TIMER 0xA8u
#define PROS_APIC_VECTOR_LAST_EXTERNAL  0xDFu
#define PROS_APIC_VECTOR_SYSCALL        0x80u
/* Fixed system IPI; outside the device/IOAPIC allocator namespace. */
#define PROS_APIC_VECTOR_SMP_IPI        0x7Fu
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

/* Build a fixed-delivery, physical-destination redirection entry that
 * is always masked. Runtime unmasking is a separate, gated operation. */
int pros_apic_build_masked_redirection(uint8_t vector, uint8_t destination_apic_id,
                                       uint8_t active_low, uint8_t level_triggered,
                                       uint64_t *entry_out);

/* Early-BSP-only, read-only IOAPIC ID/version probe. Caller must keep
 * local interrupts disabled and must not start another CPU. */
int pros_apic_probe_ioapic(const struct pros_acpi_madt_ioapic *entry,
                           struct pros_apic_ioapic_probe *out);
void pros_apic_unmap_ioapic(struct pros_apic_ioapic_probe *probe);

/* Safely read IA32_APIC_BASE (MSR 0x1B). The assembly helper has a
 * narrowly scoped #GP fixup; this never changes APIC mode or enable state. */
int pros_apic_read_base_msr(uint8_t has_msr, uint8_t has_apic,
                            uint64_t *value);

/* Early-boot hardware operations require IF=0 and a single active CPU. */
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
int pros_apic_ioapic_set_mask(struct pros_apic_ioapic_probe *probe,
                              uint32_t pin, uint8_t masked);

typedef void (*pros_apic_irq_handler)(uint64_t *interrupt_frame);

/* BSP-only live vector/route API. Handler callbacks run with IF=0 and must
 * not issue EOI, block, or perform lengthy device work. */
int kernel_apic_vector_allocate(uint8_t owner, uint8_t *vector_out);
int kernel_apic_vector_register_handler(uint8_t vector, uint8_t owner,
                                        pros_apic_irq_handler handler);
/* Raw GSI API is for non-ISA sources. Use the ISA helper for legacy lines so
 * PIC source/cascade masks are preserved across APIC handoff. */
int kernel_apic_route_gsi_masked(uint32_t gsi, uint8_t vector, uint8_t owner,
                                 uint8_t active_low, uint8_t level_triggered);
int kernel_apic_route_isa_irq_masked(uint8_t source_irq, uint8_t vector,
                                     uint8_t owner);
int kernel_apic_unmask_gsi(uint32_t gsi, uint8_t vector, uint8_t owner);
int kernel_apic_mask_gsi(uint32_t gsi, uint8_t vector, uint8_t owner);
int kernel_apic_unmask_vector(uint8_t vector, uint8_t owner);
int kernel_apic_mask_vector(uint8_t vector, uint8_t owner);
int kernel_apic_vector_release(uint8_t vector, uint8_t owner);

/* Pure LAPIC NMI encoder and timer encoders/calibration; safe for host tests. */
int pros_apic_encode_lapic_nmi_lvt(uint16_t madt_flags, uint8_t masked,
                                   uint32_t *value_out);
int pros_apic_encode_lapic_timer_lvt(uint8_t vector, uint8_t periodic,
                                     uint8_t masked, uint32_t *value_out);
int pros_apic_calculate_lapic_timer_count(uint32_t elapsed_counts,
                                          uint32_t reference_ticks,
                                          uint32_t reference_hz,
                                          uint32_t target_hz,
                                          uint32_t *count_out);

/* Early-BSP-only LAPIC timer programming. Divide encoding follows the
 * architectural DIVIDE_CONFIG field: 0..7 encode /2,/4,/8,/16,/32,/64,/128,/1.
 * Configure always leaves the timer masked; explicit unmask is separate. */
/* Enable legacy 8259 ExtINT forwarding on LINT0 only after MADT NMI
 * reservations have been checked by the caller. IF must be clear. */
int pros_apic_lapic_lint0_set_extint(volatile uint32_t *registers);
/* BSP-only firmware NMI route; IF must be clear. Configure masked before unmask. */
int pros_apic_lapic_lint_nmi_configure(volatile uint32_t *registers,
                                       uint8_t lint, uint16_t madt_flags,
                                       uint8_t masked);
/* Pure xAPIC ICR encoders. Physical destination 0xFF (broadcast) and
 * SIPI vector 0 are rejected; send routines require IF=0 and bounded polling. */
int pros_apic_encode_icr_init(uint32_t destination_apic_id, uint8_t asserted,
                              uint32_t *icr_high, uint32_t *icr_low);
int pros_apic_encode_icr_startup(uint32_t destination_apic_id,
                                 uint8_t startup_vector,
                                 uint32_t *icr_high, uint32_t *icr_low);
int pros_apic_encode_icr_nmi(uint32_t destination_apic_id,
                             uint32_t *icr_high, uint32_t *icr_low);
int pros_apic_encode_icr_smp_ipi(uint32_t destination_apic_id,
                                 uint32_t *icr_high, uint32_t *icr_low);
/* Send one INIT assert/deassert command or one SIPI. The caller owns the
 * architectural INIT delay and the required second SIPI timing. */
int pros_apic_lapic_send_init(volatile uint32_t *registers,
                              uint32_t destination_apic_id,
                              uint8_t asserted, uint32_t spin_budget);
int pros_apic_lapic_send_startup(volatile uint32_t *registers,
                                 uint32_t destination_apic_id,
                                 uint8_t startup_vector,
                                 uint32_t spin_budget);
/* Directed physical-destination NMI; caller keeps IF clear and owns target state. */
int pros_apic_lapic_send_nmi(volatile uint32_t *registers,
                             uint32_t destination_apic_id,
                             uint32_t spin_budget);
/* Directed fixed-delivery system IPI; IF must be clear. */
int pros_apic_lapic_send_smp_ipi(volatile uint32_t *registers,
                                 uint32_t destination_apic_id,
                                 uint32_t spin_budget);
/* Bounded BSP self-NMI delivery through xAPIC ICR; IF must be clear. */
int pros_apic_lapic_send_nmi_self(volatile uint32_t *registers,
                                  uint32_t spin_budget);
int pros_apic_lapic_timer_configure(volatile uint32_t *registers,
                                    uint8_t vector, uint8_t periodic,
                                    uint8_t divide_encoding,
                                    uint32_t initial_count);
int pros_apic_lapic_timer_set_mask(volatile uint32_t *registers,
                                   uint8_t masked);
int pros_apic_lapic_timer_stop(volatile uint32_t *registers);
uint32_t pros_apic_lapic_timer_current_count(volatile uint32_t *registers);

/* Pure decoder: does not execute RDMSR/WRMSR or touch hardware. */
int pros_apic_decode_base_msr(uint64_t value, uint8_t has_msr,
                              uint8_t has_apic, uint8_t physical_address_bits,
                              struct pros_apic_base_info *out);

/* Validate that firmware's LAPIC and IOAPIC MMIO windows are well-formed
 * and mutually non-overlapping before any device mapping is attempted. */
int pros_apic_validate_madt_topology(const struct pros_acpi_madt_info *madt,
                                     uint8_t physical_address_bits);

#endif
