#ifndef PROSENJIT_INIT_H
#define PROSENJIT_INIT_H

#include <stdint.h>
#include "elf_loader.h"
#include "process.h"

#define PROS_INIT_OK 0
#define PROS_INIT_EINVAL -1
#define PROS_INIT_ENOENT -2
#define PROS_INIT_EIO -3
#define PROS_INIT_ESECURITY -4
#define PROS_INIT_EFORMAT -5
#define PROS_INIT_ENOMEM -6
#define PROS_INIT_EOVERFLOW -7
#define PROS_INIT_EROLLBACK -8

#define PROS_INIT_IMAGE_MAX (16ULL * 1024ULL * 1024ULL)

struct pros_thread;

/*
 * Load only a manifest-authenticated /init from the process-owned native root.
 * Caller metadata is not a trust source; the kernel trust store is authoritative.
 */
int pros_init_load(struct pros_process *process,
                   struct pros_elf_load_result *result);

/* Perform the first-user-thread frame construction and run-queue publication. */
int pros_init_start(struct pros_process *process,
                    struct pros_elf_load_result *result,
                    struct pros_thread *thread,
                    uint64_t tid,
                    uint64_t cpu_affinity_mask);
/* Kernel-internal /init-only native application spawn transaction. */
int pros_native_spawn(struct pros_process *parent,
                      struct pros_process *child,
                      const char *image_path,
                      const char *manifest_path,
                      const char *const *argv, uint32_t argc,
                      const char *const *envp, uint32_t envc,
                      struct pros_elf_load_result *result,
                      struct pros_thread *thread,
                      uint64_t tid,
                      uint64_t cpu_affinity_mask);
int pros_init_selftest(void);

#endif
