#include "acpi_root.h"
#include "acpi_memory.h"
#include "acpi_madt.h"
#include "apic.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

struct region {
    uint64_t base;
    uint8_t bytes[256];
    size_t size;
};

struct memory {
    struct region regions[3];
    size_t count;
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4u, (uint32_t)(v >> 32));
}

static void checksum(uint8_t *p, size_t n, size_t offset);

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void make_positive_madt(uint8_t *table, size_t length)
{
    memset(table, 0, length);
    memcpy(table, "APIC", 4u);
    put32(table + 4u, (uint32_t)length);
    put32(table + 36u, 0xFEE00000u);
    put32(table + 40u, 1u);
    /* One enabled legacy xAPIC CPU: processor UID 2, APIC ID 7. */
    table[44] = 0u; table[45] = 8u; table[46] = 2u; table[47] = 7u;
    put32(table + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    /* One IOAPIC at the conventional QEMU address. */
    table[52] = 1u; table[53] = 12u; table[54] = 3u;
    put32(table + 56u, 0xFEC00000u);
    put32(table + 60u, 0u);
    /* IRQ0 -> GSI2, conforming active-high edge-triggered. */
    table[64] = 2u; table[65] = 10u; table[66] = 0u; table[67] = 0u;
    put32(table + 68u, 2u);
    put16(table + 72u, 0u);
    checksum(table, length, 9u);
}

static void checksum(uint8_t *p, size_t n, size_t offset)
{
    uint8_t sum = 0u;
    p[offset] = 0u;
    for (size_t i = 0u; i < n; ++i) sum = (uint8_t)(sum + p[i]);
    p[offset] = (uint8_t)(0u - sum);
}

static int read_phys(void *context, uint64_t physical, size_t length,
                     const uint8_t **mapped)
{
    struct memory *memory = (struct memory *)context;
    for (size_t i = 0u; i < memory->count; ++i) {
        struct region *r = &memory->regions[i];
        if (physical >= r->base && physical - r->base <= r->size &&
            length <= r->size - (size_t)(physical - r->base)) {
            *mapped = r->bytes + (size_t)(physical - r->base);
            return 0;
        }
    }
    return -1;
}

struct admitted_memory {
    struct memory *memory;
    const struct pros_acpi_memory_map *map;
};

static int read_admitted_phys(void *context, uint64_t physical,
                              size_t length, const uint8_t **mapped)
{
    struct admitted_memory *admitted = (struct admitted_memory *)context;
    if (!admitted || !admitted->memory || !admitted->map ||
        !pros_acpi_memory_range_allowed(admitted->map, physical, length))
        return -1;
    return read_phys(admitted->memory, physical, length, mapped);
}

static void init_sdt(uint8_t *p, const char *signature, uint32_t length)
{
    memset(p, 0, 256u);
    memcpy(p, signature, 4u);
    put32(p + 4u, length);
    p[8] = 1u;
    memcpy(p + 10u, "PROSENJIT", 9u);
    checksum(p, length, 9u);
}

static void init_rsdp2(uint8_t *p, uint64_t xsdt)
{
    memset(p, 0, 36u);
    memcpy(p, "RSD PTR ", 8u);
    memcpy(p + 9u, "PROSEN", 6u);
    p[15] = 2u;
    put32(p + 20u, 36u);
    put64(p + 24u, xsdt);
    checksum(p, 20u, 8u);
    checksum(p, 36u, 32u);
}
#define LARGE_XSDT_PHYS 0x1000ULL
#define LARGE_MADT_BASE 0x100000ULL
#define LARGE_PAGE_STRIDE 0x1000ULL
#define LARGE_XSDT_LENGTH (PROS_ACPI_ROOT_HEADER_SIZE + \
                           PROS_ACPI_ROOT_MAX_ENTRIES * 8u)

struct large_memory {
    uint8_t root[LARGE_XSDT_LENGTH];
    uint8_t candidates[PROS_ACPI_ROOT_MAX_ENTRIES][44u];
};

static struct large_memory large_fixture;
static uint32_t large_candidate_header_reads;

static int read_large_phys(void *context, uint64_t physical, size_t length,
                           const uint8_t **mapped)
{
    struct large_memory *memory = (struct large_memory *)context;
    if (!memory || !mapped)
        return -1;

    if (physical >= LARGE_XSDT_PHYS) {
        uint64_t offset = physical - LARGE_XSDT_PHYS;
        if (offset <= sizeof(memory->root) &&
            (uint64_t)length <= sizeof(memory->root) - offset) {
            *mapped = memory->root + (size_t)offset;
            return 0;
        }
    }

    if (physical >= LARGE_MADT_BASE) {
        uint64_t delta = physical - LARGE_MADT_BASE;
        uint64_t index = delta / LARGE_PAGE_STRIDE;
        uint64_t offset = delta % LARGE_PAGE_STRIDE;
        if (index < PROS_ACPI_ROOT_MAX_ENTRIES &&
            offset <= sizeof(memory->candidates[0]) &&
            (uint64_t)length <= sizeof(memory->candidates[0]) - offset) {
            if (length == PROS_ACPI_ROOT_HEADER_SIZE)
                ++large_candidate_header_reads;
            *mapped = memory->candidates[index] + (size_t)offset;
            return 0;
        }
    }
    return -1;
}

