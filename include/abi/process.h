#ifndef PROSENJIT_ABI_PROCESS_H
#define PROSENJIT_ABI_PROCESS_H

#include <stdint.h>

/* CPU exception exit codes returned by PROCESS_WAIT. */
#define PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION_BASE (-0x4000)
#define PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION(vector) \
    ((int32_t)(PROSENJIT_PROCESS_EXIT_CPU_EXCEPTION_BASE - (int32_t)(vector)))

/* Pointer-free spawn blob: every offset is relative to the start of the blob. */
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

/* v2 transfers two parent-owned directional IPC handles to the child. */
#define PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2 2u
struct prosenjit_process_spawn_request_v2 {
    struct prosenjit_process_spawn_request_v1 v1;
    uint32_t reserved_alignment;
    uint64_t control_to_child_handle;
    uint64_t control_from_child_handle;
    uint32_t reserved_v2[2];
};
_Static_assert(sizeof(struct prosenjit_process_spawn_request_v2) == 576u,
               "process spawn request v2 ABI size changed");

#endif
