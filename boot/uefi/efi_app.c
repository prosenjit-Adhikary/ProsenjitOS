#include "efi_types.h"
#include "uefi_loader.h"

#define UEFI_KERNEL_PATH u"\\EFI\\PROSENJIT\\prosenjit-uefi.elf"
#define UEFI_KERNEL_FILE_MAX (128ULL * 1024ULL * 1024ULL)
#define UEFI_MAP_SCRATCH_BYTES (1024ULL * 1024ULL)
#define UEFI_HANDOFF_MMAP_CAP PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES
#define UEFI_ACPI_COPY_MAX 4096u
#define UEFI_EXIT_RETRY_MAX 8u
#define UEFI_PHYSICAL_MAX 0x3FFFFFFFULL
#define UEFI_PAGE_MASK 0xFFFULL

static const struct EFI_GUID g_loaded_image_guid =
    {0x5B1B31A1u,0x9562u,0x11D2u,{0x8Eu,0x3Fu,0x00u,0xA0u,0xC9u,0x69u,0x72u,0x3Bu}};
static const struct EFI_GUID g_simple_fs_guid =
    {0x964E5B22u,0x6459u,0x11D2u,{0x8Eu,0x39u,0x00u,0xA0u,0xC9u,0x69u,0x72u,0x3Bu}};
static const struct EFI_GUID g_device_path_guid =
    {0x09576E91u,0x6D3Fu,0x11D2u,{0x8Eu,0x39u,0x00u,0xA0u,0xC9u,0x69u,0x72u,0x3Bu}};
static const struct EFI_GUID g_gop_guid =
    {0x9042A9DEu,0x23DCu,0x4A38u,{0x96u,0xFBu,0x7Au,0xDEu,0xD0u,0x80u,0x51u,0x6Au}};
static const struct EFI_GUID g_file_info_guid =
    {0x09576E92u,0x6D3Fu,0x11D2u,{0x8Eu,0x39u,0x00u,0xA0u,0xC9u,0x69u,0x72u,0x3Bu}};
static const struct EFI_GUID g_acpi_10_guid =
    {0xEB9D2D30u,0x2D88u,0x11D3u,{0x9Au,0x16u,0x00u,0x90u,0x27u,0x3Fu,0xC1u,0x4Du}};
static const struct EFI_GUID g_acpi_20_guid =
    {0x8868E871u,0xE4F1u,0x11D3u,{0xBCu,0x22u,0x00u,0x80u,0xC7u,0x3Cu,0x88u,0x81u}};

struct elf64_header {
    uint8_t ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t program_offset;
    uint64_t section_offset;
    uint32_t flags;
    uint16_t header_size;
    uint16_t program_entry_size;
    uint16_t program_count;
    uint16_t section_entry_size;
    uint16_t section_count;
    uint16_t section_name_index;
};

struct elf64_program_header {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t virtual_address;
    uint64_t physical_address;
    uint64_t file_size;
    uint64_t memory_size;
    uint64_t alignment;
};

struct loaded_segment {
    uint64_t page_base;
    uint64_t page_bytes;
    uint64_t destination;
    uint64_t file_offset;
    uint64_t file_bytes;
    uint64_t memory_bytes;
    uint32_t flags;
};

typedef void (EFI_SYSV *efi_kernel_entry_t)(uint32_t, uint32_t)
    __attribute__((noreturn));

static void efi_zero(void *ptr, UINTN bytes)
{
    uint8_t *p = ptr;
    for (UINTN i = 0u; i < bytes; ++i)
        p[i] = 0u;
}

static void efi_copy(void *dst, const void *src, UINTN bytes)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (UINTN i = 0u; i < bytes; ++i)
        d[i] = s[i];
}

