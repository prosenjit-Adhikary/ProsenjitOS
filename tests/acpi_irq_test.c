#include "acpi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "ACPI ISA IRQ test failed: %s\n", message);
        exit(1);
    }
}

int main(void)
{
    struct pros_acpi_madt madt;
    struct pros_acpi_isa_irq_route route;

    memset(&madt, 0, sizeof(madt));
    require(pros_acpi_resolve_isa_irq(&madt, 1u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.gsi == 1u && !route.active_low &&
            !route.level_triggered && !route.overridden,
            "identity-mapped ISA IRQ defaults are incorrect");

    madt.override_count = 1u;
    madt.overrides[0].bus = 0u;
    madt.overrides[0].source = 0u;
    madt.overrides[0].gsi = 2u;
    madt.overrides[0].flags = 0x0Fu;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.gsi == 2u && route.active_low &&
            route.level_triggered && route.overridden,
            "active-low level-triggered override was not decoded");

    madt.overrides[0].flags = 0u;
    madt.overrides[0].gsi = 0u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_OK &&
            route.gsi == 0u && !route.active_low &&
            !route.level_triggered && route.overridden,
            "conforming flags did not use ISA high/edge defaults");

    madt.overrides[0].flags = 0x05u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_OK &&
            !route.active_low && !route.level_triggered,
            "explicit active-high edge flags were decoded incorrectly");

    madt.overrides[0].flags = 0x02u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT && route.gsi == 0u &&
            !route.overridden,
            "reserved polarity encoding was accepted or output not cleared");
    madt.overrides[0].flags = 0x08u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "reserved trigger encoding was accepted");
    madt.overrides[0].flags = 0x10u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "nonzero reserved flags were accepted");

    madt.overrides[0].flags = 0u;
    madt.overrides[0].source = 16u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "out-of-range ISA source was accepted");
    madt.overrides[0].source = 0u;
    madt.overrides[0].bus = 1u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "non-ISA bus override was accepted");

    madt.overrides[0].bus = 0u;
    madt.override_count = 2u;
    madt.overrides[1] = madt.overrides[0];
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EFORMAT,
            "duplicate ISA source overrides were accepted");

    madt.override_count = PROS_ACPI_MAX_OVERRIDES + 1u;
    require(pros_acpi_resolve_isa_irq(&madt, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "oversized override count was accepted");
    madt.override_count = 0u;
    require(pros_acpi_resolve_isa_irq(&madt, 16u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "out-of-range ISA IRQ was accepted");
    require(pros_acpi_resolve_isa_irq(NULL, 0u, &route) ==
                PROS_ACPI_IRQ_EINVAL,
            "null MADT was accepted");
    require(pros_acpi_resolve_isa_irq(&madt, 0u, NULL) ==
                PROS_ACPI_IRQ_EINVAL,
            "null output was accepted");

    puts("ACPI ISA IRQ override tests passed.");
    return 0;
}
