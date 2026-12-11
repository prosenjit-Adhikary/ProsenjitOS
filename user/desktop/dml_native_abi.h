#ifndef PROSENJIT_USER_DML_NATIVE_ABI_H
#define PROSENJIT_USER_DML_NATIVE_ABI_H

#include "../../include/abi/syscall.h"

/*
 * PR stacking note:
 * The canonical process ABI is introduced by the Phase-1 native process
 * syscall PRs. While this DML branch is based on the desktop-runtime PR, use
 * this compile-only compatibility declaration. Once include/abi/process.h
 * is present, the canonical shared ABI is used automatically and these
 * fallback declarations disappear.
 */
#if defined(__has_include)
# if __has_include("../../include/abi/process.h")
#  include "../../include/abi/process.h"
#  define PROS_DML_HAS_CANONICAL_PROCESS_ABI 1
# endif
#endif

#define PROS_DML_SYS_PROCESS_WAIT 16u
#define PROS_DML_SYS_PROCESS_SPAWN 17u
#define PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY 18u
#define PROS_DML_SYS_PROCESS_TERMINATE 19u
#define PROS_DML_SYS_IPC_CREATE 20u
#define PROS_DML_SYS_IPC_TRY_RECEIVE 21u
#define PROS_DML_SYS_SCHED_YIELD 22u
#define PROS_DML_SYS_IPC_SEND 5u
#define PROS_DML_SYS_HANDLE_CLOSE 3u
#define PROS_DML_PROCESS_SPAWN_ABI_VERSION_V2 2u
#define PROS_DML_SYSCALL_EAGAIN 0xFFFFFFFFFFFFFFF5ULL
#ifdef PROS_DML_HAS_CANONICAL_PROCESS_ABI
typedef struct prosenjit_process_spawn_request_v1
    pros_dml_process_spawn_request_v1;
typedef struct {
    pros_dml_process_spawn_request_v1 v1;
    uint32_t reserved_alignment;
    uint64_t control_to_child_handle;
    uint64_t control_from_child_handle;
    uint32_t reserved_v2[2];
} pros_dml_process_spawn_request_v2;
#define PROS_DML_PROCESS_SPAWN_ABI_VERSION PROSENJIT_PROCESS_SPAWN_ABI_VERSION
#define PROS_DML_PROCESS_SPAWN_MAX_REQUEST_BYTES PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES
_Static_assert(PROSENJIT_SYS_PROCESS_WAIT == PROS_DML_SYS_PROCESS_WAIT,
               "DML wait syscall number differs from canonical ABI");
_Static_assert(PROSENJIT_SYS_PROCESS_SPAWN == PROS_DML_SYS_PROCESS_SPAWN,
               "DML spawn syscall number differs from canonical ABI");
_Static_assert(PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY ==
               PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY,
               "DML cleanup syscall number differs from canonical ABI");
_Static_assert(PROSENJIT_SYS_PROCESS_TERMINATE ==
               PROS_DML_SYS_PROCESS_TERMINATE,
               "DML terminate syscall number differs from canonical ABI");
#else
#define PROS_DML_PROCESS_SPAWN_ABI_VERSION 1u
#define PROS_DML_PROCESS_SPAWN_MAX_REQUEST_BYTES 9216u
#define PROS_DML_PROCESS_SPAWN_MAX_ARGS 64u
struct pros_dml_process_spawn_request_v1 {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t argc;
    uint32_t envc;
    uint32_t path_offset;
    uint32_t argv_offsets[PROS_DML_PROCESS_SPAWN_MAX_ARGS];
    uint32_t envp_offsets[PROS_DML_PROCESS_SPAWN_MAX_ARGS];
    uint32_t reserved[4];
};
typedef struct pros_dml_process_spawn_request_v1
    pros_dml_process_spawn_request_v1;
typedef struct {
    pros_dml_process_spawn_request_v1 v1;
    uint32_t reserved_alignment;
    uint64_t control_to_child_handle;
    uint64_t control_from_child_handle;
    uint32_t reserved_v2[2];
} pros_dml_process_spawn_request_v2;
_Static_assert(sizeof(pros_dml_process_spawn_request_v1) == 548u,
               "DML spawn request compatibility layout changed");
#endif

_Static_assert(sizeof(pros_dml_process_spawn_request_v2) == 576u,
               "DML spawn request v2 layout changed");

#endif
