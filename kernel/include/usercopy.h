#ifndef PROSENJIT_USERCOPY_H
#define PROSENJIT_USERCOPY_H

#include <stdint.h>

struct pros_address_space;

/*
 * Validated user-memory access foundation.
 * These helpers validate and pin the address space before copying. The pin
 * prevents concurrent unmap/destroy until the fault-recovering copy returns;
 * it is a coarse address-space pin, not a per-page reference.
 */
int copy_from_user(const struct pros_address_space *space,
                   void *kernel_destination,
                   uint64_t user_source,
                   uint64_t size);

int copy_to_user(const struct pros_address_space *space,
                 uint64_t user_destination,
                 const void *kernel_source,
                 uint64_t size);

/* Per-CPU state used by the fault-recovering assembly copy paths. */
int percpu_init(void);
uint64_t usercopy_fault_active(void);
uint64_t usercopy_fault_rip(void);
void usercopy_fault_clear(void);

#endif
