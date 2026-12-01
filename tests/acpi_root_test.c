#include "acpi_root.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

struct region {
    uint64_t base;
    uint8_t bytes[512];
    size_t size;
};

struct memory {
    struct region regions[3];
    size_t count;
    size_t map_count;
    size_t unmap_count;
    size_t active;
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

static int map_phys(void *context, uint64_t physical, size_t length,
                     struct pros_acpi_phys_mapping *mapping)
{
    struct memory *memory = (struct memory *)context;
    if (!mapping) return -1;
    mapping->bytes = 0;
    mapping->token = 0u;
    for (size_t i = 0u; i < memory->count; ++i) {
        struct region *r = &memory->regions[i];
        if (physical >= r->base && physical - r->base <= r->size &&
            length <= r->size - (size_t)(physical - r->base)) {
            mapping->bytes = r->bytes + (size_t)(physical - r->base);
            mapping->token = i + 1u;
            ++memory->map_count;
            ++memory->active;
            return 0;
        }
    }
    return -1;
}

static void unmap_phys(void *context,
                       struct pros_acpi_phys_mapping *mapping,
                       size_t length)
{
    struct memory *memory = (struct memory *)context;
    (void)length;
    if (!mapping) return;
    if (mapping->token != 0u) {
        if (memory->active != 0u) --memory->active;
        ++memory->unmap_count;
    }
    mapping->bytes = 0;
    mapping->token = 0u;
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
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.root_table_phys == 0x1000u);
    CHECK(result.madt_phys == 0x2000u);
    CHECK(result.root_table_length == 44u && result.madt_length == 44u);
    CHECK(result.used_xsdt == 1u);

    sentinel = result;

    /* Non-MADT candidates are unmapped before the scan continues. */
    init_sdt(memory.regions[1].bytes, "FACP", 44u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_ENOTFOUND);
    CHECK(memory.active == 0u &&
          memory.map_count == memory.unmap_count);
    init_sdt(memory.regions[1].bytes, "APIC", 44u);

    rsdp[8] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_EFORMAT);
    CHECK(memcmp(&result, &sentinel, sizeof(result)) == 0);
    init_rsdp2(rsdp, 0x1000u);

    /* A corrupt root checksum is rejected before its entries are consumed. */
    memory.regions[0].bytes[10] ^= 1u;
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_ECHECKSUM);
    memory.regions[0].bytes[10] ^= 1u;

    /* Root entry pointers outside the platform mapper's approved ranges fail. */
    put64(memory.regions[0].bytes + 36u, 0x9000u);
    checksum(memory.regions[0].bytes, 44u, 9u);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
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
    CHECK(pros_acpi_find_madt(rsdp1, sizeof(rsdp1), map_phys, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_OK);
    CHECK(result.used_xsdt == 0u && result.madt_phys == 0x2000u);

    /* Firmware table objects are byte-packed: unaligned RSDT and MADT
     * physical addresses must be parsed bytewise rather than rejected. */
    {
        uint8_t rsdp_unaligned[20] = {0};
        memory.regions[0].size = 41u;
        init_sdt(memory.regions[0].bytes + 1u, "RSDT", 40u);
        put32(memory.regions[0].bytes + 1u + 36u, 0x2003u);
        checksum(memory.regions[0].bytes + 1u, 40u, 9u);
        memory.regions[1].size = 47u;
        init_sdt(memory.regions[1].bytes + 3u, "APIC", 44u);
        memcpy(rsdp_unaligned, "RSD PTR ", 8u);
        memcpy(rsdp_unaligned + 9u, "PROSEN", 6u);
        put32(rsdp_unaligned + 16u, 0x1001u);
        checksum(rsdp_unaligned, sizeof(rsdp_unaligned), 8u);
        CHECK(pros_acpi_find_madt(rsdp_unaligned, sizeof(rsdp_unaligned),
                                  map_phys, unmap_phys, &memory, &result) ==
              PROS_ACPI_ROOT_OK);
        CHECK(result.root_table_phys == 0x1001u);
        CHECK(result.madt_phys == 0x2003u);
    }

    /* The callback is the only route to physical memory; null arguments fail. */
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), 0, unmap_phys,
                              &memory, &result) == PROS_ACPI_ROOT_EINVAL);
    CHECK(pros_acpi_find_madt(rsdp, sizeof(rsdp), map_phys, unmap_phys,
                              &memory, 0) == PROS_ACPI_ROOT_EINVAL);

    CHECK(memory.active == 0u);
    CHECK(memory.map_count == memory.unmap_count);

    puts("ProsenjitOS: ACPI root-table discovery tests passed");
    return 0;
}
