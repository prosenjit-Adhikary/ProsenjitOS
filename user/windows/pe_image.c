#include "abi/windows_pe.h"

#define PE_DOS_HEADER_SIZE 0x40u
#define PE_SIGNATURE_SIZE 4u
#define PE_COFF_HEADER_SIZE 20u
#define PE_OPTIONAL_FIXED_SIZE 112u
#define PE_SECTION_HEADER_SIZE 40u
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
        if (i == PE_DIRECTORY_BASERELOC)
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
