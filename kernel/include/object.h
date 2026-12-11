#ifndef PROSENJIT_OBJECT_H
#define PROSENJIT_OBJECT_H

#include <stdint.h>
#include "../../include/abi/capability.h"

#define PROSENJIT_HANDLE_INVALID 0ULL
#define PROSENJIT_HANDLE_MAX 256u
#define PROSENJIT_HANDLE_VALUE_MASK 0xFFFFFFULL

#define PROS_OBJECT_FLAG_REVOKED 0x0001u
#define PROS_OBJECT_FLAGS_ALL PROS_OBJECT_FLAG_REVOKED

#define PROS_OBJECT_NONE PROSENJIT_OBJECT_NONE
#define PROS_OBJECT_PROCESS PROSENJIT_OBJECT_PROCESS
#define PROS_OBJECT_THREAD PROSENJIT_OBJECT_THREAD
#define PROS_OBJECT_ADDRESS_SPACE PROSENJIT_OBJECT_MEMORY
#define PROS_OBJECT_FILE PROSENJIT_OBJECT_FILE
#define PROS_OBJECT_DEVICE PROSENJIT_OBJECT_DEVICE
#define PROS_OBJECT_SOCKET PROSENJIT_OBJECT_SOCKET
#define PROS_OBJECT_IPC PROSENJIT_OBJECT_IPC
#define PROS_OBJECT_EVENT PROSENJIT_OBJECT_EVENT

struct pros_object;
struct pros_thread;
struct pros_process;
struct pros_wait_registration_link;
struct pros_wait_owner_ops;

typedef void (*pros_object_finalizer_fn)(struct pros_object *object,
                                         void *context);

#define PROS_OBJECT_SUBTYPE_GENERIC 0u
#define PROS_OBJECT_SUBTYPE_LINUX_VFS_DESCRIPTION 1u

struct pros_object {
    uint16_t type;
    uint16_t flags;
    uint16_t subtype;
    uint16_t reserved;
    uint32_t refcount;
    pros_object_finalizer_fn finalizer;
    void *finalizer_context;
};

#define PROS_EVENT_WAITERS_MAX 32u
#define PROS_OBJECT_WAIT_TIMED_OUT 2

/* Event objects provide signal state and a bounded scheduler waiter queue. */
struct pros_event_object {
    struct pros_object object;
    uint8_t manual_reset;
    uint8_t signaled;
    uint8_t reserved[2];
    uint32_t waiter_count;
    struct pros_wait_registration_link *waiters[PROS_EVENT_WAITERS_MAX];
    uint8_t wake_pending[PROS_EVENT_WAITERS_MAX];
};

struct pros_handle_entry {
    struct pros_object *object;
    uint16_t generation;
    uint16_t reserved;
    uint64_t rights;
};

struct pros_handle_table {
    struct pros_handle_entry entries[PROSENJIT_HANDLE_MAX];
};

/*
 * Guest namespaces are deliberately distinct from native capability tokens.
 * Windows HANDLE values are 64-bit generation-tagged opaque tokens; Linux
 * descriptors are small reusable integers whose duplicates share one object.
 */
#define PROS_WIN_HANDLE_MAX 128u
#define PROS_LINUX_FD_MAX 256u
#define PROS_WIN_HANDLE_INVALID 0ULL
#define PROS_LINUX_FD_INVALID (-1)

#define PROS_WIN_ACCESS_READ    0x0001u
#define PROS_WIN_ACCESS_WRITE   0x0002u
#define PROS_WIN_ACCESS_EXECUTE 0x0004u
#define PROS_WIN_ACCESS_ADMIN      0x0008u
/* Process-object-only right authorizing cross-process HANDLE transfer. */
#define PROS_WIN_ACCESS_DUP_HANDLE 0x0010u
#define PROS_WIN_ACCESS_SYNCHRONIZE 0x0020u
#define PROS_WIN_ACCESS_EVENT_MODIFY_STATE 0x0040u
#define PROS_WIN_ACCESS_ALL (PROS_WIN_ACCESS_READ | PROS_WIN_ACCESS_WRITE | \
                             PROS_WIN_ACCESS_EXECUTE | PROS_WIN_ACCESS_ADMIN | \
                             PROS_WIN_ACCESS_DUP_HANDLE | \
                             PROS_WIN_ACCESS_SYNCHRONIZE | \
                             PROS_WIN_ACCESS_EVENT_MODIFY_STATE)

