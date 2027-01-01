/*
 * Host-side contract tests for the native UEFI loader's bounded handoff
 * producer. The implementation is included in this translation unit so its
 * private parsers/normalizers are tested without a firmware emulator.
 */
#include <stdio.h>
#include <string.h>
#include "../boot/uefi_loader.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static const void *mock_device_path;
static struct efi_memory_descriptor exit_test_descriptors[2];
static uint32_t mock_map_calls;
static uint32_t mock_exit_calls;
static uint32_t mock_exit_invalid_remaining;
static EFI_UINTN mock_exit_keys[EFI_EXIT_RETRIES];
static uint64_t mock_freed_page_addresses[EFI_KERNEL_SEGMENT_MAX];
static EFI_UINTN mock_freed_page_counts[EFI_KERNEL_SEGMENT_MAX];
static uint32_t mock_free_pages_calls;

static EFI_STATUS EFIAPI mock_free_pages(uint64_t memory, EFI_UINTN pages)
{
    if (mock_free_pages_calls < EFI_KERNEL_SEGMENT_MAX) {
        mock_freed_page_addresses[mock_free_pages_calls] = memory;
        mock_freed_page_counts[mock_free_pages_calls] = pages;
    }
    ++mock_free_pages_calls;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_get_memory_map(
    EFI_UINTN *size, void *buffer, EFI_UINTN *key,
    EFI_UINTN *descriptor_size, uint32_t *version)
{
    uint64_t bytes = sizeof(exit_test_descriptors);
    if (!size || !buffer || !key || !descriptor_size || !version)
        return EFI_INVALID_PARAMETER;
    if (*size < bytes) {
        *size = bytes;
        return EFI_BUFFER_TOO_SMALL;
    }
    memcpy(buffer, exit_test_descriptors, sizeof(exit_test_descriptors));
    *size = bytes;
    *key = ++mock_map_calls;
    *descriptor_size = sizeof(struct efi_memory_descriptor);
    *version = EFI_MEMORY_DESCRIPTOR_VERSION;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_exit_boot_services(EFI_HANDLE image, EFI_UINTN key)
{
    (void)image;
    if (mock_exit_calls < EFI_EXIT_RETRIES)
        mock_exit_keys[mock_exit_calls] = key;
    ++mock_exit_calls;
    if (mock_exit_invalid_remaining) {
        --mock_exit_invalid_remaining;
        return EFI_INVALID_PARAMETER;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_handle_protocol(
    EFI_HANDLE handle, struct efi_guid *guid, void **interface_out)
{
    (void)handle;
    if (!guid || !interface_out ||
        !guid_equal(guid, &GUID_DEVICE_PATH) || !mock_device_path)
        return EFI_UNSUPPORTED;
    *interface_out = (void *)(uintptr_t)mock_device_path;
    return EFI_SUCCESS;
}

static void make_desc(struct efi_memory_descriptor *d, uint32_t type,
                      uint64_t base, uint64_t pages, uint64_t attributes)
{
    *d = (struct efi_memory_descriptor){
        .type = type, .pad = 0u, .physical_start = base,
        .virtual_start = 0u, .pages = pages, .attributes = attributes
    };
}

static int test_kernel_elf_segment_rollback(void)
{
    struct efi_context context = {0};
    uint64_t ranges[EFI_KERNEL_SEGMENT_MAX][2] = {0};

    context.free_pages = mock_free_pages;
    context.segment_count = 3u;
    ranges[0][0] = 0x00100000u; ranges[0][1] = 0x00102000u;
    ranges[1][0] = 0x00103000u; ranges[1][1] = 0x00105000u;
    ranges[2][0] = 0x00106000u; ranges[2][1] = 0x00109000u;
    memset(mock_freed_page_addresses, 0, sizeof(mock_freed_page_addresses));
    memset(mock_freed_page_counts, 0, sizeof(mock_freed_page_counts));
    mock_free_pages_calls = 0u;

    CHECK(kernel_elf_release_ranges(&context, ranges, 3u) == EFI_SUCCESS);
    CHECK(mock_free_pages_calls == 3u);
    CHECK(mock_freed_page_addresses[0] == 0x00106000u &&
          mock_freed_page_counts[0] == 3u);
    CHECK(mock_freed_page_addresses[1] == 0x00103000u &&
          mock_freed_page_counts[1] == 2u);
    CHECK(mock_freed_page_addresses[2] == 0x00100000u &&
          mock_freed_page_counts[2] == 2u);
    CHECK(context.segment_count == 0u);
    return 0;
}

static int test_elf_entry_admission(void)
{
    struct elf64_header header = {0};
    struct elf64_phdr ph[2] = {0};

    header.entry = 0x00100100u;
    ph[0].type = 1u;
    ph[0].flags = 5u; /* Read + execute. */
    ph[0].paddr = 0x00100000u;
    ph[0].vaddr = 0x00100000u;
    ph[0].memsz = 0x2000u;
    ph[1].type = 1u;
    ph[1].flags = 6u; /* Read + write, not executable. */
    ph[1].paddr = 0x00200000u;
    ph[1].vaddr = 0x00200000u;
    ph[1].memsz = 0x1000u;

    CHECK(elf_entry_is_executable(&header, ph, 2u));
    header.entry = 0x00200010u;
    CHECK(!elf_entry_is_executable(&header, ph, 2u));
    header.entry = 0x00102000u; /* Exclusive end of executable segment. */
    CHECK(!elf_entry_is_executable(&header, ph, 2u));
    header.entry = 0x40000000u; /* Outside the early identity window. */
    CHECK(!elf_entry_is_executable(&header, ph, 2u));
    header.entry = 0x00100100u;
    ph[0].vaddr++;
    CHECK(!elf_entry_is_executable(&header, ph, 2u));
    ph[0].vaddr = ph[0].paddr;
    ph[0].paddr = UINT64_MAX - 0x100u;
    ph[0].vaddr = ph[0].paddr;
    ph[0].memsz = 0x200u; /* Physical range overflow. */
    CHECK(!elf_entry_is_executable(&header, ph, 2u));
    CHECK(!elf_entry_is_executable(&header, ph, 129u));
    return 0;
}
static int test_find_uefi_transition_symbol(void)
{
    static uint8_t elf_bytes[512] __attribute__((aligned(8)));
    static const char strings[] = "\0uefi_enter_legacy32";
    struct elf64_header *header = (struct elf64_header *)(void *)elf_bytes;
    struct elf64_shdr *sections =
        (struct elf64_shdr *)(void *)(elf_bytes + 64u);
    struct elf64_sym *symbols =
        (struct elf64_sym *)(void *)(elf_bytes + 256u);
    uint64_t entry = UINT64_MAX;

    memset(elf_bytes, 0, sizeof(elf_bytes));
    header->shoff = 64u;
    header->shentsize = sizeof(*sections);
    header->shnum = 3u;
    header->shstrndx = 0u;

    sections[1].type = 2u; /* SHT_SYMTAB */
    sections[1].offset = 256u;
    sections[1].size = 2u * sizeof(*symbols);
    sections[1].link = 2u;
    sections[1].entsize = sizeof(*symbols);
    sections[2].type = 3u; /* SHT_STRTAB */
    sections[2].offset = 384u;
    sections[2].size = sizeof(strings);
    memcpy(elf_bytes + sections[2].offset, strings, sizeof(strings));

    symbols[1].name = 1u;
    symbols[1].info = 2u; /* STT_FUNC */
    symbols[1].shndx = 1u;
    symbols[1].value = 0x00101234u;
    CHECK(find_uefi_entry(elf_bytes, sizeof(elf_bytes), header, &entry));
    CHECK(entry == 0x00101234u);

    /* A data object with the same spelling is never a handoff entry. */
    entry = UINT64_MAX;
    symbols[1].info = 1u; /* STT_OBJECT */
    CHECK(!find_uefi_entry(elf_bytes, sizeof(elf_bytes), header, &entry));
    CHECK(entry == UINT64_MAX);

    /* Undefined symbols are not valid transition targets. */
    symbols[1].info = 2u;
    symbols[1].shndx = 0u;
    CHECK(!find_uefi_entry(elf_bytes, sizeof(elf_bytes), header, &entry));
    CHECK(entry == UINT64_MAX);
    return 0;
}

static int test_elf_loader_image_overlap(void)
{
    struct elf64_phdr ph[2] = {0};

    ph[0].type = 1u;
    ph[0].paddr = 0x00100000u;
    ph[0].memsz = 0x2000u;
    ph[1].type = 1u;
    ph[1].paddr = 0x00200000u;
    ph[1].memsz = 0x1000u;

    /* The relocated EFI application is well outside the kernel load pages. */
    CHECK(elf_load_ranges_avoid_image(ph, 2u, 0x20000000u, 0x18000u));

    /* Exact and page-rounded partial overlap with the kernel is rejected. */
    CHECK(!elf_load_ranges_avoid_image(ph, 2u, 0x00100000u, 0x1000u));
    CHECK(!elf_load_ranges_avoid_image(ph, 2u, 0x00101fffu, 0x1000u));
    /* The exact next-page boundary remains adjacent and non-overlapping. */
    CHECK(elf_load_ranges_avoid_image(ph, 2u, 0x00102000u, 0x1000u));

    /* Adjacent, non-overlapping page ranges remain valid. */
    CHECK(elf_load_ranges_avoid_image(ph, 2u, 0x00103000u, 0x1000u));
    CHECK(elf_load_ranges_avoid_image(ph, 2u, 0x00104000u, 0x1000u));

    CHECK(!elf_load_ranges_avoid_image(ph, 2u, 0u, 0x1000u));
    CHECK(!elf_load_ranges_avoid_image(ph, 2u, 0x20000000u, 0u));
    CHECK(!elf_load_ranges_avoid_image(ph, 2u, UINT64_MAX - 0x100u, 0x200u));
    CHECK(!elf_load_ranges_avoid_image(ph, 129u, 0x20000000u, 0x1000u));
    ph[0].paddr = UINT64_MAX - 0x100u;
    ph[0].memsz = 0x200u;
    CHECK(!elf_load_ranges_avoid_image(ph, 2u, 0x20000000u, 0x1000u));
    return 0;
}

static int test_descriptor_classification(void)
{
    struct efi_memory_descriptor d = {0};
    uint32_t type = 0xFFFFFFFFu;

    make_desc(&d, EFI_CONVENTIONAL_MEMORY, 0x100000u, 1u, 0u);
    CHECK(descriptor_type(&d, &type) && type == PROSENJIT_BOOT_MEMORY_USABLE);
    make_desc(&d, EFI_ACPI_RECLAIM_MEMORY, 0x100000u, 1u, 0u);
    CHECK(descriptor_type(&d, &type) &&
          type == PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM);
    make_desc(&d, EFI_ACPI_MEMORY_NVS, 0x100000u, 1u, 0u);
    CHECK(descriptor_type(&d, &type) &&
          type == PROSENJIT_BOOT_MEMORY_ACPI_NVS);

    /* Loader/boot-services/runtime/MMIO/unknown remain reserved. */
    const uint32_t reserved_types[] = {1u, 2u, 3u, 4u, 5u, 6u, 8u,
                                       11u, 12u, 13u, 14u, 15u, 0x100u};
    for (uint32_t i = 0u; i < sizeof(reserved_types)/sizeof(reserved_types[0]); ++i) {
        make_desc(&d, reserved_types[i], 0x100000u, 1u, 0u);
        CHECK(descriptor_type(&d, &type) &&
              type == PROSENJIT_BOOT_MEMORY_RESERVED);
    }
    make_desc(&d, EFI_CONVENTIONAL_MEMORY, 0x100000u, 1u, EFI_MEMORY_RUNTIME);
    CHECK(descriptor_type(&d, &type) &&
          type == PROSENJIT_BOOT_MEMORY_RESERVED);
    return 0;
}

static int test_boot_v1_normalization(void)
{
    static uint8_t boot_storage[EFI_BOOTINFO_PAGES * EFI_PAGE_SIZE]
        __attribute__((aligned(4096)));
    static struct efi_memory_descriptor descriptors[6];
    static uint8_t extended_map[6u * 48u];
    struct efi_context context = {0};
    struct pros_boot_v1_header *header;
    struct pros_boot_v1_uefi_path_locator *locator;

    make_desc(&descriptors[0], 2u, 0x6000u, EFI_BOOTINFO_PAGES, 0u);
    make_desc(&descriptors[1], EFI_LOADER_CODE, 0x100000u, 16u, 0u);
    make_desc(&descriptors[2], EFI_LOADER_DATA, 0x2000000u, 1u, 0u);
    make_desc(&descriptors[3], 11u, 0x3000000u, 512u, 0u);
    make_desc(&descriptors[4], EFI_CONVENTIONAL_MEMORY, 0x4000000u, 4096u, 0u);
    /* Firmware overlap: conventional memory must never override this
     * reserved loader-code interval. The normalized map uses reserved-wins. */
    make_desc(&descriptors[5], EFI_CONVENTIONAL_MEMORY, 0x100000u, 2u, 0u);

    context.map_buffer = descriptors;
    context.map_capacity = sizeof(descriptors);
    context.boot_info = boot_storage;
    context.boot_info_phys = 0x6000u;
    context.physical_limit = 1ULL << 36;
    context.rsdp_phys = 0x2000000u;
    context.rsdp_size = 36u;
    context.fb_phys = 0x3000000u;
    context.fb_size = 2u * 1024u * 1024u;
    context.fb_width = 640u;
    context.fb_height = 480u;
    context.fb_pitch = 2560u;
    context.fb_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    context.device_path_size = 4u;
    context.device_path[0] = 0x7fu;
    context.device_path[1] = 0xffu;
    context.device_path[2] = 4u;
    context.device_path[3] = 0u;
    context.segment_count = 1u;
    context.segment_start[0] = 0x100000u;
    context.segment_size[0] = 16u * EFI_PAGE_SIZE;

    CHECK(build_v1(&context, sizeof(descriptors),
                   sizeof(struct efi_memory_descriptor),
                   EFI_MEMORY_DESCRIPTOR_VERSION));
    header = (struct pros_boot_v1_header *)boot_storage;
    CHECK(header->magic == PROSENJIT_BOOT_V1_MAGIC);
    CHECK(header->version == PROSENJIT_BOOT_V1_VERSION);
    CHECK(header->self_phys == context.boot_info_phys);
    CHECK(header->mmap_count == 5u);
    CHECK(header->mmap_entry_size == sizeof(struct pros_boot_v1_mmap_entry));
    {
        struct pros_boot_v1_mmap_entry *entries =
            (struct pros_boot_v1_mmap_entry *)(boot_storage +
                PROSENJIT_BOOT_V1_HEADER_SIZE);
        uint8_t found_kernel_reserved = 0u;
        for (uint32_t i = 0u; i < header->mmap_count; ++i) {
            if (entries[i].base == 0x100000u &&
                entries[i].length == 16u * EFI_PAGE_SIZE &&
                entries[i].type == PROSENJIT_BOOT_MEMORY_RESERVED)
                found_kernel_reserved = 1u;
        }
        CHECK(found_kernel_reserved);
    }
    CHECK(header->boot_device_kind == PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1);
    CHECK(header->framebuffer_phys == context.fb_phys);
    CHECK(header->acpi_rsdp_phys == context.rsdp_phys);
    locator = (struct pros_boot_v1_uefi_path_locator *)(
        boot_storage + header->boot_device_offset);
    CHECK(locator->magic == PROSENJIT_BOOT_UEFI_PATH_MAGIC);
    CHECK(locator->source == PROSENJIT_BOOT_DEVICE_SOURCE_UEFI);
    CHECK(locator->path_size == 4u);
    CHECK(locator->path_bytes[0] == 0x7fu && locator->path_bytes[1] == 0xffu);

    /* UEFI 2.x descriptor stride can extend the stable 40-byte prefix. */
    memset(extended_map, 0xA5, sizeof(extended_map));
    for (uint32_t i = 0u; i < 6u; ++i)
        mem_copy(extended_map + i * 48u, &descriptors[i],
                 sizeof(struct efi_memory_descriptor));
    context.map_buffer = extended_map;
    CHECK(build_v1(&context, sizeof(extended_map), 48u,
                   EFI_MEMORY_DESCRIPTOR_VERSION));

    /* Unsupported versions, short/non-aligned strides and truncation reject. */
    CHECK(!build_v1(&context, sizeof(extended_map), 48u,
                    EFI_MEMORY_DESCRIPTOR_VERSION + 1u));
    CHECK(!build_v1(&context, sizeof(extended_map), 39u,
                    EFI_MEMORY_DESCRIPTOR_VERSION));
    CHECK(!build_v1(&context, sizeof(extended_map) - 1u, 48u,
                    EFI_MEMORY_DESCRIPTOR_VERSION));

    /* Overlap is normalized, not dropped or misclassified: a reserved
     * firmware interval wins over the overlapping conventional descriptor. */
    make_desc(&descriptors[1], EFI_LOADER_CODE, 0x100000u, 16u, 0u);
    make_desc(&descriptors[5], EFI_CONVENTIONAL_MEMORY, 0x100000u, 2u, 0u);
    context.map_buffer = descriptors;
    CHECK(build_v1(&context, sizeof(descriptors),
                   sizeof(struct efi_memory_descriptor),
                   EFI_MEMORY_DESCRIPTOR_VERSION));

    /* A zero-page descriptor cannot become a Boot v1 range. */
    make_desc(&descriptors[2], EFI_LOADER_DATA, 0x2000000u, 0u, 0u);
    CHECK(!build_v1(&context, sizeof(descriptors),
                    sizeof(struct efi_memory_descriptor),
                    EFI_MEMORY_DESCRIPTOR_VERSION));
    make_desc(&descriptors[2], EFI_LOADER_DATA, 0x2000000u, 1u, 0u);

    /* A framebuffer overlapping allocator-usable memory is rejected. */
    make_desc(&descriptors[3], EFI_CONVENTIONAL_MEMORY, 0x3000000u, 512u, 0u);
    CHECK(!build_v1(&context, sizeof(descriptors),
                    sizeof(struct efi_memory_descriptor),
                    EFI_MEMORY_DESCRIPTOR_VERSION));
    make_desc(&descriptors[3], 11u, 0x3000000u, 512u, 0u);

    /* A retained kernel segment must be covered by reserved descriptors. */
    make_desc(&descriptors[1], EFI_CONVENTIONAL_MEMORY, 0x100000u, 16u, 0u);
    CHECK(!build_v1(&context, sizeof(descriptors),
                    sizeof(struct efi_memory_descriptor),
                    EFI_MEMORY_DESCRIPTOR_VERSION));
    return 0;
}

static int test_exit_boot_services_retries(void)
{
    static uint8_t map_buffer[2u * sizeof(struct efi_memory_descriptor)];
    static uint8_t boot_storage[EFI_BOOTINFO_PAGES * EFI_PAGE_SIZE]
        __attribute__((aligned(4096)));
    struct efi_context context = {0};

    make_desc(&exit_test_descriptors[0], EFI_LOADER_DATA, 0x6000u,
              EFI_BOOTINFO_PAGES, 0u);
    make_desc(&exit_test_descriptors[1], EFI_CONVENTIONAL_MEMORY,
              0x4000000u, 4096u, 0u);
    context.image = (EFI_HANDLE)(uintptr_t)1u;
    context.get_map = mock_get_memory_map;
    context.exit_boot = mock_exit_boot_services;
    context.map_buffer = map_buffer;
    context.map_capacity = sizeof(map_buffer);
    context.boot_info = boot_storage;
    context.boot_info_phys = 0x6000u;
    context.physical_limit = 1ULL << 36;
    context.device_path_size = 4u;
    context.device_path[0] = 0x7fu;
    context.device_path[1] = 0xffu;
    context.device_path[2] = 4u;
    context.device_path[3] = 0u;

    mock_map_calls = 0u;
    mock_exit_calls = 0u;
    mock_exit_invalid_remaining = 1u;
    memset(mock_exit_keys, 0, sizeof(mock_exit_keys));
    CHECK(leave_boot_services(&context) == EFI_SUCCESS);
    CHECK(mock_map_calls == 2u && mock_exit_calls == 2u);
    CHECK(mock_exit_keys[0] == 1u && mock_exit_keys[1] == 2u);
    CHECK(mock_exit_keys[0] != mock_exit_keys[1]);

    mock_map_calls = 0u;
    mock_exit_calls = 0u;
    mock_exit_invalid_remaining = EFI_EXIT_RETRIES;
    memset(mock_exit_keys, 0, sizeof(mock_exit_keys));
    CHECK(leave_boot_services(&context) == EFI_INVALID_PARAMETER);
    CHECK(mock_map_calls == EFI_EXIT_RETRIES &&
          mock_exit_calls == EFI_EXIT_RETRIES);
    for (uint32_t i = 0u; i < EFI_EXIT_RETRIES; ++i)
        CHECK(mock_exit_keys[i] == i + 1u);

    return 0;
}

static int test_device_path_copy(void)
{
    struct efi_context context = {0};
    struct efi_loaded_image image = {0};
    uint8_t path[] = {
        0x02u,0x01u,0x0cu,0x00u, 0xd0u,0x41u,0x03u,0x0au,
        0,0,0,0,
        0x01u,0x01u,0x06u,0x00u, 1u,3u,
        0x03u,0x02u,0x08u,0x00u, 0u,1u,0u,0u,
        0x7fu,0xffu,0x04u,0x00u
    };
    static const uint8_t malformed_end[] = {
        0x02u,0x01u,0x0cu,0x00u, 0xd0u,0x41u,0x03u,0x0au,
        0,0,0,0,
        0x7fu,0x01u,0x04u,0x00u
    };
    uint8_t handle_marker = 1u;

    context.handle_protocol = mock_handle_protocol;
    image.device_handle = &handle_marker;
    mock_device_path = path;
    CHECK(capture_device_path(&context, &image));
    CHECK(context.device_path_size == sizeof(path));
    CHECK(memcmp(context.device_path, path, sizeof(path)) == 0);

    mock_device_path = malformed_end;
    CHECK(!capture_device_path(&context, &image));

    /* Unterminated path beyond the bounded maximum is never copied. */
    static uint8_t too_long[PROSENJIT_BOOT_UEFI_PATH_MAX + 8u];
    for (uint32_t i = 0u; i < sizeof(too_long); i += 4u) {
        too_long[i] = 1u; too_long[i + 1u] = 1u;
        too_long[i + 2u] = 4u; too_long[i + 3u] = 0u;
    }
    mock_device_path = too_long;
    CHECK(!capture_device_path(&context, &image));
    return 0;
}

int main(void)
{
    CHECK(test_kernel_elf_segment_rollback() == 0);
    CHECK(test_elf_entry_admission() == 0);
    CHECK(test_find_uefi_transition_symbol() == 0);
    CHECK(test_elf_loader_image_overlap() == 0);
    CHECK(test_descriptor_classification() == 0);
    CHECK(test_boot_v1_normalization() == 0);
    CHECK(test_device_path_copy() == 0);
    CHECK(test_exit_boot_services_retries() == 0);
    puts("UEFI loader Boot v1, descriptor/device-path and ExitBootServices contract tests passed");
    return 0;
}
