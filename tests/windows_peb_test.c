#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_peb.h"

static int fail(const char *message)
{
    fprintf(stderr, "windows_peb_test: %s\n", message);
    return 1;
}

int main(void)
{
    struct pros_win64_peb peb;
    memset(&peb, 0xA5, sizeof(peb));
    if (pros_win_peb_validate_user_address(0x0000008000000000ULL) != 0 ||
        pros_win_peb_validate_user_address(0x0000008000000001ULL) == 0 ||
        pros_win_peb_validate_user_address(0u) == 0 ||
        pros_win_peb_validate_user_address(PROS_WIN_PEB_USER_LIMIT -
                                           PROS_WIN_PEB_PAGE_SIZE) != 0 ||
        pros_win_peb_validate_user_address(PROS_WIN_PEB_USER_LIMIT) == 0)
        return fail("PEB user-address boundary validation failed");

    if (pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0x0000008000010000ULL,
                                0x0000008000020000ULL,
                                0x0000008000030000ULL,
                                0x0000008000040000ULL, 4u) != 0)
        return fail("valid PEB initialization failed");
    if (peb.image_base_address != 0x0000008000010000ULL ||
        peb.ldr != 0x0000008000020000ULL ||
        peb.process_parameters != 0x0000008000030000ULL ||
        peb.process_heap != 0x0000008000040000ULL || peb.number_of_processors != 4u)
        return fail("PEB initialization fields mismatch");
    if (peb.inherited_address_space || peb.read_image_file_exec_options ||
        peb.being_debugged || peb.bit_field || peb.tls_bitmap ||
        peb.tls_bitmap_bits[0] || peb.tls_bitmap_bits[1])
        return fail("PEB reserved/default state was not zeroed");

    if (pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0x0000800000000000ULL, 0u, 0u, 0u, 1u) == 0 ||
        pros_win_peb_initialize(&peb, 0x0000008000000000ULL,
                                0u, 0u, 0u, 0u, 0u) == 0)
        return fail("invalid PEB initialization arguments accepted");

    uint8_t ldr_mapping[PROS_WIN_PEB_PAGE_SIZE];
    static const uint16_t image_path[] = {
        '\\', '?', '?', '\\', 'P', 'r', 'o', 's', 'e',
        'n', 'j', 'i', 't', 'O', 'S', '\\',
        'b', 'i', 'n', '\\', 'a', 'p', 'p', '.', 'e', 'x', 'e'
    };
    const struct pros_win_ldr_data_input ldr_input = {
        .image_base = 0x0000008100000000ULL,
        .entry_point = 0x0000008100001000ULL,
        .image_size = 0x4000u,
        .full_image_path = image_path,
        .full_image_path_bytes = sizeof(image_path)
    };
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &ldr_input) != 0)
        return fail("single-module PEB loader database initialization failed");
    const struct pros_win64_peb_ldr_data *ldr =
        (const struct pros_win64_peb_ldr_data *)ldr_mapping;
    const struct pros_win64_ldr_data_table_entry *entry =
        (const struct pros_win64_ldr_data_table_entry *)(ldr_mapping + 0x80u);
    uint64_t load_head = PROS_WIN_PEB_LDR_USER_VA + 0x10u;
    uint64_t memory_head = PROS_WIN_PEB_LDR_USER_VA + 0x20u;
    uint64_t init_head = PROS_WIN_PEB_LDR_USER_VA + 0x30u;
    uint64_t entry_va = PROS_WIN_PEB_LDR_USER_VA + 0x80u;
    if (ldr->length != PROS_WIN_PEB_LDR_DATA_SIZE || !ldr->initialized)
        return fail("PEB loader header metadata mismatch");
    if (ldr->in_load_order_module_list.flink != entry_va ||
        ldr->in_load_order_module_list.blink != entry_va ||
        ldr->in_memory_order_module_list.flink != entry_va + 0x10u ||
        ldr->in_memory_order_module_list.blink != entry_va + 0x10u ||
        ldr->in_initialization_order_module_list.flink != entry_va + 0x20u ||
        ldr->in_initialization_order_module_list.blink != entry_va + 0x20u ||
        entry->in_load_order_links.flink != load_head ||
        entry->in_load_order_links.blink != load_head ||
        entry->in_memory_order_links.flink != memory_head ||
        entry->in_memory_order_links.blink != memory_head ||
        entry->in_initialization_order_links.flink != init_head ||
        entry->in_initialization_order_links.blink != init_head)
        return fail("PEB loader circular list links mismatch");
    if (entry->dll_base != ldr_input.image_base ||
        entry->entry_point != ldr_input.entry_point ||
        entry->size_of_image != ldr_input.image_size ||
        entry->full_dll_name.buffer != PROS_WIN_PEB_LDR_USER_VA + 0x200u ||
        entry->base_dll_name.length != 14u ||
        entry->load_count != 1u)
        return fail("PEB loader executable metadata mismatch");
    const uint16_t *full_name = (const uint16_t *)(ldr_mapping + 0x200u);
    const uint16_t *base_name = (const uint16_t *)(ldr_mapping +
        (entry->base_dll_name.buffer - PROS_WIN_PEB_LDR_USER_VA));
    if (memcmp(full_name, image_path, sizeof(image_path)) != 0 ||
        full_name[sizeof(image_path) / sizeof(image_path[0])] != 0u ||
        base_name[0] != (uint16_t)'a' || base_name[1] != (uint16_t)'p' ||
        base_name[2] != (uint16_t)'p' || base_name[3] != (uint16_t)'.' ||
        base_name[4] != (uint16_t)'e' || base_name[5] != (uint16_t)'x' ||
        base_name[6] != (uint16_t)'e' || base_name[7] != 0u)
        return fail("PEB loader module names were not packed correctly");
    struct pros_win_ldr_data_input invalid_ldr = ldr_input;
    invalid_ldr.entry_point = invalid_ldr.image_base + invalid_ldr.image_size;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an entry point outside the image");
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path = 0;
    invalid_ldr.full_image_path_bytes = 0u;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an empty image path");

    uint16_t malformed_path[sizeof(image_path) / sizeof(image_path[0])];
    memcpy(malformed_path, image_path, sizeof(image_path));
    malformed_path[2] = 0u;
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path = malformed_path;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an embedded UTF-16 NUL");
    memcpy(malformed_path, image_path, sizeof(image_path));
    malformed_path[2] = 0xD800u;
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path = malformed_path;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an unpaired UTF-16 high surrogate");
    memcpy(malformed_path, image_path, sizeof(image_path));
    malformed_path[2] = 0xDC00u;
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path = malformed_path;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an unpaired UTF-16 low surrogate");

    uint16_t supplementary_path[(sizeof(image_path) / sizeof(image_path[0])) + 1u];
    memcpy(supplementary_path, image_path, 2u * sizeof(uint16_t));
    supplementary_path[2] = 0xD83Du;
    supplementary_path[3] = 0xDE00u;
    memcpy(&supplementary_path[4], &image_path[3],
           sizeof(image_path) - 3u * sizeof(uint16_t));
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path = supplementary_path;
    invalid_ldr.full_image_path_bytes = sizeof(supplementary_path);
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) != 0)
        return fail("PEB loader rejected a valid UTF-16 surrogate pair");
    invalid_ldr = ldr_input;
    invalid_ldr.full_image_path_bytes--;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &invalid_ldr) == 0)
        return fail("PEB loader accepted an odd UTF-16 byte length");

    static const uint16_t dll_path[] = {
        '\\', '?', '?', '\\', 'P', 'r', 'o', 's', 'e',
        'n', 'j', 'i', 't', 'O', 'S', '\\',
        'b', 'i', 'n', '\\', 'h', 'e', 'l', 'p', 'e', 'r', '.', 'd', 'l', 'l'
    };
    const struct pros_win_ldr_data_input modules[2] = {
        ldr_input,
        {
            .image_base = 0x0000008200000000ULL,
            .entry_point = 0u,
            .image_size = 0x3000u,
            .full_image_path = dll_path,
            .full_image_path_bytes = sizeof(dll_path)
        }
    };
    if (pros_win_ldr_data_build_many(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                    modules, 2u) != 0)
        return fail("multi-module PEB loader database initialization failed");
    ldr = (const struct pros_win64_peb_ldr_data *)ldr_mapping;
    const struct pros_win64_ldr_data_table_entry *second =
        (const struct pros_win64_ldr_data_table_entry *)(ldr_mapping + 0x80u +
            sizeof(struct pros_win64_ldr_data_table_entry));
    entry = (const struct pros_win64_ldr_data_table_entry *)(ldr_mapping + 0x80u);
    for (uint32_t list = 0u; list < 3u; ++list) {
        const struct pros_win_list_entry *head =
            (const struct pros_win_list_entry *)(ldr_mapping + 0x10u + list * 0x10u);
        const struct pros_win_list_entry *first_link =
            (const struct pros_win_list_entry *)((const uint8_t *)entry + list * 0x10u);
        const struct pros_win_list_entry *second_link =
            (const struct pros_win_list_entry *)((const uint8_t *)second + list * 0x10u);
        uint64_t first_va = PROS_WIN_PEB_LDR_USER_VA + 0x80u + list * 0x10u;
        uint64_t second_va = PROS_WIN_PEB_LDR_USER_VA + 0x80u +
            sizeof(struct pros_win64_ldr_data_table_entry) + list * 0x10u;
        uint64_t head_va = PROS_WIN_PEB_LDR_USER_VA + 0x10u + list * 0x10u;
        if (head->flink != first_va || head->blink != second_va ||
            first_link->flink != second_va || first_link->blink != head_va ||
            second_link->flink != head_va || second_link->blink != first_va)
            return fail("multi-module loader list is not circular or correctly linked");
    }
    if (second->dll_base != modules[1].image_base ||
        second->entry_point != 0u ||
        second->full_dll_name.length != sizeof(dll_path) ||
        second->base_dll_name.length != 20u)
        return fail("multi-module loader metadata mismatch");
    struct pros_win_ldr_data_input overlapping[2] = { modules[0], modules[1] };
    overlapping[1].image_base = modules[0].image_base + 0x1000u;
    if (pros_win_ldr_data_build_many(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                    overlapping, 2u) == 0)
        return fail("multi-module loader accepted overlapping image ranges");
    if (pros_win_ldr_data_build_many(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                    modules, 0u) == 0)
        return fail("multi-module loader accepted an empty module set");

    if (pros_win_ldr_data_build_many(ldr_mapping,
            PROS_WIN_PEB_LDR_USER_VA,
            (const struct pros_win_ldr_data_input *)ldr_mapping, 1u) == 0)
        return fail("multi-module loader accepted input metadata aliased with its output page");
    struct pros_win_ldr_data_input aliased_path = ldr_input;
    aliased_path.full_image_path = (const uint16_t *)ldr_mapping;
    if (pros_win_ldr_data_build_many(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                    &aliased_path, 1u) == 0)
        return fail("multi-module loader accepted a path aliased with its output page");

    struct pros_win_ldr_data_input no_entry = ldr_input;
    no_entry.entry_point = 0u;
    if (pros_win_ldr_data_build(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                &no_entry) == 0)
        return fail("single executable loader accepted a zero entry point");
    struct pros_win_ldr_data_input ldr_overlap = modules[1];
    ldr_overlap.image_base = PROS_WIN_PEB_LDR_USER_VA;
    if (pros_win_ldr_data_build_many(ldr_mapping, PROS_WIN_PEB_LDR_USER_VA,
                                    &ldr_overlap, 1u) == 0)
        return fail("multi-module loader accepted image overlap with its LDR page");

    puts("Windows x64 PEB ABI and initialization tests passed.");
    return 0;
}
