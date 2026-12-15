#include <string.h>
#include "abi/windows_pe.h"

#define PE_DOS_HEADER_SIZE 0x40u
#define PE_SIGNATURE_SIZE 4u
#define PE_COFF_HEADER_SIZE 20u
#define PE_OPTIONAL_FIXED_SIZE 112u
#define PE_SECTION_HEADER_SIZE 40u
#define PE_DIRECTORY_EXPORT 0u
#define PE_DIRECTORY_IMPORT 1u
#define PE_DIRECTORY_BASERELOC 5u
#define PE_SCN_MEM_EXECUTE 0x20000000u
#define PE_PAGE_SIZE 4096u

static uint16_t pe_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t pe_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t pe_u64(const uint8_t *p)
{
    return (uint64_t)pe_u32(p) | ((uint64_t)pe_u32(p + 4u) << 32);
}

static int pe_range(uint64_t offset, uint64_t length, uint64_t limit)
{
    return offset <= limit && length <= limit - offset;
}

static int pe_power_of_two(uint32_t value)
{
    return value != 0u && (value & (value - 1u)) == 0u;
}

static int pe_directory_valid(uint32_t rva, uint32_t size,
                              uint32_t image_size)
{
    if (rva == 0u || size == 0u)
        return rva == 0u && size == 0u;
    return rva < image_size && size <= image_size - rva;
}

static uint64_t pe_align_down(uint64_t value, uint64_t alignment)
{
    return value & ~(alignment - 1u);
}

static int pe_align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    if (value > UINT64_MAX - (alignment - 1u))
        return -1;
    *out = (value + alignment - 1u) & ~(alignment - 1u);
    return 0;
}

int pros_win_pe_parse(const uint8_t *file, uint64_t file_size,
                      struct pros_win_pe_image *out)
{
    uint32_t pe_offset, optional_offset, section_offset;
    uint32_t image_size, headers_size, section_alignment, file_alignment;
    uint32_t directory_count, available_directories;
    uint16_t section_count, optional_size;
    uint64_t table_size, section_table_end;
    int entry_is_executable = 0;
    struct pros_win_pe_image parsed = {0};

    if (!file || !out)
        return PROS_WIN_PE_EINVAL;
    if (file_size < PE_DOS_HEADER_SIZE ||
        file_size > PROS_WIN_PE_MAX_FILE_SIZE)
        return PROS_WIN_PE_EBOUNDS;
    if (file[0] != 'M' || file[1] != 'Z')
        return PROS_WIN_PE_EFORMAT;

    pe_offset = pe_u32(file + 0x3Cu);
    if (!pe_range(pe_offset, PE_SIGNATURE_SIZE + PE_COFF_HEADER_SIZE,
                  file_size))
        return PROS_WIN_PE_EBOUNDS;
    if (file[pe_offset] != 'P' || file[pe_offset + 1u] != 'E' ||
        file[pe_offset + 2u] != 0u || file[pe_offset + 3u] != 0u)
        return PROS_WIN_PE_EFORMAT;

    const uint8_t *coff = file + pe_offset + PE_SIGNATURE_SIZE;
    if (pe_u16(coff) != PROS_WIN_PE_MACHINE_AMD64)
        return PROS_WIN_PE_ENOTSUP;
    section_count = pe_u16(coff + 2u);
    optional_size = pe_u16(coff + 16u);
    if (section_count == 0u || section_count > PROS_WIN_PE_MAX_SECTIONS)
        return PROS_WIN_PE_ENOTSUP;

    optional_offset = pe_offset + PE_SIGNATURE_SIZE + PE_COFF_HEADER_SIZE;
    if (optional_size < PE_OPTIONAL_FIXED_SIZE ||
        !pe_range(optional_offset, optional_size, file_size))
        return PROS_WIN_PE_EBOUNDS;
    const uint8_t *optional = file + optional_offset;
    if (pe_u16(optional) != PROS_WIN_PE_OPTIONAL_MAGIC_PE32_PLUS)
        return PROS_WIN_PE_ENOTSUP;

    section_alignment = pe_u32(optional + 32u);
    file_alignment = pe_u32(optional + 36u);
    image_size = pe_u32(optional + 56u);
    headers_size = pe_u32(optional + 60u);
    directory_count = pe_u32(optional + 108u);
    available_directories = (optional_size - PE_OPTIONAL_FIXED_SIZE) / 8u;

