#ifndef PROSENJIT_IRQ_STATE_H
#define PROSENJIT_IRQ_STATE_H

#include <stdint.h>

/*
 * Save the caller's interrupt-enable state and disable maskable interrupts
 * on the current CPU. This is local interrupt-state management only: it is
 * NOT a cross-CPU lock and does not serialize shared data on SMP systems.
 *
 * Keep the memory clobber on both operations so protected memory accesses
 * cannot be moved across the local interrupt-state boundary by the compiler.
 */
static inline uint64_t pros_irq_save_disable(void)
{
#ifdef PROSENJIT_HOST_TEST
    return 0u;
#else
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) :: "memory");
    return flags;
#endif
}

/*
 * Restore only IF, not the complete RFLAGS register. In particular, callers
 * that entered with IF=0 remain interrupt-disabled after this call.
 */
static inline void pros_irq_restore(uint64_t flags)
{
#ifdef PROSENJIT_HOST_TEST
    (void)flags;
#else
    if ((flags & (1ull << 9)) != 0u)
        __asm__ volatile ("sti" ::: "memory");
#endif
}

#endif
