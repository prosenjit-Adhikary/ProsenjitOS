#ifndef PROSENJIT_TICKET_LOCK_H
#define PROSENJIT_TICKET_LOCK_H

#include <stdint.h>
#include "irq_state.h"

/*
 * Fair, non-sleeping ticket lock for short kernel critical sections.
 *
 * Local maskable interrupts are disabled before taking a ticket, preventing
 * same-CPU maskable-interrupt re-entry from waiting behind its interrupted
 * owner. Atomic ticket counters serialize participating CPUs. Every access
 * to the protected state must use this lock (or a stronger documented lock).
 *
 * Never recurse, sleep, yield, perform blocking I/O, or hold across a context
 * switch while owning this lock. It is not NMI-safe: NMI handlers must not
 * acquire it. Ticket-counter wrap is defined by unsigned 32-bit arithmetic;
 * fewer than 2^31 tickets may be outstanding at any one time.
 */
struct pros_ticket_lock {
    volatile uint32_t next;
    volatile uint32_t owner;
};

#define PROS_TICKET_LOCK_INITIALIZER { 0u, 0u }

static inline uint64_t pros_ticket_lock_acquire(struct pros_ticket_lock *lock)
{
    uint64_t irq_flags = pros_irq_save_disable();
    uint32_t ticket = __atomic_fetch_add(&lock->next, 1u, __ATOMIC_RELAXED);
    while (__atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE) != ticket)
        __asm__ volatile ("pause");
    return irq_flags;
}

static inline void pros_ticket_lock_release(struct pros_ticket_lock *lock,
                                            uint64_t irq_flags)
{
    __atomic_fetch_add(&lock->owner, 1u, __ATOMIC_RELEASE);
    pros_irq_restore(irq_flags);
}

#endif
