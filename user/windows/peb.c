#include "abi/windows_peb.h"

static int peb_pointer_valid(uint64_t value)
{
    return value == 0u ||
           (value >= 0x0000008000000000ULL &&
            value < PROS_WIN_PEB_USER_LIMIT);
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
