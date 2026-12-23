#include "acpi_runtime.h"

#include <stdio.h>
#include <string.h>

static unsigned failures;

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
    ++failures; \
} } while (0)

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4u, (uint32_t)(v >> 32));
}

static void checksum(uint8_t *p, size_t size, size_t offset)
{
    uint8_t sum = 0u;
    p[offset] = 0u;
    for (size_t i = 0u; i < size; ++i)
        sum = (uint8_t)(sum + p[i]);
    p[offset] = (uint8_t)(0u - sum);
}

static void init_sdt(uint8_t *p, const char signature[4], uint32_t length)
{
    memset(p, 0, length);
    memcpy(p, signature, 4u);
    put32(p + 4u, length);
    p[8] = 1u;
    memcpy(p + 10u, "PROSENJIT", 9u);
}

struct physical_memory {
    uint64_t base;
    uint8_t bytes[0x4000];
    size_t size;
    uint64_t reserved_start;
    uint64_t reserved_end;
    int allow_reads;
};

static int read_physical(void *context, uint64_t physical, size_t length,
                         const uint8_t **mapped)
{
    struct physical_memory *memory = (struct physical_memory *)context;
    if (!memory || !mapped || !memory->allow_reads ||
        physical < memory->base ||
        physical > UINT64_MAX - length ||
        physical + length > memory->base + memory->size ||
        physical < memory->reserved_start ||
        physical + length > memory->reserved_end)
        return -1;
    *mapped = memory->bytes + (size_t)(physical - memory->base);
    return 0;
}

static void make_acpi_fixture(uint8_t rsdp[20], struct physical_memory *memory)
{
    uint8_t *rsdt = memory->bytes + (0x1000u - memory->base);
    uint8_t *madt = memory->bytes + (0x2000u - memory->base);

    memset(rsdp, 0, 20u);
    memcpy(rsdp, "RSD PTR ", 8u);
    memcpy(rsdp + 9u, "PROSEN", 6u);
    rsdp[15] = 0u;
    put32(rsdp + 16u, 0x1000u);
    checksum(rsdp, 20u, 8u);

    init_sdt(rsdt, "RSDT", 40u);
    put32(rsdt + 36u, 0x2000u);
    checksum(rsdt, 40u, 9u);

    init_sdt(madt, "APIC", 64u);
    put32(madt + 36u, 0xFEE00000u);
    put32(madt + 40u, 1u);
    madt[44] = 0u; madt[45] = 8u; madt[46] = 0u; madt[47] = 0u;
    put32(madt + 48u, PROS_ACPI_MADT_CPU_ENABLED);
    madt[52] = 1u; madt[53] = 12u; madt[54] = 0u; madt[55] = 0u;
    put32(madt + 56u, 0xFEC00000u);
    put32(madt + 60u, 0u);
    checksum(madt, 64u, 9u);
}

static void test_discovery(void)
{
    uint8_t rsdp[20];
    struct physical_memory memory;
    struct pros_acpi_runtime_result result;
    struct pros_acpi_runtime_result sentinel;

    memset(&memory, 0, sizeof(memory));
    memory.base = 0x1000u;
    memory.size = sizeof(memory.bytes);
    memory.reserved_start = 0x1000u;
    memory.reserved_end = 0x5000u;
    memory.allow_reads = 1;
    make_acpi_fixture(rsdp, &memory);

    memset(&result, 0xA5, sizeof(result));
    CHECK(pros_acpi_discover_from_rsdp(rsdp, sizeof(rsdp), read_physical,
                                       &memory, &result) == PROS_ACPI_RUNTIME_OK);
    CHECK(result.root.used_xsdt == 0u);
    CHECK(result.root.madt_phys == 0x2000u);
    CHECK(result.madt.cpu_count == 1u);
    CHECK(result.madt.cpus[0].apic_id == 0u);
    CHECK(result.madt.ioapic_count == 1u);
    CHECK(result.madt.ioapics[0].address == 0xFEC00000u);

    sentinel = result;
    memory.allow_reads = 0;
    CHECK(pros_acpi_discover_from_rsdp(rsdp, sizeof(rsdp), read_physical,
                                       &memory, &result) == PROS_ACPI_RUNTIME_EROOT);
    CHECK(memcmp(&result, &sentinel, sizeof(result)) == 0);
}

