#ifndef PROSENJIT_INIT_H
#define PROSENJIT_INIT_H

#include <stdint.h>
#include "elf_loader.h"
#include "security_admission.h"
#include "rootfs.h"

#define PROS_INIT_OK 0
#define PROS_INIT_EINVAL -1
#define PROS_INIT_ENOENT -2
#define PROS_INIT_EIO -3
#define PROS_INIT_ESECURITY -4
#define PROS_INIT_EFORMAT -5
#define PROS_INIT_ENOMEM -6
#define PROS_INIT_EOVERFLOW -7

#define PROS_INIT_IMAGE_MAX (16ULL * 1024ULL * 1024ULL)

/* Kernel-only loader. It acquires an owned snapshot of the published root
 * for the complete file-read/admission window. Production boot must remain
 * fail-closed until an immutable signing-key trust store is provisioned. */
int pros_init_load(struct pros_process *process,
                   const struct pros_file_security_metadata *metadata,
                   struct pros_elf_load_result *result);
int pros_init_selftest(void);

#endif
