#include "ticket_lock.h"

#define PROS_RFLAGS_IF (1ULL << 9)

int pros_ticket_lock_init(struct pros_ticket_lock *lock)
{
    if (!lock)
        return -1;
    __atomic_store_n(&lock->next_ticket, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&lock->now_serving, 0u, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < sizeof(lock->cacheline_padding); ++i)
        lock->cacheline_padding[i] = 0u;
    return 0;
}

int pros_ticket_lock_acquire(struct pros_ticket_lock *lock,
                             uint32_t *ticket_out)
{
    uint32_t ticket;

    if (!lock || !ticket_out)
        return -1;

    ticket = __atomic_fetch_add(&lock->next_ticket, 1u, __ATOMIC_RELAXED);
    while (__atomic_load_n(&lock->now_serving, __ATOMIC_ACQUIRE) != ticket)
        __asm__ volatile ("pause" ::: "memory");

    *ticket_out = ticket;
    return 0;
}

int pros_ticket_lock_release(struct pros_ticket_lock *lock,
                             uint32_t ticket)
{
    uint32_t expected = ticket;

    if (!lock)
        return -1;

    /*
     * Compare/exchange makes duplicate or out-of-order release fail without
     * advancing the queue a second time.
     */
    if (!__atomic_compare_exchange_n(&lock->now_serving, &expected,
                                    ticket + 1u, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return -1;
    return 0;
}

int pros_ticket_lock_acquire_irqsave(struct pros_ticket_lock *lock,
                                     struct pros_ticket_lock_token *token)
{
    uint64_t flags;

    if (!lock || !token)
        return -1;

    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) : : "memory", "cc");

    token->lock = lock;
    token->restore_if = (uint8_t)((flags & PROS_RFLAGS_IF) != 0u);
    token->reserved[0] = 0u;
    token->reserved[1] = 0u;
    token->reserved[2] = 0u;

    if (pros_ticket_lock_acquire(lock, &token->ticket) != 0) {
        token->lock = 0;
        token->ticket = 0u;
        token->restore_if = 0u;
        if (flags & PROS_RFLAGS_IF)
            __asm__ volatile ("sti" ::: "memory", "cc");
        return -1;
    }
    return 0;
}

int pros_ticket_lock_release_irqrestore(
    struct pros_ticket_lock_token *token)
{
    struct pros_ticket_lock *lock;
    uint32_t ticket;
    uint8_t restore_if;

    if (!token || !token->lock)
        return -1;

    lock = token->lock;
    ticket = token->ticket;
    restore_if = token->restore_if;

    /*
     * On an ownership mismatch, fail closed with interrupts still disabled.
     * A caller must not resume as though the protected invariant were safe.
     */
    if (pros_ticket_lock_release(lock, ticket) != 0)
        return -1;

    token->lock = 0;
    token->ticket = 0u;
    token->restore_if = 0u;
    token->reserved[0] = 0u;
    token->reserved[1] = 0u;
    token->reserved[2] = 0u;

    if (restore_if)
        __asm__ volatile ("sti" ::: "memory", "cc");
    return 0;
}
