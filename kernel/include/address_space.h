#ifndef PROSENJIT_ADDRESS_SPACE_H
#define PROSENJIT_ADDRESS_SPACE_H

#include <stdint.h>

#define PROSENJIT_USER_TEST_VA   0x0000008000001000ULL
#define PROSENJIT_USER_CODE_VA   0x0000008000000000ULL
#define PROSENJIT_USER_STACK_VA  0x0000008000002000ULL
#define PROSENJIT_USER_STACK_TOP 0x0000008000003000ULL

struct pros_owned_page;
struct pros_address_space;

/*
 * A one-shot pin token is bound to its owner address space and its exact
 * storage address. Keep active tokens at a stable address; copying an active
 * token does not duplicate the underlying pin and is rejected by unpin.
 */
struct pros_usercopy_pin {
    const struct pros_address_space *owner;
    struct pros_usercopy_pin *next;
    uint64_t virtual_address;
    uint64_t size;
    uint32_t active;
    uint32_t reserved;
};

/* Detailed failures from the ownership-taking user-page mapper. */
#define PROS_ADDRESS_SPACE_MAP_EINVAL   -1
#define PROS_ADDRESS_SPACE_MAP_EPHYS    -2
#define PROS_ADDRESS_SPACE_MAP_EALIAS   -3
#define PROS_ADDRESS_SPACE_MAP_ENOMEM   -4
#define PROS_ADDRESS_SPACE_MAP_EPT      -5
#define PROS_ADDRESS_SPACE_MAP_ESPACE   -6
#define PROS_ADDRESS_SPACE_MAP_EVA      -7
#define PROS_ADDRESS_SPACE_MAP_EFLAGS   -8

struct pros_address_space {
    uint64_t *root;
    struct pros_owned_page *owned_pages;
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
/*
 * Unmapping an owned page transfers its physical page to physical_address_out.
 * If physical_address_out is NULL, the owned physical page is freed here.
 * Unowned mappings are never freed by this function.
 */
int address_space_unmap_user_page(struct pros_address_space *space,
                                  uint64_t virtual_address,
                                  uint64_t *physical_address_out);
int address_space_can_destroy(const struct pros_address_space *space);
int address_space_destroy(struct pros_address_space *space);
int address_space_switch(struct pros_address_space *space);
int address_space_translate_user(const struct pros_address_space *space,
                                 uint64_t virtual_address,
                                 uint64_t *physical_address_out,
                                 uint64_t *flags_out);
int address_space_validate_user_entry(const struct pros_address_space *space,
                                      uint64_t entry);
int address_space_validate_user_stack(const struct pros_address_space *space,
                                      uint64_t stack_top);
int address_space_validate_user_range(const struct pros_address_space *space,
                                      uint64_t virtual_address,
                                      uint64_t size,
                                      int write_access);
/* Pins every owned user page in the range until the matching one-shot unpin. */
int address_space_usercopy_pin(const struct pros_address_space *space,
                               uint64_t virtual_address, uint64_t size,
                               int write_access,
                               struct pros_usercopy_pin *pin_out);
/* Validate that an exact active token is still registered and pins its pages. */
int address_space_usercopy_pin_valid(
    const struct pros_address_space *space,
    const struct pros_usercopy_pin *pin);
int address_space_usercopy_unpin(const struct pros_address_space *space,
                                 struct pros_usercopy_pin *pin);
int address_space_selftest(void);

#endif