    if (!pe_power_of_two(section_alignment) ||
        !pe_power_of_two(file_alignment) ||
        file_alignment > 0x10000u ||
        (file_alignment < 512u &&
         section_alignment != file_alignment) ||
        section_alignment < file_alignment ||
        image_size == 0u || image_size > PROS_WIN_PE_MAX_IMAGE_SIZE ||
        image_size % section_alignment != 0u ||
        headers_size == 0u || headers_size > file_size ||
        headers_size > image_size || headers_size % file_alignment != 0u ||
        directory_count > available_directories ||
        directory_count > 16u)
        return PROS_WIN_PE_EFORMAT;

    table_size = (uint64_t)section_count * PE_SECTION_HEADER_SIZE;
    section_offset = optional_offset + optional_size;
    if (!pe_range(section_offset, table_size, file_size))
        return PROS_WIN_PE_EBOUNDS;
    section_table_end = (uint64_t)section_offset + table_size;
    if (section_table_end > headers_size)
        return PROS_WIN_PE_EFORMAT;

    parsed.preferred_image_base = pe_u64(optional + 24u);
    parsed.entry_rva = pe_u32(optional + 16u);
    parsed.image_size = image_size;
    parsed.headers_size = headers_size;
    parsed.section_alignment = section_alignment;
    parsed.file_alignment = file_alignment;
    parsed.subsystem = pe_u16(optional + 68u);
    parsed.section_count = section_count;

    if (directory_count > PE_DIRECTORY_EXPORT) {
        const uint8_t *directory = optional + PE_OPTIONAL_FIXED_SIZE +
                                   PE_DIRECTORY_EXPORT * 8u;
        parsed.export_rva = pe_u32(directory);
        parsed.export_size = pe_u32(directory + 4u);
        if (!pe_directory_valid(parsed.export_rva, parsed.export_size,
                                image_size))
            return PROS_WIN_PE_EBOUNDS;
    }
    if (directory_count > PE_DIRECTORY_IMPORT) {
        const uint8_t *directory = optional + PE_OPTIONAL_FIXED_SIZE +
                                   PE_DIRECTORY_IMPORT * 8u;
        parsed.import_rva = pe_u32(directory);
        parsed.import_size = pe_u32(directory + 4u);
        if (!pe_directory_valid(parsed.import_rva, parsed.import_size,
                                image_size))
            return PROS_WIN_PE_EBOUNDS;
    }
    if (directory_count > PE_DIRECTORY_BASERELOC) {
        const uint8_t *directory = optional + PE_OPTIONAL_FIXED_SIZE +
                                   PE_DIRECTORY_BASERELOC * 8u;
        parsed.relocation_rva = pe_u32(directory);
        parsed.relocation_size = pe_u32(directory + 4u);
        if (!pe_directory_valid(parsed.relocation_rva,
                                parsed.relocation_size, image_size))
            return PROS_WIN_PE_EBOUNDS;
    }

    /*
     * Only base relocations are implemented by the current execution path.
     * Record every other present directory so the kernel loader can reject
     * imports, TLS callbacks, unwind metadata, delay imports, CLR images, etc.
     * Directory 4 is a file-offset certificate table; it is still unsupported.
     */
    for (uint32_t i = 0u; i < directory_count; ++i) {
        if (i == PE_DIRECTORY_EXPORT || i == PE_DIRECTORY_BASERELOC)
            continue;
        const uint8_t *directory = optional + PE_OPTIONAL_FIXED_SIZE + i * 8u;
        if (pe_u32(directory) != 0u || pe_u32(directory + 4u) != 0u)
            parsed.unsupported_directory_mask |= (1u << i);
    }

