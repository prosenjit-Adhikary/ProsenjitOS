#include "abi/windows_peb.h"

static int peb_pointer_valid(uint64_t value)
{
    return value == 0u ||
           (value >= 0x0000008000000000ULL &&
            value < PROS_WIN_PEB_USER_LIMIT);
}

static int ldr_user_range_valid(uint64_t address, uint64_t size)
{
    return address >= 0x0000008000000000ULL &&
           address < PROS_WIN_PEB_USER_LIMIT &&
           size <= PROS_WIN_PEB_USER_LIMIT - address;
}

static int ldr_host_ranges_overlap(const void *left, size_t left_size,
                                     const void *right, size_t right_size)
{
    uintptr_t left_start = (uintptr_t)left;
    uintptr_t right_start = (uintptr_t)right;
    uintptr_t left_end, right_end;
    if (!left || !right || left_size == 0u || right_size == 0u)
        return 0;
    if (left_start > UINTPTR_MAX - left_size ||
        right_start > UINTPTR_MAX - right_size)
        return 1;
    left_end = left_start + left_size;
    right_end = right_start + right_size;
    return left_start < right_end && right_start < left_end;
}

static int ldr_utf16_path_valid(const uint16_t *path, uint16_t bytes)
{
    uint32_t units = bytes / sizeof(uint16_t);
    if (!path || bytes == 0u || (bytes & 1u) != 0u)
        return 0;
    for (uint32_t i = 0u; i < units; ++i) {
        uint16_t ch = path[i];
        if (ch == 0u)
            return 0;
        if (ch >= 0xD800u && ch <= 0xDBFFu) {
            if (++i >= units || path[i] < 0xDC00u || path[i] > 0xDFFFu)
                return 0;
        } else if (ch >= 0xDC00u && ch <= 0xDFFFu) {
            return 0;
        }
    }
    return 1;
}

