#include "acpi_fadt.h"

#define ACPI_FADT_MIN_PM_TIMER_SIZE 116u
#define ACPI_FADT_PM_TMR_BLK_OFFSET 76u
#define ACPI_FADT_PM_TMR_LEN_OFFSET 91u
#define ACPI_FADT_FLAGS_OFFSET 112u
#define ACPI_FADT_TMR_VAL_EXT (1u << 8)
#define ACPI_FADT_X_PM_TMR_BLK_OFFSET 208u
#define ACPI_FADT_X_PM_TMR_BLK_SIZE 12u
#define ACPI_FADT_LENGTH_OFFSET 4u
#define ACPI_FADT_CHECKSUM_OFFSET 9u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) |
           ((uint64_t)read_le32(p + 4u) << 32);
}

static int checksum_valid(const uint8_t *bytes, size_t length)
{
    uint8_t sum = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0u;
}

static int address_valid(uint8_t address_space, uint64_t address)
{
    if (address_space == PROS_ACPI_GAS_SYSTEM_IO)
        return address != 0u && address <= 0xFFFCu;
    if (address_space == PROS_ACPI_GAS_SYSTEM_MEMORY)
        return address != 0u && (address & 3u) == 0u &&
               address <= UINT64_MAX - 3u;
    return 0;
}

int pros_acpi_fadt_decode_pm_timer(const void *table, size_t available_bytes,
                                   struct pros_acpi_pm_timer *out)
{
    const uint8_t *bytes = (const uint8_t *)table;
    struct pros_acpi_pm_timer result;
    uint32_t declared;
    uint32_t flags;
    uint32_t legacy_port;
    uint64_t address = 0u;
    uint8_t address_space = PROS_ACPI_GAS_SYSTEM_IO;
    uint8_t use_extended = 0u;
    uint8_t gas_space = 0u;
    uint64_t gas_address = 0u;

    if (!bytes || !out)
        return PROS_ACPI_FADT_EINVAL;
    if (available_bytes < ACPI_FADT_MIN_PM_TIMER_SIZE)
        return PROS_ACPI_FADT_EFORMAT;
    if (bytes[0] != 'F' || bytes[1] != 'A' ||
        bytes[2] != 'C' || bytes[3] != 'P')
        return PROS_ACPI_FADT_EFORMAT;

    declared = read_le32(bytes + ACPI_FADT_LENGTH_OFFSET);
    if (declared < ACPI_FADT_MIN_PM_TIMER_SIZE ||
        declared > available_bytes)
        return PROS_ACPI_FADT_EFORMAT;
    if (!checksum_valid(bytes, declared))
        return PROS_ACPI_FADT_ECHECKSUM;

    if (bytes[ACPI_FADT_PM_TMR_LEN_OFFSET] == 0u)
        return PROS_ACPI_FADT_ENOTFOUND;
    if (bytes[ACPI_FADT_PM_TMR_LEN_OFFSET] != 4u)
        return PROS_ACPI_FADT_EFORMAT;

    legacy_port = read_le32(bytes + ACPI_FADT_PM_TMR_BLK_OFFSET);
    flags = read_le32(bytes + ACPI_FADT_FLAGS_OFFSET);

    if (declared >= ACPI_FADT_X_PM_TMR_BLK_OFFSET +
                    ACPI_FADT_X_PM_TMR_BLK_SIZE) {
        const uint8_t *gas = bytes + ACPI_FADT_X_PM_TMR_BLK_OFFSET;
        gas_space = gas[0];
        gas_address = read_le64(gas + 4u);
        if (gas_address != 0u &&
            (gas_space == PROS_ACPI_GAS_SYSTEM_IO ||
             gas_space == PROS_ACPI_GAS_SYSTEM_MEMORY)) {
            /*
             * PM_TMR is a 32-bit register. Runtime access is a single 32-bit
             * IN/MMIO read, so reject subfields and incompatible access widths.
             * AccessSize 0 is ACPI's undefined/default encoding; 3 is DWORD.
             * A malformed nonzero extended GAS fails closed instead of
             * silently falling back to the legacy block.
             */
            if (gas[1] != 32u || gas[2] != 0u ||
                (gas[3] != 0u && gas[3] != 3u))
                return PROS_ACPI_FADT_EFORMAT;
            address = gas_address;
            address_space = gas_space;
            use_extended = 1u;
        }
    }

    /* ACPI requires X_PM_TMR_BLK to take precedence when it is usable. */
    if (!use_extended) {
        if (legacy_port == 0u)
            return gas_address != 0u ? PROS_ACPI_FADT_EUNSUPPORTED :
                                       PROS_ACPI_FADT_ENOTFOUND;
        address = legacy_port;
        address_space = PROS_ACPI_GAS_SYSTEM_IO;
    }

    if (!address_valid(address_space, address))
        return PROS_ACPI_FADT_ERANGE;

    result.address = address;
    result.address_space = address_space;
    result.width_bits = (flags & ACPI_FADT_TMR_VAL_EXT) != 0u ?
        PROS_ACPI_PM_TIMER_WIDTH_32 : PROS_ACPI_PM_TIMER_WIDTH_24;
    result.counter_mask = result.width_bits == PROS_ACPI_PM_TIMER_WIDTH_32 ?
        UINT32_MAX : 0x00FFFFFFu;
    result.extended_gas = use_extended;
    *out = result;
    return PROS_ACPI_FADT_OK;
}

int pros_acpi_pm_timer_ticks_for_us(const struct pros_acpi_pm_timer *timer,
                                    uint32_t microseconds,
                                    uint32_t *ticks_out)
{
    uint64_t scaled;
    uint64_t ticks;
    uint64_t half_range;

    if (!timer || !ticks_out || microseconds == 0u)
        return PROS_ACPI_FADT_EINVAL;
    if ((timer->width_bits == PROS_ACPI_PM_TIMER_WIDTH_24 &&
         timer->counter_mask != 0x00FFFFFFu) ||
        (timer->width_bits == PROS_ACPI_PM_TIMER_WIDTH_32 &&
         timer->counter_mask != UINT32_MAX) ||
        (timer->width_bits != PROS_ACPI_PM_TIMER_WIDTH_24 &&
         timer->width_bits != PROS_ACPI_PM_TIMER_WIDTH_32))
        return PROS_ACPI_FADT_EFORMAT;

    scaled = (uint64_t)PROS_ACPI_PM_TIMER_HZ * microseconds;
    ticks = (scaled + 999999u) / 1000000u;
    half_range = timer->width_bits == PROS_ACPI_PM_TIMER_WIDTH_24 ?
        0x00800000u : 0x80000000ULL;
    if (ticks == 0u || ticks >= half_range)
        return PROS_ACPI_FADT_ERANGE;
    *ticks_out = (uint32_t)ticks;
    return PROS_ACPI_FADT_OK;
}

int pros_acpi_pm_timer_elapsed(uint32_t start, uint32_t end, uint32_t mask,
                               uint32_t *elapsed_out)
{
    if (!elapsed_out)
        return PROS_ACPI_FADT_EINVAL;
    if (mask != 0x00FFFFFFu && mask != UINT32_MAX)
        return PROS_ACPI_FADT_EFORMAT;
    if ((start & ~mask) != 0u || (end & ~mask) != 0u)
        return PROS_ACPI_FADT_ERANGE;
    *elapsed_out = (end - start) & mask;
    return PROS_ACPI_FADT_OK;
}
