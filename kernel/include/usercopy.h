#ifndef PROSENJIT_USERCOPY_H
#define PROSENJIT_USERCOPY_H

#include <stdint.h>

struct pros_address_space;

/*
 * Validated user-memory access foundation.
 * These helpers validate the complete range before copying and never hold
 * kernel locks while touching user memory. A later fault may leave a copied
 * prefix in the destination; failure does not roll back bytes already moved.
 * Exception recovery is fail-closed: active state must equal one, the fixup
 * RIP must be nonzero, and both the faulting instruction RIP and CR2 must
 * match the armed user-memory access.
 */
int copy_from_user(const struct pros_address_space *space,
                   void *kernel_destination,
                   uint64_t user_source,
                   uint64_t size);

int copy_to_user(const struct pros_address_space *space,
                 uint64_t user_destination,
                 const void *kernel_source,
                 uint64_t size);

/* Legacy percpu_init name; this state is single-CPU and must become per-CPU before SMP. */
int percpu_init(void);
uint64_t usercopy_fault_active(void);
uint64_t usercopy_fault_rip(void);
int usercopy_fault_matches(uint64_t rip, uint64_t cr2);
void usercopy_fault_clear(void);

#endif
