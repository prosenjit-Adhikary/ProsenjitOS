#ifndef PROSENJIT_IRQ_GUARD_H
#define PROSENJIT_IRQ_GUARD_H

#include <stdint.h>

/*
 * Nested local-interrupt exclusion for the current single-CPU kernel.
 *
 * Tokens are stack-scoped and must be released in strict LIFO order:
 *   uint64_t token = irq_guard_enter();
 *   ...
 *   irq_guard_leave(token);
 *
 * This is NOT an SMP lock and does not exclude NMIs. Do not use it from NMI
 * context or across a CPU migration. The kernel must add per-CPU state plus
 * cross-CPU synchronization before enabling SMP.
 */
uint64_t irq_guard_enter(void);
void irq_guard_leave(uint64_t token);

/* Boot-time regression for nesting and preservation of the caller's IF bit. */
int irq_guard_selftest(void);

#endif
