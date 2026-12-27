#ifndef PROSENJIT_SMP_IPI_H
#define PROSENJIT_SMP_IPI_H

#include <stdint.h>
#include "apic.h"
#include "cpu_local.h"

#define PROS_SMP_IPI_OK 0
#define PROS_SMP_IPI_EINVAL -1
#define PROS_SMP_IPI_EUNSUPPORTED -2
#define PROS_SMP_IPI_EFORMAT -3
#define PROS_SMP_IPI_EALREADY -4

struct pros_smp_ipi_dispatch_ops {
    void *context;
    void (*invalidate_page)(void *context, uint64_t virtual_address);
    void (*eoi)(void *context);
};

/*
 * Host-testable receive-side state machine. The caller supplies the local
 * INVLPG and LAPIC EOI operations. A TLB request is acknowledged only after
 * the invalidation callback has completed. A request abandoned by its sender
 * transitions busy=1 -> busy=2 after the late acknowledgement; it is never
 * silently reused by the receiver.
 *
 * Every recognized/reserved IPI vector receives exactly one EOI, including
 * stale, malformed and unsupported messages.
 */
int pros_smp_ipi_dispatch_local(
    struct pros_cpu_local *cpu, uint8_t vector,
    const struct pros_smp_ipi_dispatch_ops *ops);

int pros_smp_ipi_take_reschedule_local(struct pros_cpu_local *cpu);

#ifndef PROSENJIT_HOST_TEST
/* Called from the dedicated reschedule-vector IDT entry. */
void pros_smp_ipi_dispatch(uint64_t vector);
int pros_smp_ipi_take_reschedule(void);
#endif

#endif
