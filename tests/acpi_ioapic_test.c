#include "acpi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "ACPI IOAPIC GSI test failed: %s\n", message);
        exit(1);
    }
}

static void reset(struct pros_acpi_madt *madt)
{
    memset(madt, 0, sizeof(*madt));
    madt->ioapic_count = 2u;
    madt->ioapics[0].id = 2u;
    madt->ioapics[0].address = 0xFEC00000u;
    madt->ioapics[0].gsi_base = 0u;
    madt->ioapics[1].id = 3u;
    madt->ioapics[1].address = 0xFEC01000u;
    madt->ioapics[1].gsi_base = 24u;
}

int main(void)
{
    struct pros_acpi_madt madt;
    struct pros_acpi_gsi_route route;
    uint8_t max_entries[2] = {23u, 23u};
    uint8_t decoded = 0xFFu;

    require(pros_acpi_ioapic_decode_version(0x00170011u, &decoded) ==
                PROS_ACPI_IOAPIC_OK && decoded == 23u,
            "valid IOAPICVER max-entry field did not decode");
    decoded = 0xFFu;
    require(pros_acpi_ioapic_decode_version(0x00000011u, &decoded) ==
                PROS_ACPI_IOAPIC_OK && decoded == 0u,
            "single-entry IOAPICVER field did not decode");
    decoded = 0xFFu;
    require(pros_acpi_ioapic_decode_version(0x01000011u, &decoded) ==
                PROS_ACPI_IOAPIC_EFORMAT && decoded == 0u,
            "reserved high IOAPICVER bits were accepted");
    decoded = 0xFFu;
    require(pros_acpi_ioapic_decode_version(0x00000111u, &decoded) ==
                PROS_ACPI_IOAPIC_EFORMAT && decoded == 0u,
            "reserved middle IOAPICVER bits were accepted");
    require(pros_acpi_ioapic_decode_version(0x00170011u, NULL) ==
                PROS_ACPI_IOAPIC_EINVAL,
            "null IOAPICVER decode output was accepted");


    {
        uint64_t entry = UINT64_MAX;
        require(pros_acpi_ioapic_build_redirection(0x42u, 2u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_OK &&
                entry == 0x0200000000010042ULL,
                "masked edge/high redirection encoding is incorrect");
        require(pros_acpi_ioapic_build_redirection(0x51u, 0xA5u, 1u, 1u,
                    0u, &entry) == PROS_ACPI_IOAPIC_OK &&
                entry == 0xA50000000000A051ULL,
                "level/low redirection encoding is incorrect");
        entry = UINT64_MAX;
        require(pros_acpi_ioapic_build_redirection(31u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "exception vector accepted or output not cleared");
        require(pros_acpi_ioapic_build_redirection(0x20u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "legacy PIC vector accepted");
        require(pros_acpi_ioapic_build_redirection(0x2Fu, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "legacy PIC slave vector accepted");
        require(pros_acpi_ioapic_build_redirection(0x80u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "CPL3 syscall vector accepted for an external interrupt");
        require(pros_acpi_ioapic_build_redirection(0x40u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "local APIC timer vector accepted for an IOAPIC route");
        require(pros_acpi_ioapic_build_redirection(0x41u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "local APIC keyboard vector accepted for an IOAPIC route");
        require(pros_acpi_ioapic_build_redirection(0x4Fu, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT && entry == 0u,
                "local APIC error vector accepted for an IOAPIC route");
        require(pros_acpi_ioapic_build_redirection(255u, 0u, 0u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT,
                "reserved vector 255 accepted");
        require(pros_acpi_ioapic_build_redirection(0x40u, 0u, 2u, 0u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT,
                "invalid polarity value accepted");
        require(pros_acpi_ioapic_build_redirection(0x40u, 0u, 0u, 2u,
                    1u, &entry) == PROS_ACPI_IOAPIC_EFORMAT,
                "invalid trigger value accepted");
        require(pros_acpi_ioapic_build_redirection(0x40u, 0u, 0u, 0u,
                    2u, &entry) == PROS_ACPI_IOAPIC_EFORMAT,
                "invalid mask value accepted");
        require(pros_acpi_ioapic_build_redirection(0x40u, 0u, 0u, 0u,
                    1u, NULL) == PROS_ACPI_IOAPIC_EINVAL,
                "null redirection output accepted");
    }

    reset(&madt);
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.ioapic_index == 0u && route.pin == 0u,
            "first GSI of first IOAPIC did not resolve");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 23u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.ioapic_index == 0u && route.pin == 23u,
            "last GSI of first IOAPIC did not resolve");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 24u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.ioapic_index == 1u && route.pin == 0u,
            "first GSI of second IOAPIC did not resolve");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 47u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.ioapic_index == 1u && route.pin == 23u,
            "last GSI of second IOAPIC did not resolve");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 48u, &route) ==
                PROS_ACPI_GSI_ENOTFOUND,
            "GSI outside all IOAPIC ranges was accepted");

    max_entries[0] = 255u;
    max_entries[1] = 23u;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 24u, &route) ==
                PROS_ACPI_IRQ_EFORMAT && route.gsi == 0u,
            "overlapping IOAPIC GSI ranges were accepted");
    max_entries[0] = 23u;
    madt.ioapics[1].gsi_base = UINT32_MAX - 10u;
    max_entries[1] = 11u;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "GSI range overflow was accepted");

    reset(&madt);
    max_entries[0] = 0u;
    max_entries[1] = 0u;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_OK && route.pin == 0u,
            "single-entry IOAPIC range was rejected");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 1u, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL && route.gsi == 0u,
            "mismatched hardware entry count was accepted");

    madt.ioapics[1].id = madt.ioapics[0].id;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "duplicate IOAPIC ID was accepted");
    reset(&madt);
    madt.ioapics[1].address = madt.ioapics[0].address;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "duplicate IOAPIC MMIO address was accepted");
    reset(&madt);
    madt.ioapics[1].address |= 1u;
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "unaligned IOAPIC MMIO address was accepted");

    reset(&madt);
    require(pros_acpi_resolve_gsi(&madt, NULL, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "null redirection metadata was accepted");
    require(pros_acpi_resolve_gsi(NULL, max_entries, 2u, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "null MADT was accepted");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 2u, 0u, NULL) ==
                PROS_ACPI_IRQ_EINVAL,
            "null output was accepted");
    require(pros_acpi_resolve_gsi(&madt, max_entries, 9u, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "mismatched IOAPIC count was accepted");

    puts("ACPI IOAPIC GSI range tests passed.");
    return 0;
}