    for (uint16_t i = 0u; i < section_count; ++i) {
        const uint8_t *raw = file + section_offset +
                             (uint64_t)i * PE_SECTION_HEADER_SIZE;
        struct pros_win_pe_section *section = &parsed.sections[i];
        uint64_t extent, virtual_end, mapped_start, mapped_end;

        for (uint32_t n = 0u; n < sizeof(section->name); ++n)
            section->name[n] = raw[n];
        section->virtual_size = pe_u32(raw + 8u);
        section->virtual_address = pe_u32(raw + 12u);
        section->raw_size = pe_u32(raw + 16u);
        section->raw_offset = pe_u32(raw + 20u);
        section->characteristics = pe_u32(raw + 36u);

        extent = section->virtual_size > section->raw_size
                     ? section->virtual_size : section->raw_size;
        if (extent == 0u ||
            section->virtual_address < headers_size ||
            section->virtual_address % section_alignment != 0u ||
            extent > image_size ||
            section->virtual_address > image_size - extent)
            return PROS_WIN_PE_EBOUNDS;
        virtual_end = (uint64_t)section->virtual_address + extent;
        if ((section->characteristics & 0x80000000u) != 0u &&
            (section->characteristics & PE_SCN_MEM_EXECUTE) != 0u)
            return PROS_WIN_PE_ECONFLICT;

        if (section->raw_size != 0u) {
            if (section->raw_offset < headers_size ||
                section->raw_offset % file_alignment != 0u ||
                section->raw_size % file_alignment != 0u ||
                !pe_range(section->raw_offset, section->raw_size, file_size))
                return PROS_WIN_PE_EBOUNDS;
            for (uint16_t j = 0u; j < i; ++j) {
                const struct pros_win_pe_section *previous = &parsed.sections[j];
                if (previous->raw_size != 0u &&
                    section->raw_offset <
                        (uint64_t)previous->raw_offset + previous->raw_size &&
                    previous->raw_offset <
                        (uint64_t)section->raw_offset + section->raw_size)
                    return PROS_WIN_PE_ECONFLICT;
            }
        } else if (section->raw_offset != 0u) {
            return PROS_WIN_PE_EFORMAT;
        }

        mapped_start = pe_align_down(section->virtual_address, PE_PAGE_SIZE);
        if (pe_align_up(virtual_end, PE_PAGE_SIZE, &mapped_end) != 0 ||
            mapped_end > image_size)
            return PROS_WIN_PE_EBOUNDS;

        for (uint16_t j = 0u; j < i; ++j) {
            const struct pros_win_pe_section *previous = &parsed.sections[j];
            uint64_t previous_extent =
                previous->virtual_size > previous->raw_size
                    ? previous->virtual_size : previous->raw_size;
            uint64_t previous_end =
                (uint64_t)previous->virtual_address + previous_extent;
            uint64_t previous_start_page =
                pe_align_down(previous->virtual_address, PE_PAGE_SIZE);
            uint64_t previous_end_page;
            if (pe_align_up(previous_end, PE_PAGE_SIZE,
                            &previous_end_page) != 0)
                return PROS_WIN_PE_EBOUNDS;
            if (mapped_start < previous_end_page &&
                previous_start_page < mapped_end)
                return PROS_WIN_PE_ECONFLICT;
        }

        if ((section->characteristics & PE_SCN_MEM_EXECUTE) != 0u &&
            parsed.entry_rva >= section->virtual_address &&
            parsed.entry_rva < virtual_end)
            entry_is_executable = 1;
    }

    if (parsed.entry_rva == 0u || parsed.entry_rva >= image_size ||
        !entry_is_executable)
        return PROS_WIN_PE_EFORMAT;

    *out = parsed;
    return PROS_WIN_PE_OK;
}

#define PE_EXPORT_DIRECTORY_SIZE 40u
#define PE_EXPORT_MAX_STRING 4096u

struct pe_export_view {
    uint32_t ordinal_base;
    uint32_t function_count;
    uint32_t name_count;
    uint32_t functions_rva;
    uint32_t names_rva;
    uint32_t ordinals_rva;
};

static int pe_export_string_length(const uint8_t *image, uint32_t image_size,
                                   uint32_t rva, uint32_t limit,
                                   uint32_t *length_out)
{
    uint32_t length = 0u;
    if (!image || !length_out || rva >= image_size ||
        limit > image_size - rva)
        return -1;
    while (length < limit && image[rva + length] != 0u)
        ++length;
    if (length == limit || length > PE_EXPORT_MAX_STRING)
        return -1;
    *length_out = length;
    return 0;
}