static int test_madt_at_last_root_entry(void)
{
    uint8_t rsdp[36];
    struct pros_acpi_root_result result = {0};

    memset(&large_fixture, 0, sizeof(large_fixture));
    large_candidate_header_reads = 0u;
    memcpy(large_fixture.root, "XSDT", 4u);
    put32(large_fixture.root + 4u, LARGE_XSDT_LENGTH);
    large_fixture.root[8] = 1u;
    memcpy(large_fixture.root + 10u, "PROSENJIT", 9u);

    for (uint32_t i = 0u; i < PROS_ACPI_ROOT_MAX_ENTRIES; ++i) {
        uint8_t *candidate = large_fixture.candidates[i];
        uint64_t candidate_phys = LARGE_MADT_BASE +
                                  (uint64_t)i * LARGE_PAGE_STRIDE;
        put64(large_fixture.root + PROS_ACPI_ROOT_HEADER_SIZE +
              (size_t)i * 8u, candidate_phys);
        memcpy(candidate, i + 1u == PROS_ACPI_ROOT_MAX_ENTRIES ?
                         "APIC" : "DSDT", 4u);
        put32(candidate + 4u, 44u);
        candidate[8] = 1u;
        memcpy(candidate + 10u, "PROSENJIT", 9u);
        checksum(candidate, 44u, 9u);
    }
    checksum(large_fixture.root, sizeof(large_fixture.root), 9u);
    init_rsdp2(rsdp, LARGE_XSDT_PHYS);

    CHECK(PROS_ACPI_ROOT_MAX_READER_MAPPINGS >=
          PROS_ACPI_ROOT_MAX_ENTRIES + 3u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_large_phys,
                              &large_fixture, &result) == PROS_ACPI_ROOT_OK);
    CHECK(large_candidate_header_reads == PROS_ACPI_ROOT_MAX_ENTRIES + 1u);
    CHECK(result.root_table_phys == LARGE_XSDT_PHYS);
    CHECK(result.madt_phys == LARGE_MADT_BASE +
          (uint64_t)(PROS_ACPI_ROOT_MAX_ENTRIES - 1u) * LARGE_PAGE_STRIDE);
    CHECK(result.madt_length == 44u && result.used_xsdt == 1u);
    return 0;
}