int pros_win_ldr_data_build_many(
    void *mapping, uint64_t user_base,
    const struct pros_win_ldr_data_input *inputs, uint32_t module_count)
{
    const uint32_t entries_offset = 0x80u;
    const uint32_t page_size = PROS_WIN_PEB_PAGE_SIZE;
    const uint32_t max_modules =
        (page_size - entries_offset) /
        sizeof(struct pros_win64_ldr_data_table_entry);
    struct pros_win64_peb_ldr_data *ldr;
    struct pros_win64_ldr_data_table_entry *entries;
    uint32_t name_cursor;
    uint64_t heads[3];
    if (!mapping || !inputs || module_count == 0u ||
        module_count > max_modules ||
        pros_win_peb_validate_user_address(user_base) != 0 ||
        !ldr_user_range_valid(user_base, page_size) ||
        ldr_host_ranges_overlap(mapping, page_size, inputs,
            (size_t)module_count * sizeof(*inputs)))
        return -1;

    name_cursor = (entries_offset + module_count *
        sizeof(struct pros_win64_ldr_data_table_entry) + 1u) & ~1u;
    if (name_cursor < 0x200u)
        name_cursor = 0x200u;
    for (uint32_t i = 0u; i < module_count; ++i) {
        const struct pros_win_ldr_data_input *in = &inputs[i];
        uint32_t units, base_start = 0u, base_bytes;
        if (in->image_base < 0x0000008000000000ULL ||
            in->image_base >= PROS_WIN_PEB_USER_LIMIT ||
            in->image_size == 0u || in->image_size > UINT32_MAX ||
            in->image_size > PROS_WIN_PEB_USER_LIMIT - in->image_base ||
            (in->image_base < user_base + page_size &&
             user_base < in->image_base + in->image_size) ||
            (in->entry_point != 0u &&
             (in->entry_point < in->image_base ||
              in->entry_point >= in->image_base + in->image_size)) ||
            ldr_host_ranges_overlap(mapping, page_size,
                in->full_image_path, in->full_image_path_bytes) ||
            !ldr_utf16_path_valid(in->full_image_path,
                                  in->full_image_path_bytes) ||
            in->full_image_path_bytes >
                PROS_WIN_PROCESS_PARAMETERS_MAX_STRING - 2u)
            return -1;
        for (uint32_t j = 0u; j < i; ++j) {
            uint64_t a_end = in->image_base + in->image_size;
            uint64_t b_end = inputs[j].image_base + inputs[j].image_size;
            if (in->image_base < b_end && inputs[j].image_base < a_end)
                return -1;
        }
        units = in->full_image_path_bytes / sizeof(uint16_t);
        for (uint32_t j = 0u; j < units; ++j) {
            uint16_t ch = in->full_image_path[j];
            if (ch == (uint16_t)'\\' || ch == (uint16_t)'/')
                base_start = j + 1u;
        }
        if (base_start >= units)
            return -1;
        base_bytes = in->full_image_path_bytes -
                     base_start * sizeof(uint16_t);
        if (name_cursor > page_size ||
            in->full_image_path_bytes + sizeof(uint16_t) >
                page_size - name_cursor)
            return -1;
        name_cursor += in->full_image_path_bytes + sizeof(uint16_t);
        name_cursor = (name_cursor + 1u) & ~1u;
        if (name_cursor > page_size ||
            base_bytes + sizeof(uint16_t) > page_size - name_cursor)
            return -1;
        name_cursor += base_bytes + sizeof(uint16_t);
        name_cursor = (name_cursor + 1u) & ~1u;
    }

    for (uint32_t i = 0u; i < page_size; ++i)
        ((uint8_t *)mapping)[i] = 0u;
    ldr = (struct pros_win64_peb_ldr_data *)mapping;
    entries = (struct pros_win64_ldr_data_table_entry *)
        ((uint8_t *)mapping + entries_offset);
    heads[0] = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                    in_load_order_module_list);
    heads[1] = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                    in_memory_order_module_list);
    heads[2] = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                    in_initialization_order_module_list);
    ldr->length = sizeof(*ldr);
    ldr->initialized = 1u;
    for (uint32_t list = 0u; list < 3u; ++list) {
        uint64_t first = user_base + entries_offset +
            (list * sizeof(struct pros_win_list_entry));
        uint64_t last = user_base + entries_offset +
            ((module_count - 1u) * sizeof(struct pros_win64_ldr_data_table_entry)) +
            (list * sizeof(struct pros_win_list_entry));
        struct pros_win_list_entry *head =
            (struct pros_win_list_entry *)((uint8_t *)mapping +
                offsetof(struct pros_win64_peb_ldr_data,
                    in_load_order_module_list) + list * sizeof(struct pros_win_list_entry));
        head->flink = first;
        head->blink = last;
    }

    name_cursor = (entries_offset + module_count *
        sizeof(struct pros_win64_ldr_data_table_entry) + 1u) & ~1u;
    if (name_cursor < 0x200u)
        name_cursor = 0x200u;
    for (uint32_t i = 0u; i < module_count; ++i) {
        struct pros_win64_ldr_data_table_entry *entry = &entries[i];
        uint32_t units = inputs[i].full_image_path_bytes / sizeof(uint16_t);
        uint32_t base_start = 0u, base_bytes;
        uint32_t full_offset = name_cursor;
        uint32_t base_offset;
        uint64_t entry_va = user_base + entries_offset +
            i * sizeof(struct pros_win64_ldr_data_table_entry);
        for (uint32_t j = 0u; j < units; ++j) {
            uint16_t ch = inputs[i].full_image_path[j];
            if (ch == (uint16_t)'\\' || ch == (uint16_t)'/')
                base_start = j + 1u;
        }
        base_bytes = inputs[i].full_image_path_bytes -
                     base_start * sizeof(uint16_t);
        for (uint32_t j = 0u; j < inputs[i].full_image_path_bytes; ++j)
            ((uint8_t *)mapping)[full_offset + j] =
                ((const uint8_t *)inputs[i].full_image_path)[j];
        name_cursor += inputs[i].full_image_path_bytes;
        ((uint8_t *)mapping)[name_cursor++] = 0u;
        ((uint8_t *)mapping)[name_cursor++] = 0u;
        name_cursor = (name_cursor + 1u) & ~1u;
        base_offset = name_cursor;
        for (uint32_t j = 0u; j < base_bytes; ++j)
            ((uint8_t *)mapping)[base_offset + j] =
                ((const uint8_t *)inputs[i].full_image_path)[
                    base_start * sizeof(uint16_t) + j];
        name_cursor += base_bytes;
        ((uint8_t *)mapping)[name_cursor++] = 0u;
        ((uint8_t *)mapping)[name_cursor++] = 0u;
        name_cursor = (name_cursor + 1u) & ~1u;

        entry->dll_base = inputs[i].image_base;
        entry->entry_point = inputs[i].entry_point;
        entry->size_of_image = (uint32_t)inputs[i].image_size;
        entry->full_dll_name.length = inputs[i].full_image_path_bytes;
        entry->full_dll_name.maximum_length =
            (uint16_t)(inputs[i].full_image_path_bytes + sizeof(uint16_t));
        entry->full_dll_name.buffer = user_base + full_offset;
        entry->base_dll_name.length = (uint16_t)base_bytes;
        entry->base_dll_name.maximum_length =
            (uint16_t)(base_bytes + sizeof(uint16_t));
        entry->base_dll_name.buffer = user_base + base_offset;
        entry->load_count = 1u;
        for (uint32_t list = 0u; list < 3u; ++list) {
            uint64_t link_va = entry_va +
                list * sizeof(struct pros_win_list_entry);
            uint64_t previous = i == 0u ? heads[list] :
                entry_va - sizeof(struct pros_win64_ldr_data_table_entry) +
                list * sizeof(struct pros_win_list_entry);
            uint64_t next = i + 1u == module_count ? heads[list] :
                entry_va + sizeof(struct pros_win64_ldr_data_table_entry) +
                list * sizeof(struct pros_win_list_entry);
            struct pros_win_list_entry *link =
                (struct pros_win_list_entry *)((uint8_t *)entry +
                    list * sizeof(struct pros_win_list_entry));
            link->flink = next;
            link->blink = previous;
            if (i == 0u)
                ((struct pros_win_list_entry *)((uint8_t *)mapping +
                    offsetof(struct pros_win64_peb_ldr_data,
                        in_load_order_module_list) +
                    list * sizeof(struct pros_win_list_entry)))->flink = link_va;
            if (i + 1u == module_count)
                ((struct pros_win_list_entry *)((uint8_t *)mapping +
                    offsetof(struct pros_win64_peb_ldr_data,
                        in_load_order_module_list) +
                    list * sizeof(struct pros_win_list_entry)))->blink = link_va;
        }
    }
    return 0;
}

