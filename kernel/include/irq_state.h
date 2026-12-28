#ifndef PROSENJIT_IRQ_STATE_H
#define PROSENJIT_IRQ_STATE_H

#include <stdint.h>

/*
 * Save the caller's interrupt-enable state and disable maskable interrupts
 * on this CPU. This is local interrupt-state management only: it is not a
 * cross-CPU lock. Pair it with a real shared lock when protecting SMP state.
 *
 * NMI handlers must not acquire ticket locks guarded by this helper. The
 * helper does not disable NMI delivery and does not provide NMI reentrancy.
 */
#ifdef PROSENJIT_HOST_TEST
static _Thread_local uint64_t pros_irq_test_rflags = (1ull << 9);
#endif

static inline uint64_t pros_irq_save_disable(void)
{
#ifdef PROSENJIT_HOST_TEST
    uint64_t flags = pros_irq_test_rflags;
    pros_irq_test_rflags &= ~(1ull << 9);
    return flags;
#else
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) :: "memory");
    return flags;
#endif
}

static inline void pros_irq_restore(uint64_t flags)
{
#ifdef PROSENJIT_HOST_TEST
    if (flags & (1ull << 9))
        pros_irq_test_rflags |= (1ull << 9);
    else
        pros_irq_test_rflags &= ~(1ull << 9);
#else
    if (flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
    else
        __asm__ volatile ("cli" ::: "memory");
#endif
}

#ifdef PROSENJIT_HOST_TEST
/* Per-thread host model for verifying exact incoming IF-state restoration. */
static inline void pros_irq_test_set_enabled(int enabled)
{
    if (enabled)
        pros_irq_test_rflags |= (1ull << 9);
    else
        pros_irq_test_rflags &= ~(1ull << 9);
}

static inline int pros_irq_test_is_enabled(void)
{
    return (pros_irq_test_rflags & (1ull << 9)) != 0u;
}
#endif

#endif
