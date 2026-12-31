#ifndef PROSENJIT_ADDRESS_SPACE_H
#define PROSENJIT_ADDRESS_SPACE_H

#include <stdint.h>
#include "ticket_lock.h"

#define PROSENJIT_USER_TEST_VA   0x0000008000001000ULL
#define PROSENJIT_USER_CODE_VA   0x0000008000000000ULL
#define PROSENJIT_USER_STACK_VA  0x0000008000002000ULL
#define PROSENJIT_USER_STACK_TOP 0x0000008000003000ULL
#define PROSENJIT_USER_SMP_TLB_TEST_VA 0x000000800000A000ULL

struct pros_owned_page;
struct pros_tlb_pending_unmap;

struct pros_address_space {
    uint64_t *root;
    struct pros_owned_page *owned_pages;
    /* Detached frames/tables stay quarantined until all remote TLB ACKs. */
    struct pros_tlb_pending_unmap *pending_unmaps;
    /* CPUs that may currently execute with this root loaded in CR3. */
    volatile uint64_t active_cpu_mask;
    /* Blocks new mappings/CPU entry while pending unmaps are reaped for destroy. */
    volatile uint32_t destroying;
    /* Coarse address-space pin count protects validated user ranges from unmap/reap. */
    volatile uint32_t user_range_pins;
    struct pros_ticket_lock lock;
};

/* A live token pins all user mappings in its address space until released. */
struct pros_user_range_pin {
    struct pros_address_space *space;
    uint32_t active;
};

int address_space_create(struct pros_address_space *space);
int address_space_map_user_page(struct pros_address_space *space,
                                uint64_t virtual_address,
                                uint64_t physical_address,
                                uint64_t flags);
int address_space_map_user_page_owned(struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t physical_address,
                                      uint64_t flags);
int address_space_unmap_user_page(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out);
int address_space_destroy(struct pros_address_space *space);
/* Staged teardown: reserve before releasing dependent process resources.
 * A failed reserved commit retains the gate for retry or explicit abort. */
int address_space_can_reserve_destroy(const struct pros_address_space *space);
int address_space_destroy_reserve(struct pros_address_space *space);
int address_space_destroy_reserved(struct pros_address_space *space);
int address_space_destroy_abort(struct pros_address_space *space);
/* Non-mutating full residency/pin preflight for transactional teardown. */
int address_space_can_destroy(const struct pros_address_space *space);
int address_space_switch(struct pros_address_space *space);
/* Publish/retire CPU residency around a CR3 switch. Only the owning CPU
 * may retire its bit, and only after it has loaded a different CR3. */
int address_space_cpu_enter(struct pros_address_space *space,
                            uint32_t logical_cpu_id);
int address_space_cpu_leave(struct pros_address_space *space,
                            uint32_t logical_cpu_id);
int address_space_translate_user(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out);
int address_space_validate_user_range(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access);
int address_space_pin_user_range(struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t size,
                                 int write_access,
                                 struct pros_user_range_pin *pin);
int address_space_unpin_user_range(struct pros_user_range_pin *pin);
int address_space_selftest(void);

#endif
