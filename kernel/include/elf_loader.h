#ifndef PROSENJIT_ELF_LOADER_H
#define PROSENJIT_ELF_LOADER_H

#include <stdint.h>
#include "process.h"

#define PROS_ELF_OK 0
#define PROS_ELF_EINVAL -1
#define PROS_ELF_EFORMAT -2
#define PROS_ELF_EBOUNDS -3
#define PROS_ELF_ENOMEM -4
#define PROS_ELF_EPERM -5
#define PROS_ELF_EOVERFLOW -6
#define PROS_ELF_ECONFLICT -7
#define PROS_ELF_ENOTSUP -8
#define PROS_ELF_EROLLBACK -9

struct pros_init_authorization;

struct pros_elf_load_result {
    uint64_t entry;
    uint64_t image_start;
    uint64_t image_end;
    uint64_t stack_top;
    uint64_t mapped_pages;
};

int pros_elf_validate(const uint8_t *image, uint64_t size);
int pros_elf_selftest(void);
int pros_elf_load_with_args(struct pros_process *process,
                             const uint8_t *image,
                             uint64_t size,
                             const char *const *argv,
                             uint32_t argc,
                             const char *const *envp,
                             uint32_t envc,
                             struct pros_elf_load_result *result);
int pros_elf_load(struct pros_process *process,
                  const uint8_t *image,
                  uint64_t size,
                  struct pros_elf_load_result *result);
/* Roll back a validated but not-yet-launched image. */
int pros_elf_unload(struct pros_process *process,
                    struct pros_elf_load_result *result);
/* Consume a one-shot manifest authorization before loading the init image. */
int pros_elf_load_authorized(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    uint16_t expected_purpose,
    struct pros_init_authorization *authorization,
    struct pros_elf_load_result *result);
int pros_elf_load_authorized_with_args(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    uint16_t expected_purpose,
    struct pros_init_authorization *authorization,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    struct pros_elf_load_result *result);
int pros_elf_load_init_authorized(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    struct pros_init_authorization *authorization,
    struct pros_elf_load_result *result);

#endif