#define PROS_LINUX_FD_CLOEXEC 0x0001u
#define PROS_LINUX_FD_FLAGS_ALL PROS_LINUX_FD_CLOEXEC

struct pros_win_handle_entry {
    struct pros_object *object;
    uint64_t native_rights;
    uint32_t access;
    uint32_t generation;
    uint8_t inheritable;
    uint8_t reserved[3];
};

struct pros_win_handle_table {
    struct pros_win_handle_entry entries[PROS_WIN_HANDLE_MAX];
};

#define PROS_LINUX_FD_ENTRY_EMPTY 0u
#define PROS_LINUX_FD_ENTRY_OPEN 1u
#define PROS_LINUX_FD_ENTRY_CLOSING 2u
#define PROS_LINUX_FD_ENTRY_RESERVED 3u

struct pros_linux_fd_entry {
    struct pros_object *open_description;
    uint64_t native_rights;
    uint32_t descriptor_flags;
    uint8_t state;
    uint8_t reserved[3];
};

struct pros_vfs_mount;

struct pros_linux_fd_table {
    struct pros_linux_fd_entry entries[PROS_LINUX_FD_MAX];
};

void pros_win_handle_table_init(struct pros_win_handle_table *table);
uint64_t pros_win_handle_install(struct pros_win_handle_table *table,
                                 struct pros_object *object,
                                 uint32_t access, uint64_t native_rights,
                                 uint8_t inheritable);
int pros_win_handle_acquire(struct pros_win_handle_table *table,
                            uint64_t handle, uint32_t required_access,
                            uint16_t expected_type,
                            struct pros_object **object_out,
                            uint64_t *native_rights_out);
uint64_t pros_win_handle_duplicate(struct pros_win_handle_table *table,
                                   uint64_t source, uint32_t access,
                                   uint8_t inheritable);
/* Cross-process duplicate; requires TRANSFER on the source handle. */
uint64_t pros_win_handle_transfer(struct pros_win_handle_table *source_table,
                                  struct pros_win_handle_table *target_table,
                                  uint64_t source, uint32_t access,
                                  uint8_t inheritable, uint8_t close_source);
int pros_win_handle_close(struct pros_win_handle_table *table,
                          uint64_t handle);
int pros_win_handle_table_can_close_all(
    const struct pros_win_handle_table *table);
int pros_win_handle_table_close_all(struct pros_win_handle_table *table);
int pros_win_handle_table_inherit(struct pros_win_handle_table *source,
                                  struct pros_win_handle_table *target);
int pros_win_handle_table_empty(const struct pros_win_handle_table *table);

void pros_linux_fd_table_init(struct pros_linux_fd_table *table);
int32_t pros_linux_fd_open(struct pros_linux_fd_table *table,
                           struct pros_vfs_mount *mount, const char *path,
                           uint32_t open_flags, uint32_t descriptor_flags,
                           int32_t minimum_fd);
int32_t pros_linux_fd_install(struct pros_linux_fd_table *table,
                              struct pros_object *open_description,
                              uint64_t native_rights,
                              uint32_t descriptor_flags,
                              int32_t minimum_fd);
int pros_linux_fd_acquire(struct pros_linux_fd_table *table, int32_t fd,
                          uint16_t expected_type,
                          struct pros_object **object_out,
                          uint64_t *native_rights_out,
                          uint32_t *descriptor_flags_out);
struct pros_linux_vfs_description;
int pros_linux_fd_acquire_vfs(
    struct pros_linux_fd_table *table, int32_t fd, uint64_t required_rights,
    struct pros_linux_vfs_description **description_out,
    uint64_t *native_rights_out, uint32_t *descriptor_flags_out);
int32_t pros_linux_fd_dup(struct pros_linux_fd_table *table, int32_t old_fd,
                          int32_t minimum_fd);
int32_t pros_linux_fd_dup2(struct pros_linux_fd_table *table, int32_t old_fd,
                           int32_t new_fd);
int pros_linux_fd_close(struct pros_linux_fd_table *table, int32_t fd);
int pros_linux_fd_close_on_exec(struct pros_linux_fd_table *table);
int pros_linux_fd_table_can_close_all(
    const struct pros_linux_fd_table *table);
int pros_linux_fd_table_close_all(struct pros_linux_fd_table *table);
int pros_linux_fd_table_inherit(struct pros_linux_fd_table *source,
                                struct pros_linux_fd_table *target);
int pros_linux_fd_table_empty(const struct pros_linux_fd_table *table);

