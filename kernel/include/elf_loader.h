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
/* Internal loader-stage diagnostics surfaced by the spawn failure code. */
#define PROS_ELF_EMAP -9
#define PROS_ELF_ESTACKMAP -10
#define PROS_ELF_ESTACK -11
#define PROS_ELF_EMAP_PHYS -12
#define PROS_ELF_EMAP_ALIAS -13
#define PROS_ELF_EMAP_PT -14
#define PROS_ELF_EMAP_SPACE -15
#define PROS_ELF_EMAP_VA -16
#define PROS_ELF_EMAP_FLAGS -17

struct pros_elf_load_result {
    uint64_t entry;
    uint64_t image_start;
    uint64_t image_end;
    uint64_t stack_top;
    uint64_t mapped_pages;
};

int pros_elf_validate(const uint8_t *image, uint64_t size);
int pros_elf_selftest(void);
/* One-shot user-stack page allocation failure hook for spawn rollback tests. */
void pros_elf_test_fail_stack_allocation_once(void);
void pros_elf_test_fail_after_first_image_page_once(void);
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

#endif
