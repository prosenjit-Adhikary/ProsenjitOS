#include "usercopy.h"
#include "address_space.h"
#include "kernel_cpu.h"
#include "cpu_local.h"
#include "irq_state.h"

/*
 * Fault-recovery state belongs to the executing CPU. Assembly receives
 * pointers to the current CPU's fields, so a fault on one CPU cannot redirect
 * another CPU's usercopy continuation.
 */
int percpu_init(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return -1;
    __atomic_store_n(&cpu->usercopy_fault_active, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu->usercopy_fault_rip, 0u, __ATOMIC_RELAXED);
    return 0;
}

extern int copy_from_user_asm(void *destination, const void *source,
                              uint64_t size, volatile uint64_t *active,
                              volatile uint64_t *fixup_rip);
extern int copy_to_user_asm(void *destination, const void *source,
                            uint64_t size, volatile uint64_t *active,
                            volatile uint64_t *fixup_rip);

static struct pros_cpu_local *usercopy_current_cpu(void)
{
    return kernel_cpu_current_local();
}

uint64_t usercopy_fault_active(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    return cpu ? __atomic_load_n(&cpu->usercopy_fault_active,
                                 __ATOMIC_ACQUIRE) : 0u;
}

uint64_t usercopy_fault_rip(void)
{
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    return cpu ? __atomic_load_n(&cpu->usercopy_fault_rip,
                                 __ATOMIC_ACQUIRE) : 0u;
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
                   void *kernel_destination,
                   uint64_t user_source,
                   uint64_t size) {
    if (!space || !kernel_destination || size == 0)
        return -1;

    /*
     * Keep the current process/CR3 stable from range pinning through the
     * fault-recovering copy and matching unpin. Otherwise a local timer
     * interrupt could schedule another process after validation but before
     * the assembly helper disables interrupts.
     */
    uint64_t irq_flags = pros_irq_save_disable();
    struct pros_usercopy_pin pin = {0};
    if (address_space_usercopy_pin(space, user_source, size, 0, &pin) != 0) {
        pros_irq_restore(irq_flags);
        return -1;
    }
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    if (!cpu) {
        (void)address_space_usercopy_unpin(space, &pin);
        pros_irq_restore(irq_flags);
        return -1;
    }
    int rc = copy_from_user_asm(kernel_destination,
                                (const void *)(uintptr_t)user_source, size,
                                &cpu->usercopy_fault_active,
                                &cpu->usercopy_fault_rip);
    if (address_space_usercopy_unpin(space, &pin) != 0)
        rc = -1;
    pros_irq_restore(irq_flags);
    return rc;
}

int copy_to_user(const struct pros_address_space *space,
                 uint64_t user_destination,
                 const void *kernel_source,
                 uint64_t size) {
    if (!space || !kernel_source || size == 0)
        return -1;

    /* Match copy_from_user(): validation, copy and unpin are one
     * non-preemptible BSP transaction so the current CR3 cannot change. */
    uint64_t irq_flags = pros_irq_save_disable();
    struct pros_usercopy_pin pin = {0};
    if (address_space_usercopy_pin(space, user_destination, size, 1, &pin) != 0) {
        pros_irq_restore(irq_flags);
        return -1;
    }
    struct pros_cpu_local *cpu = usercopy_current_cpu();
    if (!cpu) {
        (void)address_space_usercopy_unpin(space, &pin);
        pros_irq_restore(irq_flags);
        return -1;
    }
    int rc = copy_to_user_asm((void *)(uintptr_t)user_destination,
                              kernel_source, size,
                              &cpu->usercopy_fault_active,
                              &cpu->usercopy_fault_rip);
    if (address_space_usercopy_unpin(space, &pin) != 0)
        rc = -1;
    pros_irq_restore(irq_flags);
    return rc;
}
