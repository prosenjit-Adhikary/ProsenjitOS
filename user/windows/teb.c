#include "abi/windows_teb.h"

static int user_address_valid(uint64_t address)
{
    return address >= 0x0000008000000000ULL &&
           address < PROS_WIN_TEB_USER_LIMIT;
}

int pros_win_teb_validate(uint64_t teb_user_address,
                          uint64_t stack_base,
                          uint64_t stack_limit,
                          uint64_t process_id,
                          uint64_t thread_id)
{
    const uint64_t user_min = 0x0000008000000000ULL;
    const uint64_t user_limit = PROS_WIN_TEB_USER_LIMIT;
    const uint64_t teb_mapping_end =
        teb_user_address <= UINT64_MAX - PROS_WIN_TEB_MAPPING_SIZE
            ? teb_user_address + PROS_WIN_TEB_MAPPING_SIZE : UINT64_MAX;

    if (!user_address_valid(teb_user_address) ||
        (teb_user_address & (PROS_WIN_TEB_PAGE_SIZE - 1u)) != 0u ||
        teb_mapping_end > user_limit ||
        stack_base <= user_min || stack_base > user_limit ||
        stack_limit < user_min || stack_limit >= stack_base ||
        (stack_base & 0xFu) != 0u ||
        /* The complete TEB mapping must not alias the thread stack. */
        !(teb_mapping_end <= stack_limit || teb_user_address >= stack_base) ||
        process_id == 0u || thread_id == 0u)
        return -1;
    return 0;
}

int pros_win_teb_initialize(struct pros_win64_teb *teb,
                            uint64_t teb_user_address,
                            uint64_t stack_base,
                            uint64_t stack_limit,
                            uint64_t process_id,
                            uint64_t thread_id)
{
    if (!teb ||
        pros_win_teb_validate(teb_user_address, stack_base, stack_limit,
                              process_id, thread_id) != 0)
        return -1;

    uint64_t *words = (uint64_t *)teb;
    for (size_t i = 0; i < sizeof(*teb) / sizeof(*words); ++i)
        words[i] = 0u;

    teb->tib.stack_base = stack_base;
    teb->tib.stack_limit = stack_limit;
    teb->tib.self = teb_user_address;
    teb->client_id.process_id = process_id;
    teb->client_id.thread_id = thread_id;
    return 0;
}

int pros_win_teb_set_peb(struct pros_win64_teb *teb, uint64_t peb_user_address)
{
    if (!teb ||
        (peb_user_address != 0u &&
         (peb_user_address < 0x0000008000000000ULL ||
          peb_user_address >= PROS_WIN_TEB_USER_LIMIT ||
          (peb_user_address & (PROS_WIN_TEB_PAGE_SIZE - 1u)) != 0u)))
        return -1;
    teb->process_environment_block = peb_user_address;
    return 0;
}

int pros_win_teb_set_last_error(struct pros_win64_teb *teb, uint32_t value)
{
    if (!teb)
        return -1;
    teb->last_error_value = value;
    return 0;
}

int pros_win_teb_get_last_error(const struct pros_win64_teb *teb,
                                uint32_t *value_out)
{
    if (!teb || !value_out)
        return -1;
    *value_out = teb->last_error_value;
    return 0;
}

int pros_win_teb_set_tls_slot(struct pros_win64_teb *teb,
                              uint32_t index, uint64_t value)
{
    if (!teb || index >= PROS_WIN_TEB_TLS_SLOT_COUNT)
        return -1;
    teb->tls_slots[index] = value;
    return 0;
}

int pros_win_teb_get_tls_slot(const struct pros_win64_teb *teb,
                              uint32_t index, uint64_t *value_out)
{
    if (!teb || !value_out || index >= PROS_WIN_TEB_TLS_SLOT_COUNT)
        return -1;
    *value_out = teb->tls_slots[index];
    return 0;
}
