#include "apic.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "apic_base_test:%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    uint64_t redirection = 0u;
    CHECK(pros_apic_build_masked_redirection(0x42u, 2u, 0u, 0u,
                                              &redirection) == PROS_APIC_OK);
    CHECK((redirection & 0xFFu) == 0x42u);
    CHECK((redirection & (1ULL << 16)) != 0u);
    CHECK((redirection >> 56) == 2u);
    CHECK((redirection & ((1ULL << 13) | (1ULL << 15))) == 0u);
    CHECK(pros_apic_build_masked_redirection(0x43u, 0xFEu, 1u, 1u,
                                              &redirection) == PROS_APIC_OK);
    CHECK((redirection & ((1ULL << 13) | (1ULL << 15) |
                          (1ULL << 16))) ==
          ((1ULL << 13) | (1ULL << 15) | (1ULL << 16)));
    CHECK((redirection >> 56) == 0xFEu);
    CHECK(pros_apic_build_masked_redirection(0x20u, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x80u, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x42u, 0u, 2u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x42u, 0u, 0u, 2u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x42u, 0u, 0u, 0u, 0) ==
          PROS_APIC_EINVAL);

    struct pros_apic_lapic_info lapic;
    CHECK(pros_apic_decode_lapic_registers(0x02000000u, 0x00050014u,
                                           &lapic) == PROS_APIC_OK);
    CHECK(lapic.apic_id == 2u && lapic.version == 0x14u &&
          lapic.max_lvt_entry == 5u);
    CHECK(pros_apic_decode_lapic_registers(0x02000001u, 0x00050014u,
                                           &lapic) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_lapic_registers(0x02000000u, 0x00050114u,
                                           &lapic) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_lapic_registers(0x02000000u, 0x00050000u,
                                           &lapic) == PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_decode_lapic_registers(0u, 0u, 0) == PROS_APIC_EINVAL);

    struct pros_apic_base_info info;
    struct pros_acpi_madt_info madt;
    memset(&info, 0xA5, sizeof(info));
    CHECK(pros_apic_decode_base_msr(0xFEE00900ULL, 1u, 1u, 36u, &info) == PROS_APIC_OK);
    CHECK(info.physical_base == 0xFEE00000ULL);
    CHECK(info.globally_enabled == 1u && info.x2apic_enabled == 0u && info.is_bsp == 1u);
    /* IA32_APIC_BASE carries the full architectural physical-address field. */
    CHECK(pros_apic_decode_base_msr(0x0000001000000800ULL, 1u, 1u, 40u,
                                    &info) == PROS_APIC_OK);
    CHECK(info.physical_base == 0x0000001000000000ULL);
    CHECK(pros_apic_decode_base_msr(0x0000001000000800ULL, 1u, 1u, 36u,
                                    &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0xFEE00D00ULL, 1u, 1u, 36u, &info) == PROS_APIC_OK);
    CHECK(info.x2apic_enabled == 1u);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 0u, 1u, 36u, &info) == PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 0u, 36u, &info) == PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 1u, 31u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0xFEE00001ULL, 1u, 1u, 36u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0xFEE00801ULL, 1u, 1u, 36u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0x100FEE00800ULL, 1u, 1u, 36u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0x1000000000ULL, 1u, 1u, 36u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0x100000800ULL, 1u, 1u, 32u, &info) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 1u, 36u, 0) == PROS_APIC_EINVAL);

    /* Read-only LAPIC admission must match MSR, MADT and executing BSP. */
    CHECK(pros_apic_decode_lapic_registers(0x02000000u, 0x00050014u,
                                           &lapic) == PROS_APIC_OK);
    CHECK(pros_apic_decode_base_msr(0xFEE00900ULL, 1u, 1u, 36u,
                                    &info) == PROS_APIC_OK);
    CHECK(pros_apic_validate_lapic_admission(
              &info, 0xFEE00000ULL, 2u, &lapic) == PROS_APIC_OK);
    CHECK(pros_apic_validate_lapic_admission(
              &info, 0u, 2u, &lapic) == PROS_APIC_OK);
    CHECK(pros_apic_validate_lapic_admission(
              &info, 0xFEC00000ULL, 2u, &lapic) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_validate_lapic_admission(
              &info, 0xFEE00000ULL, 3u, &lapic) == PROS_APIC_EFORMAT);
    CHECK(pros_apic_validate_lapic_admission(
              0, 0u, 2u, &lapic) == PROS_APIC_EINVAL);
    CHECK(pros_apic_validate_lapic_admission(
              &info, 0u, 2u, 0) == PROS_APIC_EINVAL);
    {
        struct pros_apic_base_info disabled;
        struct pros_apic_base_info x2;
        struct pros_apic_base_info non_bsp;
        CHECK(pros_apic_decode_base_msr(0xFEE00100ULL, 1u, 1u, 36u,
                                        &disabled) == PROS_APIC_OK);
        CHECK(pros_apic_validate_lapic_admission(
                  &disabled, 0u, 2u, &lapic) == PROS_APIC_EUNSUPPORTED);
        CHECK(pros_apic_decode_base_msr(0xFEE00D00ULL, 1u, 1u, 36u,
                                        &x2) == PROS_APIC_OK);
        CHECK(pros_apic_validate_lapic_admission(
                  &x2, 0u, 2u, &lapic) == PROS_APIC_EUNSUPPORTED);
        CHECK(pros_apic_decode_base_msr(0xFEE00800ULL, 1u, 1u, 36u,
                                        &non_bsp) == PROS_APIC_OK);
        CHECK(pros_apic_validate_lapic_admission(
                  &non_bsp, 0u, 2u, &lapic) == PROS_APIC_EUNSUPPORTED);
    }

    memset(&madt, 0, sizeof(madt));
    madt.local_apic_address = 0xFEE00000ULL;
    madt.ioapic_count = 2u;
    madt.ioapics[0].id = 0u;
    madt.ioapics[0].address = 0xFEC00000u;
    madt.ioapics[0].gsi_base = 0u;
    madt.ioapics[1].id = 1u;
    madt.ioapics[1].address = 0xFEC01000u;
    madt.ioapics[1].gsi_base = 24u;
    madt.iso_count = 1u;
    madt.isos[0].bus = 0u;
    madt.isos[0].source = 1u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_OK);
    madt.ioapics[1].gsi_base = 0u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    madt.ioapics[1].gsi_base = 24u;
    madt.ioapics[1].id = 16u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    madt.ioapics[1].id = 1u;
    madt.ioapics[1].address = 0xFEC00000u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EOVERLAP);
    madt.ioapics[1].address = 0xFEC01000u;
    madt.local_apic_address = 0xFEC00000u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EOVERLAP);
    madt.local_apic_address = 0xFEE00000ULL;
    madt.isos[0].flags = 0x0002u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    madt.isos[0].flags = 0x0008u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    madt.isos[0].flags = 0u;
    madt.isos[0].bus = 1u;
    CHECK(pros_apic_validate_madt_topology(&madt, 36u) == PROS_APIC_EFORMAT);
    {
        struct pros_apic_isa_route route;
        uint32_t pin = 0xFFFFFFFFu;
        memset(&madt, 0, sizeof(madt));
        CHECK(pros_apic_resolve_isa_irq(&madt, 0u, &route) == PROS_APIC_OK);
        CHECK(route.gsi == 0u && route.active_low == 0u &&
              route.level_triggered == 0u);
        madt.iso_count = 1u;
        madt.isos[0].bus = 0u;
        madt.isos[0].source = 1u;
        madt.isos[0].gsi = 9u;
        madt.isos[0].flags = 0x000Fu; /* active-low + level */
        CHECK(pros_apic_resolve_isa_irq(&madt, 1u, &route) == PROS_APIC_OK);
        CHECK(route.gsi == 9u && route.active_low == 1u &&
              route.level_triggered == 1u);
        CHECK(pros_apic_resolve_isa_irq(&madt, 2u, &route) == PROS_APIC_OK);
        CHECK(route.gsi == 2u && route.active_low == 0u &&
              route.level_triggered == 0u);
        /* A later malformed ISO must not be hidden by an earlier match. */
        madt.iso_count = 2u;
        madt.isos[0].flags = 0u;
        madt.isos[1].bus = 0u;
        madt.isos[1].source = 3u;
        madt.isos[1].flags = 0x0002u;
        CHECK(pros_apic_resolve_isa_irq(&madt, 1u, &route) == PROS_APIC_EFORMAT);
        madt.iso_count = 1u;
        madt.isos[0].flags = 0x0002u; /* reserved polarity encoding */
        CHECK(pros_apic_resolve_isa_irq(&madt, 1u, &route) == PROS_APIC_EFORMAT);
        madt.isos[0].flags = 0x0008u | 0x0001u | 0x0010u;
        CHECK(pros_apic_resolve_isa_irq(&madt, 1u, &route) == PROS_APIC_EFORMAT);
        CHECK(pros_apic_resolve_isa_irq(&madt, 16u, &route) == PROS_APIC_EINVAL);

        struct pros_acpi_madt_ioapic io;
        memset(&io, 0, sizeof(io));
        io.gsi_base = 24u;
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 24u, 24u, &pin) == PROS_APIC_OK);
        CHECK(pin == 0u);
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 24u, 47u, &pin) == PROS_APIC_OK);
        CHECK(pin == 23u);
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 24u, 48u, &pin) == PROS_APIC_ENOTFOUND);
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 24u, 23u, &pin) == PROS_APIC_ENOTFOUND);
        io.gsi_base = UINT32_MAX - 3u;
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 8u, UINT32_MAX, &pin) == PROS_APIC_ERANGE);
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 121u, 0u, &pin) == PROS_APIC_EINVAL);
        CHECK(pros_apic_gsi_to_ioapic_pin(&io, 257u, 0u, &pin) == PROS_APIC_EINVAL);
    }
    {
        struct pros_acpi_madt_info ranges;
        uint32_t counts[2] = {24u, 16u};
        memset(&ranges, 0, sizeof(ranges));
        ranges.ioapic_count = 2u;
        ranges.ioapics[0].gsi_base = 0u;
        ranges.ioapics[1].gsi_base = 24u;
        ranges.iso_count = 2u;
        ranges.isos[0].gsi = 2u;
        ranges.isos[1].gsi = 30u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_OK);
        ranges.ioapics[1].gsi_base = 20u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_EOVERLAP);
        ranges.ioapics[1].gsi_base = 24u;
        ranges.isos[1].gsi = 40u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_ENOTFOUND);
        ranges.iso_count = 0u;
        counts[0] = 121u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_EFORMAT);
        counts[0] = 257u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_EFORMAT);
        counts[0] = 8u;
        ranges.ioapics[0].gsi_base = UINT32_MAX - 3u;
        CHECK(pros_apic_validate_ioapic_gsi_ranges(&ranges, counts) == PROS_APIC_ERANGE);
    }
    {
        uint64_t redirection = 0u;
        CHECK(pros_apic_build_masked_redirection(0x42u, 0xFEu, 1u, 1u,
                                                  &redirection) == PROS_APIC_OK);
        CHECK(redirection == (0xFE00000000000000ULL |
                              PROS_APIC_IOAPIC_REDIR_MASK |
                              (1ULL << 15) | (1ULL << 13) | 0x42u));
        CHECK(pros_apic_build_masked_redirection(0x40u, 0u, 0u, 0u,
                                                  &redirection) == PROS_APIC_EINVAL);
        CHECK(pros_apic_build_masked_redirection(0x41u, 0u, 0u, 0u,
                                                  &redirection) == PROS_APIC_EINVAL);
        CHECK(pros_apic_build_masked_redirection(0x80u, 0u, 0u, 0u,
                                                  &redirection) == PROS_APIC_EINVAL);
        CHECK(pros_apic_build_masked_redirection(0x42u, 0u, 2u, 0u,
                                                  &redirection) == PROS_APIC_EINVAL);
        CHECK(pros_apic_build_masked_redirection(0x42u, 0u, 0u, 2u,
                                                  &redirection) == PROS_APIC_EINVAL);
    }
    {
        struct pros_apic_vector_registry registry;
        uint8_t vector = 0u;
        pros_apic_vector_registry_init(&registry);
        CHECK(registry.slots[0x20u].owner == PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[0x28u].owner == PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_LAPIC_TIMER].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_KEYBOARD].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_SYSCALL].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_ERROR].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_SPURIOUS].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(pros_apic_vector_allocate(&registry, 1u, &vector) == PROS_APIC_OK);
        CHECK(vector == 0x42u);
        CHECK(pros_apic_vector_can_route(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_activate(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_register_handler(&registry, vector, 2u) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_register_handler(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_can_route(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_activate(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_release(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_deactivate(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_release(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_allocate(&registry, 2u, &vector) == PROS_APIC_OK);
        CHECK(vector == 0x42u);
        CHECK(pros_apic_vector_register_handler(&registry,
              PROS_APIC_VECTOR_SYSCALL, 2u) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_allocate(&registry, 0u, &vector) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_allocate(&registry, 0xFFu, &vector) == PROS_APIC_EINVAL);
    }
    {
        uint32_t lvt = 0xDEADBEEFu;
        uint32_t count = 0xA5A5A5A5u;

        CHECK(pros_apic_encode_lapic_timer_lvt(0u, 1u, &lvt) == PROS_APIC_OK);
        CHECK(lvt == (PROS_APIC_VECTOR_LAPIC_TIMER | (1u << 16)));
        CHECK(pros_apic_encode_lapic_timer_lvt(1u, 0u, &lvt) == PROS_APIC_OK);
        CHECK(lvt == (PROS_APIC_VECTOR_LAPIC_TIMER | (1u << 17)));
        CHECK(pros_apic_encode_lapic_timer_lvt(1u, 1u, &lvt) == PROS_APIC_OK);
        CHECK(lvt == (PROS_APIC_VECTOR_LAPIC_TIMER | (1u << 17) |
                      (1u << 16)));
        CHECK(pros_apic_encode_lapic_timer_lvt(2u, 0u, &lvt) ==
              PROS_APIC_EINVAL);
        CHECK(pros_apic_encode_lapic_timer_lvt(0u, 2u, &lvt) ==
              PROS_APIC_EINVAL);
        CHECK(pros_apic_encode_lapic_timer_lvt(0u, 0u, 0) ==
              PROS_APIC_EINVAL);

        CHECK(pros_apic_calculate_lapic_timer_count(
                  240000u, 1000u, 1000000u, 100u, &count) == PROS_APIC_OK);
        CHECK(count == 2400000u);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  1u, 1u, 1000u, 1000u, &count) == PROS_APIC_OK);
        CHECK(count == 1u);
        count = 0xA5A5A5A5u;
        CHECK(pros_apic_calculate_lapic_timer_count(
                  UINT32_MAX, 1u, 10000000u, 1u, &count) ==
              PROS_APIC_ERANGE);
        CHECK(count == 0xA5A5A5A5u);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  0u, 1u, 1000000u, 100u, &count) == PROS_APIC_EINVAL);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  1u, 0u, 1000000u, 100u, &count) == PROS_APIC_EINVAL);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  1u, 1u, 10000001u, 100u, &count) == PROS_APIC_EINVAL);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  1u, 1u, 1000000u, 1000001u, &count) == PROS_APIC_EINVAL);
        CHECK(pros_apic_calculate_lapic_timer_count(
                  1u, 1u, 1000000u, 100u, 0) == PROS_APIC_EINVAL);
    }
    puts("APIC base/topology and LAPIC timer policy tests passed.");
    return 0;
}
