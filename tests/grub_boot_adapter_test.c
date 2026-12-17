#include "grub_boot_adapter.h"

#include <stdio.h>
#include <stdint.h>

#define INFO_CAPACITY 512u
#define MB2_TAG_END 0u
#define MB2_TAG_MODULE 3u
#define MB2_TAG_MMAP 6u
#define MB2_TAG_ACPI_OLD 14u
#define MB2_TAG_ACPI_NEW 15u

static uint8_t info[INFO_CAPACITY] __attribute__((aligned(8)));
static uint8_t storage[PROS_GRUB_BOOT_V1_STORAGE_SIZE] __attribute__((aligned(8)));
static uint8_t rsdp_storage[4096u] __attribute__((aligned(8)));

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

static uint32_t align8(uint32_t value)
{
    return (value + 7u) & ~7u;
}

static uint32_t append_module(uint32_t cursor, uint32_t start,
                              uint32_t end, const char *command)
{
    uint32_t length = 0u;
    while (command[length] != '\0')
        ++length;
    uint32_t size = 16u + length + 1u;
    put32(info + cursor, MB2_TAG_MODULE);
    put32(info + cursor + 4u, size);
    put32(info + cursor + 8u, start);
    put32(info + cursor + 12u, end);
    for (uint32_t i = 0u; i < length; ++i)
        info[cursor + 16u + i] = (uint8_t)command[i];
    info[cursor + 16u + length] = 0u;
    return align8(cursor + size);
}

static uint32_t append_rsdp(uint32_t cursor, uint32_t tag_type,
                            uint32_t revision)
{
    uint32_t payload_size = revision == 0u ? 20u : 36u;
    uint32_t tag_size = 8u + payload_size;
    uint8_t *rsdp = info + cursor + 8u;
    put32(info + cursor, tag_type);
    put32(info + cursor + 4u, tag_size);
    for (uint32_t i = 0u; i < payload_size; ++i)
        rsdp[i] = 0u;
    rsdp[0] = 'R'; rsdp[1] = 'S'; rsdp[2] = 'D'; rsdp[3] = ' ';
    rsdp[4] = 'P'; rsdp[5] = 'T'; rsdp[6] = 'R'; rsdp[7] = ' ';
    rsdp[15] = (uint8_t)revision;
    if (revision != 0u)
        put32(rsdp + 20u, payload_size);
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < 20u; ++i)
        sum = (uint8_t)(sum + rsdp[i]);
    rsdp[8] = (uint8_t)(0u - sum);
    if (revision != 0u) {
        sum = 0u;
        for (uint32_t i = 0u; i < payload_size; ++i)
            sum = (uint8_t)(sum + rsdp[i]);
        rsdp[32] = (uint8_t)(0u - sum);
    }
    return align8(cursor + tag_size);
}

