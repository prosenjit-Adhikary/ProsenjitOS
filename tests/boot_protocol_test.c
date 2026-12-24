#include "abi/boot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t block[256] __attribute__((aligned(8)));

static void set_checksum(uint8_t *bytes, size_t length, size_t checksum_offset)
{
    uint8_t sum = 0u;
    bytes[checksum_offset] = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    bytes[checksum_offset] = (uint8_t)(0u - sum);
}


static void set_edd3_path_checksum(struct pros_boot_v1_bios_edd_path_locator *locator)
{
    uint8_t *path = (uint8_t *)locator + offsetof(struct pros_boot_v1_bios_edd_path_locator, path_signature);
    uint8_t sum = 0u;
    locator->path_checksum = 0u;
    for (size_t i = 0u; i < PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH; ++i)
        sum = (uint8_t)(sum + path[i]);
    locator->path_checksum = (uint8_t)(0u - sum);
}

static void make_valid_edd3_path(struct pros_boot_v1_bios_edd_path_locator *locator)
{
    memset(locator, 0, sizeof(*locator));
    locator->magic = PROSENJIT_BOOT_BIOS_EDD_PATH_MAGIC;
    locator->size = sizeof(*locator);
    locator->version = 1u;
    locator->source = PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD;
    locator->bios_drive = 0x80u;
    locator->edd_version = 0x30u;
    locator->bytes_per_sector = 512u;
    locator->edd_features = 0x0005u;
    locator->total_sectors = 1024u;
    locator->path_signature = PROSENJIT_BOOT_BIOS_EDD_PATH_SIGNATURE;
    locator->path_length = PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH;
    memcpy(locator->host_bus, "PCI", 4u);
    memcpy(locator->interface_type, "ATA", 4u);
    locator->interface_path[0] = 0u;
    locator->interface_path[1] = 31u;
    locator->interface_path[2] = 7u;
    locator->device_path[0] = 1u; /* ATA slave */
    set_edd3_path_checksum(locator);
}

static void make_rsdp_v0(uint8_t rsdp[20])
{
    memset(rsdp, 0, 20u);
    memcpy(rsdp, "RSD PTR ", 8u);
    rsdp[15] = 0u;
    set_checksum(rsdp, 20u, 8u);
}

static void make_rsdp_v2(uint8_t *rsdp, size_t length)
{
    memset(rsdp, 0, length);
    memcpy(rsdp, "RSD PTR ", 8u);
    rsdp[15] = 2u;
    rsdp[20] = (uint8_t)length;
    rsdp[21] = (uint8_t)(length >> 8);
    rsdp[22] = (uint8_t)(length >> 16);
    rsdp[23] = (uint8_t)(length >> 24);
    set_checksum(rsdp, 20u, 8u);
    set_checksum(rsdp, length, 32u);
}

