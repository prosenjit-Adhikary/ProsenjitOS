#ifndef PROSENJIT_TLB_SHOOTDOWN_H
#define PROSENJIT_TLB_SHOOTDOWN_H

#include <stdint.h>
#include "apic.h"
#include "cpu_local.h"

#define PROS_TLB_SHOOTDOWN_OK 0
#define PROS_TLB_SHOOTDOWN_EINVAL -1
#define PROS_TLB_SHOOTDOWN_ESTATE -2
#define PROS_TLB_SHOOTDOWN_EBUSY -3
#define PROS_TLB_SHOOTDOWN_ETIMEOUT -4
#define PROS_TLB_SHOOTDOWN_ETRANSPORT -5
#define PROS_TLB_SHOOTDOWN_EUNSUPPORTED -6

#define PROS_TLB_SHOOTDOWN_TICKET_MAGIC 0x544C4251u

/*
 * A ticket owns the lifetime of one multi-CPU invalidation. It is caller
 * allocated and must be zero-initialized before the first start call.
 *
 * started_mask records CPUs for which a generation was successfully
 * published. pending_mask remains set until that exact generation is ACKed
 * and retired. A timed-out generation stays pending and may be resent; it
 * must never be replaced by a newer generation while its old IPI can arrive.
 */
struct pros_tlb_shootdown_ticket {
    uint32_t magic;
    uint32_t initiator_cpu_id;
    uint64_t virtual_address;
    uint64_t target_mask;
    uint64_t started_mask;
    uint64_t pending_mask;
    uint64_t generation[PROS_CPU_TOPOLOGY_MAX_CPUS];
};

struct pros_tlb_shootdown_ops {
    void *context;
    int (*send_fixed_ipi)(void *context, uint8_t destination_apic_id,
                          uint8_t vector);
    void (*pause)(void *context);
};

/*
 * Begin a shootdown from a stable active-CPU snapshot. active_cpu_mask must
 * include initiator_cpu_id. The caller captures this mask while holding its
 * address-space residency lock and stores it with the pending-unmap record.
 * It must release that lock before start/wait can poll or send remote IPIs;
 * the ticket preserves the original target set across timeout/retry.
 *
 * A partial start is retained in ticket and returns EBUSY/ESTATE. The caller
 * must retain the detached frame and page-table resources until wait returns
 * OK for every target generation. A failed/ambiguous wait is not cancellation.
 */
int pros_tlb_shootdown_start(
    const struct pros_cpu_local_registry *registry,
    uint64_t active_cpu_mask, uint32_t initiator_cpu_id,
    uint64_t virtual_address,
    struct pros_tlb_shootdown_ticket *ticket);

/*
 * Send the current generation to every started target, wait a bounded number
 * of polls, and retire only matching ACKs. On timeout/transport ambiguity,
 * the corresponding target remains pending and its generation is abandoned
 * but quarantined. Calling wait again resends that same generation.
 *
 * The callback must send a physical-destination fixed IPI. Hardware callers
 * must invoke this while local maskable interrupts are disabled.
 */
int pros_tlb_shootdown_wait(
    const struct pros_cpu_local_registry *registry,
    struct pros_tlb_shootdown_ticket *ticket,
    const struct pros_tlb_shootdown_ops *ops,
    uint32_t poll_limit);

#endif
