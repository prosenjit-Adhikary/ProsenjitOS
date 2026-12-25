#ifndef PROSENJIT_ADDRESS_SPACE_H
#define PROSENJIT_ADDRESS_SPACE_H

#include <stdint.h>
#include "ticket_lock.h"

#define PROSENJIT_USER_TEST_VA   0x0000008000001000ULL
#define PROSENJIT_USER_CODE_VA   0x0000008000000000ULL
#define PROSENJIT_USER_STACK_VA  0x0000008000002000ULL
#define PROSENJIT_USER_STACK_TOP 0x0000008000003000ULL

struct pros_mapping;

struct pros_usercopy_pin {
    uint64_t virtual_address;
    uint64_t size;
    uint32_t active;
    uint32_t reserved;
};

/*
 * User page-table mutations and queries are serialized by lock. The owning
 * process/address-space object must remain alive for the duration of every
 * API call. active_cpu_mask tracks CPU residency. Per-mapping pin counts
 * prevent unmap/destroy of pages participating in usercopy. Unmap waits for
 * generation-matched remote TLB acknowledgements before page-table
 * reclamation; new mapping publication and whole-space destruction remain
 * restricted until their full SMP lifetime protocols are validated.
 * AP scheduling remains disabled.
 */
struct pros_address_space {
    uint64_t *root;
    struct pros_mapping *mappings;
    /* One bit per logical CPU; protected by lock. */
    uint64_t active_cpu_mask;
    uint32_t reserved;
    struct pros_ticket_lock lock;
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
int address_space_can_destroy(struct pros_address_space *space);
int address_space_destroy(struct pros_address_space *space);
int address_space_cpu_enter(struct pros_address_space *space,
                             uint32_t logical_cpu_id);
int address_space_cpu_leave(struct pros_address_space *space,
                             uint32_t logical_cpu_id);
int address_space_switch(struct pros_address_space *space);
int address_space_translate_user(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out);
int address_space_validate_user_range(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access);
/* Pins every mapped page in the range until the matching one-shot token unpin. */
int address_space_usercopy_pin(const struct pros_address_space *space,
                               uint64_t virtual_address, uint64_t size,
                               int write_access,
                               struct pros_usercopy_pin *pin_out);
int address_space_usercopy_unpin(const struct pros_address_space *space,
                                 struct pros_usercopy_pin *pin);
int address_space_selftest(void);

#endif
