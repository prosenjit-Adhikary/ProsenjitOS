#include "uefi_loader.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "UEFI loader contract test failed at line %d: %s\n", \
            __LINE__, #x); return 1; } } while (0)

static int entry_is(const struct pros_boot_v1_mmap_entry *entries,
                    size_t count, size_t index, uint64_t base,
                    uint64_t length, uint32_t type)
{
    return index < count && entries[index].base == base &&
           entries[index].length == length && entries[index].type == type &&
           entries[index].attributes == 0u;
}

static int test_memory_map(void)
{
    struct descriptor_stride48 {
        struct pros_efi_memory_descriptor_v1 prefix;
        uint64_t extension;
    } __attribute__((aligned(8)));
    struct descriptor_stride48 raw[5] = {0};
    struct pros_boot_v1_mmap_entry out[32];
    struct pros_efi_reserved_range reserved[2] = {
        {0x2000u, 0x1000u},
        {0x9000u, 0x1000u}
    };
    size_t count = 0u;

    /* Deliberately unsorted descriptors; the normalizer emits sorted records. */
    raw[0].prefix.type = PROS_EFI_MEMORY_CONVENTIONAL;
    raw[0].prefix.physical_start = 0x3000u;
    raw[0].prefix.number_of_pages = 2u;
    raw[1].prefix.type = PROS_EFI_MEMORY_LOADER_DATA;
    raw[1].prefix.physical_start = 0x1000u;
    raw[1].prefix.number_of_pages = 2u;
    raw[2].prefix.type = PROS_EFI_MEMORY_ACPI_RECLAIM;
    raw[2].prefix.physical_start = 0x7000u;
    raw[2].prefix.number_of_pages = 1u;
    raw[3].prefix.type = PROS_EFI_MEMORY_CONVENTIONAL;
    raw[3].prefix.physical_start = 0x8000u;
    raw[3].prefix.number_of_pages = 2u;
    raw[4].prefix.type = PROS_EFI_MEMORY_CONVENTIONAL;
    raw[4].prefix.physical_start = 0xB000u;
    raw[4].prefix.number_of_pages = 1u;
    raw[4].prefix.attribute = PROS_EFI_MEMORY_RUNTIME_ATTRIBUTE;

    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) == 0);
    CHECK(count == 8u);
    CHECK(entry_is(out, count, 0u, 0x1000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_USABLE));
    CHECK(entry_is(out, count, 1u, 0x2000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_RESERVED));
    CHECK(entry_is(out, count, 2u, 0x3000u, 0x2000u,
                   PROSENJIT_BOOT_MEMORY_USABLE));
    CHECK(entry_is(out, count, 3u, 0x7000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM));
    CHECK(entry_is(out, count, 4u, 0x8000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_USABLE));
    CHECK(entry_is(out, count, 5u, 0x9000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_RESERVED));
    CHECK(entry_is(out, count, 6u, 0xA000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_USABLE));
    CHECK(entry_is(out, count, 7u, 0xB000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_RESERVED));

    raw[0].prefix.attribute = PROS_EFI_MEMORY_RUNTIME_ATTRIBUTE;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) == 0);
    CHECK(entry_is(out, count, 3u, 0x7000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM));

    /* Runtime attribute overrides nominal ConventionalMemory to RESERVED. */
    raw[3].prefix.attribute = PROS_EFI_MEMORY_RUNTIME_ATTRIBUTE;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) == 0);
    CHECK(entry_is(out, count, 4u, 0x8000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_RESERVED));

    /* Unknown, persistent, and unaccepted types stay reserved. */
    raw[3].prefix.attribute = 0u;
    raw[3].prefix.type = PROS_EFI_MEMORY_UNACCEPTED;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) == 0);
    CHECK(entry_is(out, count, 4u, 0x8000u, 0x1000u,
                   PROSENJIT_BOOT_MEMORY_RESERVED));

    /* Reject unsupported descriptor versions, strides and truncated arrays. */
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          2u, 1ULL << 36, reserved, 2u, out, 32u, &count) != 0);
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), 32u,
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) != 0);
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw) - 1u, sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) != 0);
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 2u, &count) != 0);

    raw[4].prefix.number_of_pages = 0u;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) != 0);
    raw[4].prefix.number_of_pages = 1u;
    raw[4].prefix.physical_start = UINT64_MAX - 0xFFFu;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, UINT64_MAX,
          reserved, 2u, out, 32u, &count) != 0);
    raw[4].prefix.physical_start = 0xB000u;

    /* Overlapping raw firmware descriptors are rejected, never guessed. */
    raw[4].prefix.physical_start = 0xA000u;
    CHECK(pros_efi_memory_map_normalize(raw, sizeof(raw), sizeof(raw[0]),
          PROS_EFI_MEMORY_DESCRIPTOR_VERSION, 1ULL << 36,
          reserved, 2u, out, 32u, &count) != 0);
    return 0;
}

static int test_device_path(void)
{
    const uint8_t valid[] = {
        0x03u, 0x0Cu, 0x04u, 0x00u, /* messaging node */
        0x7Fu, 0xFFu, 0x04u, 0x00u  /* end-entire */
    };
    uint8_t output[16u + sizeof(valid)];
    size_t written = 0u;

    CHECK(pros_efi_device_path_encode(valid, sizeof(valid), output,
                                      sizeof(output), &written) == 0);
    CHECK(written == sizeof(output));
    CHECK(output[0] == 'U' && output[1] == 'E' &&
          output[2] == 'P' && output[3] == '1');
    CHECK(output[4] == written && output[5] == 0u);
    CHECK(output[6] == 1u && output[7] == PROSENJIT_BOOT_DEVICE_SOURCE_UEFI);
    CHECK(output[8] == sizeof(valid) && output[9] == 0u);
    CHECK(output[10] == 0u && output[11] == 0u &&
          output[12] == 0u && output[15] == 0u);
    CHECK(memcmp(output + 16u, valid, sizeof(valid)) == 0);

    {
        uint8_t multi_instance[12] = {
            0x03u, 0x0Cu, 0x04u, 0x00u,
            0x7Fu, 0x01u, 0x04u, 0x00u,
            0x7Fu, 0xFFu, 0x04u, 0x00u
        };
        CHECK(pros_efi_device_path_encode(multi_instance,
              sizeof(multi_instance), output, sizeof(output), &written) != 0);
    }
    {
        uint8_t truncated[8] = {
            0x03u, 0x0Cu, 0x08u, 0x00u,
            0x7Fu, 0xFFu, 0x04u, 0x00u
        };
        CHECK(pros_efi_device_path_encode(truncated,
              sizeof(truncated), output, sizeof(output), &written) != 0);
    }
    {
        uint8_t wrong_end[8] = {
            0x03u, 0x0Cu, 0x04u, 0x00u,
            0x7Fu, 0x01u, 0x04u, 0x00u
        };
        CHECK(pros_efi_device_path_encode(wrong_end,
              sizeof(wrong_end), output, sizeof(output), &written) != 0);
    }
    CHECK(pros_efi_device_path_encode(valid, sizeof(valid), output,
                                      sizeof(output) - 1u, &written) != 0);
    CHECK(pros_efi_device_path_encode(valid, sizeof(valid) - 1u, output,
                                      sizeof(output), &written) != 0);
    return 0;
}

int main(void)
{
    if (test_memory_map() != 0 || test_device_path() != 0)
        return 1;
    puts("UEFI Stage B producer contracts: PASS");
    return 0;
}