static int pe_export_view_init(const uint8_t *image, uint32_t image_size,
                               const struct pros_win_pe_image *metadata,
                               struct pe_export_view *view)
{
    const uint8_t *directory;
    uint32_t module_name_rva, module_name_length;
    uint64_t function_bytes, name_bytes, ordinal_bytes;
    if (!image || !metadata || !view || image_size == 0u ||
        metadata->image_size != image_size ||
        metadata->export_rva == 0u || metadata->export_size < PE_EXPORT_DIRECTORY_SIZE ||
        !pe_range(metadata->export_rva, metadata->export_size, image_size))
        return PROS_WIN_PE_EINVAL;
    directory = image + metadata->export_rva;
    view->ordinal_base = pe_u32(directory + 16u);
    view->function_count = pe_u32(directory + 20u);
    view->name_count = pe_u32(directory + 24u);
    view->functions_rva = pe_u32(directory + 28u);
    view->names_rva = pe_u32(directory + 32u);
    view->ordinals_rva = pe_u32(directory + 36u);
    module_name_rva = pe_u32(directory + 12u);
    if (view->function_count == 0u ||
        view->function_count > image_size / sizeof(uint32_t) ||
        view->name_count > image_size / sizeof(uint32_t) ||
        view->functions_rva == 0u ||
        (uint64_t)view->ordinal_base + view->function_count - 1u > UINT32_MAX ||
        (view->name_count != 0u &&
         (view->names_rva == 0u || view->ordinals_rva == 0u)) ||
        module_name_rva == 0u)
        return PROS_WIN_PE_EFORMAT;
    function_bytes = (uint64_t)view->function_count * sizeof(uint32_t);
    name_bytes = (uint64_t)view->name_count * sizeof(uint32_t);
    ordinal_bytes = (uint64_t)view->name_count * sizeof(uint16_t);
    if (!pe_range(view->functions_rva, function_bytes, image_size) ||
        !pe_range(view->names_rva, name_bytes, image_size) ||
        !pe_range(view->ordinals_rva, ordinal_bytes, image_size))
        return PROS_WIN_PE_EBOUNDS;
    if (pe_export_string_length(image, image_size, module_name_rva,
                                image_size - module_name_rva,
                                &module_name_length) != 0)
        return PROS_WIN_PE_EBOUNDS;
    uint64_t export_end = (uint64_t)metadata->export_rva +
                          metadata->export_size;
    for (uint32_t i = 0u; i < view->function_count; ++i) {
        uint32_t function_rva = pe_u32(image + view->functions_rva +
                                       (uint64_t)i * sizeof(uint32_t));
        if (function_rva != 0u && function_rva >= image_size)
            return PROS_WIN_PE_EBOUNDS;
        if (function_rva >= metadata->export_rva &&
            function_rva < export_end) {
            uint32_t forwarder_length;
            if (pe_export_string_length(image, image_size, function_rva,
                    (uint32_t)(export_end - function_rva),
                    &forwarder_length) != 0)
                return PROS_WIN_PE_EBOUNDS;
        }
    }
    for (uint32_t i = 0u; i < view->name_count; ++i) {
        uint32_t name_rva = pe_u32(image + view->names_rva +
                                   (uint64_t)i * sizeof(uint32_t));
        uint16_t ordinal_index = pe_u16(image + view->ordinals_rva +
                                        (uint64_t)i * sizeof(uint16_t));
        uint32_t name_length;
        if (ordinal_index >= view->function_count || name_rva == 0u ||
            pe_export_string_length(image, image_size, name_rva,
                                    image_size - name_rva,
                                    &name_length) != 0)
            return PROS_WIN_PE_EBOUNDS;
    }
    return PROS_WIN_PE_OK;
}

static int pe_export_result_for_index(
    const uint8_t *image, uint32_t image_size,
    const struct pros_win_pe_image *metadata,
    const struct pe_export_view *view, uint32_t index,
    struct pros_win_pe_export_result *result)
{
    uint32_t function_rva;
    uint64_t ordinal;
    uint64_t export_end = (uint64_t)metadata->export_rva +
                          metadata->export_size;
    if (index >= view->function_count)
        return PROS_WIN_PE_ENOTFOUND;
    function_rva = pe_u32(image + view->functions_rva +
                          (uint64_t)index * sizeof(uint32_t));
    if (function_rva == 0u)
        return PROS_WIN_PE_ENOTFOUND;
    ordinal = (uint64_t)view->ordinal_base + index;
    if (ordinal > UINT32_MAX)
        return PROS_WIN_PE_EBOUNDS;
    result->function_rva = function_rva;
    result->ordinal = (uint32_t)ordinal;
    result->is_forwarder =
        function_rva >= metadata->export_rva && function_rva < export_end;
    result->forwarder_rva = 0u;
    if (result->is_forwarder) {
        uint32_t forwarder_length;
        if (pe_export_string_length(image, image_size, function_rva,
                (uint32_t)(export_end - function_rva),
                &forwarder_length) != 0)
            return PROS_WIN_PE_EBOUNDS;
        result->forwarder_rva = function_rva;
    }
    return PROS_WIN_PE_OK;
}

int pros_win_pe_export_validate(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata)
{
    struct pe_export_view view;
    if (!mapped_image || !metadata)
        return PROS_WIN_PE_EINVAL;
    return pe_export_view_init(mapped_image, image_size, metadata, &view);
}