static void make_valid(void)
{
    struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
    struct pros_boot_v1_mmap_entry *m;
    memset(block, 0, sizeof(block));
    h->magic = PROSENJIT_BOOT_V1_MAGIC;
    h->version = PROSENJIT_BOOT_V1_VERSION;
    h->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
    h->total_size = 176u;
    h->self_phys = 0x200000u;
    h->mmap_offset = 128u;
    h->mmap_count = 2u;
    h->mmap_entry_size = 24u;
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m[0].base = 0x100000u;
    m[0].length = 0x100000u;
    m[0].type = PROSENJIT_BOOT_MEMORY_USABLE;
    m[1].base = 0x200000u;
    m[1].length = 0x1000u;
    m[1].type = 2u;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    struct pros_boot_v1_view view;
    struct pros_boot_v1_mmap_entry *m;
    /* CPU-derived MAXPHYADDR decoding: extended leaf, PAE fallback,
     * invalid widths, and output preservation on failure. */
    {
        uint8_t bits = 0u;
        uint64_t limit = 0u;
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 48u, 1u << 6,
                                             &bits, &limit) == 0);
        CHECK(bits == 48u && limit == (1ULL << 48));
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 32u, 1u << 6,
                                             &bits, &limit) == 0);
        CHECK(bits == 32u && limit == (1ULL << 32));
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 52u, 1u << 6,
                                             &bits, &limit) == 0);
        CHECK(bits == 52u && limit == (1ULL << 52));
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000007u, 0u, 1u << 6,
                                             &bits, &limit) == 0);
        CHECK(bits == 36u && limit == (1ULL << 36));
        bits = 17u; limit = 123u;
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000007u, 0u, 0u,
                                             &bits, &limit) != 0);
        CHECK(bits == 17u && limit == 123u);
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 0u, 1u << 6,
                                             &bits, &limit) != 0);
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 31u, 1u << 6,
                                             &bits, &limit) != 0);
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 53u, 1u << 6,
                                             &bits, &limit) != 0);
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 48u, 1u << 6,
                                             0, &limit) != 0);
        CHECK(pros_boot_v1_decode_maxphyaddr(0x80000008u, 48u, 1u << 6,
                                             &bits, 0) != 0);
    }

    make_valid();
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
    CHECK(view.header->mmap_count == 2u && view.modules == 0 && view.boot_device == 0);

    /* A device aperture must be excluded from PMM before any MMIO mapping.
     * This proof does not authorize mapping or select cache attributes. */
    CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x200000u, 0x1000u) == 1);
    CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x100000u, 0x1000u) == 0);
    CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x1FF000u, 0x2000u) == 0);
    CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x200001u, 0x1000u) == -1);
    CHECK(pros_boot_v1_range_is_pmm_excluded(
              &view, UINT64_MAX - 0xFFFu, 0x2000u) == -1);

    /* The borrowed map pointer must remain bound to its exact location in
     * the validated handoff allocation. */
    {
        struct pros_boot_v1_view forged = view;
        forged.mmap = (const struct pros_boot_v1_mmap_entry *)(block + 136u);
        CHECK(pros_boot_v1_range_is_pmm_excluded(
                  &forged, 0x200000u, 0x1000u) == -1);
        ((struct pros_boot_v1_header *)block)->mmap_offset = 136u;
        CHECK(pros_boot_v1_range_is_pmm_excluded(
                  &view, 0x200000u, 0x1000u) == -1);
        ((struct pros_boot_v1_header *)block)->mmap_offset = 128u;
        ((struct pros_boot_v1_header *)block)->flags = 1u;
        CHECK(pros_boot_v1_range_is_pmm_excluded(
                  &view, 0x200000u, 0x1000u) == -1);
        ((struct pros_boot_v1_header *)block)->flags = 0u;
        ((struct pros_boot_v1_header *)block)->reserved[0] = 1u;
        CHECK(pros_boot_v1_range_is_pmm_excluded(
                  &view, 0x200000u, 0x1000u) == -1);
        ((struct pros_boot_v1_header *)block)->reserved[0] = 0u;

        /* A parsed borrowed view cannot be enlarged by mutating its header.
         * This must fail before the helper dereferences the forged 4096-entry
         * map, which extends far beyond this small allocation. */
        ((struct pros_boot_v1_header *)block)->total_size =
            PROSENJIT_BOOT_V1_MAX_SIZE;
        ((struct pros_boot_v1_header *)block)->mmap_count =
            PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES;
        CHECK(pros_boot_v1_range_is_pmm_excluded(
                  &view, 0x200000u, 0x1000u) == -1);
        make_valid();
        CHECK(pros_boot_v1_parse(
                  block, sizeof(block), 0x200000u, &view) == 0);
    }

    /* Adjacent reserved descriptors may jointly cover an aperture; a gap
     * between reserved descriptors must fail closed. */
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        struct pros_boot_v1_mmap_entry *entries =
            (struct pros_boot_v1_mmap_entry *)(block + 128u);
        h->total_size = 200u;
        h->mmap_count = 3u;
        entries[2].base = 0x201000u;
        entries[2].length = 0x1000u;
        entries[2].type = 2u;
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
        CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x200000u, 0x2000u) == 1);
        entries[2].base = 0x202000u;
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
        CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x200000u, 0x3000u) == 0);
        h->mmap_count = PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES + 1u;
        CHECK(pros_boot_v1_range_is_pmm_excluded(&view, 0x200000u, 0x1000u) == -1);
    }

    /* Native BIOS may publish an RSDP only when its complete physical range
     * is covered by reserved E820 memory and does not alias the handoff. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        struct pros_boot_v1_mmap_entry *entries =
            (struct pros_boot_v1_mmap_entry *)(block + 128u);
        h->total_size = 200u;
        h->mmap_count = 3u;
        entries[0].base = 0xF0000u;
        entries[0].length = 0x10000u;
        entries[0].type = 2u;
        entries[1].base = 0x100000u;
        entries[1].length = 0x100000u;
        entries[1].type = PROSENJIT_BOOT_MEMORY_USABLE;
        entries[2].base = 0x200000u;
        entries[2].length = 0x1000u;
        entries[2].type = 2u;
        h->acpi_rsdp_phys = 0xF0000u;
        h->acpi_rsdp_size = 36u;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
    CHECK(view.header->acpi_rsdp_phys == 0xF0000u);
    CHECK(view.header->acpi_rsdp_size == 36u);
    ((struct pros_boot_v1_header *)block)->acpi_rsdp_size =
        PROSENJIT_BOOT_ACPI_RSDP_MAX_SIZE + 1u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    ((struct pros_boot_v1_header *)block)->acpi_rsdp_size = 36u;
    ((struct pros_boot_v1_header *)block)->acpi_rsdp_phys = 0x100000u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    ((struct pros_boot_v1_header *)block)->acpi_rsdp_phys = 0xF0001u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    ((struct pros_boot_v1_header *)block)->acpi_rsdp_phys = 0x200000u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);

    /* The handoff block is early-dereferenced below 1 GiB, but a framebuffer
     * may live above that window when it remains within CPU MAXPHYADDR. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        h->framebuffer_phys = 0x100000000ULL;
        h->framebuffer_size = 0x4000u;
        h->framebuffer_width = 32u;
        h->framebuffer_height = 32u;
        h->framebuffer_pitch = 128u;
        h->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
        CHECK(pros_boot_v1_parse_with_limit(block, sizeof(block), 0x200000u,
                                            1ULL << 36, &view) == 0);
        CHECK(pros_boot_v1_parse_with_limit(block, sizeof(block), 0x200000u,
                                            1ULL << 32, &view) != 0);
        h->framebuffer_phys = (1ULL << 36) - 0x1000u;
        h->framebuffer_size = 0x2000u;
        CHECK(pros_boot_v1_parse_with_limit(block, sizeof(block), 0x200000u,
                                            1ULL << 36, &view) != 0);
    }

    ((struct pros_boot_v1_header *)block)->magic = 0u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->total_size = 127u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->self_phys = 0x200001u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_offset = 129u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_count = 0xffffffffu;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m->length = 0u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m->base = UINT64_MAX - 3u;
    m->length = 8u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m->attributes = 1u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->reserved[0] = 1u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->total_size = 151u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    CHECK(pros_boot_v1_parse(block, 151u, 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->total_size = 153u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->version = 2u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->flags = 1u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_offset = 120u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_count = 2u;
    ((struct pros_boot_v1_header *)block)->total_size = 176u;
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m[0].base = 0x100000u; m[0].length = 0x2000u; m[0].type = 1u;
    m[1].base = 0x101000u; m[1].length = 0x1000u; m[1].type = 2u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_count = 2u;
    ((struct pros_boot_v1_header *)block)->total_size = 176u;
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m[0].base = 0x200000u; m[0].length = 0x1000u; m[0].type = 1u;
    m[1].base = 0x100000u; m[1].length = 0x1000u; m[1].type = 2u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x40000000u, &view) != 0);
    make_valid();
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m[1].type = PROSENJIT_BOOT_MEMORY_USABLE;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->modules_offset = 176u;
    ((struct pros_boot_v1_header *)block)->modules_count = 1u;
    ((struct pros_boot_v1_header *)block)->module_entry_size = 24u;
    ((struct pros_boot_v1_header *)block)->total_size = 200u;
    {
        struct pros_boot_v1_module_entry *mod =
            (struct pros_boot_v1_module_entry *)(block + 176u);
        mod->start = 0x300000u; mod->length = 0x2000u;
        mod->type = PROSENJIT_BOOT_MODULE_INITRAMFS;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_count = 3u;
    ((struct pros_boot_v1_header *)block)->total_size = 224u;
    m = (struct pros_boot_v1_mmap_entry *)(block + 128u);
    m[2].base = 0x300000u; m[2].length = 0x2000u; m[2].type = 2u;
    ((struct pros_boot_v1_header *)block)->modules_offset = 200u;
    ((struct pros_boot_v1_header *)block)->modules_count = 1u;
    ((struct pros_boot_v1_header *)block)->module_entry_size = 24u;
    {
        struct pros_boot_v1_module_entry *mod =
            (struct pros_boot_v1_module_entry *)(block + 200u);
        mod->start = 0x300000u; mod->length = 0x2000u;
        mod->type = PROSENJIT_BOOT_MODULE_INITRAMFS;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->modules_offset = 176u;
    ((struct pros_boot_v1_header *)block)->modules_count = 1u;
    ((struct pros_boot_v1_header *)block)->module_entry_size = 24u;
    ((struct pros_boot_v1_header *)block)->total_size = 200u;
    {
        struct pros_boot_v1_module_entry *mod =
            (struct pros_boot_v1_module_entry *)(block + 176u);
        mod->start = 0x200080u; mod->length = 0x1000u;
        mod->type = PROSENJIT_BOOT_MODULE_INITRAMFS;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->modules_offset = 176u;
    ((struct pros_boot_v1_header *)block)->modules_count = 1u;
    ((struct pros_boot_v1_header *)block)->module_entry_size = 24u;
    ((struct pros_boot_v1_header *)block)->total_size = 200u;
    {
        struct pros_boot_v1_module_entry *mod =
            (struct pros_boot_v1_module_entry *)(block + 176u);
        mod->start = 0x3ffff000u; mod->length = 0x2000u;
        mod->type = PROSENJIT_BOOT_MODULE_INITRAMFS;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->framebuffer_phys = 0x3ffff000u;
    ((struct pros_boot_v1_header *)block)->framebuffer_size = 0x2000u;
    ((struct pros_boot_v1_header *)block)->framebuffer_width = 640u;
    ((struct pros_boot_v1_header *)block)->framebuffer_height = 480u;
    ((struct pros_boot_v1_header *)block)->framebuffer_pitch = 2560u;
    ((struct pros_boot_v1_header *)block)->framebuffer_format =
        PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);


    /* Exact maximum mmap count is accepted with complete reserved handoff coverage. */
    {
        const uint32_t count = PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES;
        const size_t total = 128u + (size_t)count * 24u;
        uint8_t *large = (uint8_t *)calloc(1u, total);
        struct pros_boot_v1_header *h;
        struct pros_boot_v1_mmap_entry *entries;
        CHECK(large != 0);
        h = (struct pros_boot_v1_header *)large;
        h->magic = PROSENJIT_BOOT_V1_MAGIC;
        h->version = PROSENJIT_BOOT_V1_VERSION;
        h->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
        h->total_size = (uint32_t)total;
        h->self_phys = 0x200000u;
        h->mmap_offset = 128u;
        h->mmap_count = count;
        h->mmap_entry_size = 24u;
        entries = (struct pros_boot_v1_mmap_entry *)(large + 128u);
        entries[0].base = 0x100000u; entries[0].length = 0x100000u;
        entries[0].type = PROSENJIT_BOOT_MEMORY_USABLE;
        entries[1].base = 0x200000u; entries[1].length = 0x20000u;
        entries[1].type = 2u;
        for (uint32_t i = 2u; i < count; ++i) {
            entries[i].base = 0x220000u + (uint64_t)(i - 2u) * 0x2000u;
            entries[i].length = 0x1000u;
            entries[i].type = 2u;
        }
        CHECK(pros_boot_v1_parse(large, total, 0x200000u, &view) == 0);
        free(large);
    }

    /* Exact maximum module count is accepted with bounded alias validation. */
    {
        const uint32_t count = PROSENJIT_BOOT_V1_MAX_MODULES;
        const size_t total = 176u + (size_t)count * 24u;
        uint8_t *large = (uint8_t *)calloc(1u, total);
        struct pros_boot_v1_header *h;
        struct pros_boot_v1_mmap_entry *entries;
        struct pros_boot_v1_module_entry *modules;
        CHECK(large != 0);
        h = (struct pros_boot_v1_header *)large;
        h->magic = PROSENJIT_BOOT_V1_MAGIC;
        h->version = PROSENJIT_BOOT_V1_VERSION;
        h->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
        h->total_size = (uint32_t)total;
        h->self_phys = 0x200000u;
        h->mmap_offset = 128u;
        h->mmap_count = 2u;
        h->mmap_entry_size = 24u;
        h->modules_offset = 176u;
        h->modules_count = count;
        h->module_entry_size = 24u;
        entries = (struct pros_boot_v1_mmap_entry *)(large + 128u);
        entries[0].base = 0x100000u; entries[0].length = 0x100000u;
        entries[0].type = PROSENJIT_BOOT_MEMORY_USABLE;
        entries[1].base = 0x200000u; entries[1].length = 0x300000u;
        entries[1].type = 2u;
        modules = (struct pros_boot_v1_module_entry *)(large + 176u);
        for (uint32_t i = 0u; i < count; ++i) {
            modules[i].start = 0x300000u + (uint64_t)i * 0x1000u;
            modules[i].length = 0x1000u;
            modules[i].type = PROSENJIT_BOOT_MODULE_INITRAMFS;
        }
        CHECK(pros_boot_v1_parse(large, total, 0x200000u, &view) == 0);
        free(large);
    }

    /* Count caps reject adversarial loop bounds before any count-sized walk. */
    make_valid();
    ((struct pros_boot_v1_header *)block)->mmap_count =
        PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES + 1u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    make_valid();
    ((struct pros_boot_v1_header *)block)->modules_offset = 176u;
    ((struct pros_boot_v1_header *)block)->modules_count =
        PROSENJIT_BOOT_V1_MAX_MODULES + 1u;
    ((struct pros_boot_v1_header *)block)->module_entry_size = 24u;
    ((struct pros_boot_v1_header *)block)->total_size = 224u;
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);

    /* A framebuffer fully inside usable RAM must be rejected. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        h->framebuffer_phys = 0x180000u;
        h->framebuffer_size = 0x1000u;
        h->framebuffer_width = 16u;
        h->framebuffer_height = 16u;
        h->framebuffer_pitch = 64u;
        h->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);

    /* Partial overlap with usable RAM is also rejected. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        h->framebuffer_phys = 0x1ff000u;
        h->framebuffer_size = 0x2000u;
        h->framebuffer_width = 16u;
        h->framebuffer_height = 16u;
        h->framebuffer_pitch = 64u;
        h->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);

    /* A framebuffer immediately adjacent to usable RAM is valid when it
     * does not alias the handoff or any other retained object. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        h->self_phys = 0x201000u;
        ((struct pros_boot_v1_mmap_entry *)(block + 128u))[1].length = 0x2000u;
        h->framebuffer_phys = 0x200000u;
        h->framebuffer_size = 0x1000u;
        h->framebuffer_width = 16u;
        h->framebuffer_height = 16u;
        h->framebuffer_pitch = 64u;
        h->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x201000u, &view) == 0);

    /* MMIO outside every RAM-map record remains valid; do not require
     * framebuffer coverage by a reserved RAM record. */
    make_valid();
    {
        struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
        h->framebuffer_phys = 0x300000u;
        h->framebuffer_size = 0x1000u;
        h->framebuffer_width = 16u;
        h->framebuffer_height = 16u;
        h->framebuffer_pitch = 64u;
        h->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    }
    CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);


    /* ACPI RSDP revision 0: exact 20-byte structure and legacy checksum. */
    {
        uint8_t rsdp[20];
        make_rsdp_v0(rsdp);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, sizeof(rsdp)) == 0);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 19u) != 0);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 21u) != 0);
        rsdp[9] ^= 1u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, sizeof(rsdp)) != 0);
    }

    /* Revision 1 is reserved; extended revisions validate both checksums. */
    {
        uint8_t rsdp[40];
        make_rsdp_v2(rsdp, 36u);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) == 0);
        make_rsdp_v2(rsdp, 40u);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 40u) == 0);
        rsdp[0] ^= 1u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 40u) != 0);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 35u) != 0);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 40u) != 0);
        rsdp[15] = 1u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[10] ^= 1u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[30] ^= 1u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[20] = 37u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[20] = 35u;
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[33] = 1u;
        set_checksum(rsdp, 36u, 32u);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[34] = 1u;
        set_checksum(rsdp, 36u, 32u);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        make_rsdp_v2(rsdp, 36u);
        rsdp[35] = 1u;
        set_checksum(rsdp, 36u, 32u);
        CHECK(pros_boot_v1_validate_rsdp(rsdp, 36u) != 0);
        CHECK(pros_boot_v1_validate_rsdp(0, 36u) != 0);
    }

    /* Boot Protocol parser accepts the typed locator only at its exact size. */
    {
        struct pros_boot_v1_header *h;
        struct pros_boot_v1_bios_edd_locator *locator;
        const struct pros_boot_v1_bios_edd_locator *decoded = 0;
        make_valid();
        h = (struct pros_boot_v1_header *)block;
        h->total_size = 208u;
        h->boot_device_offset = 176u;
        h->boot_device_size = sizeof(*locator);
        h->boot_device_kind = PROSENJIT_BOOT_DEVICE_BIOS_EDD_V1;
        locator = (struct pros_boot_v1_bios_edd_locator *)(block + 176u);
        memset(locator, 0, sizeof(*locator));
        locator->magic = PROSENJIT_BOOT_BIOS_EDD_MAGIC;
        locator->size = sizeof(*locator);
        locator->version = 1u;
        locator->source = PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD;
        locator->bios_drive = 0x80u;
        locator->edd_version = 0x30u;
        locator->bytes_per_sector = 512u;
        locator->edd_features = 1u;
        locator->total_sectors = 1024u;
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
        CHECK(view.boot_device != 0);
        CHECK(pros_boot_v1_decode_bios_edd_locator(view.boot_device,
                                                   h->boot_device_size,
                                                   &decoded) == 0);
        CHECK(decoded->bios_drive == 0x80u);
        h->boot_device_size--;
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    }

    /* Typed BIOS EDD locator is validated as a firmware-local hint only. */
    {
        struct pros_boot_v1_bios_edd_locator locator;
        const struct pros_boot_v1_bios_edd_locator *decoded = 0;
        memset(&locator, 0, sizeof(locator));
        locator.magic = PROSENJIT_BOOT_BIOS_EDD_MAGIC;
        locator.size = sizeof(locator);
        locator.version = 1u;
        locator.source = 1u;
        locator.bios_drive = 0x80u;
        locator.edd_version = 0x21u;
        locator.bytes_per_sector = 512u;
        locator.edd_features = 1u;
        locator.total_sectors = 1024u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) == 0);
        CHECK(decoded == &locator && decoded->bios_drive == 0x80u);
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator) - 1u,
                                                   &decoded) != 0);
        locator.magic = 0u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.magic = PROSENJIT_BOOT_BIOS_EDD_MAGIC;
        locator.edd_features = 0u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.edd_features = 1u;
        locator.edd_version = 0x11u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.edd_version = 0x20u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.edd_version = 0x30u;
        locator.bytes_per_sector = 768u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.bytes_per_sector = 512u;
        locator.total_sectors = 0u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        locator.total_sectors = 1024u;
        locator.reserved[3] = 1u;
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   &decoded) != 0);
        CHECK(pros_boot_v1_decode_bios_edd_locator(0, sizeof(locator),
                                                   &decoded) != 0);
        CHECK(pros_boot_v1_decode_bios_edd_locator(&locator, sizeof(locator),
                                                   0) != 0);
    }


    /* EDD 3.0 path-bearing locator is a distinct ABI kind and is validated
     * structurally; it remains only an untrusted transport hint. */
    {
        struct pros_boot_v1_bios_edd_path_locator locator;
        const struct pros_boot_v1_bios_edd_path_locator *decoded = 0;
        struct pros_boot_v1_header *h;
        make_valid_edd3_path(&locator);
        CHECK(sizeof(locator) == 60u);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) == 0);
        CHECK(decoded == &locator && decoded->interface_path[1] == 31u);

        make_valid_edd3_path(&locator);
        locator.edd_version = 0x21u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.edd_features = 0x0001u; /* EDD 3.0 subset absent */
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.path_signature ^= 1u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.path_length--;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.path_reserved[1] = 1u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.host_bus[0] = 'X';
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.interface_path[1] = 32u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.interface_path[2] = 8u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.device_path[0] = 2u;
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.interface_type[0] = 'Z';
        set_edd3_path_checksum(&locator);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        make_valid_edd3_path(&locator);
        locator.path_checksum ^= 1u;
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), &decoded) != 0);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator) - 1u, &decoded) != 0);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  0, sizeof(locator), &decoded) != 0);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  &locator, sizeof(locator), 0) != 0);

        /* The enclosing parser accepts this payload only under the new kind
         * and exact 60-byte size; the legacy BED1 record remains unchanged. */
        make_valid();
        h = (struct pros_boot_v1_header *)block;
        h->total_size = 240u;
        h->boot_device_offset = 176u;
        h->boot_device_size = sizeof(locator);
        h->boot_device_kind = PROSENJIT_BOOT_DEVICE_BIOS_EDD_PATH_V1;
        make_valid_edd3_path((struct pros_boot_v1_bios_edd_path_locator *)(block + 176u));
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) == 0);
        CHECK(view.boot_device != 0);
        CHECK(pros_boot_v1_decode_bios_edd_path_locator(
                  view.boot_device, h->boot_device_size, &decoded) == 0);
        h->boot_device_size--;
        CHECK(pros_boot_v1_parse(block, sizeof(block), 0x200000u, &view) != 0);
    }

    puts("Boot Protocol v1 structural parser tests passed.");
    return 0;
}
