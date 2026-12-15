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

int pros_win_ldr_data_build(void *mapping, uint64_t user_base,
                            const struct pros_win_ldr_data_input *input)
{
    const uint32_t entry_offset = 0x80u;
    const uint32_t full_name_offset = 0x200u;
    const uint32_t page_size = PROS_WIN_PEB_PAGE_SIZE;
    uint32_t base_name_offset;
    uint32_t base_name_bytes;
    uint32_t base_name_start = 0u;
    struct pros_win64_peb_ldr_data *ldr;
    struct pros_win64_ldr_data_table_entry *entry;
    uint64_t load_head, memory_head, init_head, entry_base;
    if (!mapping || !input ||
        pros_win_peb_validate_user_address(user_base) != 0 ||
        input->image_base < 0x0000008000000000ULL ||
        input->image_base >= PROS_WIN_PEB_USER_LIMIT ||
        input->image_size == 0u || input->image_size > UINT32_MAX ||
        input->image_size > PROS_WIN_PEB_USER_LIMIT - input->image_base ||
        input->entry_point < input->image_base ||
        input->entry_point >= input->image_base + input->image_size ||
        !ldr_utf16_path_valid(input->full_image_path,
                               input->full_image_path_bytes) ||
        input->full_image_path_bytes > PROS_WIN_PROCESS_PARAMETERS_MAX_STRING - 2u)
        return -1;

    for (uint32_t i = 0u; i < input->full_image_path_bytes / 2u; ++i) {
        uint16_t ch = input->full_image_path[i];
        if (ch == (uint16_t)'\\' || ch == (uint16_t)'/')
            base_name_start = i + 1u;
    }
    if (base_name_start >= input->full_image_path_bytes / 2u)
        return -1;
    base_name_bytes = input->full_image_path_bytes -
                      base_name_start * sizeof(uint16_t);
    base_name_offset = (full_name_offset + input->full_image_path_bytes +
                        sizeof(uint16_t) + 1u) & ~1u;
    if (base_name_offset > page_size ||
        input->full_image_path_bytes + sizeof(uint16_t) >
            page_size - full_name_offset ||
        base_name_bytes + sizeof(uint16_t) > page_size - base_name_offset ||
        !ldr_user_range_valid(user_base + full_name_offset,
                              input->full_image_path_bytes + sizeof(uint16_t)) ||
        !ldr_user_range_valid(user_base + base_name_offset,
                              base_name_bytes + sizeof(uint16_t)))
        return -1;

    for (uint32_t i = 0u; i < page_size; ++i)
        ((uint8_t *)mapping)[i] = 0u;
    ldr = (struct pros_win64_peb_ldr_data *)mapping;
    entry = (struct pros_win64_ldr_data_table_entry *)
        ((uint8_t *)mapping + entry_offset);
    load_head = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                     in_load_order_module_list);
    memory_head = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                       in_memory_order_module_list);
    init_head = user_base + offsetof(struct pros_win64_peb_ldr_data,
                                     in_initialization_order_module_list);
    entry_base = user_base + entry_offset;

    ldr->length = sizeof(*ldr);
    ldr->initialized = 1u;
    ldr->in_load_order_module_list.flink = entry_base;
    ldr->in_load_order_module_list.blink = entry_base;
    ldr->in_memory_order_module_list.flink = entry_base + 0x10u;
    ldr->in_memory_order_module_list.blink = entry_base + 0x10u;
    ldr->in_initialization_order_module_list.flink = entry_base + 0x20u;
    ldr->in_initialization_order_module_list.blink = entry_base + 0x20u;

    entry->in_load_order_links.flink = load_head;
    entry->in_load_order_links.blink = load_head;
    entry->in_memory_order_links.flink = memory_head;
    entry->in_memory_order_links.blink = memory_head;
    entry->in_initialization_order_links.flink = init_head;
    entry->in_initialization_order_links.blink = init_head;
    entry->dll_base = input->image_base;
    entry->entry_point = input->entry_point;
    entry->size_of_image = (uint32_t)input->image_size;
    entry->full_dll_name.length = input->full_image_path_bytes;
    entry->full_dll_name.maximum_length =
        (uint16_t)(input->full_image_path_bytes + sizeof(uint16_t));
    entry->full_dll_name.buffer = user_base + full_name_offset;
    entry->base_dll_name.length = (uint16_t)base_name_bytes;
    entry->base_dll_name.maximum_length =
        (uint16_t)(base_name_bytes + sizeof(uint16_t));
    entry->base_dll_name.buffer = user_base + base_name_offset;
    entry->load_count = 1u;

    for (uint32_t i = 0u; i < input->full_image_path_bytes; ++i)
        ((uint8_t *)mapping)[full_name_offset + i] =
            ((const uint8_t *)input->full_image_path)[i];
    ((uint8_t *)mapping)[full_name_offset + input->full_image_path_bytes] = 0u;
    ((uint8_t *)mapping)[full_name_offset + input->full_image_path_bytes + 1u] = 0u;
    for (uint32_t i = 0u; i < base_name_bytes; ++i)
        ((uint8_t *)mapping)[base_name_offset + i] =
            ((const uint8_t *)input->full_image_path)[
                base_name_start * sizeof(uint16_t) + i];
    ((uint8_t *)mapping)[base_name_offset + base_name_bytes] = 0u;
    ((uint8_t *)mapping)[base_name_offset + base_name_bytes + 1u] = 0u;
    return 0;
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
