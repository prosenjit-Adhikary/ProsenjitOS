#include <stddef.h>
#include <stdint.h>
#include "abi/windows_runtime.h"

void *pros_win_get_teb(void)
{
    uint64_t self = 0u;
    const uintptr_t offset = offsetof(struct pros_win64_nt_tib, self);
    __asm__ volatile ("movq %%gs:(%1), %0"
                      : "=r"(self) : "r"(offset) : "memory");
    return (void *)(uintptr_t)self;
}

uint32_t pros_win_get_last_error(void)
{
    uint32_t value = 0u;
    const uintptr_t offset =
        offsetof(struct pros_win64_teb, last_error_value);
    __asm__ volatile ("movl %%gs:(%1), %0"
                      : "=r"(value) : "r"(offset) : "memory");
    return value;
}

void pros_win_set_last_error(uint32_t value)
{
    const uintptr_t offset =
        offsetof(struct pros_win64_teb, last_error_value);
    __asm__ volatile ("movl %1, %%gs:(%0)"
                      : : "r"(offset), "r"(value) : "memory");
}

uint32_t GetLastError(void)
{
    return pros_win_get_last_error();
}

void SetLastError(uint32_t value)
{
    pros_win_set_last_error(value);
}

int pros_win_get_tls_slot(uint32_t index, uint64_t *value_out)
{
    if (!value_out || index >= PROS_WIN_TEB_TLS_SLOT_COUNT)
        return -1;

    uint64_t value = 0u;
    const uintptr_t offset =
        offsetof(struct pros_win64_teb, tls_slots) +
        (uintptr_t)index * sizeof(uint64_t);
    __asm__ volatile ("movq %%gs:(%1), %0"
                      : "=r"(value) : "r"(offset) : "memory");
    *value_out = value;
    return 0;
}

int pros_win_set_tls_slot(uint32_t index, uint64_t value)
{
    if (index >= PROS_WIN_TEB_TLS_SLOT_COUNT)
        return -1;

    const uintptr_t offset =
        offsetof(struct pros_win64_teb, tls_slots) +
        (uintptr_t)index * sizeof(uint64_t);
    __asm__ volatile ("movq %1, %%gs:(%0)"
                      : : "r"(offset), "r"(value) : "memory");
    return 0;
}
