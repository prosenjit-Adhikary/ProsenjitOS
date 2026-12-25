#ifndef PROSENJIT_USER_DML_NATIVE_ABI_H
#define PROSENJIT_USER_DML_NATIVE_ABI_H

#include "../../include/abi/syscall.h"
#include "../../include/abi/process.h"

/* DML uses aliases only; syscall numbers and process request layouts are
 * owned by the shared kernel/userspace ABI headers. */
#define PROS_DML_SYS_PROCESS_WAIT PROSENJIT_SYS_PROCESS_WAIT
#define PROS_DML_SYS_PROCESS_SPAWN PROSENJIT_SYS_PROCESS_SPAWN
#define PROS_DML_SYS_PROCESS_SPAWN_CLEANUP_RETRY \
    PROSENJIT_SYS_PROCESS_SPAWN_CLEANUP_RETRY
#define PROS_DML_SYS_PROCESS_TERMINATE PROSENJIT_SYS_PROCESS_TERMINATE
#define PROS_DML_SYS_IPC_CREATE PROSENJIT_SYS_IPC_CREATE
#define PROS_DML_SYS_IPC_RECEIVE PROSENJIT_SYS_IPC_RECEIVE
#define PROS_DML_SYS_IPC_RECEIVE_TIMEOUT PROSENJIT_SYS_IPC_RECEIVE_TIMEOUT
#define PROS_DML_SYS_IPC_TRY_RECEIVE PROSENJIT_SYS_IPC_TRY_RECEIVE
#define PROS_DML_SYS_SCHED_YIELD PROSENJIT_SYS_SCHED_YIELD
#define PROS_DML_SYS_CLOCK_MONOTONIC PROSENJIT_SYS_CLOCK_MONOTONIC
#define PROS_DML_SYS_IPC_SEND PROSENJIT_SYS_IPC_SEND
#define PROS_DML_SYS_HANDLE_CLOSE PROSENJIT_SYS_HANDLE_CLOSE
#define PROS_DML_PROCESS_SPAWN_ABI_VERSION \
    PROSENJIT_PROCESS_SPAWN_ABI_VERSION
#define PROS_DML_PROCESS_SPAWN_ABI_VERSION_V2 \
    PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2
#define PROS_DML_PROCESS_SPAWN_MAX_REQUEST_BYTES \
    PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES
#define PROS_DML_SYSCALL_EAGAIN PROSENJIT_SYSCALL_EAGAIN
#define PROS_DML_SYSCALL_INTERNAL_BLOCK PROSENJIT_SYSCALL_INTERNAL_BLOCK

typedef struct prosenjit_process_spawn_request_v1
    pros_dml_process_spawn_request_v1;
typedef struct prosenjit_process_spawn_request_v2
    pros_dml_process_spawn_request_v2;

_Static_assert(sizeof(pros_dml_process_spawn_request_v1) == 548u,
               "DML process spawn v1 must match shared ABI");
_Static_assert(sizeof(pros_dml_process_spawn_request_v2) == 576u,
               "DML process spawn v2 must match shared ABI");

#endif
