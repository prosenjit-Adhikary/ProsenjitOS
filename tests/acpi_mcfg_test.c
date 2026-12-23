#include "acpi_mcfg.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

#define TEST_TABLE_BYTES (PROS_ACPI_MCFG_FIXED_SIZE + 3u * PROS_ACPI_MCFG_ALLOCATION_SIZE)
#define LARGE_ENTRY_COUNT (PROS_ACPI_MCFG_MAX_ALLOCATIONS + 1u)
#define LARGE_TABLE_BYTES (PROS_ACPI_MCFG_FIXED_SIZE + \
                           LARGE_ENTRY_COUNT * PROS_ACPI_MCFG_ALLOCATION_SIZE)

static uint8_t large_table[LARGE_TABLE_BYTES];

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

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

static void checksum(uint8_t *bytes, size_t length)
{
    uint8_t sum = 0u;
    bytes[9] = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    bytes[9] = (uint8_t)(0u - sum);
}

static void init_table(uint8_t *bytes, size_t length)
{
    memset(bytes, 0, length);
    memcpy(bytes, "MCFG", 4u);
    put32(bytes + 4u, (uint32_t)length);
    bytes[8] = 1u;
    checksum(bytes, length);
}

static void set_allocation(uint8_t *bytes, uint32_t index,
                           uint64_t base, uint16_t segment,
                           uint8_t start_bus, uint8_t end_bus)
{
    uint8_t *entry = bytes + PROS_ACPI_MCFG_FIXED_SIZE +
                     (size_t)index * PROS_ACPI_MCFG_ALLOCATION_SIZE;
    put64(entry, base);
    put16(entry + 8u, segment);
    entry[10] = start_bus;
    entry[11] = end_bus;
    put32(entry + 12u, 0u);
}

