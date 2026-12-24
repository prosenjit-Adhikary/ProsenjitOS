#include "acpi_root.h"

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
    struct region regions[4];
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

int main(void)
{
    struct memory memory = {0};
    struct pros_acpi_root_result result;
    struct pros_acpi_root_result sentinel;
    uint8_t rsdp[36];

    memory.count = 2u;
    memory.regions[0].base = 0x1000u;
    memory.regions[0].size = 44u;
    init_sdt(memory.regions[0].bytes, "XSDT", 44u);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);

    memory.regions[1].base = 0x2000u;
    memory.regions[1].size = 44u;
    init_sdt(memory.regions[1].bytes, "APIC", 44u);
    init_rsdp2(rsdp, 0x1000u);

    memset(&result, 0xA5, sizeof(result));
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.root_table_phys == 0x1000u);
    CHECK(result.madt_phys == 0x2000u);
    CHECK(result.root_table_length == 44u && result.madt_length == 44u);
    CHECK(result.used_xsdt == 1u);

    sentinel = result;
    /* A second MADT signature in the root table is ambiguous and rejected. */
    memory.count = 3u;
    memory.regions[0].size = 52u;
    init_sdt(memory.regions[0].bytes, "XSDT", 52u);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    put64(memory.regions[0].bytes + 44u, 0x3000u);
    checksum(memory.regions[0].bytes, 52u, 9u);
    memory.regions[2].base = 0x3000u;
    memory.regions[2].size = 44u;
    init_sdt(memory.regions[2].bytes, "APIC", 44u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_EDUPLICATE);
    CHECK(memcmp(&result, &sentinel, sizeof(result)) == 0);

    memory.count = 2u;
    memory.regions[0].size = 44u;
    init_sdt(memory.regions[0].bytes, "XSDT", 44u);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    rsdp[8] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_EFORMAT);
    CHECK(memcmp(&result, &sentinel, sizeof(result)) == 0);
    init_rsdp2(rsdp, 0x1000u);

    /* Firmware physical pointers are byte addresses; the mapper returns
     * an offset pointer, so an unaligned root or candidate remains safe. */
    memory.regions[0].base = 0x1001u;
    init_rsdp2(rsdp, 0x1001u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    memory.regions[0].base = 0x1000u;
    init_rsdp2(rsdp, 0x1000u);
    put64(memory.regions[0].bytes + 36u, 0x2001u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    memory.regions[1].base = 0x2001u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    memory.regions[1].base = 0x2000u;

    /* A corrupt root checksum is rejected before its entries are consumed. */
    memory.regions[0].bytes[10] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_ECHECKSUM);
    memory.regions[0].bytes[10] ^= 1u;

    /* Root entry pointers outside the platform mapper's approved ranges fail. */
    put64(memory.regions[0].bytes + 36u, 0x9000u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_ERANGE);
    put64(memory.regions[0].bytes + 36u, 0x2000u);
    checksum(memory.regions[0].bytes, 44u, 9u);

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
    CHECK(pros_acpi_find_madt(rsdp1, sizeof(rsdp1), read_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.used_xsdt == 0u && result.madt_phys == 0x2000u);

    /* The callback is the only route to physical memory; null arguments fail. */
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), 0,
                              &memory, &result) == PROS_ACPI_ROOT_EINVAL);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), read_phys,
                              &memory, 0) == PROS_ACPI_ROOT_EINVAL);

    /*
     * MCFG discovery uses the same validated physical-reader contract and
     * returns metadata only; it does not map the table or ECAM aperture.
     */
    {
        struct pros_acpi_mcfg_root_result mcfg_result;
        struct pros_acpi_mcfg_root_result mcfg_sentinel;

        memory.count = 3u;
        memory.regions[0].base = 0x1000u;
        memory.regions[0].size = 52u;
        init_sdt(memory.regions[0].bytes, "XSDT", 52u);
        put64(memory.regions[0].bytes + 36u, 0x2000u);
        put64(memory.regions[0].bytes + 44u, 0x3000u);
        checksum(memory.regions[0].bytes, 52u, 9u);

        memory.regions[1].base = 0x2000u;
        memory.regions[1].size = 44u;
        init_sdt(memory.regions[1].bytes, "APIC", 44u);
        memory.regions[2].base = 0x3000u;
        memory.regions[2].size = 44u;
        init_sdt(memory.regions[2].bytes, "MCFG", 44u);
        init_rsdp2(rsdp, 0x1000u);

        memset(&mcfg_result, 0xA5, sizeof(mcfg_result));
        CHECK(pros_acpi_find_mcfg(rsdp, sizeof(rsdp), read_phys,
                                  &memory, &mcfg_result) == PROS_ACPI_ROOT_OK);
        CHECK(mcfg_result.root_table_phys == 0x1000u);
        CHECK(mcfg_result.mcfg_phys == 0x3000u);
        CHECK(mcfg_result.root_table_length == 52u);
        CHECK(mcfg_result.mcfg_length == 44u);
        CHECK(mcfg_result.used_xsdt == 1u);
        mcfg_sentinel = mcfg_result;

        /* An absent MCFG returns NOTFOUND and preserves caller output. */
        memory.regions[0].size = 44u;
        init_sdt(memory.regions[0].bytes, "XSDT", 44u);
        put64(memory.regions[0].bytes + 36u, 0x2000u);
        checksum(memory.regions[0].bytes, 44u, 9u);
        CHECK(pros_acpi_find_mcfg(rsdp, sizeof(rsdp), read_phys,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_ENOTFOUND);
        CHECK(memcmp(&mcfg_result, &mcfg_sentinel,
                     sizeof(mcfg_result)) == 0);

        /* Two MCFG entries are ambiguous even when both tables are valid. */
        memory.count = 4u;
        memory.regions[0].size = 60u;
        init_sdt(memory.regions[0].bytes, "XSDT", 60u);
        put64(memory.regions[0].bytes + 36u, 0x2000u);
        put64(memory.regions[0].bytes + 44u, 0x3000u);
        put64(memory.regions[0].bytes + 52u, 0x4000u);
        checksum(memory.regions[0].bytes, 60u, 9u);
        memory.regions[3].base = 0x4000u;
        memory.regions[3].size = 44u;
        init_sdt(memory.regions[3].bytes, "MCFG", 44u);
        CHECK(pros_acpi_find_mcfg(rsdp, sizeof(rsdp), read_phys,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_EDUPLICATE);
        CHECK(memcmp(&mcfg_result, &mcfg_sentinel,
                     sizeof(mcfg_result)) == 0);

        /* A checksum failure in the selected MCFG is propagated unchanged. */
        memory.count = 3u;
        memory.regions[0].size = 52u;
        init_sdt(memory.regions[0].bytes, "XSDT", 52u);
        put64(memory.regions[0].bytes + 36u, 0x2000u);
        put64(memory.regions[0].bytes + 44u, 0x3000u);
        checksum(memory.regions[0].bytes, 52u, 9u);
        memory.regions[2].bytes[10] ^= 1u;
        CHECK(pros_acpi_find_mcfg(rsdp, sizeof(rsdp), read_phys,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_ECHECKSUM);
        CHECK(memcmp(&mcfg_result, &mcfg_sentinel,
                     sizeof(mcfg_result)) == 0);

        /* A checksummed ACPI table shorter than the MCFG fixed body is invalid. */
        memory.regions[2].size = 43u;
        init_sdt(memory.regions[2].bytes, "MCFG", 43u);
        CHECK(pros_acpi_find_mcfg(rsdp, sizeof(rsdp), read_phys,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_EFORMAT);
        CHECK(memcmp(&mcfg_result, &mcfg_sentinel,
                     sizeof(mcfg_result)) == 0);

        /* ACPI revision zero resolves the MCFG through a 32-bit RSDT entry. */
        memory.regions[0].size = 40u;
        init_sdt(memory.regions[0].bytes, "RSDT", 40u);
        put32(memory.regions[0].bytes + 36u, 0x3000u);
        checksum(memory.regions[0].bytes, 40u, 9u);
        memory.regions[2].size = 44u;
        init_sdt(memory.regions[2].bytes, "MCFG", 44u);
        uint8_t rsdp0[20] = {0};
        memcpy(rsdp0, "RSD PTR ", 8u);
        memcpy(rsdp0 + 9u, "PROSEN", 6u);
        put32(rsdp0 + 16u, 0x1000u);
        checksum(rsdp0, sizeof(rsdp0), 8u);
        CHECK(pros_acpi_find_mcfg(rsdp0, sizeof(rsdp0), read_phys,
                                  &memory, &mcfg_result) == PROS_ACPI_ROOT_OK);
        CHECK(mcfg_result.root_table_phys == 0x1000u);
        CHECK(mcfg_result.mcfg_phys == 0x3000u);
        CHECK(mcfg_result.used_xsdt == 0u);

        CHECK(pros_acpi_find_mcfg(rsdp0, sizeof(rsdp0), 0,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_EINVAL);
        CHECK(pros_acpi_find_mcfg(rsdp0, sizeof(rsdp0), read_phys,
                                  &memory, 0) == PROS_ACPI_ROOT_EINVAL);
        rsdp0[8] ^= 1u;
        CHECK(pros_acpi_find_mcfg(rsdp0, sizeof(rsdp0), read_phys,
                                  &memory, &mcfg_result) ==
              PROS_ACPI_ROOT_EFORMAT);
    }

    puts("ProsenjitOS: ACPI root-table discovery tests passed");
    return 0;
}