void object_init(struct pros_object *object, uint16_t type);
int object_selftest(void);
int object_retain(struct pros_object *object);
/* Trusted owner-lock path: caller must already hold object_handle_lock. */
int object_retain_locked(struct pros_object *object);
/* Owner-lock path; refuses to drop the final object reference. */
int object_release_locked_nonfinalizing(struct pros_object *object);
/* Finalization payload may be dispatched after an owner-specific lock drops. */
struct pros_object_finalize_event {
    struct pros_object *object;
    pros_object_finalizer_fn callback;
    void *context;
};
/* Install once before publication; callback runs after the final ref drops. */
int object_set_finalizer(struct pros_object *object,
                         pros_object_finalizer_fn finalizer,
                         void *context);
int object_release(struct pros_object *object);
int object_release_owner_deferred(
    struct pros_object *object,
    struct pros_object_finalize_event *event);
void object_finalize_dispatch(
    const struct pros_object_finalize_event *event);
int object_release_owner(struct pros_object *object);
int object_revoke_all(struct pros_object *object);
/* EVENT state plus a bounded single-object scheduler waiter queue. */
int object_event_init(struct pros_event_object *event, int manual_reset,
                      int initially_signaled);
/* Typed owner operations for coordinated WaitAny/WaitAll registrations. */
const struct pros_wait_owner_ops *object_event_coordinated_wait_ops(void);
const struct pros_wait_owner_ops *object_process_coordinated_wait_ops(void);
int object_process_notify_waiters(struct pros_process *process);
const struct pros_wait_owner_ops *object_thread_coordinated_wait_ops(void);
int object_thread_notify_waiters(struct pros_thread *thread);
int object_wait_retry_pending_notifications(void);
uint32_t object_wait_pending_notifications(void);
/* Shared SMP-safe owner lock used by coordinated EVENT/PROCESS/THREAD waits. */
int object_wait_owner_lock(void *owner, uint64_t *token);
void object_wait_owner_unlock(void *owner, uint64_t token);
/*
 * Shared atomic WaitAll transaction. Caller must hold the common object-owner
 * lock used by every link's lock_owner/unlock_owner pair.
 */
int object_coordinated_wait_all_claim_locked(
    struct pros_wait_registration_link *claim_link);

int object_event_set(struct pros_event_object *event);
/* Returns 1 if acquired immediately, 0 if the current thread was blocked. */
int object_event_wait_block(struct pros_event_object *event);
/* Returns 2 for timeout; finite deadline is an absolute monotonic PIT tick. */
int object_event_wait_block_until(struct pros_event_object *event,
                                  uint64_t deadline_tick);
/* Returns 0 blocked, 1 signaled, 2 timed out; winner index is zero-based. */
int object_wait_set_block_internal(struct pros_object *const *objects, uint32_t count,
                                   uint32_t wait_mode, int has_deadline,
                                   uint64_t deadline_tick, uint32_t *winner_index_out);
int object_event_wait_any_block(
    struct pros_event_object *const *events, uint32_t count,
    uint32_t *winner_index_out);
int object_event_wait_any_block_until(
    struct pros_event_object *const *events, uint32_t count,
    uint64_t deadline_tick, uint32_t *winner_index_out);
/* Returns 0 blocked, 1 when every event was acquired, 2 timed out. */
int object_event_wait_all_block(
    struct pros_event_object *const *events, uint32_t count);
int object_event_wait_all_block_until(
    struct pros_event_object *const *events, uint32_t count,
    uint64_t deadline_tick);
int object_event_reset(struct pros_event_object *event);
/* Returns 1 when acquired, 0 when unsignaled, and -1 for invalid/revoked. */
int object_event_try_acquire(struct pros_event_object *event);
int object_event_is_signaled(struct pros_event_object *event);
uint32_t object_event_debug_notify_error(void);

void handle_table_init(struct pros_handle_table *table);
uint64_t handle_alloc(struct pros_handle_table *table,
                      struct pros_object *object,
                      uint64_t rights);
int handle_check(const struct pros_handle_table *table,
                 uint64_t handle,
                 uint64_t required_rights,
                 uint16_t expected_type);
int handle_close(struct pros_handle_table *table, uint64_t handle);
int handle_table_can_close_all(const struct pros_handle_table *table);
int handle_table_close_all(struct pros_handle_table *table);
uint64_t handle_duplicate(struct pros_handle_table *table,
                          uint64_t source_handle,
                          uint64_t requested_rights);
uint64_t handle_transfer_copy(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights);
uint64_t handle_transfer_move(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights);

#endif
