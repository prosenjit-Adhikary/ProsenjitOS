#include "acpi_ecam.h"

#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

int main(void)
{
    const struct pros_acpi_mcfg_allocation allocations[] = {
        { .base_address = 0xE0000000u, .segment_group = 0u,
          .start_bus = 0u, .end_bus = 63u },
        { .base_address = 0xF0000000u, .segment_group = 1u,
          .start_bus = 0u, .end_bus = 31u }
    };
    struct pros_acpi_mcfg_allocation ambiguous[] = {
        { .base_address = 0xE0000000u, .segment_group = 0u,
          .start_bus = 0u, .end_bus = 63u },
        { .base_address = 0xF0000000u, .segment_group = 0u,
          .start_bus = 32u, .end_bus = 80u }
    };
    uint64_t address = 0x1122334455667788ull;
    const uint64_t sentinel = address;

    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 0u,
          0u, 0u, 0u, &address) == PROS_ACPI_MCFG_OK);
    CHECK(address == 0xE0000000u);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 1u,
          2u, 3u, 0x40u, &address) == PROS_ACPI_MCFG_OK);
    CHECK(address == 0xE0113040u);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 1u, 31u,
          31u, 7u, 4092u, &address) == PROS_ACPI_MCFG_OK);
    CHECK(address == 0xF1FFFFFFCu);

    address = sentinel;
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 2u, 0u,
          0u, 0u, 0u, &address) == PROS_ACPI_MCFG_ENOTFOUND);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 64u,
          0u, 0u, 0u, &address) == PROS_ACPI_MCFG_ENOTFOUND);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 0u,
          32u, 0u, 0u, &address) == PROS_ACPI_MCFG_EFORMAT);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 0u,
          0u, 8u, 0u, &address) == PROS_ACPI_MCFG_EFORMAT);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 0u,
          0u, 0u, 4096u, &address) == PROS_ACPI_MCFG_EFORMAT);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(allocations, 2u, 0u, 0u,
          0u, 0u, 2u, &address) == PROS_ACPI_MCFG_EFORMAT);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(ambiguous, 2u, 0u, 40u,
          0u, 0u, 0u, &address) == PROS_ACPI_MCFG_EDUPLICATE);
    CHECK(address == sentinel);
    CHECK(pros_acpi_ecam_calculate_address(0, 0u, 0u, 0u,
          0u, 0u, 0u, &address) == PROS_ACPI_MCFG_EINVAL);
    CHECK(address == sentinel);
    {
        const struct pros_acpi_mcfg_allocation overflow[] = {
            { .base_address = 0xFFFFFFFFFFF00000ull, .segment_group = 0u,
              .start_bus = 0u, .end_bus = 1u }
        };
        CHECK(pros_acpi_ecam_calculate_address(overflow, 1u, 0u, 0u,
              0u, 0u, 0u, &address) == PROS_ACPI_MCFG_EOVERFLOW);
        CHECK(address == sentinel);
    }

    puts("ACPI ECAM address calculation tests passed.");
    return 0;
}
