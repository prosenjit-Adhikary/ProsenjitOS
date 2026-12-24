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
    CHECK(pros_apic_build_masked_redirection(0x42u, 0xFEu, 1u, 1u,
                                              &redirection) == PROS_APIC_OK);
    CHECK((redirection & 0xFFu) == 0x42u);
    CHECK((redirection & ((1ULL << 13) | (1ULL << 15) |
                          (1ULL << 16))) ==
          ((1ULL << 13) | (1ULL << 15) | (1ULL << 16)));
    CHECK((redirection >> 56) == 0xFEu);
    CHECK(pros_apic_build_masked_redirection(0x20u, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x80u, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(PROS_APIC_VECTOR_TIMER, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    redirection = UINT64_MAX;
    CHECK(pros_apic_build_masked_redirection(PROS_APIC_VECTOR_KEYBOARD, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(redirection == 0u);
    CHECK(pros_apic_build_masked_redirection(PROS_APIC_VECTOR_ERROR, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0x7Fu, 0u, 0u, 0u,
                                              &redirection) == PROS_APIC_EINVAL);
    CHECK(pros_apic_build_masked_redirection(0xDFu, 0u, 0u, 0u,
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
        CHECK(registry.slots[PROS_APIC_VECTOR_SYSCALL].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_TIMER].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_KEYBOARD].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_ERROR].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[PROS_APIC_VECTOR_SPURIOUS].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[0x7Fu].owner == PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(registry.slots[0xDFu].owner == PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(pros_apic_vector_release(&registry, PROS_APIC_VECTOR_TIMER,
                                       PROS_APIC_VECTOR_OWNER_RESERVED) ==
              PROS_APIC_EINVAL);
        CHECK(registry.slots[PROS_APIC_VECTOR_TIMER].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(pros_apic_vector_release(&registry, PROS_APIC_VECTOR_ERROR,
                                       PROS_APIC_VECTOR_OWNER_RESERVED) ==
              PROS_APIC_EINVAL);
        CHECK(registry.slots[PROS_APIC_VECTOR_ERROR].owner ==
              PROS_APIC_VECTOR_OWNER_RESERVED);
        CHECK(pros_apic_vector_allocate(&registry, 1u, &vector) == PROS_APIC_OK);
        CHECK(vector == PROS_APIC_VECTOR_FIRST_EXTERNAL + 2u);
        CHECK(pros_apic_vector_can_route(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_activate(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_register_handler(&registry, vector, 2u) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_register_handler(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_can_route(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_activate(&registry, vector, 1u) == PROS_APIC_OK);
        CHECK(pros_apic_vector_release(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(pros_apic_vector_deactivate(&registry, vector, 1u) == PROS_APIC_OK);
        /* Deactivation only changes software state; it does not prove that
         * the IOAPIC source is masked or that in-flight LAPIC delivery has
         * drained. A handler-registered vector must not be recycled. */
        CHECK(pros_apic_vector_release(&registry, vector, 1u) == PROS_APIC_EBUSY);
        CHECK(registry.slots[vector].owner == 1u);
        CHECK(registry.slots[vector].handler_registered == 1u);
        CHECK(pros_apic_vector_allocate(&registry, 2u, &vector) == PROS_APIC_OK);
        CHECK(vector == PROS_APIC_VECTOR_FIRST_EXTERNAL + 3u);
        CHECK(pros_apic_vector_register_handler(&registry,
              PROS_APIC_VECTOR_SYSCALL, 2u) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_allocate(&registry, 0u, &vector) == PROS_APIC_EINVAL);
        CHECK(pros_apic_vector_allocate(&registry, 0xFFu, &vector) == PROS_APIC_EINVAL);
    }
    /* Exhaustively verify that the registry and IOAPIC route builder share
     * the same allocatable-vector contract across the complete byte namespace. */
    {
        struct pros_apic_vector_registry exhaustive;
        uint32_t allocatable_count = 0u;
        pros_apic_vector_registry_init(&exhaustive);
        for (uint32_t value = 0u; value < 256u; ++value) {
            const uint8_t candidate = (uint8_t)value;
            const int expected_allocatable =
                candidate >= PROS_APIC_VECTOR_DEVICE_FIRST &&
                candidate <= PROS_APIC_VECTOR_DEVICE_LAST &&
                candidate != PROS_APIC_VECTOR_ERROR;
            uint64_t entry = UINT64_MAX;
            const int route_rc = pros_apic_build_masked_redirection(
                candidate, 0u, 0u, 0u, &entry);
            CHECK(exhaustive.slots[value].owner ==
                  (expected_allocatable ? 0u :
                   PROS_APIC_VECTOR_OWNER_RESERVED));
            if (expected_allocatable) {
                ++allocatable_count;
                CHECK(route_rc == PROS_APIC_OK);
                CHECK((entry & 0xFFu) == candidate);
                CHECK((entry & PROS_APIC_IOAPIC_REDIR_MASK) != 0u);
            } else {
                CHECK(route_rc == PROS_APIC_EINVAL);
                CHECK(entry == 0u);
            }
        }
        CHECK(allocatable_count == 60u);

        /* Allocation must visit exactly the allocatable set, then exhaust. */
        for (uint32_t expected = PROS_APIC_VECTOR_DEVICE_FIRST;
             expected <= PROS_APIC_VECTOR_DEVICE_LAST; ++expected) {
            uint8_t allocated = 0u;
            if (expected == PROS_APIC_VECTOR_ERROR)
                continue;
            CHECK(pros_apic_vector_allocate(&exhaustive, 1u, &allocated) ==
                  PROS_APIC_OK);
            CHECK(allocated == (uint8_t)expected);
        }
        {
            uint8_t unchanged = 0xA5u;
            CHECK(pros_apic_vector_allocate(&exhaustive, 2u, &unchanged) ==
                  PROS_APIC_ENOTFOUND);
            CHECK(unchanged == 0xA5u);
        }
    }
    puts("APIC base/topology validation tests passed.");
    return 0;
}
