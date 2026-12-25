#ifndef PROSENJIT_TLB_SHOOTDOWN_H
#define PROSENJIT_TLB_SHOOTDOWN_H

#include <stdint.h>

#define PROS_TLB_SHOOTDOWN_OK        0
#define PROS_TLB_SHOOTDOWN_EINVAL   -1
#define PROS_TLB_SHOOTDOWN_EBUSY    -2
#define PROS_TLB_SHOOTDOWN_ESEND    -3
#define PROS_TLB_SHOOTDOWN_ETIMEOUT -4

/*
 * Invalidate one page on every remote CPU in target_mask before returning
 * success. The calling CPU is excluded and must perform its own local INVLPG.
 * The caller must serialize page-table mutation against address-space entry
 * by holding the owning address_space lock. This API does not publish CPUs
 * online, migrate threads, or reclaim mappings by itself.
 */
int kernel_tlb_shootdown_mask(uint64_t target_mask,
                              uint64_t virtual_address);

#endif
