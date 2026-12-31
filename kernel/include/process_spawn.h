#ifndef PROSENJIT_PROCESS_SPAWN_H
#define PROSENJIT_PROCESS_SPAWN_H

#include <stdint.h>

struct pros_process;

enum pros_process_spawn_result {
    PROS_PROCESS_SPAWN_OK = 0,
    PROS_PROCESS_SPAWN_EINVAL = -1,
    PROS_PROCESS_SPAWN_EPERM = -2,
    PROS_PROCESS_SPAWN_ENOMEM = -3,
    PROS_PROCESS_SPAWN_ENOENT = -4,
    PROS_PROCESS_SPAWN_ESECURITY = -5,
    PROS_PROCESS_SPAWN_EFORMAT = -6,
    PROS_PROCESS_SPAWN_EBUSY = -7,
    PROS_PROCESS_SPAWN_EIO = -8,
    PROS_PROCESS_SPAWN_E2BIG = -9,
    PROS_PROCESS_SPAWN_ECLEANUP = -10
};

/*
 * blob is already copied from the caller's address space and has passed the
 * ABI size bound. On success pid_out is a live direct child; cleanup_token_out
 * is zero. If rollback cannot finish, pid_out is zero and a one-shot token is
 * returned so the same parent can retry cleanup without losing the child slot.
 */
int pros_process_spawn_user_blob(
    struct pros_process *parent,
    const uint8_t *blob,
    uint32_t blob_bytes,
    uint64_t *pid_out,
    uint64_t *cleanup_token_out);

/* Retry only the rollback belonging to the calling parent and opaque token. */
int pros_process_spawn_cleanup_retry(
    struct pros_process *parent,
    uint64_t cleanup_token);

/* Called after PROCESS_WAIT has successfully reaped a spawned child. */
void pros_process_spawn_note_reaped(struct pros_process *parent,
                                    uint64_t child_pid);

#endif