int pros_win_pe_export_lookup_name(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata, const char *name,
    struct pros_win_pe_export_result *result)
{
    struct pe_export_view view;
    uint32_t requested_length = 0u;
    if (!mapped_image || !metadata || !name || !result)
        return PROS_WIN_PE_EINVAL;
    while (requested_length < PE_EXPORT_MAX_STRING &&
           name[requested_length] != '\0')
        ++requested_length;
    if (requested_length == 0u || requested_length == PE_EXPORT_MAX_STRING)
        return PROS_WIN_PE_EINVAL;
    int rc = pe_export_view_init(mapped_image, image_size, metadata, &view);
    if (rc != PROS_WIN_PE_OK)
        return rc;
    for (uint32_t i = 0u; i < view.name_count; ++i) {
        uint32_t name_rva = pe_u32(mapped_image + view.names_rva +
                                   (uint64_t)i * sizeof(uint32_t));
        uint32_t length = 0u;
        if (pe_export_string_length(mapped_image, image_size, name_rva,
                                    image_size - name_rva, &length) != 0)
            return PROS_WIN_PE_EBOUNDS;
        if (length != requested_length ||
            memcmp(mapped_image + name_rva, name, length) != 0)
            continue;
        uint16_t ordinal_index = pe_u16(mapped_image + view.ordinals_rva +
                                        (uint64_t)i * sizeof(uint16_t));
        return pe_export_result_for_index(mapped_image, image_size, metadata,
                                          &view, ordinal_index, result);
    }
    return PROS_WIN_PE_ENOTFOUND;
}

int pros_win_pe_export_lookup_ordinal(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata, uint32_t ordinal,
    struct pros_win_pe_export_result *result)
{
    struct pe_export_view view;
    uint64_t index;
    if (!mapped_image || !metadata || !result)
        return PROS_WIN_PE_EINVAL;
    int rc = pe_export_view_init(mapped_image, image_size, metadata, &view);
    if (rc != PROS_WIN_PE_OK)
        return rc;
    if (ordinal < view.ordinal_base)
        return PROS_WIN_PE_ENOTFOUND;
    index = (uint64_t)ordinal - view.ordinal_base;
    if (index >= view.function_count)
        return PROS_WIN_PE_ENOTFOUND;
    return pe_export_result_for_index(mapped_image, image_size, metadata,
                                      &view, (uint32_t)index, result);
}


#define PE_IMPORT_DESCRIPTOR_SIZE 20u
#define PE_IMPORT_MAX_DESCRIPTORS 128u
#define PE_IMPORT_MAX_THUNKS 4096u
#define PE_IMPORT_MAX_STRING 4096u
#define PE_ORDINAL_FLAG64 0x8000000000000000ULL

static int pe_import_string_validate(const uint8_t *image,
                                     uint32_t image_size, uint32_t rva,
                                     uint32_t maximum)
{
    if (!image || rva >= image_size || maximum == 0u ||
        maximum > image_size - rva)
        return PROS_WIN_PE_EBOUNDS;
    for (uint32_t i = 0u; i < maximum && i < PE_IMPORT_MAX_STRING; ++i)
        if (image[rva + i] == 0u)
            return i == 0u ? PROS_WIN_PE_EFORMAT : PROS_WIN_PE_OK;
    return PROS_WIN_PE_EBOUNDS;
}

