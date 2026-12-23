#ifndef PROSENJIT_TICKET_LOCK_H
#define PROSENJIT_TICKET_LOCK_H

#include <stdint.h>
#include "irq_state.h"

/*
 * Fair, non-sleeping ticket lock for short kernel critical sections.
 * Local maskable interrupts are disabled before taking a ticket, preventing
 * same-CPU interrupt re-entry from deadlocking behind its interrupted owner.
 * This is a cross-CPU lock only when every participant uses this API.
 * Never block, yield, or wait for I/O while holding it.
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
