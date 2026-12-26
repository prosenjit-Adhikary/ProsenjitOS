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
static inline uint64_t pros_irq_save_disable(void)
{
#ifdef PROSENJIT_HOST_TEST
    static _Thread_local uint64_t test_rflags = (1ull << 9);
    uint64_t flags = test_rflags;
    test_rflags &= ~(1ull << 9);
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
    static _Thread_local uint64_t test_rflags = (1ull << 9);
    if (flags & (1ull << 9))
        test_rflags |= (1ull << 9);
    else
        test_rflags &= ~(1ull << 9);
#else
    if (flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
#endif
}

#ifdef PROSENJIT_HOST_TEST
/*
 * Per-thread host model for checking that lock acquisition disables IF and
 * release restores only the caller's original IF state.
 */
static inline void pros_irq_test_set_enabled(int enabled)
{
    static _Thread_local uint64_t test_rflags = (1ull << 9);
    if (enabled)
        test_rflags |= (1ull << 9);
    else
        test_rflags &= ~(1ull << 9);
}

static inline int pros_irq_test_is_enabled(void)
{
    static _Thread_local uint64_t test_rflags = (1ull << 9);
    return (test_rflags & (1ull << 9)) != 0u;
}
#endif

#endif
