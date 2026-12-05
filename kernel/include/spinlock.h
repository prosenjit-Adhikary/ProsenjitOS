#ifndef PROSENJIT_SPINLOCK_H
#define PROSENJIT_SPINLOCK_H

#include <stdint.h>

/*
 * IRQ-save spinlock for shared kernel metadata.
 *
 * Disabling local interrupts before acquiring the atomic word prevents a
 * same-CPU interrupt from recursively entering a lock held by interrupted
 * code. The atomic exchange provides inter-CPU exclusion if AP execution is
 * enabled in a future milestone. This primitive alone does not enable SMP:
 * callers still need lifetime, per-CPU, TLB-shootdown, and scheduler rules.
 *
 * Lock order for the current allocator stack:
 *   heap -> paging -> PMM
 *
 * Heap growth obtains/releases PMM around page allocation, then obtains
 * paging; paging may obtain PMM while allocating page-table pages. PMM code
 * must never call heap or paging while holding the PMM lock.
 */
struct pros_spinlock {
    volatile uint32_t word;
};

#define PROS_SPINLOCK_INITIALIZER { 0u }

static inline uint64_t pros_spin_lock_irqsave(struct pros_spinlock *lock)
{
#ifdef PROS_SPINLOCK_HOST_TEST
    while (__atomic_exchange_n(&lock->word, 1u, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("pause");
    return 0u;
#else
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_exchange_n(&lock->word, 1u, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("pause");
    return flags;
#endif
}

static inline void pros_spin_unlock_irqrestore(struct pros_spinlock *lock,
                                                uint64_t flags)
{
    __atomic_store_n(&lock->word, 0u, __ATOMIC_RELEASE);
#ifndef PROS_SPINLOCK_HOST_TEST
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
#else
    (void)flags;
#endif
}

#endif