static uint32_t make_info(uint32_t module_count, const char *first_command,
                          uint32_t first_start, uint32_t first_end,
                          const char *second_command,
                          uint32_t second_start, uint32_t second_end)
{
    uint32_t cursor = 8u;
    for (uint32_t i = 0u; i < INFO_CAPACITY; ++i)
        info[i] = 0u;

    /* Two sorted memory-map entries: low reserved memory and available RAM. */
    put32(info + cursor, MB2_TAG_MMAP);
    put32(info + cursor + 4u, 64u);
    put32(info + cursor + 8u, 24u);
    put32(info + cursor + 12u, 0u);
    put64(info + cursor + 16u, 0u);
    put64(info + cursor + 24u, 0x100000u);
    put32(info + cursor + 32u, 2u);
    put32(info + cursor + 36u, 0u);
    put64(info + cursor + 40u, 0x100000u);
    put64(info + cursor + 48u, 0xF00000u);
    put32(info + cursor + 56u, 1u);
    put32(info + cursor + 60u, 0u);
    cursor = align8(cursor + 64u);

    if (module_count > 0u)
        cursor = append_module(cursor, first_start, first_end, first_command);
    if (module_count > 1u)
        cursor = append_module(cursor, second_start, second_end, second_command);

    put32(info + cursor, MB2_TAG_END);
    put32(info + cursor + 4u, 8u);
    cursor += 8u;
    put32(info, cursor);
    put32(info + 4u, 0u);
    return cursor;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

static int build(uint32_t info_size, struct pros_boot_v1_view *view)
{
    return pros_grub_boot_v1_build(info, info_size, 0x900000u,
                                   0x100000u, 0x200000u,
                                   0x180000u, storage, sizeof(storage),
                                    rsdp_storage, sizeof(rsdp_storage),
                                    1ULL << 30, view);
}

int main(void)
{
    struct pros_boot_v1_view view;
    uint32_t size;

    size = make_info(1u, "initramfs", 0x400000u, 0x401000u, "", 0u, 0u);
    CHECK(build(size, &view) == 0);
    CHECK(view.header->magic == PROSENJIT_BOOT_V1_MAGIC);
    CHECK(view.header->modules_count == 1u);
    CHECK(view.modules[0].type == PROSENJIT_BOOT_MODULE_INITRAMFS);
    CHECK(view.modules[0].flags == 0u);
    CHECK(view.modules[0].start == 0x400000u);
    CHECK(view.modules[0].length == 0x1000u);
    CHECK(view.header->mmap_count >= 5u);
    CHECK(view.header->self_phys == 0x180000u);

    /* The kernel/output block and module are all reserved in the new map. */
    {
        uint32_t kernel_reserved = 0u, module_reserved = 0u;
        for (uint32_t i = 0u; i < view.header->mmap_count; ++i) {
            uint64_t start = view.mmap[i].base;
            uint64_t end = start + view.mmap[i].length;
            if (start <= 0x180000u && end >= 0x199800u &&
                view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE)
                kernel_reserved = 1u;
            if (start <= 0x400000u && end >= 0x401000u &&
                view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE)
                module_reserved = 1u;
        }
        CHECK(kernel_reserved && module_reserved);
    }

    /*
     * Firmware maps may label low legacy memory as available. It must still
     * be reserved, and the RSDP copy must be placed above the kernel/lowmem.
     */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        put32(info + 40u, 1u); /* incorrectly advertised low 1 MiB as usable */
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_OLD, 0u);
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(build(tag_end, &view) == 0);
        CHECK(view.header->acpi_rsdp_phys >= 0x200000u);
        CHECK(rsdp_storage[0] == 'R' && rsdp_storage[1] == 'S' &&
              rsdp_storage[2] == 'D' && rsdp_storage[19] == 0u);
        uint32_t lowmem_reserved = 0u;
        for (uint32_t i = 0u; i < view.header->mmap_count; ++i) {
            uint64_t start = view.mmap[i].base;
            uint64_t end = start + view.mmap[i].length;
            if (start == 0u && end >= 0x100000u &&
                view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE)
                lowmem_reserved = 1u;
        }
        CHECK(lowmem_reserved);
    }

    /* Multiboot2 ACPI old/new tags are validated and reserved in the map. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_OLD, 0u);
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(build(tag_end, &view) == 0);
        CHECK(view.header->acpi_rsdp_size == 20u);
        CHECK(view.header->acpi_rsdp_phys == 0x200000u);
        CHECK(rsdp_storage[0] == 'R' && rsdp_storage[1] == 'S' &&
              rsdp_storage[2] == 'D' && rsdp_storage[19] == 0u);
        uint32_t rsdp_reserved = 0u;
        for (uint32_t i = 0u; i < view.header->mmap_count; ++i) {
            uint64_t start = view.mmap[i].base;
            uint64_t end = start + view.mmap[i].length;
            if (start <= view.header->acpi_rsdp_phys &&
                end >= view.header->acpi_rsdp_phys + 20u &&
                view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE)
                rsdp_reserved = 1u;
        }
        CHECK(rsdp_reserved);
    }

    /*
     * Real GRUB layouts can place the Multiboot2 information block inside
     * the kernel's broad reserved span. The RSDP remains readable there and
     * is protected from PMM reuse by the existing kernel reservation.
     */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_OLD, 0u);
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(pros_grub_boot_v1_build(info, tag_end, 0x150000u,
                                      0x100000u, 0x200000u,
                                      0x180000u, storage, sizeof(storage),
                                   rsdp_storage, sizeof(rsdp_storage),
                                   1ULL << 30, &view) == 0);
        CHECK(view.header->acpi_rsdp_phys == 0x200000u);
        CHECK(rsdp_storage[0] == 'R' && rsdp_storage[1] == 'S' &&
              rsdp_storage[2] == 'D' && rsdp_storage[19] == 0u);
        uint32_t covered_by_kernel_reservation = 0u;
        for (uint32_t i = 0u; i < view.header->mmap_count; ++i) {
            uint64_t start = view.mmap[i].base;
            uint64_t end = start + view.mmap[i].length;
            if (start <= view.header->acpi_rsdp_phys &&
                end >= view.header->acpi_rsdp_phys + 20u &&
                view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE)
                covered_by_kernel_reservation = 1u;
        }
        CHECK(covered_by_kernel_reservation);
    }

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_NEW, 2u);
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(build(tag_end, &view) == 0);
        CHECK(view.header->acpi_rsdp_size == 36u);
        CHECK(view.header->acpi_rsdp_phys == 0x200000u);
        CHECK(rsdp_storage[0] == 'R' && rsdp_storage[1] == 'S' &&
              rsdp_storage[2] == 'D' && rsdp_storage[19] == 0u);
    }

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_OLD, 0u);
        info[cursor + 8u + 10u] ^= 1u;
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(build(tag_end, &view) != 0);
    }
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    {
        uint32_t cursor = size - 8u;
        uint32_t tag_end = append_rsdp(cursor, MB2_TAG_ACPI_OLD, 0u);
        tag_end = append_rsdp(tag_end, MB2_TAG_ACPI_NEW, 2u);
        put32(info + tag_end, MB2_TAG_END);
        put32(info + tag_end + 4u, 8u);
        tag_end += 8u;
        put32(info, tag_end);
        CHECK(build(tag_end, &view) != 0);
    }

    /* No module is a valid handoff and preserves the zeroed module fields. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    CHECK(build(size, &view) == 0);
    CHECK(view.header->modules_count == 0u);
    CHECK(view.modules == 0);
    CHECK(view.header->modules_offset == 0u);
    CHECK(view.header->module_entry_size == 0u);

    /* Unknown modules are retained only as optional, non-executable data. */
    size = make_info(1u, "diagnostic-data", 0x500000u, 0x501000u, "", 0u, 0u);
    CHECK(build(size, &view) == 0);
    CHECK(view.modules[0].type == 0u);
    CHECK(view.modules[0].flags == PROSENJIT_BOOT_MODULE_OPTIONAL);

    /* A duplicate initramfs is ambiguous and must be rejected. */
    size = make_info(2u, "initramfs", 0x400000u, 0x401000u,
                     "initramfs", 0x500000u, 0x501000u);
    CHECK(build(size, &view) != 0);

    /* GRUB may place its temporary info block inside the kernel's reserved
       load range. It remains reserved, but must not alias our output buffer. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    CHECK(pros_grub_boot_v1_build(info, size, 0x150000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage),
                                   rsdp_storage, sizeof(rsdp_storage),
                                   1ULL << 30, &view) == 0);
    CHECK(pros_grub_boot_v1_build(info, size, 0x180000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage),
                                   rsdp_storage, sizeof(rsdp_storage),
                                   1ULL << 30, &view) != 0);

    /* A module may not alias the kernel image or the handoff storage. */
    size = make_info(1u, "initramfs", 0x180000u, 0x181000u, "", 0u, 0u);
    CHECK(build(size, &view) != 0);

    /* Malformed module bounds, memory-map records, and tag termination fail. */
    size = make_info(1u, "initramfs", 0x401000u, 0x400000u, "", 0u, 0u);
    CHECK(build(size, &view) != 0);

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    put32(info + 8u + 8u, 8u); /* undersized mmap entry */
    CHECK(build(size, &view) != 0);

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    put32(info + size - 4u, 16u); /* invalid end tag size */
    CHECK(build(size, &view) != 0);

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    put32(info, INFO_CAPACITY + 8u);
    CHECK(build(INFO_CAPACITY, &view) != 0);

    CHECK(pros_grub_boot_v1_build(info, sizeof(info), 0x900000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage) - 8u,
                                   rsdp_storage, sizeof(rsdp_storage),
                                   1ULL << 30, &view) != 0);
    CHECK(pros_grub_boot_v1_build(info, sizeof(info), 0x900000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage),
                                   rsdp_storage, sizeof(rsdp_storage),
                                   (1ULL << 30) - 1u, &view) != 0);

    puts("GRUB Multiboot2 to Boot Protocol v1 adapter tests passed");
    return 0;
}