int pros_win_pe_import_validate(const uint8_t *mapped_image,
                                uint32_t image_size,
                                const struct pros_win_pe_image *metadata)
{
    uint32_t descriptor_offset = 0u;
    uint32_t descriptor_count = 0u;
    int terminated = 0;

    if (!mapped_image || !metadata || image_size == 0u ||
        metadata->image_size != image_size)
        return PROS_WIN_PE_EINVAL;
    if (metadata->import_rva == 0u && metadata->import_size == 0u)
        return PROS_WIN_PE_OK;
    if (!pe_directory_valid(metadata->import_rva, metadata->import_size,
                            image_size) ||
        metadata->import_size < PE_IMPORT_DESCRIPTOR_SIZE)
        return PROS_WIN_PE_EBOUNDS;

    while (descriptor_offset <=
           metadata->import_size - PE_IMPORT_DESCRIPTOR_SIZE) {
        const uint8_t *descriptor =
            mapped_image + metadata->import_rva + descriptor_offset;
        uint32_t original_thunk = pe_u32(descriptor);
        uint32_t name_rva = pe_u32(descriptor + 12u);
        uint32_t first_thunk = pe_u32(descriptor + 16u);
        uint32_t lookup_rva;
        uint32_t thunk_count = 0u;
        int thunk_terminated = 0;

        if (original_thunk == 0u && pe_u32(descriptor + 4u) == 0u &&
            pe_u32(descriptor + 8u) == 0u && name_rva == 0u &&
            first_thunk == 0u) {
            terminated = 1;
            break;
        }
        if (++descriptor_count > PE_IMPORT_MAX_DESCRIPTORS ||
            name_rva == 0u || first_thunk == 0u)
            return PROS_WIN_PE_EFORMAT;
        if (pe_import_string_validate(mapped_image, image_size, name_rva,
                image_size - name_rva) != PROS_WIN_PE_OK)
            return PROS_WIN_PE_EBOUNDS;

        lookup_rva = original_thunk != 0u ? original_thunk : first_thunk;
        if (lookup_rva >= image_size || first_thunk >= image_size)
            return PROS_WIN_PE_EBOUNDS;

        for (uint32_t index = 0u; index < PE_IMPORT_MAX_THUNKS; ++index) {
            uint64_t thunk_offset = (uint64_t)index * sizeof(uint64_t);
            uint64_t lookup_slot = (uint64_t)lookup_rva + thunk_offset;
            uint64_t iat_slot = (uint64_t)first_thunk + thunk_offset;
            uint64_t thunk;
            if (!pe_range(lookup_slot, sizeof(uint64_t), image_size) ||
                !pe_range(iat_slot, sizeof(uint64_t), image_size))
                return PROS_WIN_PE_EBOUNDS;
            thunk = pe_u64(mapped_image + lookup_slot);
            ++thunk_count;
            if (thunk == 0u) {
                thunk_terminated = 1;
                break;
            }
            if ((thunk & PE_ORDINAL_FLAG64) != 0u) {
                if ((thunk & 0x7FFFFFFFFFFF0000ULL) != 0u)
                    return PROS_WIN_PE_EFORMAT;
            } else {
                uint32_t import_name_rva;
                if (thunk > UINT32_MAX || thunk < sizeof(uint16_t))
                    return PROS_WIN_PE_EBOUNDS;
                import_name_rva = (uint32_t)thunk;
                if (!pe_range(import_name_rva, sizeof(uint16_t), image_size) ||
                    pe_import_string_validate(mapped_image, image_size,
                        import_name_rva + sizeof(uint16_t),
                        image_size - import_name_rva - sizeof(uint16_t)) !=
                            PROS_WIN_PE_OK)
                    return PROS_WIN_PE_EBOUNDS;
            }
        }
        if (!thunk_terminated || thunk_count == 0u)
            return PROS_WIN_PE_EBOUNDS;
        descriptor_offset += PE_IMPORT_DESCRIPTOR_SIZE;
    }
    return terminated ? PROS_WIN_PE_OK : PROS_WIN_PE_EFORMAT;
}


static uint8_t pe_import_ascii_lower(uint8_t value)
{
    return value >= 'A' && value <= 'Z'
               ? (uint8_t)(value + ('a' - 'A')) : value;
}

int pros_win_pe_import_collect_modules(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata,
    struct pros_win_pe_import_modules *modules)
{
    uint32_t descriptor_offset = 0u;
    int rc;

    if (!mapped_image || !metadata || !modules)
        return PROS_WIN_PE_EINVAL;
    modules->count = 0u;
    rc = pros_win_pe_import_validate(mapped_image, image_size, metadata);
    if (rc != PROS_WIN_PE_OK)
        return rc;
    if (metadata->import_rva == 0u)
        return PROS_WIN_PE_OK;