int pros_win_ldr_data_build(void *mapping, uint64_t user_base,
                            const struct pros_win_ldr_data_input *input)
{
    if (!input || input->entry_point == 0u)
        return -1;
    return pros_win_ldr_data_build_many(mapping, user_base, input, 1u);
}

int pros_win_peb_validate_user_address(uint64_t peb_user_address)
{
    if (peb_user_address < 0x0000008000000000ULL ||
        peb_user_address >= PROS_WIN_PEB_USER_LIMIT ||
        (peb_user_address & (PROS_WIN_PEB_PAGE_SIZE - 1u)) != 0u ||
        peb_user_address > PROS_WIN_PEB_USER_LIMIT - PROS_WIN_PEB_PAGE_SIZE)
        return -1;
    return 0;
}

int pros_win_peb_initialize(struct pros_win64_peb *peb,
                            uint64_t peb_user_address,
                            uint64_t image_base,
                            uint64_t ldr,
                            uint64_t process_parameters,
                            uint64_t process_heap,
                            uint32_t processor_count)
{
    if (!peb || pros_win_peb_validate_user_address(peb_user_address) != 0 ||
        !peb_pointer_valid(image_base) || !peb_pointer_valid(ldr) ||
        !peb_pointer_valid(process_parameters) ||
        !peb_pointer_valid(process_heap) || processor_count == 0u)
        return -1;

    uint8_t *bytes = (uint8_t *)peb;
    for (size_t i = 0u; i < sizeof(*peb); ++i)
        bytes[i] = 0u;

    peb->image_base_address = image_base;
    peb->ldr = ldr;
    peb->process_parameters = process_parameters;
    peb->process_heap = process_heap;
    peb->number_of_processors = processor_count;
    return 0;
}
