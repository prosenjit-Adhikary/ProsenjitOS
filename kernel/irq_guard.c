#include "irq_guard.h"

#define IRQ_GUARD_RFLAGS_IF (1ULL << 9)

static volatile uint32_t irq_guard_depth;
static volatile uint64_t irq_guard_saved_flags;

static __attribute__((noreturn)) void irq_guard_fail_closed(void)
{
    __asm__ volatile ("cli" ::: "memory");
    for (;;) __asm__ volatile ("hlt" ::: "memory");
}

static uint64_t irq_guard_read_rflags(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags) : : "memory");
    return flags;
}

uint64_t irq_guard_enter(void)
{
    uint64_t flags;

    /*
     * Capture the caller's IF state and disable maskable interrupts before
     * touching shared nesting state. On this UP kernel, the CLI makes the
     * depth transition indivisible with respect to ordinary IRQ handlers.
     */
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) : : "memory", "cc");

    if (irq_guard_depth == UINT32_MAX)
        irq_guard_fail_closed();

    if (irq_guard_depth == 0u)
        irq_guard_saved_flags = flags;

    ++irq_guard_depth;
    return irq_guard_depth;
}

void irq_guard_leave(uint64_t token)
{
    uint64_t restore_flags;

    /* Never let an accidental STI inside a guarded region escape this point. */
    __asm__ volatile ("cli" ::: "memory", "cc");

    if (token == 0u || token != irq_guard_depth)
        irq_guard_fail_closed();

    --irq_guard_depth;
    if (irq_guard_depth != 0u)
        return;

    restore_flags = irq_guard_saved_flags;
    irq_guard_saved_flags = 0u;

    /*
     * Restore only the outermost caller's saved RFLAGS. Nested callers must
     * leave interrupts disabled until the matching outer token is released.
     */
    __asm__ volatile ("pushq %0; popfq"
                      : : "r"(restore_flags) : "memory", "cc");
}

int irq_guard_selftest(void)
{
    uint64_t before;
    uint64_t outer;
    uint64_t inner;
    uint64_t after;

    if (irq_guard_depth != 0u)
        return -1;

    before = irq_guard_read_rflags();
    outer = irq_guard_enter();
    if (outer != 1u || irq_guard_depth != 1u ||
        (irq_guard_read_rflags() & IRQ_GUARD_RFLAGS_IF) != 0u) {
        irq_guard_leave(outer);
        return -1;
    }

    inner = irq_guard_enter();
    if (inner != 2u || irq_guard_depth != 2u ||
        (irq_guard_read_rflags() & IRQ_GUARD_RFLAGS_IF) != 0u) {
        irq_guard_leave(inner);
        irq_guard_leave(outer);
        return -1;
    }

    irq_guard_leave(inner);
    if (irq_guard_depth != 1u ||
        (irq_guard_read_rflags() & IRQ_GUARD_RFLAGS_IF) != 0u) {
        irq_guard_leave(outer);
        return -1;
    }

    irq_guard_leave(outer);
    after = irq_guard_read_rflags();

    if (irq_guard_depth != 0u ||
        ((before ^ after) & IRQ_GUARD_RFLAGS_IF) != 0u)
        return -1;

    return 0;
}
