#include "acpi_fadt.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

#define FADT_MIN_LENGTH 116u
#define FADT_EXT_LENGTH 220u
#define FADT_PM_TMR_BLK 76u
#define FADT_PM_TMR_LEN 91u
#define FADT_FLAGS 112u
#define FADT_X_PM_TMR_BLK 208u

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4u, (uint32_t)(value >> 32));
}

static void checksum(uint8_t *p, size_t length)
{
    uint8_t sum = 0u;
    p[9] = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + p[i]);
    p[9] = (uint8_t)(0u - sum);
}

static void init_fadt(uint8_t *p, uint32_t length)
{
    memset(p, 0, 256u);
    memcpy(p, "FACP", 4u);
    put32(p + 4u, length);
    p[8] = 6u;
    p[FADT_PM_TMR_LEN] = 4u;
    put32(p + FADT_PM_TMR_BLK, 0x408u);
    checksum(p, length);
}

int main(void)
{
    uint8_t fadt[256];
    struct pros_acpi_pm_timer timer;
    struct pros_acpi_pm_timer sentinel;

    init_fadt(fadt, FADT_MIN_LENGTH);
    memset(&timer, 0xA5, sizeof(timer));
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0x408u);
    CHECK(timer.address_space == PROS_ACPI_GAS_SYSTEM_IO);
    CHECK(timer.width_bits == 24u);
    CHECK(timer.counter_mask == 0x00FFFFFFu);
    CHECK(timer.extended_gas == 0u);

    /* TMR_VAL_EXT selects the upper eight counter bits. */
    put32(fadt + FADT_FLAGS, 1u << 8);
    checksum(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.width_bits == 32u && timer.counter_mask == UINT32_MAX);

    /* A valid extended System-I/O GAS takes precedence over legacy PM_TMR_BLK. */
    init_fadt(fadt, FADT_EXT_LENGTH);
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_IO;
    fadt[FADT_X_PM_TMR_BLK + 1u] = 32u;
    fadt[FADT_X_PM_TMR_BLK + 2u] = 0u;
    fadt[FADT_X_PM_TMR_BLK + 3u] = 3u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x420u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0x420u && timer.extended_gas == 1u);

    /* Extended System-Memory GAS is retained for a future mapped-MMIO reader. */
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_MEMORY;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0xFED00000u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0xFED00000u);
    CHECK(timer.address_space == PROS_ACPI_GAS_SYSTEM_MEMORY);

    /* Extended System-Memory GAS is retained for the mapped-MMIO reader. */
    init_fadt(fadt, FADT_EXT_LENGTH);
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_MEMORY;
    fadt[FADT_X_PM_TMR_BLK + 1u] = 32u;
    fadt[FADT_X_PM_TMR_BLK + 3u] = 3u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0xFED00000u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0xFED00000u &&
          timer.address_space == PROS_ACPI_GAS_SYSTEM_MEMORY &&
          timer.extended_gas == 1u);

    /* Extended GAS must describe the complete 32-bit register, no subfield. */
    init_fadt(fadt, FADT_EXT_LENGTH);
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_IO;
    fadt[FADT_X_PM_TMR_BLK + 1u] = 24u;
    fadt[FADT_X_PM_TMR_BLK + 3u] = 3u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x420u);
    checksum(fadt, FADT_EXT_LENGTH);
    sentinel = timer;
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_EFORMAT);
    CHECK(memcmp(&timer, &sentinel, sizeof(timer)) == 0);

    init_fadt(fadt, FADT_EXT_LENGTH);
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_IO;
    fadt[FADT_X_PM_TMR_BLK + 1u] = 32u;
    fadt[FADT_X_PM_TMR_BLK + 2u] = 1u;
    fadt[FADT_X_PM_TMR_BLK + 3u] = 3u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x420u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_EFORMAT);

    for (uint8_t access_size = 1u; access_size <= 4u; ++access_size) {
        if (access_size == 3u) continue;
        init_fadt(fadt, FADT_EXT_LENGTH);
        fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_IO;
        fadt[FADT_X_PM_TMR_BLK + 1u] = 32u;
        fadt[FADT_X_PM_TMR_BLK + 3u] = access_size;
        put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x420u);
        checksum(fadt, FADT_EXT_LENGTH);
        CHECK(pros_acpi_fadt_decode_pm_timer(
            fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_EFORMAT);
    }

    /* Undefined AccessSize remains the architecture default for 32-bit I/O. */
    init_fadt(fadt, FADT_EXT_LENGTH);
    fadt[FADT_X_PM_TMR_BLK] = PROS_ACPI_GAS_SYSTEM_IO;
    fadt[FADT_X_PM_TMR_BLK + 1u] = 32u;
    fadt[FADT_X_PM_TMR_BLK + 3u] = 0u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x420u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0x420u && timer.extended_gas == 1u);

    /* An unsupported extended GAS may fall back to a valid legacy block. */
    fadt[FADT_X_PM_TMR_BLK] = 2u;
    put64(fadt + FADT_X_PM_TMR_BLK + 4u, 0x1234u);
    checksum(fadt, FADT_EXT_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_OK);
    CHECK(timer.address == 0x408u && timer.extended_gas == 0u);

    /* If no usable legacy block exists, unsupported GAS is not guessed. */
    put32(fadt + FADT_PM_TMR_BLK, 0u);
    checksum(fadt, FADT_EXT_LENGTH);
    sentinel = timer;
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_EXT_LENGTH, &timer) == PROS_ACPI_FADT_EUNSUPPORTED);
    CHECK(memcmp(&timer, &sentinel, sizeof(timer)) == 0);

    /* Address-space range and register-block length are validated. */
    init_fadt(fadt, FADT_MIN_LENGTH);
    put32(fadt + FADT_PM_TMR_BLK, 0xFFFDu);
    checksum(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_ERANGE);
    init_fadt(fadt, FADT_MIN_LENGTH);
    fadt[FADT_PM_TMR_LEN] = 2u;
    checksum(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_EFORMAT);

    /* Missing timer, invalid header/length/checksum, and nulls fail closed. */
    init_fadt(fadt, FADT_MIN_LENGTH);
    put32(fadt + FADT_PM_TMR_BLK, 0u);
    fadt[FADT_PM_TMR_LEN] = 0u;
    checksum(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_ENOTFOUND);
    fadt[0] = 'X';
    checksum(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_EFORMAT);
    init_fadt(fadt, FADT_MIN_LENGTH);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH - 1u, &timer) == PROS_ACPI_FADT_EFORMAT);
    fadt[10] ^= 1u;
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_ECHECKSUM);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        0, FADT_MIN_LENGTH, &timer) == PROS_ACPI_FADT_EINVAL);
    CHECK(pros_acpi_fadt_decode_pm_timer(
        fadt, FADT_MIN_LENGTH, 0) == PROS_ACPI_FADT_EINVAL);


    /* Delay conversion rounds up and rejects intervals spanning half a wrap. */
    {
        uint32_t ticks = 0xA5A5A5A5u;
        CHECK(pros_acpi_pm_timer_ticks_for_us(&timer, 0u, &ticks) ==
              PROS_ACPI_FADT_EINVAL);
        CHECK(ticks == 0xA5A5A5A5u);
        CHECK(pros_acpi_pm_timer_ticks_for_us(&timer, 1u, &ticks) ==
              PROS_ACPI_FADT_OK);
        CHECK(ticks == 4u);
        CHECK(pros_acpi_pm_timer_ticks_for_us(&timer, 10u, &ticks) ==
              PROS_ACPI_FADT_OK);
        CHECK(ticks == 36u);
        CHECK(pros_acpi_pm_timer_ticks_for_us(&timer, 700000000u, &ticks) ==
              PROS_ACPI_FADT_ERANGE);

        CHECK(pros_acpi_pm_timer_elapsed(0x00FFFFF0u, 0x00000010u,
              0x00FFFFFFu, &ticks) == PROS_ACPI_FADT_OK);
        CHECK(ticks == 32u);
        CHECK(pros_acpi_pm_timer_elapsed(5u, 9u, UINT32_MAX, &ticks) ==
              PROS_ACPI_FADT_OK && ticks == 4u);
        CHECK(pros_acpi_pm_timer_elapsed(0x01000000u, 0u,
              0x00FFFFFFu, &ticks) == PROS_ACPI_FADT_ERANGE);
        CHECK(pros_acpi_pm_timer_elapsed(0u, 1u, 0x7FFFFFFFu,
              &ticks) == PROS_ACPI_FADT_EFORMAT);
    }

    puts("ProsenjitOS: ACPI FADT PM timer descriptor/timing tests passed");
    return 0;
}