int main(void)
{
    uint8_t table[TEST_TABLE_BYTES];
    struct pros_acpi_mcfg_allocation allocations[3];
    struct pros_acpi_mcfg_allocation sentinel[3];
    uint32_t count = 0xFFFFFFFFu;

    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE +
                      2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0x00u, 0x1Fu);
    set_allocation(table, 1u, 0xE0000000ULL, 0u, 0x20u, 0x4Fu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);

    memset(allocations, 0xA5, sizeof(allocations));
    CHECK(pros_acpi_mcfg_parse_table(
        table, PROS_ACPI_MCFG_FIXED_SIZE +
                   2u * PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) == PROS_ACPI_MCFG_OK);
    CHECK(count == 2u);
    CHECK(allocations[0].ecam_base == 0xE0000000ULL);
    CHECK(allocations[0].aperture_start == 0xE0000000ULL);
    CHECK(allocations[0].aperture_size == 0x02000000ULL);
    CHECK(allocations[0].aperture_end == 0xE2000000ULL);
    CHECK(allocations[0].segment_group == 0u);
    CHECK(allocations[0].start_bus == 0x00u &&
          allocations[0].end_bus == 0x1Fu);
    CHECK(allocations[1].aperture_start == 0xE2000000ULL);
    CHECK(allocations[1].aperture_size == 0x03000000ULL);
    CHECK(allocations[1].aperture_end == 0xE5000000ULL);
    CHECK(allocations[1].start_bus == 0x20u &&
          allocations[1].end_bus == 0x4Fu);

    /* Different segments may use distinct, non-overlapping ECAM windows. */
    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE +
                      2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0xFFu);
    set_allocation(table, 1u, 0xF0000000ULL, 1u, 0u, 0xFFu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(
        table, PROS_ACPI_MCFG_FIXED_SIZE +
                   2u * PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) == PROS_ACPI_MCFG_OK);
    CHECK(count == 2u && allocations[1].segment_group == 1u);

    /* Same-segment bus overlap is rejected even with different physical bases. */
    init_table(table, TEST_TABLE_BYTES);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0x3Fu);
    set_allocation(table, 1u, 0xF0000000ULL, 0u, 0x20u, 0x4Fu);
    checksum(table, TEST_TABLE_BYTES);
    memcpy(sentinel, allocations, sizeof(sentinel));
    CHECK(pros_acpi_mcfg_parse_table(table, TEST_TABLE_BYTES,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EOVERLAP);
    CHECK(count == 0u && memcmp(allocations, sentinel, sizeof(sentinel)) == 0);

    /* Physical aperture overlap is rejected across different segments. */
    init_table(table, TEST_TABLE_BYTES);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0x3Fu);
    set_allocation(table, 1u, 0xE2000000ULL, 1u, 0u, 0x3Fu);
    checksum(table, TEST_TABLE_BYTES);
    CHECK(pros_acpi_mcfg_parse_table(table, TEST_TABLE_BYTES,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EOVERLAP);
    CHECK(count == 0u);

    /* Structural header and entry validation. */
    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE +
                      PROS_ACPI_MCFG_ALLOCATION_SIZE);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0xFFu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    table[0] = 'X';
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);
    table[0] = 'M';
    table[8] = 2u;
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EUNSUPPORTED);
    table[8] = 1u;
    table[36] = 1u;
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);
    table[36] = 0u;
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    table[9] ^= 0x80u;
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_ECHECKSUM);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table, 43u, 0x100000000ULL,
        allocations, 3u, &count) == PROS_ACPI_MCFG_EINVAL);
    CHECK(pros_acpi_mcfg_parse_table(table, 44u, 0x100000000ULL,
        allocations, 3u, &count) == PROS_ACPI_MCFG_ERANGE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE - 1u,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_ERANGE);

    /* Entry reserved bytes, bus ordering, zero base, and alignment fail closed. */
    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE +
                      PROS_ACPI_MCFG_ALLOCATION_SIZE);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0xFFu);
    table[PROS_ACPI_MCFG_FIXED_SIZE + 12u] = 1u;
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0x80u, 0x7Fu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);
    set_allocation(table, 0u, 0u, 0u, 0u, 0u);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);
    set_allocation(table, 0u, 0xE0000001ULL, 0u, 0u, 0u);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_EFORMAT);

    /* Physical-width and address arithmetic failures are rejected. */
    set_allocation(table, 0u, 0xF0000000ULL, 0u, 0u, 0xFFu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0xFFFFFFFFULL, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_ERANGE);
    set_allocation(table, 0u, 0xFFFFFFFFFFE00000ULL, 0u, 2u, 2u);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    PROS_ACPI_MCFG_ALLOCATION_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + PROS_ACPI_MCFG_ALLOCATION_SIZE,
        UINT64_MAX, allocations, 3u, &count) ==
        PROS_ACPI_MCFG_ERANGE);

    /* Insufficient output capacity never partially publishes entries. */
    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE +
                      2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);
    set_allocation(table, 0u, 0xE0000000ULL, 0u, 0u, 0x0Fu);
    set_allocation(table, 1u, 0xE1000000ULL, 0u, 0x10u, 0x1Fu);
    checksum(table, PROS_ACPI_MCFG_FIXED_SIZE +
                    2u * PROS_ACPI_MCFG_ALLOCATION_SIZE);
    memset(allocations, 0x5A, sizeof(allocations));
    memcpy(sentinel, allocations, sizeof(sentinel));
    CHECK(pros_acpi_mcfg_parse_table(table,
        PROS_ACPI_MCFG_FIXED_SIZE + 2u * PROS_ACPI_MCFG_ALLOCATION_SIZE,
        0x100000000ULL, allocations, 1u, &count) ==
        PROS_ACPI_MCFG_ENOSPC);
    CHECK(count == 0u && memcmp(allocations, sentinel, sizeof(sentinel)) == 0);

    /* Excessive table allocation counts are bounded before iteration. */
    init_table(large_table, LARGE_TABLE_BYTES);
    for (uint32_t i = 0u; i < LARGE_ENTRY_COUNT; ++i)
        set_allocation(large_table, i,
                       0x10000000ULL + (uint64_t)i * 0x100000ULL,
                       (uint16_t)i, 0u, 0u);
    checksum(large_table, LARGE_TABLE_BYTES);
    CHECK(pros_acpi_mcfg_parse_table(large_table, LARGE_TABLE_BYTES,
        UINT64_MAX, 0, 0u, &count) == PROS_ACPI_MCFG_ENOSPC);
    CHECK(count == 0u);

    /* A valid empty MCFG table is reported as an empty inventory. */
    init_table(table, PROS_ACPI_MCFG_FIXED_SIZE);
    CHECK(pros_acpi_mcfg_parse_table(table, PROS_ACPI_MCFG_FIXED_SIZE,
        0x100000000ULL, 0, 0u, &count) == PROS_ACPI_MCFG_OK);
    CHECK(count == 0u);

    puts("ProsenjitOS: ACPI MCFG parsing tests passed");
    return 0;
}
