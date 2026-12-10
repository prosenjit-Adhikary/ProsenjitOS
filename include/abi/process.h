#ifndef PROSENJIT_ABI_PROCESS_H
#define PROSENJIT_ABI_PROCESS_H

#include <stdint.h>

/*
 * Versioned, pointer-free request blob for PROSENJIT_SYS_PROCESS_SPAWN.
 * Offsets are byte offsets from the beginning of this structure. All strings
 * are copied into kernel-owned memory before VFS lookup or process creation.
 */
#define PROSENJIT_PROCESS_SPAWN_ABI_VERSION 1u
#define PROSENJIT_PROCESS_SPAWN_MAX_ARGS 64u
#define PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES 4096u
#define PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES 9216u

struct prosenjit_process_spawn_request_v1 {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t argc;
    uint32_t envc;
    uint32_t path_offset;
    uint32_t argv_offsets[PROSENJIT_PROCESS_SPAWN_MAX_ARGS];
    uint32_t envp_offsets[PROSENJIT_PROCESS_SPAWN_MAX_ARGS];
    uint32_t reserved[4];
};

_Static_assert(sizeof(struct prosenjit_process_spawn_request_v1) == 548u,
               "process spawn request v1 ABI size changed");

#endif