static void test_boot_v1_reserved_ranges(void)
{
    struct pros_boot_v1_header header;
    struct pros_boot_v1_mmap_entry entries[3];
    struct pros_boot_v1_view view;

    memset(&header, 0, sizeof(header));
    memset(entries, 0, sizeof(entries));
    header.mmap_count = 3u;
    entries[0].base = 0x1000u;
    entries[0].length = 0x1000u;
    entries[0].type = 2u;
    entries[1].base = 0x2000u;
    entries[1].length = 0x1000u;
    entries[1].type = PROSENJIT_BOOT_MEMORY_USABLE;
    entries[2].base = 0x3000u;
    entries[2].length = 0x1000u;
    entries[2].type = 2u;
    memset(&view, 0, sizeof(view));
    view.header = &header;
    view.mmap = entries;

    CHECK(pros_acpi_boot_v1_range_reserved(&view, 0x1100u, 0x100u) == 1);
    CHECK(pros_acpi_boot_v1_range_reserved(&view, 0x2100u, 0x100u) == 0);
    CHECK(pros_acpi_boot_v1_range_reserved(&view, 0x1F00u, 0x200u) == 0);
    CHECK(pros_acpi_boot_v1_range_reserved(&view, 0x3F00u, 0x200u) == 0);
    entries[2].base = 0x2F00u;
    CHECK(pros_acpi_boot_v1_range_reserved(&view, 0x1100u, 0x100u) == 0);
}

static size_t make_mb2_mmap(uint8_t *info, uint32_t second_type)
{
    const uint32_t mmap_tag_size = 16u + 3u * 24u;
    const uint32_t total_size = 8u + mmap_tag_size + 8u;
    uint8_t *tag = info + 8u;
    uint8_t *entry = tag + 16u;

    memset(info, 0, total_size);
    put32(info, total_size);
    put32(tag, 6u);
    put32(tag + 4u, mmap_tag_size);
    put32(tag + 8u, 24u);
    put32(tag + 12u, 0u);

    put64(entry, 0x1000u); put64(entry + 8u, 0x1000u); put32(entry + 16u, 2u);
    entry += 24u;
    put64(entry, 0x2000u); put64(entry + 8u, 0x1000u); put32(entry + 16u, second_type);
    entry += 24u;
    put64(entry, 0x3000u); put64(entry + 8u, 0x1000u); put32(entry + 16u, 2u);

    put32(info + 8u + mmap_tag_size, 0u);
    put32(info + 12u + mmap_tag_size, 8u);
    return total_size;
}

static void test_multiboot2_reserved_ranges(void)
{
    uint8_t info[128];
    size_t size = make_mb2_mmap(info, 1u);
    CHECK(pros_acpi_multiboot2_range_reserved(info, size, 0x1100u, 0x100u) == 1);
    CHECK(pros_acpi_multiboot2_range_reserved(info, size, 0x2100u, 0x100u) == 0);
    CHECK(pros_acpi_multiboot2_range_reserved(info, size, 0x1F00u, 0x200u) == 0);
    CHECK(pros_acpi_multiboot2_range_reserved(info, size, 0x3F00u, 0x200u) == 0);
    CHECK(pros_acpi_multiboot2_range_reserved(info, size - 1u, 0x1100u, 0x100u) == 0);
    /* A second memory-map tag is ambiguous and rejected. */
    put32(info, 120u);
    put32(info + 96u, 6u);
    put32(info + 100u, 16u);
    put32(info + 104u, 24u);
    put32(info + 108u, 0u);
    put32(info + 112u, 0u);
    put32(info + 116u, 8u);
    CHECK(pros_acpi_multiboot2_range_reserved(info, 120u, 0x1100u, 0x100u) == 0);
}

int main(void)
{
    test_discovery();
    test_boot_v1_reserved_ranges();
    test_multiboot2_reserved_ranges();
    if (failures != 0u)
        return 1;
    puts("ACPI runtime discovery and reserved physical-range tests passed.");
    return 0;
}