int main(void)
{
    struct memory memory = {0};
    struct pros_acpi_memory_map admitted_map = {0};
    struct pros_boot_v1_header boot_header = {0};
    struct pros_boot_v1_mmap_entry boot_entries[3] = {
        {0x1000u, 0x1000u, PROSENJIT_BOOT_MEMORY_USABLE, 0u},
        {0x2000u, 0x1000u, PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM, 0u},
        {0x3000u, 0x1000u, PROSENJIT_BOOT_MEMORY_RESERVED, 0u}
    };
    struct pros_boot_v1_view boot_view = {0};
    struct admitted_memory admitted = {0};
    struct pros_acpi_root_result result;
    struct pros_acpi_root_result sentinel;
    uint8_t rsdp[36];

    boot_header.mmap_count = 3u;
    boot_view.header = &boot_header;
    boot_view.mmap = boot_entries;
    CHECK(pros_acpi_memory_map_from_boot_v1(&boot_view, &admitted_map) ==
          PROS_ACPI_MEMORY_OK);
    admitted.memory = &memory;
    admitted.map = &admitted_map;
    CHECK(pros_acpi_memory_range_allowed(&admitted_map, 0x1000u, 44u));
    CHECK(pros_acpi_memory_range_allowed(&admitted_map, 0x2000u, 44u));
    CHECK(!pros_acpi_memory_range_allowed(&admitted_map, 0x3000u, 44u));

    memory.count = 2u;
    memory.regions[0].base = 0x1000u;
    memory.regions[0].size = 44u;
    init_sdt(memory.regions[0].bytes, "XSDT", 44u);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);

    memory.regions[1].base = 0x2000u;
    memory.regions[1].size = 74u;
    make_positive_madt(memory.regions[1].bytes, 74u);
    init_rsdp2(rsdp, 0x1000u);

    memset(&result, 0xA5, sizeof(result));
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.root_table_phys == 0x1000u);
    CHECK(result.madt_phys == 0x2000u);
    CHECK(result.root_table_length == 44u && result.madt_length == 74u);
    CHECK(result.used_xsdt == 1u);

    /*
     * Positive, fully synthetic BSP admission path: an XSDT and MADT reside
     * in explicitly admitted RAM/ACPI-reclaim ranges; the LAPIC MMIO page is
     * disjoint; the APIC-base policy, MADT topology and fake LAPIC identity
     * all agree. This exercises the success path without privileged MMIO.
     */
    {
        struct pros_acpi_madt_info madt;
        struct pros_apic_base_info base;
        struct pros_apic_lapic_info lapic;
        uint32_t fake_lapic_id = 7u << 24;
        uint32_t fake_lapic_version = 0x00050014u;

        CHECK(pros_acpi_madt_parse(memory.regions[1].bytes, 74u, &madt) ==
              PROS_ACPI_MADT_OK);
        CHECK(madt.cpu_count == 1u && madt.cpus[0].apic_id == 7u);
        CHECK(pros_apic_validate_madt_topology(&madt, 36u) ==
              PROS_APIC_OK);
        CHECK(pros_acpi_memory_range_disjoint_from_allowed(
                  &admitted_map, madt.local_apic_address, 0x1000u) ==
              PROS_ACPI_MEMORY_OK);
        CHECK(pros_apic_decode_base_msr(0xFEE00900ULL, 1u, 1u, 36u,
                                        &base) == PROS_APIC_OK);
        CHECK(base.globally_enabled && !base.x2apic_enabled && base.is_bsp);
        CHECK(base.physical_base == madt.local_apic_address);
        CHECK(pros_apic_decode_lapic_registers(fake_lapic_id,
                                                fake_lapic_version,
                                                &lapic) == PROS_APIC_OK);
        CHECK(lapic.apic_id == 7u && lapic.max_lvt_entry == 5u);
        CHECK(lapic.apic_id == madt.cpus[0].apic_id);
    }

    sentinel = result;
    rsdp[8] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_EFORMAT);
    CHECK(memcmp(&result, &sentinel, sizeof(result)) == 0);
    init_rsdp2(rsdp, 0x1000u);

    /* A corrupt root checksum is rejected before its entries are consumed. */
    memory.regions[0].bytes[10] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_ECHECKSUM);
    memory.regions[0].bytes[10] ^= 1u;

    /* A generic E820 type-2 reserved pointer is denied by the admission gate. */
    put64(memory.regions[0].bytes + 36u, 0x3000u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_ERANGE);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);

    /* A present but inaccessible XSDT falls back to a valid RSDT. */
    memory.regions[0].size = 40u;
    init_sdt(memory.regions[0].bytes, "RSDT", 40u);
    put32(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 40u, 9u);
    init_rsdp2(rsdp, 0x3000u);
    put32(rsdp + 16u, 0x1000u);
    checksum(rsdp, 20u, 8u);
    checksum(rsdp, 36u, 32u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.root_table_phys == 0x1000u &&
          result.madt_phys == 0x2000u && result.used_xsdt == 0u);

    /* ACPI revision 0 uses the 32-bit RSDT path. */
    memory.regions[0].size = 40u;
    init_sdt(memory.regions[0].bytes, "RSDT", 40u);
    put32(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 40u, 9u);
    uint8_t rsdp1[20] = {0};
    memcpy(rsdp1, "RSD PTR ", 8u);
    memcpy(rsdp1 + 9u, "PROSEN", 6u);
    put32(rsdp1 + 16u, 0x1000u);
    checksum(rsdp1, sizeof(rsdp1), 8u);
    CHECK(pros_acpi_find_madt(rsdp1, sizeof(rsdp1), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.used_xsdt == 0u && result.madt_phys == 0x2000u);

    /* The callback is the only route to physical memory; null arguments fail. */
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), 0,
                              &memory, &result) == PROS_ACPI_ROOT_EINVAL);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, 0) == PROS_ACPI_ROOT_EINVAL);

    CHECK(test_madt_at_last_root_entry() == 0);

    /* ACPI root/candidate physical pointers are byte-addressed. Verify
     * unaligned firmware table locations are accepted by the bounded reader,
     * then still subjected to signature, length, and checksum validation. */
    memory.regions[0].base = 0x1001u;
    memory.regions[0].size = 44u;
    memory.regions[1].base = 0x2003u;
    memory.regions[1].size = 44u;
    init_sdt(memory.regions[0].bytes, "XSDT", 44u);
    put64(memory.regions[0].bytes + 36u, 0x2003u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    init_sdt(memory.regions[1].bytes, "APIC", 44u);
    init_rsdp2(rsdp, 0x1001u);
    memset(&result, 0, sizeof(result));
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_admitted_phys,
                              &admitted, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.root_table_phys == 0x1001u &&
          result.madt_phys == 0x2003u && result.used_xsdt == 1u);

    puts("ProsenjitOS: ACPI root-table discovery tests passed");
    return 0;
}
