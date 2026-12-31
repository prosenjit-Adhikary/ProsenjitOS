#ifndef PROSENJIT_ABI_PROCESS_H
#define PROSENJIT_ABI_PROCESS_H

#include <stdint.h>

/*
 * Pointer-free native spawn request. All offsets are byte offsets from the
 * beginning of this copied request; user virtual addresses never enter kernel
 * process/ELF/VFS interfaces.
 */
#define PROSENJIT_PROCESS_SPAWN_VERSION 1u
#define PROSENJIT_PROCESS_SPAWN_REQUEST_MAX 16384u
#define PROSENJIT_PROCESS_SPAWN_MAX_ARGS 64u
#define PROSENJIT_PROCESS_SPAWN_MAX_ENVS 64u
#define PROSENJIT_PROCESS_SPAWN_MAX_STRING 4096u

struct __attribute__((packed)) pros_process_spawn_request_v1 {
    uint32_t size;
    uint32_t version;
    uint32_t image_path_offset;
    uint32_t image_path_length;
    uint32_t manifest_path_offset;
    uint32_t manifest_path_length;
    uint32_t argc;
    uint32_t argv_offsets_offset;
    uint32_t envc;
    uint32_t envp_offsets_offset;
    uint32_t flags;
    uint32_t reserved;
};

_Static_assert(sizeof(struct pros_process_spawn_request_v1) == 48u,
               "native process spawn request ABI changed");

#endif
