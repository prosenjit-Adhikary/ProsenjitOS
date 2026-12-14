#ifndef PROSENJIT_TICKET_LOCK_H
#define PROSENJIT_TICKET_LOCK_H

#include <stdint.h>

/*
 * Fair FIFO ticket lock with a 64-byte footprint. Place frequently contended
 * locks on separate cache-line boundaries where the containing allocator or
 * static layout can guarantee that alignment. The type itself keeps ordinary
 * 8-byte alignment so it remains safe inside the current 16-byte-aligned heap.
 *
 * Raw acquire/release are usable by host-side concurrency tests and by code
 * that already excludes local interrupt re-entry. Kernel critical sections
 * should use the IRQ-save token API below.
 *
 * Locks are non-recursive, must never be held across blocking/scheduling or
 * synchronous I/O, and must not be acquired from NMI context. Ticket wrap is
 * safe while fewer than 2^31 acquisitions are outstanding (the kernel CPU
 * topology is bounded to 64 CPUs).
 */
struct pros_ticket_lock {
    volatile uint32_t next_ticket;
    volatile uint32_t now_serving;
    uint8_t cacheline_padding[56];
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct pros_ticket_lock) == 64u,
               "ticket lock must occupy exactly one cache line");
_Static_assert(__alignof__(struct pros_ticket_lock) >= 8u,
               "ticket lock must be naturally aligned");

#define PROS_TICKET_LOCK_INITIALIZER { 0u, 0u, { 0u } }

struct pros_ticket_lock_token {
    struct pros_ticket_lock *lock;
    uint32_t ticket;
    uint8_t restore_if;
    uint8_t reserved[3];
};

/* Initialize only before publishing the lock to concurrent CPUs. */
int pros_ticket_lock_init(struct pros_ticket_lock *lock);

/* FIFO raw primitives; callers must pair each successful acquire exactly once. */
int pros_ticket_lock_acquire(struct pros_ticket_lock *lock,
                             uint32_t *ticket_out);
int pros_ticket_lock_release(struct pros_ticket_lock *lock,
                             uint32_t ticket);

/*
 * CPL0-only kernel API. Disables local maskable interrupts before waiting for
 * the ticket and restores the caller's prior IF state after releasing it.
 * Use a distinct token object for every nested lock acquisition.
 */
int pros_ticket_lock_acquire_irqsave(struct pros_ticket_lock *lock,
                                     struct pros_ticket_lock_token *token);
int pros_ticket_lock_release_irqrestore(
    struct pros_ticket_lock_token *token);

#endif
