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
#define PROS_SMP_IPI_ESTATE -5
#define PROS_SMP_IPI_ETRANSPORT -6

struct pros_smp_ipi_dispatch_ops {
    void *context;
    void (*invalidate_page)(void *context, uint64_t virtual_address);
    void (*eoi)(void *context);
};

struct pros_smp_ipi_send_ops {
    void *context;
    int (*send_fixed_ipi)(void *context, uint8_t destination_apic_id,
                          uint8_t vector);
};

/*
 * Host-testable receive-side state machine. The caller supplies the local
 * INVLPG and LAPIC EOI operations. A TLB request is acknowledged only after
 * both local invalidation and LAPIC EOI have completed. A request abandoned by its sender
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

/* Host-testable physical-unicast reschedule sender and peer fanout. */
int pros_smp_ipi_send_reschedule_local(
    const struct pros_cpu_local_registry *registry,
    uint32_t sender_logical_id, uint32_t target_logical_id,
    const struct pros_smp_ipi_send_ops *ops);
int pros_smp_ipi_send_reschedule_all_local(
    const struct pros_cpu_local_registry *registry,
    uint32_t sender_logical_id,
    const struct pros_smp_ipi_send_ops *ops,
    uint32_t *sent_count_out);

#ifndef PROSENJIT_HOST_TEST
/* Called from the dedicated reschedule-vector IDT entry. */
void pros_smp_ipi_dispatch(uint64_t vector);
int pros_smp_ipi_take_reschedule(void);
/* Notify every online, IPI-ready peer that a runnable thread is available. */
int pros_smp_ipi_kick_online_cpus(void);
#endif

#endif
