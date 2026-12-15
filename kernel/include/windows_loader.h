#ifndef PROSENJIT_WINDOWS_LOADER_H
#define PROSENJIT_WINDOWS_LOADER_H

#include <stdint.h>
#include "process.h"
#include "../../include/abi/windows_pe.h"

#define PROS_WIN_LOADER_OK 0
#define PROS_WIN_LOADER_EINVAL -1
#define PROS_WIN_LOADER_EFORMAT -2
#define PROS_WIN_LOADER_ENOMEM -3
#define PROS_WIN_LOADER_ECONFLICT -4
#define PROS_WIN_LOADER_EMAP -5
#define PROS_WIN_LOADER_EUNSUPPORTED -6

struct pros_win_load_result {
    uint64_t image_base;
    uint64_t entry;
    uint64_t image_size;
    uint64_t mapped_pages;
};

/*
 * Map a validated AMD64 PE32+ image into an unpublished NEW process.
 * The caller owns process rollback and must discard the process on failure.
 * This stage maps the image only; imports, DLLs, PEB/parameters and the
 * initial Windows user frame are prepared by later startup stages.
 */
int pros_windows_pe_load_image(struct pros_process *process,
                               const uint8_t *file, uint64_t file_size,
                               struct pros_win_load_result *result);

#endif
