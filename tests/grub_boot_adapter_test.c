#include "grub_boot_adapter.h"

#include <stdio.h>
#include <stdint.h>

#define INFO_CAPACITY 512u
#define MB2_TAG_END 0u
#define MB2_TAG_MODULE 3u
#define MB2_TAG_MMAP 6u

static uint8_t info[INFO_CAPACITY] __attribute__((aligned(8)));
static uint8_t storage[PROS_GRUB_BOOT_V1_STORAGE_SIZE] __attribute__((aligned(8)));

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

static uint32_t make_info(uint32_t module_count, const char *first_command,
                          uint32_t first_start, uint32_t first_end,
                          const char *second_command,
                          uint32_t second_start, uint32_t second_end)
{
    uint32_t cursor = 8u;
    for (uint32_t i = 0u; i < INFO_CAPACITY; ++i)
        info[i] = 0u;

    /* Sorted low reserved, usable RAM, ACPI reclaim, and ACPI NVS ranges. */
    put32(info + cursor, MB2_TAG_MMAP);
    put32(info + cursor + 4u, 112u);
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
    put64(info + cursor + 64u, 0x1000000u);
    put64(info + cursor + 72u, 0x10000u);
    put32(info + cursor + 80u, 3u);
    put32(info + cursor + 84u, 0u);
    put64(info + cursor + 88u, 0x1010000u);
    put64(info + cursor + 96u, 0x10000u);
    put32(info + cursor + 104u, 4u);
    put32(info + cursor + 108u, 0u);
    cursor = align8(cursor + 112u);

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

static uint32_t append_framebuffer(uint32_t info_size, uint64_t address,
                                   uint32_t width, uint32_t height,
                                   uint32_t pitch, uint8_t red_position)
{
    uint32_t cursor = info_size - 8u;
    put32(info + cursor, 8u);
    put32(info + cursor + 4u, 38u);
    put64(info + cursor + 8u, address);
    put32(info + cursor + 16u, pitch);
    put32(info + cursor + 20u, width);
    put32(info + cursor + 24u, height);
    info[cursor + 28u] = 32u;
    info[cursor + 29u] = 1u;
    info[cursor + 30u] = 0u;
    info[cursor + 31u] = 0u;
    info[cursor + 32u] = red_position;
    info[cursor + 33u] = 8u;
    info[cursor + 34u] = 8u;
    info[cursor + 35u] = 8u;
    info[cursor + 36u] = red_position == 16u ? 0u : 16u;
    info[cursor + 37u] = 8u;
    put32(info + cursor + 40u, MB2_TAG_END);
    put32(info + cursor + 44u, 8u);
    info_size = cursor + 48u;
    put32(info, info_size);
    return info_size;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

static int build(uint32_t info_size, struct pros_boot_v1_view *view)
{
    return pros_grub_boot_v1_build(info, info_size, 0x900000u,
                                   0x100000u, 0x200000u,
                                   0x180000u, storage, sizeof(storage),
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
    {
        uint32_t acpi_reclaim = 0u, acpi_nvs = 0u;
        for (uint32_t i = 0u; i < view.header->mmap_count; ++i) {
            uint64_t start = view.mmap[i].base;
            uint64_t end = start + view.mmap[i].length;
            if (start <= 0x1000000u && end >= 0x1010000u &&
                view.mmap[i].type == PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM)
                acpi_reclaim = 1u;
            if (start <= 0x1010000u && end >= 0x1020000u &&
                view.mmap[i].type == PROSENJIT_BOOT_MEMORY_ACPI_NVS)
                acpi_nvs = 1u;
        }
        CHECK(acpi_reclaim && acpi_nvs);
    }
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
     * Firmware may omit a physical-map hole even though the loaded kernel
     * spans it. The adapter must synthesize RESERVED coverage for that
     * occupied interval, never expose it as usable or reject its own handoff.
     */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    put64(info + 56u, 0x80000u);   /* usable RAM ends at 1.5 MiB */
    put64(info + 72u, 0x200000u);  /* next firmware range starts at 2 MiB */
    put64(info + 80u, 0xE00000u);
    put32(info + 88u, 1u);         /* next range is usable RAM */
    CHECK(build(size, &view) == 0);
    {
        uint64_t cursor = 0x100000u;
        const uint64_t kernel_end = 0x200000u;
        for (uint32_t i = 0u; i < view.header->mmap_count &&
             cursor < kernel_end; ++i) {
            uint64_t entry_end = view.mmap[i].base + view.mmap[i].length;
            if (entry_end <= cursor)
                continue;
            CHECK(view.mmap[i].base <= cursor);
            CHECK(view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE);
            cursor = entry_end < kernel_end ? entry_end : kernel_end;
        }
        CHECK(cursor == kernel_end);
    }

    /* Zero-length Multiboot2 map entries describe no range and are ignored. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    put64(info + 8u + 16u + 8u, 0u); /* first E820 length */
    CHECK(build(size, &view) == 0);
    CHECK(view.header->mmap_count >= 4u);
    CHECK(view.mmap[0].length != 0u);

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
                                  1ULL << 30, &view) == 0);
    CHECK(pros_grub_boot_v1_build(info, size, 0x180000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage),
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
                                  1ULL << 30, &view) != 0);
    CHECK(pros_grub_boot_v1_build(info, sizeof(info), 0x900000u,
                                  0x100000u, 0x200000u,
                                  0x180000u, storage, sizeof(storage),
                                  (1ULL << 30) - 1u, &view) != 0);


    /* A valid 32-bit BGR framebuffer is handed off and reserved from PMM. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x500000u, 640u, 480u, 2560u, 16u);
    CHECK(build(size, &view) == 0);
    CHECK(view.header->framebuffer_phys == 0x500000u);
    CHECK(view.header->framebuffer_size == 2560u * 480u);
    CHECK(view.header->framebuffer_width == 640u);
    CHECK(view.header->framebuffer_height == 480u);
    CHECK(view.header->framebuffer_pitch == 2560u);
    CHECK(view.header->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888);
    {
        uint64_t fb_end = view.header->framebuffer_phys +
                          view.header->framebuffer_size;
        uint64_t cursor = view.header->framebuffer_phys;
        for (uint32_t i = 0u; i < view.header->mmap_count && cursor < fb_end; ++i) {
            uint64_t entry_end = view.mmap[i].base + view.mmap[i].length;
            if (entry_end <= cursor)
                continue;
            CHECK(view.mmap[i].base <= cursor);
            CHECK(view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE);
            cursor = entry_end < fb_end ? entry_end : fb_end;
        }
        CHECK(cursor == fb_end);
    }

    /* RGB byte ordering is represented separately from BGR ordering. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x20000000u, 800u, 600u, 3200u, 0u);
    CHECK(build(size, &view) == 0);
    CHECK(view.header->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888);

    /* The Multiboot2 framebuffer reserved field is ignored, not interpreted. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x21000000u, 640u, 480u, 2560u, 16u);
    info[size - 48u + 30u] = 0xA5u;
    info[size - 48u + 31u] = 0x5Au;
    CHECK(build(size, &view) == 0);
    CHECK(view.header->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888);

    /* Unsupported optional layouts are ignored without breaking text-mode boot. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x500000u, 640u, 480u, 1920u, 16u);
    info[size - 48u + 28u] = 24u;
    CHECK(build(size, &view) == 0);
    CHECK(view.header->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_NONE);
    CHECK(view.header->framebuffer_phys == 0u);
    CHECK(view.header->framebuffer_size == 0u);
    CHECK(view.header->framebuffer_width == 0u);
    CHECK(view.header->framebuffer_height == 0u);
    CHECK(view.header->framebuffer_pitch == 0u);
    {
        uint64_t cursor = 0x500000u;
        uint64_t fb_end = cursor + 1920u * 480u;
        for (uint32_t i = 0u; i < view.header->mmap_count && cursor < fb_end; ++i) {
            uint64_t entry_end = view.mmap[i].base + view.mmap[i].length;
            if (entry_end <= cursor)
                continue;
            CHECK(view.mmap[i].base <= cursor);
            CHECK(view.mmap[i].type != PROSENJIT_BOOT_MEMORY_USABLE);
            cursor = entry_end < fb_end ? entry_end : fb_end;
        }
        CHECK(cursor == fb_end);
    }

    /* Indexed modes validate their palette count/byte span before fallback. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x22000000u, 640u, 480u, 640u, 16u);
    info[size - 48u + 28u] = 8u;
    info[size - 48u + 29u] = 0u;
    info[size - 48u + 32u] = 1u;
    info[size - 48u + 33u] = 0u;
    CHECK(build(size, &view) == 0);
    CHECK(view.header->framebuffer_format == PROSENJIT_BOOT_FRAMEBUFFER_NONE);

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x22000000u, 640u, 480u, 640u, 16u);
    info[size - 48u + 28u] = 8u;
    info[size - 48u + 29u] = 0u;
    info[size - 48u + 32u] = 2u;
    info[size - 48u + 33u] = 0u;
    CHECK(build(size, &view) != 0);

    /* A direct-RGB tag must contain its complete six-byte channel description. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x22000000u, 640u, 480u, 2560u, 16u);
    put32(info + size - 48u + 4u, 37u);
    CHECK(build(size, &view) != 0);

    /* A supported layout with an undersized pitch is malformed and rejected. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x20000000u, 640u, 480u, 100u, 16u);
    CHECK(build(size, &view) != 0);

    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x20000000u, 640u, 480u, 2560u, 16u);
    size = append_framebuffer(size, 0x21000000u, 640u, 480u, 2560u, 16u);
    CHECK(build(size, &view) != 0);

    /* A framebuffer may not alias kernel or handoff storage. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x180000u, 640u, 480u, 2560u, 16u);
    CHECK(build(size, &view) != 0);

    /* The GRUB info block and a module are also protected from framebuffer aliasing. */
    size = make_info(0u, "", 0u, 0u, "", 0u, 0u);
    size = append_framebuffer(size, 0x900000u, 640u, 480u, 2560u, 16u);
    CHECK(build(size, &view) != 0);

    size = make_info(1u, "initramfs", 0x400000u, 0x401000u, "", 0u, 0u);
    size = append_framebuffer(size, 0x400000u, 640u, 480u, 2560u, 16u);
    CHECK(build(size, &view) != 0);

    puts("GRUB Multiboot2 to Boot Protocol v1 adapter tests passed");
    return 0;
}