    while (descriptor_offset <=
           metadata->import_size - PE_IMPORT_DESCRIPTOR_SIZE) {
        const uint8_t *descriptor =
            mapped_image + metadata->import_rva + descriptor_offset;
        uint32_t name_rva = pe_u32(descriptor + 12u);
        uint32_t length = 0u;
        uint32_t i;
        int duplicate = 0;
        char *destination;

        if (pe_u32(descriptor) == 0u &&
            pe_u32(descriptor + 4u) == 0u &&
            pe_u32(descriptor + 8u) == 0u &&
            name_rva == 0u && pe_u32(descriptor + 16u) == 0u)
            return PROS_WIN_PE_OK;

        while (length < PROS_WIN_PE_IMPORT_MODULE_NAME_MAX &&
               mapped_image[name_rva + length] != 0u) {
            uint8_t ch = mapped_image[name_rva + length];
            if (!((ch >= 'A' && ch <= 'Z') ||
                  (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') ||
                  ch == '.' || ch == '_' || ch == '-'))
                {
                    modules->count = 0u;
                    return PROS_WIN_PE_EFORMAT;
                }
            if (ch == '.' && length != 0u &&
                mapped_image[name_rva + length - 1u] == '.') {
                modules->count = 0u;
                return PROS_WIN_PE_EFORMAT;
            }
            ++length;
        }
        if (length == 0u ||
            length >= PROS_WIN_PE_IMPORT_MODULE_NAME_MAX) {
            modules->count = 0u;
            return PROS_WIN_PE_EBOUNDS;
        }
        if (length < 5u ||
            pe_import_ascii_lower(mapped_image[name_rva + length - 4u]) != '.' ||
            pe_import_ascii_lower(mapped_image[name_rva + length - 3u]) != 'd' ||
            pe_import_ascii_lower(mapped_image[name_rva + length - 2u]) != 'l' ||
            pe_import_ascii_lower(mapped_image[name_rva + length - 1u]) != 'l') {
            modules->count = 0u;
            return PROS_WIN_PE_EFORMAT;
        }

        for (i = 0u; i < modules->count; ++i) {
            uint32_t n = 0u;
            while (n < length &&
                   pe_import_ascii_lower((uint8_t)modules->names[i][n]) ==
                   pe_import_ascii_lower(mapped_image[name_rva + n]))
                ++n;
            if (n == length && modules->names[i][n] == '\\0') {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate) {
            if (modules->count >= PROS_WIN_PE_IMPORT_MODULE_MAX) {
                modules->count = 0u;
                return PROS_WIN_PE_ENOTSUP;
            }
            destination = modules->names[modules->count];
            for (i = 0u; i < length; ++i)
                destination[i] = (char)mapped_image[name_rva + i];
            destination[length] = '\\0';
            ++modules->count;
        }
        descriptor_offset += PE_IMPORT_DESCRIPTOR_SIZE;
    }
    modules->count = 0u;
    return PROS_WIN_PE_EFORMAT;
}


static int pe_import_user_address_valid(uint64_t address)
{
    /* Match the user VA window reserved by the Windows process mapper. */
    return address >= 0x0000008000000000ULL &&
           address < 0x0000800000000000ULL;
}

static void pe_put_u64(uint8_t *p, uint64_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
    p[4] = (uint8_t)(value >> 32);
    p[5] = (uint8_t)(value >> 40);
    p[6] = (uint8_t)(value >> 48);
    p[7] = (uint8_t)(value >> 56);
}

int pros_win_pe_import_bind(uint8_t *mapped_image, uint32_t image_size,
                            const struct pros_win_pe_image *metadata,
                            pros_win_pe_import_resolver_fn resolver,
                            void *context)
{
    uint32_t descriptor_offset = 0u;
    int rc;

    if (!mapped_image || !metadata)
        return PROS_WIN_PE_EINVAL;
    rc = pros_win_pe_import_validate(mapped_image, image_size, metadata);
    if (rc != PROS_WIN_PE_OK)
        return rc;
    if (metadata->import_rva == 0u)
        return PROS_WIN_PE_OK;
    if (!resolver)
        return PROS_WIN_PE_EINVAL;

    while (descriptor_offset <=
           metadata->import_size - PE_IMPORT_DESCRIPTOR_SIZE) {
        const uint8_t *descriptor =
            mapped_image + metadata->import_rva + descriptor_offset;
        uint32_t original_thunk = pe_u32(descriptor);
        uint32_t name_rva = pe_u32(descriptor + 12u);
        uint32_t first_thunk = pe_u32(descriptor + 16u);
        uint32_t lookup_rva;

        if (original_thunk == 0u && pe_u32(descriptor + 4u) == 0u &&
            pe_u32(descriptor + 8u) == 0u && name_rva == 0u &&
            first_thunk == 0u)
            return PROS_WIN_PE_OK;

        lookup_rva = original_thunk != 0u ? original_thunk : first_thunk;
        const char *module_name = (const char *)(mapped_image + name_rva);
        for (uint32_t index = 0u; index < PE_IMPORT_MAX_THUNKS; ++index) {
            uint64_t lookup_slot = (uint64_t)lookup_rva +
                                   (uint64_t)index * sizeof(uint64_t);
            uint64_t iat_slot = (uint64_t)first_thunk +
                                (uint64_t)index * sizeof(uint64_t);
            uint64_t thunk = pe_u64(mapped_image + lookup_slot);
            uint64_t resolved = 0u;
            const char *symbol_name = 0;
            uint16_t hint = 0u;
            uint16_t ordinal = 0u;

            if (thunk == 0u)
                break;
            if ((thunk & PE_ORDINAL_FLAG64) != 0u) {
                ordinal = (uint16_t)(thunk & 0xFFFFu);
            } else {
                uint32_t import_name_rva = (uint32_t)thunk;
                hint = pe_u16(mapped_image + import_name_rva);
                symbol_name =
                    (const char *)(mapped_image + import_name_rva + 2u);
            }
            if (resolver(context, module_name, symbol_name, hint, ordinal,
                         &resolved) != 0 ||
                !pe_import_user_address_valid(resolved))
                return PROS_WIN_PE_ENOTFOUND;
            pe_put_u64(mapped_image + iat_slot, resolved);
        }
        descriptor_offset += PE_IMPORT_DESCRIPTOR_SIZE;
    }
    return PROS_WIN_PE_EFORMAT;
}

static int pe_compute_delta(uint64_t preferred, uint64_t actual,
                            int64_t *delta_out)
{
    if (!delta_out)
        return -1;
    if (actual >= preferred) {
        uint64_t amount = actual - preferred;
        if (amount > 0x7FFFFFFFFFFFFFFFULL)
            return -1;
        *delta_out = (int64_t)amount;
        return 0;
    }
    {
        uint64_t amount = preferred - actual;
        if (amount > 0x8000000000000000ULL)
            return -1;
        if (amount == 0x8000000000000000ULL)
            *delta_out = INT64_MIN;
        else
            *delta_out = -(int64_t)amount;
    }
    return 0;
}

int pros_win_pe_build_image(const uint8_t *file, uint64_t file_size,
                            uint8_t *mapped_image, uint64_t mapped_capacity,
                            uint64_t load_base)
{
    struct pros_win_pe_image validated;
    const struct pros_win_pe_image *parsed = &validated;
    int64_t delta;
    int parse_rc;

    if (!file || !mapped_image || load_base == 0u)
        return PROS_WIN_PE_EINVAL;

    /* Never trust caller-constructed metadata: derive every copy range and
     * relocation directory from the exact file bytes being staged. */
    parse_rc = pros_win_pe_parse(file, file_size, &validated);
    if (parse_rc != PROS_WIN_PE_OK)
        return parse_rc;
    if (mapped_capacity < parsed->image_size ||
        load_base % parsed->section_alignment != 0u ||
        load_base > UINT64_MAX - parsed->image_size ||
        pe_compute_delta(parsed->preferred_image_base, load_base,
                         &delta) != 0)
        return PROS_WIN_PE_EINVAL;

    /* Recheck caller-supplied metadata before touching the destination. */
    for (uint16_t i = 0u; i < parsed->section_count; ++i) {
        const struct pros_win_pe_section *section = &parsed->sections[i];
        uint64_t extent = section->virtual_size > section->raw_size
                              ? section->virtual_size : section->raw_size;
        uint64_t section_end;
        if (extent == 0u || section->virtual_address < parsed->headers_size ||
            section->virtual_address > parsed->image_size ||
            extent > parsed->image_size - section->virtual_address)
            return PROS_WIN_PE_EBOUNDS;
        section_end = (uint64_t)section->virtual_address + extent;
        if ((section->characteristics & 0x80000000u) != 0u &&
            (section->characteristics & PE_SCN_MEM_EXECUTE) != 0u)
            return PROS_WIN_PE_ECONFLICT;
        if (section->raw_size != 0u &&
            (section->raw_offset < parsed->headers_size ||
             section->raw_offset > file_size ||
             section->raw_size > file_size - section->raw_offset))
            return PROS_WIN_PE_EBOUNDS;
        if (section->raw_size == 0u && section->raw_offset != 0u)
            return PROS_WIN_PE_EFORMAT;
        for (uint16_t j = 0u; j < i; ++j) {
            const struct pros_win_pe_section *previous = &parsed->sections[j];
            uint64_t previous_extent =
                previous->virtual_size > previous->raw_size
                    ? previous->virtual_size : previous->raw_size;
            uint64_t previous_end =
                (uint64_t)previous->virtual_address + previous_extent;
            if (section->virtual_address < previous_end &&
                previous->virtual_address < section_end)
                return PROS_WIN_PE_ECONFLICT;
            if (section->raw_size != 0u && previous->raw_size != 0u &&
                section->raw_offset <
                    (uint64_t)previous->raw_offset + previous->raw_size &&
                previous->raw_offset <
                    (uint64_t)section->raw_offset + section->raw_size)
                return PROS_WIN_PE_ECONFLICT;
        }
    }
    if (!pe_directory_valid(parsed->relocation_rva,
                            parsed->relocation_size, parsed->image_size))
        return PROS_WIN_PE_EBOUNDS;

    for (uint64_t i = 0u; i < parsed->image_size; ++i)
        mapped_image[i] = 0u;
    for (uint64_t i = 0u; i < parsed->headers_size; ++i)
        mapped_image[i] = file[i];

    for (uint16_t i = 0u; i < parsed->section_count; ++i) {
        const struct pros_win_pe_section *section = &parsed->sections[i];
        for (uint32_t n = 0u; n < section->raw_size; ++n)
            mapped_image[section->virtual_address + n] =
                file[section->raw_offset + n];
    }

    return pros_win_pe_apply_relocations(mapped_image, parsed->image_size,
                                          parsed->relocation_rva,
                                          parsed->relocation_size, delta);
}
