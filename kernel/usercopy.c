#include "usercopy.h"
#include "address_space.h"
#include "kernel_cpu.h"
#include "cpu_local.h"

static struct pros_cpu_local *usercopy_current_cpu(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id >= 64u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return 0;
    return cpu;
}

int percpu_init(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    if (!cpu)
        return -1;
    __atomic_store_n(&cpu->usercopy_fault_active, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu->usercopy_fault_rip, 0u, __ATOMIC_RELAXED);
    return 0;
}

extern int copy_from_user_asm(void *destination, const void *source, uint64_t size);
extern int copy_to_user_asm(void *destination, const void *source, uint64_t size);

uint64_t usercopy_fault_active(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    return cpu ? __atomic_load_n(&cpu->usercopy_fault_active, __ATOMIC_ACQUIRE) : 0u;
}

uint64_t usercopy_fault_rip(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    return cpu ? __atomic_load_n(&cpu->usercopy_fault_rip, __ATOMIC_ACQUIRE) : 0u;
}

void usercopy_fault_clear(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    if (!cpu)
        return;
    __atomic_store_n(&cpu->usercopy_fault_active, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->usercopy_fault_rip, 0u, __ATOMIC_RELAXED);
}

int copy_from_user(const struct pros_address_space *space,
                   void *kernel_destination, uint64_t user_source,
                   uint64_t size)
{
    if (!space || !kernel_destination || size == 0u || !usercopy_current_cpu())
        return -1;
    struct pros_user_range_pin pin;
    if (address_space_pin_user_range((struct pros_address_space *)(uintptr_t)space,
                                     user_source, size, 0, &pin) != 0)
        return -1;
    int rc = copy_from_user_asm(kernel_destination,
                                (const void *)(uintptr_t)user_source, size);
    if (address_space_unpin_user_range(&pin) != 0)
        return -1;
    return rc;
}

int copy_to_user(const struct pros_address_space *space,
                 uint64_t user_destination, const void *kernel_source,
                 uint64_t size)
{
    if (!space || !kernel_source || size == 0u || !usercopy_current_cpu())
        return -1;
    struct pros_user_range_pin pin;
    if (address_space_pin_user_range((struct pros_address_space *)(uintptr_t)space,
                                     user_destination, size, 1, &pin) != 0)
        return -1;
    int rc = copy_to_user_asm((void *)(uintptr_t)user_destination,
                              kernel_source, size);
    if (address_space_unpin_user_range(&pin) != 0)
        return -1;
    return rc;
}