static int bytes_equal(const uint8_t *a, const uint8_t *b, UINTN bytes)
{
    uint8_t diff = 0u;
    for (UINTN i = 0u; i < bytes; ++i)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

static void efi_log(struct EFI_SYSTEM_TABLE *system_table, const char *ascii)
{
    CHAR16 text[160];
    UINTN n = 0u;
    if (!system_table || !system_table->con_out ||
        !system_table->con_out->output_string || !ascii)
        return;
    while (ascii[n] != '\0' && n + 1u < sizeof(text) / sizeof(text[0])) {
        text[n] = (uint8_t)ascii[n];
        ++n;
    }
    text[n] = 0u;
    (void)system_table->con_out->output_string(system_table->con_out, text);
}

static int guid_equal(const struct EFI_GUID *a, const struct EFI_GUID *b)
{
    return a && b && bytes_equal((const uint8_t *)a, (const uint8_t *)b,
                                  sizeof(*a));
}

static int range_valid(uint64_t base, uint64_t length, uint64_t limit,
                       uint64_t *end_out)
{
    if (length == 0u || base >= limit || length > limit - base)
        return 0;
    if (end_out)
        *end_out = base + length;
    return 1;
}

static EFI_STATUS allocate_pages_max(struct EFI_BOOT_SERVICES *bs,
                                     UINTN pages,
                                     EFI_PHYSICAL_ADDRESS *address)
{
    if (!bs || !bs->allocate_pages || !address || pages == 0u)
        return EFI_INVALID_PARAMETER;
    *address = UEFI_PHYSICAL_MAX;
    EFI_STATUS status = bs->allocate_pages(EFI_ALLOCATE_MAX_ADDRESS,
                                            EFI_LOADER_DATA, pages, address);
    if (EFI_ERROR(status))
        return status;
    if (*address > UEFI_PHYSICAL_MAX ||
        pages > (UEFI_PHYSICAL_MAX + 1u - *address) / PROS_EFI_PAGE_SIZE)
        return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

static EFI_STATUS allocate_zeroed_pages(struct EFI_BOOT_SERVICES *bs,
                                         UINTN pages,
                                         EFI_PHYSICAL_ADDRESS *address)
{
    EFI_STATUS status = allocate_pages_max(bs, pages, address);
    if (EFI_ERROR(status))
        return status;
    efi_zero((void *)(uintptr_t)*address, pages * PROS_EFI_PAGE_SIZE);
    return EFI_SUCCESS;
}

static UINTN pages_for_bytes(uint64_t bytes)
{
    return (UINTN)((bytes + PROS_EFI_PAGE_SIZE - 1u) / PROS_EFI_PAGE_SIZE);
}

static size_t uefi_device_path_size(const struct EFI_DEVICE_PATH_PROTOCOL *path)
{
    size_t total = 0u;
    if (!path)
        return 0u;
    while (total < PROSENJIT_BOOT_UEFI_PATH_MAX) {
        const uint8_t *p = (const uint8_t *)path + total;
        uint16_t length = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
        if (length < 4u || length > PROSENJIT_BOOT_UEFI_PATH_MAX - total)
            return 0u;
        if (p[0] == 0x7Fu) {
            if (p[1] != 0xFFu || length != 4u)
                return 0u;
            return total + length;
        }
        if (p[0] == 0x7Fu && p[1] == 0x01u)
            return 0u;
        total += length;
    }
    return 0u;
}

static uint8_t checksum8(const uint8_t *bytes, size_t length)
{
    uint8_t sum = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    return sum;
}

static size_t capture_acpi_rsdp(struct EFI_SYSTEM_TABLE *st,
                                uint8_t *destination, size_t capacity)
{
    const struct EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *best = 0;
    const struct EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *fallback = 0;
    if (!st || !destination || capacity < 20u ||
        !st->configuration_table || st->number_of_table_entries > 256u)
        return 0u;
    for (UINTN i = 0u; i < st->number_of_table_entries; ++i) {
        const struct EFI_CONFIGURATION_TABLE *entry = &st->configuration_table[i];
        if (!entry->vendor_table)
            continue;
        if (guid_equal(&entry->vendor_guid, &g_acpi_20_guid))
            best = entry->vendor_table;
        else if (guid_equal(&entry->vendor_guid, &g_acpi_10_guid))
            fallback = entry->vendor_table;
    }
    const struct EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *rsdp =
        best ? best : fallback;
    if (!rsdp || !bytes_equal((const uint8_t *)rsdp,
                               (const uint8_t *)"RSD PTR ", 8u) ||
        checksum8((const uint8_t *)rsdp, 20u) != 0u)
        return 0u;
    size_t length = 20u;
    if (rsdp->revision >= 2u) {
        uint32_t declared = rsdp->length;
        if (declared < 36u || declared > UEFI_ACPI_COPY_MAX ||
            declared > capacity ||
            checksum8((const uint8_t *)rsdp, declared) != 0u)
            return 0u;
        length = declared;
    }
    efi_copy(destination, rsdp, length);
    return length;
}

static void capture_gop(struct EFI_BOOT_SERVICES *bs,
                        struct pros_boot_v1_header *header)
{
    struct EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
    EFI_STATUS status;
    if (!bs || !bs->locate_protocol || !header)
        return;
    status = bs->locate_protocol((struct EFI_GUID *)&g_gop_guid, 0,
                                 (void **)&gop);
    if (EFI_ERROR(status) || !gop || !gop->mode || !gop->mode->info)
        return;
    const struct EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = gop->mode->info;
    uint64_t size = gop->mode->frame_buffer_size;
    uint64_t end;
    if (info->horizontal_resolution == 0u || info->vertical_resolution == 0u ||
        info->pixels_per_scan_line < info->horizontal_resolution ||
        info->pixels_per_scan_line > UINT32_MAX / 4u ||
        info->vertical_resolution > UINT32_MAX /
            (info->pixels_per_scan_line * 4u) ||
        size < (uint64_t)info->pixels_per_scan_line *
            info->vertical_resolution * 4u ||
        !range_valid(gop->mode->frame_buffer_base, size,
                     UEFI_PHYSICAL_MAX + 1u, &end))
        return;

    if (info->pixel_format == 0u)
        header->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_RGBX8888;
    else if (info->pixel_format == 1u)
        header->framebuffer_format = PROSENJIT_BOOT_FRAMEBUFFER_BGRX8888;
    else
        return;
    header->framebuffer_phys = gop->mode->frame_buffer_base;
    header->framebuffer_size = size;
    header->framebuffer_width = info->horizontal_resolution;
    header->framebuffer_height = info->vertical_resolution;
    header->framebuffer_pitch = info->pixels_per_scan_line * 4u;
}

static EFI_STATUS read_kernel_file(
    EFI_HANDLE image_handle, struct EFI_SYSTEM_TABLE *st,
    void **file_buffer_out, UINTN *file_size_out,
    EFI_PHYSICAL_ADDRESS *file_buffer_phys_out, UINTN *file_pages_out)
{
    struct EFI_LOADED_IMAGE_PROTOCOL *loaded = 0;
    struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
    struct EFI_FILE_PROTOCOL *root = 0;
    struct EFI_FILE_PROTOCOL *file = 0;
    struct EFI_FILE_INFO_PREFIX *file_info = 0;
    UINTN info_size = 0u;
    EFI_PHYSICAL_ADDRESS file_phys = 0u;
    UINTN file_pages = 0u;
    EFI_STATUS status;

    *file_buffer_out = 0;
    *file_size_out = 0u;
    *file_buffer_phys_out = 0u;
    *file_pages_out = 0u;

    status = st->boot_services->handle_protocol(
        image_handle, (struct EFI_GUID *)&g_loaded_image_guid,
        (void **)&loaded);
    if (EFI_ERROR(status) || !loaded || !loaded->device_handle)
        return EFI_NOT_FOUND;
    status = st->boot_services->handle_protocol(
        loaded->device_handle, (struct EFI_GUID *)&g_simple_fs_guid,
        (void **)&fs);
    if (EFI_ERROR(status) || !fs || !fs->open_volume)
        return EFI_NOT_FOUND;
    status = fs->open_volume(fs, &root);
    if (EFI_ERROR(status) || !root || !root->open)
        return status;
    status = root->open(root, &file, (CHAR16 *)UEFI_KERNEL_PATH,
                        EFI_FILE_MODE_READ, 0u);
    if (EFI_ERROR(status) || !file || !file->get_info || !file->read) {
        (void)root->close(root);
        return EFI_NOT_FOUND;
    }
    status = file->get_info(file, (struct EFI_GUID *)&g_file_info_guid,
                            &info_size, 0);
    if (status != EFI_BUFFER_TOO_SMALL || info_size < sizeof(*file_info) ||
        info_size > 4096u) {
        (void)file->close(file);
        (void)root->close(root);
        return EFI_DEVICE_ERROR;
    }
    status = st->boot_services->allocate_pool(EFI_LOADER_DATA, info_size,
                                               (void **)&file_info);
    if (EFI_ERROR(status) || !file_info) {
        (void)file->close(file);
        (void)root->close(root);
        return status;
    }
    status = file->get_info(file, (struct EFI_GUID *)&g_file_info_guid,
                            &info_size, file_info);
    if (EFI_ERROR(status) || file_info->file_size < sizeof(struct elf64_header) ||
        file_info->file_size > UEFI_KERNEL_FILE_MAX) {
        (void)st->boot_services->free_pool(file_info);
        (void)file->close(file);
        (void)root->close(root);
        return EFI_BAD_BUFFER_SIZE;
    }

    file_pages = pages_for_bytes(file_info->file_size);
    status = allocate_zeroed_pages(st->boot_services, file_pages, &file_phys);
    if (EFI_ERROR(status)) {
        (void)st->boot_services->free_pool(file_info);
        (void)file->close(file);
        (void)root->close(root);
        return status;
    }
    UINTN read_size = (UINTN)file_info->file_size;
    status = file->read(file, &read_size, (void *)(uintptr_t)file_phys);
    uint64_t expected_size = file_info->file_size;
    (void)st->boot_services->free_pool(file_info);
    (void)file->close(file);
    (void)root->close(root);
    if (EFI_ERROR(status) || read_size != expected_size) {
        (void)st->boot_services->free_pages(file_phys, file_pages);
        return EFI_DEVICE_ERROR;
    }
    *file_buffer_out = (void *)(uintptr_t)file_phys;
    *file_size_out = read_size;
    *file_buffer_phys_out = file_phys;
    *file_pages_out = file_pages;
    return EFI_SUCCESS;
}

static int load_kernel_elf(struct EFI_BOOT_SERVICES *bs,
                           const void *file, size_t file_size,
                           struct loaded_segment *segments,
                           size_t segment_capacity, size_t *segment_count,
                           uint64_t *entry_out,
                           struct pros_efi_reserved_range *reserved,
                           size_t reserved_capacity, size_t *reserved_count)
{
    const struct elf64_header *eh = file;
    size_t count = 0u;
    int entry_executable = 0;
    if (!eh || !segments || !segment_count || !entry_out ||
        !reserved || !reserved_count || file_size < sizeof(*eh) ||
        eh->ident[0] != 0x7Fu || eh->ident[1] != 'E' ||
        eh->ident[2] != 'L' || eh->ident[3] != 'F' ||
        eh->ident[4] != 2u || eh->ident[5] != 1u ||
        eh->ident[6] != 1u || eh->type != 2u || eh->machine != 62u ||
        eh->version != 1u || eh->header_size != sizeof(*eh) ||
        eh->program_entry_size != sizeof(struct elf64_program_header) ||
        eh->program_count == 0u || eh->program_count > 128u ||
        eh->program_offset > file_size ||
        (uint64_t)eh->program_count * eh->program_entry_size >
            file_size - eh->program_offset)
        return -1;

    for (uint32_t i = 0u; i < eh->program_count; ++i) {
        const struct elf64_program_header *ph =
            (const struct elf64_program_header *)((const uint8_t *)file +
                eh->program_offset + (uint64_t)i * eh->program_entry_size);
        uint64_t end, page_base, page_end, page_bytes;
        if (ph->type != 1u)
            continue;
        if (count >= segment_capacity || ph->memory_size == 0u ||
            ph->file_size > ph->memory_size || ph->virtual_address !=
                ph->physical_address ||
            ph->virtual_address < 0x00100000ULL ||
            ph->virtual_address >= (1ULL << 30) ||
            ph->memory_size > (1ULL << 30) - ph->virtual_address ||
            ph->offset > file_size || ph->file_size > file_size - ph->offset ||
            (ph->alignment > 1u &&
             ((ph->alignment & (ph->alignment - 1u)) != 0u ||
              (ph->virtual_address & (ph->alignment - 1u)) !=
              (ph->offset & (ph->alignment - 1u)))) ||
            ((ph->flags & 0x1u) && (ph->flags & 0x2u)))
            return -1;
        end = ph->virtual_address + ph->memory_size;
        page_base = ph->virtual_address & ~UEFI_PAGE_MASK;
        if (end > UINT64_MAX - UEFI_PAGE_MASK)
            return -1;
        page_end = (end + UEFI_PAGE_MASK) & ~UEFI_PAGE_MASK;
        if (page_end <= page_base || page_end > (1ULL << 30))
            return -1;
        page_bytes = page_end - page_base;
        for (size_t j = 0u; j < count; ++j) {
            uint64_t other_end = segments[j].page_base +
                                 segments[j].page_bytes;
            if (page_base < other_end &&
                segments[j].page_base < page_end)
                return -1;
        }
        segments[count] = (struct loaded_segment){
            .page_base = page_base,
            .page_bytes = page_bytes,
            .destination = ph->virtual_address,
            .file_offset = ph->offset,
            .file_bytes = ph->file_size,
            .memory_bytes = ph->memory_size,
            .flags = ph->flags
        };
        if ((ph->flags & 0x1u) &&
            eh->entry >= ph->virtual_address && eh->entry < end)
            entry_executable = 1;
        ++count;
    }
    if (count == 0u || !entry_executable ||
        count > reserved_capacity || reserved_capacity - count < 8u)
        return -1;

    /* Reserve every fixed-address PT_LOAD interval before asking firmware. */
    for (size_t i = 0u; i < count; ++i) {
        reserved[i].base = segments[i].page_base;
        reserved[i].length = segments[i].page_bytes;
    }

    for (size_t i = 0u; i < count; ++i) {
        EFI_PHYSICAL_ADDRESS address = segments[i].page_base;
        UINTN pages = pages_for_bytes(segments[i].page_bytes);
        EFI_STATUS status = bs->allocate_pages(
            EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, pages, &address);
        if (EFI_ERROR(status) || address != segments[i].page_base) {
            for (size_t j = 0u; j < i; ++j)
                (void)bs->free_pages(segments[j].page_base,
                                    pages_for_bytes(segments[j].page_bytes));
            return -1;
        }
        efi_zero((void *)(uintptr_t)address, segments[i].page_bytes);
        efi_copy((void *)(uintptr_t)segments[i].destination,
                 (const uint8_t *)file + segments[i].file_offset,
                 (UINTN)segments[i].file_bytes);
    }

    *segment_count = count;
    *reserved_count = count;
    *entry_out = eh->entry;
    return 0;
}

static int device_path_copy(
    struct EFI_BOOT_SERVICES *bs, EFI_HANDLE device_handle,
    uint8_t *destination, size_t capacity, size_t *size_out)
{
    struct EFI_DEVICE_PATH_PROTOCOL *path = 0;
    EFI_STATUS status = bs->handle_protocol(
        device_handle, (struct EFI_GUID *)&g_device_path_guid, (void **)&path);
    size_t path_size;
    if (EFI_ERROR(status) || !path)
        return -1;
    path_size = uefi_device_path_size(path);
    if (path_size == 0u)
        return -1;
    return pros_efi_device_path_encode(path, path_size,
                                       destination, capacity, size_out);
}

static size_t uefi_gop_capture(struct EFI_BOOT_SERVICES *bs,
                               struct pros_boot_v1_header *header)
{
    capture_gop(bs, header);
    return 0u;
}

static EFI_STATUS allocate_boot_buffers(
    struct EFI_BOOT_SERVICES *bs,
    EFI_PHYSICAL_ADDRESS *handoff_phys, UINTN *handoff_pages,
    EFI_PHYSICAL_ADDRESS *map_phys, UINTN *map_pages)
{
    const uint64_t handoff_bytes =
        sizeof(struct pros_boot_v1_header) +
        UEFI_HANDOFF_MMAP_CAP * sizeof(struct pros_boot_v1_mmap_entry) +
        16u + PROSENJIT_BOOT_UEFI_PATH_MAX + UEFI_ACPI_COPY_MAX + 16u;
    *handoff_pages = pages_for_bytes(handoff_bytes);
    *map_pages = pages_for_bytes(UEFI_MAP_SCRATCH_BYTES);
    EFI_STATUS status = allocate_zeroed_pages(bs, *handoff_pages, handoff_phys);
    if (EFI_ERROR(status))
        return status;
    status = allocate_zeroed_pages(bs, *map_pages, map_phys);
    if (EFI_ERROR(status)) {
        (void)bs->free_pages(*handoff_phys, *handoff_pages);
        return status;
    }
    return EFI_SUCCESS;
}

static int build_boot_v1(
    struct EFI_SYSTEM_TABLE *st, struct EFI_BOOT_SERVICES *bs,
    EFI_PHYSICAL_ADDRESS handoff_phys, UINTN handoff_pages,
    EFI_PHYSICAL_ADDRESS map_phys, UINTN map_pages,
    UINTN map_bytes, UINTN descriptor_size, uint32_t descriptor_version,
    UINTN map_key, const struct pros_efi_reserved_range *kernel_ranges,
    size_t kernel_range_count)
{
    (void)map_key;
    uint8_t *allocation = (uint8_t *)(uintptr_t)handoff_phys;
    struct pros_boot_v1_header *header = (struct pros_boot_v1_header *)allocation;
    struct pros_boot_v1_mmap_entry *mmap =
        (struct pros_boot_v1_mmap_entry *)(allocation +
            sizeof(struct pros_boot_v1_header));
    const size_t path_offset =
        sizeof(struct pros_boot_v1_header) +
        UEFI_HANDOFF_MMAP_CAP * sizeof(struct pros_boot_v1_mmap_entry);
    const size_t acpi_offset =
        path_offset + 16u + PROSENJIT_BOOT_UEFI_PATH_MAX;
    size_t path_bytes = 0u, mmap_count = 0u, rsdp_bytes;
    struct pros_efi_reserved_range reserved[PROS_EFI_RESERVED_RANGE_MAX_COUNT];
    size_t reserved_count = kernel_range_count;
    uint64_t handoff_length = handoff_pages * PROS_EFI_PAGE_SIZE;
    uint64_t map_length = map_pages * PROS_EFI_PAGE_SIZE;
    uint64_t map_end;

    if (reserved_count + 2u > PROS_EFI_RESERVED_RANGE_MAX_COUNT ||
        map_bytes > map_length || map_bytes == 0u ||
        !range_valid(map_phys, map_length, UEFI_PHYSICAL_MAX + 1u, &map_end))
        return -1;
    for (size_t i = 0u; i < kernel_range_count; ++i)
        reserved[i] = kernel_ranges[i];
    reserved[reserved_count++] = (struct pros_efi_reserved_range){
        handoff_phys, handoff_length
    };
    reserved[reserved_count++] = (struct pros_efi_reserved_range){
        map_phys, map_length
    };

    efi_zero(allocation, (UINTN)handoff_length);
    if (device_path_copy(bs, ((struct EFI_LOADED_IMAGE_PROTOCOL *)0)->device_handle,
                         allocation + path_offset, 0u, &path_bytes) != 0)
        return -1;
    /* The caller fills the UEFI device path after it has the loaded-image handle. */
    (void)path_bytes;
    return -1;
}

static int build_boot_v1(
    uint8_t *allocation, EFI_PHYSICAL_ADDRESS handoff_phys,
    EFI_PHYSICAL_ADDRESS map_phys, UINTN map_bytes, UINTN descriptor_size,
    uint32_t descriptor_version,
    const struct pros_efi_reserved_range *kernel_ranges,
    size_t kernel_range_count, size_t path_bytes, size_t rsdp_bytes,
    uint64_t physical_limit)
{
    struct pros_boot_v1_header *header = (struct pros_boot_v1_header *)allocation;
    struct pros_boot_v1_mmap_entry *mmap =
        (struct pros_boot_v1_mmap_entry *)(allocation +
            sizeof(struct pros_boot_v1_header));
    const size_t path_offset =
        sizeof(struct pros_boot_v1_header) +
        UEFI_HANDOFF_MMAP_CAP * sizeof(struct pros_boot_v1_mmap_entry);
    const size_t acpi_offset =
        path_offset + 16u + PROSENJIT_BOOT_UEFI_PATH_MAX;
    struct pros_efi_reserved_range reserved[PROS_EFI_RESERVED_RANGE_MAX_COUNT];
    size_t reserved_count = kernel_range_count;
    size_t mmap_count = 0u;
    uint64_t handoff_length = pages_for_bytes(
        sizeof(struct pros_boot_v1_header) +
        UEFI_HANDOFF_MMAP_CAP * sizeof(struct pros_boot_v1_mmap_entry) +
        16u + PROSENJIT_BOOT_UEFI_PATH_MAX + UEFI_ACPI_COPY_MAX + 16u) *
        PROS_EFI_PAGE_SIZE;
    uint64_t map_length = pages_for_bytes(UEFI_MAP_SCRATCH_BYTES) *
                          PROS_EFI_PAGE_SIZE;
    uint64_t path_end, total_size;

    if (!allocation || kernel_range_count + 2u >
            PROS_EFI_RESERVED_RANGE_MAX_COUNT ||
        path_bytes < 16u ||
        path_bytes > 16u + PROSENJIT_BOOT_UEFI_PATH_MAX ||
        rsdp_bytes > UEFI_ACPI_COPY_MAX ||
        map_bytes == 0u || map_bytes > map_length)
        return -1;
    path_end = path_offset + path_bytes;
    total_size = rsdp_bytes != 0u ? acpi_offset + rsdp_bytes : path_end;
    total_size = (total_size + 7u) & ~7ULL;
    if (total_size > PROSENJIT_BOOT_V1_MAX_SIZE ||
        total_size > handoff_length)
        return -1;

    for (size_t i = 0u; i < kernel_range_count; ++i)
        reserved[i] = kernel_ranges[i];
    reserved[reserved_count++] = (struct pros_efi_reserved_range){
        handoff_phys, handoff_length
    };
    reserved[reserved_count++] = (struct pros_efi_reserved_range){
        map_phys, map_length
    };

    if (pros_efi_memory_map_normalize(
            (const void *)(uintptr_t)map_phys, (size_t)map_bytes,
            descriptor_size, descriptor_version, physical_limit,
            reserved, reserved_count, mmap, UEFI_HANDOFF_MMAP_CAP,
            &mmap_count) != 0 ||
        mmap_count == 0u || mmap_count > UEFI_HANDOFF_MMAP_CAP)
        return -1;

    header->magic = PROSENJIT_BOOT_V1_MAGIC;
    header->version = PROSENJIT_BOOT_V1_VERSION;
    header->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
    header->total_size = (uint32_t)total_size;
    header->flags = 0u;
    header->self_phys = handoff_phys;
    header->mmap_offset = sizeof(*header);
    header->mmap_count = (uint32_t)mmap_count;
    header->mmap_entry_size = sizeof(struct pros_boot_v1_mmap_entry);
    header->modules_offset = 0u;
    header->modules_count = 0u;
    header->module_entry_size = 0u;
    header->acpi_rsdp_phys = rsdp_bytes != 0u
        ? handoff_phys + acpi_offset : 0u;
    header->acpi_rsdp_size = (uint32_t)rsdp_bytes;
    header->boot_device_offset = (uint32_t)path_offset;
    header->boot_device_size = (uint32_t)path_bytes;
    header->boot_device_kind = PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1;
    for (size_t i = 0u; i < sizeof(header->reserved); ++i)
        header->reserved[i] = 0u;
    return 0;
}

static uint64_t efi_physical_limit(void)
{
    uint32_t max_leaf = 0u, eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ volatile ("cpuid" : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(0x80000000u), "c"(0u));
    if (max_leaf >= 0x80000008u) {
        __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                          : "a"(0x80000008u), "c"(0u));
        uint32_t bits = eax & 0xFFu;
        if (bits >= 32u && bits <= 52u)
            return 1ULL << bits;
    }
    return 1ULL << 36;
}

static EFI_STATUS efi_fail(struct EFI_SYSTEM_TABLE *st, EFI_STATUS status,
                           const char *message)
{
    efi_log(st, "ProsenjitOS UEFI loader: ");
    efi_log(st, message);
    efi_log(st, "\r\n");
    return status;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image_handle,
                           struct EFI_SYSTEM_TABLE *system_table)
{
    struct EFI_BOOT_SERVICES *bs;
    struct EFI_LOADED_IMAGE_PROTOCOL *loaded = 0;
    EFI_PHYSICAL_ADDRESS handoff_phys = 0u, map_phys = 0u;
    UINTN handoff_pages = 0u, map_pages = 0u;
    EFI_PHYSICAL_ADDRESS file_phys = 0u;
    UINTN file_pages = 0u, file_size = 0u;
    void *file_buffer = 0;
    struct loaded_segment segments[128];
    struct pros_efi_reserved_range kernel_ranges[128];
    size_t segment_count = 0u, reserved_count = 0u;
    uint64_t kernel_entry = 0u;
    uint8_t *handoff;
    const size_t path_offset =
        sizeof(struct pros_boot_v1_header) +
        UEFI_HANDOFF_MMAP_CAP * sizeof(struct pros_boot_v1_mmap_entry);
    const size_t acpi_offset =
        path_offset + 16u + PROSENJIT_BOOT_UEFI_PATH_MAX;
    size_t path_bytes = 0u, rsdp_bytes;
    uint64_t physical_limit;
    int exit_attempted = 0;

    if (!system_table ||
        system_table->header.signature != 0x5453595320494249ULL ||
        system_table->header.header_size < sizeof(*system_table) ||
        system_table->header.revision < 0x00020000u ||
        !system_table->boot_services)
        return EFI_INVALID_PARAMETER;
    bs = system_table->boot_services;
    if (bs->header.signature != 0x56524553544F4F42ULL ||
        !bs->allocate_pages || !bs->free_pages || !bs->get_memory_map ||
        !bs->handle_protocol || !bs->allocate_pool || !bs->free_pool ||
        !bs->exit_boot_services)
        return efi_fail(system_table, EFI_UNSUPPORTED,
                        "required Boot Services are unavailable");

    EFI_STATUS status = bs->handle_protocol(
        image_handle, (struct EFI_GUID *)&g_loaded_image_guid,
        (void **)&loaded);
    if (EFI_ERROR(status) || !loaded || !loaded->device_handle)
        return efi_fail(system_table, EFI_NOT_FOUND,
                        "loaded-image device handle unavailable");

    status = allocate_boot_buffers(bs, &handoff_phys, &handoff_pages,
                                   &map_phys, &map_pages);
    if (EFI_ERROR(status))
        return efi_fail(system_table, status,
                        "could not allocate low-memory boot handoff buffers");
    handoff = (uint8_t *)(uintptr_t)handoff_phys;

    if (device_path_copy(bs, loaded->device_handle,
                         handoff + path_offset,
                         16u + PROSENJIT_BOOT_UEFI_PATH_MAX,
                         &path_bytes) != 0)
        return efi_fail(system_table, EFI_DEVICE_ERROR,
                        "loaded-image device path is malformed or oversized");
    rsdp_bytes = capture_acpi_rsdp(system_table,
                                   handoff + acpi_offset,
                                   UEFI_ACPI_COPY_MAX);
    struct pros_boot_v1_header *header =
        (struct pros_boot_v1_header *)(uintptr_t)handoff_phys;
    efi_zero(header, sizeof(*header));
    (void)uefi_gop_capture(bs, header);

    status = read_kernel_file(image_handle, system_table,
                              &file_buffer, &file_size,
                              &file_phys, &file_pages);
    if (EFI_ERROR(status))
        return efi_fail(system_table, status,
                        "cannot read EFI/PROSENJIT/prosenjit-uefi.elf");
    if (load_kernel_elf(bs, file_buffer, file_size, segments,
                        sizeof(segments) / sizeof(segments[0]),
                        &segment_count, &kernel_entry,
                        kernel_ranges,
                        sizeof(kernel_ranges) / sizeof(kernel_ranges[0]),
                        &reserved_count) != 0) {
        (void)bs->free_pages(file_phys, file_pages);
        return efi_fail(system_table, EFI_LOAD_ERROR,
                        "kernel ELF segments are invalid or cannot be allocated");
    }
    status = bs->free_pages(file_phys, file_pages);
    if (EFI_ERROR(status))
        return efi_fail(system_table, status,
                        "could not release the temporary kernel file buffer");
    file_buffer = 0;
    file_phys = 0u;
    file_pages = 0u;
    physical_limit = efi_physical_limit();

    for (uint32_t attempt = 0u; attempt < UEFI_EXIT_RETRY_MAX; ++attempt) {
        UINTN map_bytes = map_pages * PROS_EFI_PAGE_SIZE;
        UINTN map_key = 0u, descriptor_size = 0u;
        uint32_t descriptor_version = 0u;
        status = bs->get_memory_map(
            &map_bytes, (struct EFI_MEMORY_DESCRIPTOR *)(uintptr_t)map_phys,
            &map_key, &descriptor_size, &descriptor_version);
        if (EFI_ERROR(status)) {
            if (exit_attempted)
                break;
            return efi_fail(system_table, status,
                            "GetMemoryMap failed or descriptor buffer exhausted");
        }

        if (build_boot_v1(handoff, handoff_phys, map_phys, map_bytes,
                          descriptor_size, descriptor_version,
                          kernel_ranges, segment_count,
                          path_bytes, rsdp_bytes, physical_limit) != 0) {
            if (exit_attempted)
                break;
            return efi_fail(system_table, EFI_LOAD_ERROR,
                            "firmware map cannot be normalized into Boot Protocol v1");
        }

        status = bs->exit_boot_services(image_handle, map_key);
        if (status == EFI_SUCCESS) {
            efi_kernel_entry_t entry = (efi_kernel_entry_t)(uintptr_t)kernel_entry;
            entry(PROSENJIT_BOOT_V1_MAGIC, (uint32_t)handoff_phys);
        }
        exit_attempted = 1;
        if (status != EFI_INVALID_PARAMETER)
            break;
    }

    /* No console or firmware service is touched after the first failed exit. */
    for (;;)
        __asm__ volatile ("cli; hlt");
}
