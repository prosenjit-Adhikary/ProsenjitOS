#ifndef PROSENJIT_INIT_H
#define PROSENJIT_INIT_H

#include <stdint.h>
#include "elf_loader.h"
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
#define PROS_INIT_SIGNATURE_BYTES 64u

/* Kernel-only loader: immutable Ed25519 key + raw 64-byte /init.sig. */
int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result);
int pros_init_selftest(void);

#endif
