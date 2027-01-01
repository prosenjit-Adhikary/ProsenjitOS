#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include <stdatomic.h>
#include "object.h"
#include "address_space.h"

#define PROS_INIT_SUPERVISOR_PID 0x1A170000ULL

struct pros_vfs_mount;
struct pros_vfs_vnode;

/* RETRYABLE keeps process admission closed after a bounded CPU-quiescence timeout. */
enum pros_process_reap_state {
    PROS_PROCESS_REAP_IDLE = 0,
    PROS_PROCESS_REAP_ACTIVE = 1,
    PROS_PROCESS_REAP_RETRYABLE = 2,
};

/* Monotonic per-resource completion record for retryable process teardown. */
enum pros_process_resource_cleanup {
    PROS_PROCESS_RESOURCE_HANDLES_RELEASED = 1u << 0,
    PROS_PROCESS_RESOURCE_CWD_RELEASED = 1u << 1,
    PROS_PROCESS_RESOURCE_ROOT_RELEASED = 1u << 2,
    PROS_PROCESS_RESOURCE_MOUNT_RELEASED = 1u << 3,
    PROS_PROCESS_RESOURCE_ADDRESS_SPACE_RELEASED = 1u << 4,
    PROS_PROCESS_RESOURCE_ALL_RELEASED = (1u << 5) - 1u,
};

enum pros_exec_state {
    PROS_EXEC_EMPTY = 0,
    PROS_EXEC_LOADING = 1,
    PROS_EXEC_AUTHORIZED = 2,
    PROS_EXEC_PUBLISHING = 3,
    PROS_EXEC_SPENT = 4,
    PROS_EXEC_UNLOADING = 5,
    PROS_EXEC_POISONED = 6,
};

enum pros_process_state {
    PROS_PROCESS_NEW = 0,
    PROS_PROCESS_READY = 1,
    PROS_PROCESS_RUNNING = 2,
    PROS_PROCESS_BLOCKED = 3,
    PROS_PROCESS_ZOMBIE = 4,
    PROS_PROCESS_DEAD = 5,
};

enum pros_security_level {
    PROS_SECURITY_LIMITED = 1,
    PROS_SECURITY_SUPER = 2,
};

struct pros_process {
    struct pros_object object;
    uint64_t pid;
    uint64_t parent_pid;
    uint32_t security_level;
    /* Kernel-assigned filesystem identity; never supplied by user callers. */
    uint32_t uid;
    uint32_t gid;
    /* Separate trusted filesystem identity; never derived from a user argument. */
    uint32_t fs_uid;
    uint32_t fs_gid;
    uint8_t fs_identity_valid;
    uint8_t fs_identity_reserved[3];
    _Atomic uint32_t state;
    _Atomic uint32_t reaping;
    /* Serializes process-owned kernel-thread stack reclamation. */
    _Atomic uint32_t thread_reap_claim;
    /* Durable owner-progress bits; never cleared before process storage reuse. */
    _Atomic uint32_t resource_cleanup_state;
    int32_t exit_code;
    uint64_t capability_policy;
    uint64_t syscall_policy;
    _Atomic uint8_t quarantined;
    uint8_t quarantine_previous_state;
    /* Single atomic execution lifecycle state; EMPTY is the zero-init state. */
    _Atomic uint8_t exec_state;
    _Atomic uint8_t execution_authority_valid;
    uint8_t security_reserved[4];
    /* Root artifact delegation ceilings are distinct from rights held by init. */
    uint64_t delegable_capability_policy;
    uint64_t delegable_syscall_policy;
    /* Process-owned VFS context; root/cwd vnode refs pin the mount lifetime. */
    struct pros_vfs_mount *root_mount;
    struct pros_vfs_vnode *root_vnode;
    struct pros_vfs_vnode *cwd_vnode;
    struct pros_address_space address_space;
    uint64_t user_entry;
    uint64_t user_stack_top;
    struct pros_handle_table handles;
    struct pros_process *parent;
    struct pros_process *next;
};

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level);
int process_manager_init(void);
struct pros_process *process_lookup(uint64_t pid);
/* Returned process owns one object reference; caller must object_release(). */
struct pros_process *process_lookup_retain(uint64_t pid);
/* Retain an exact registered process for a one-shot init authorization. */
int process_authorization_retain(struct pros_process *process);
int process_register(struct pros_process *process);
int process_unregister(struct pros_process *process);
int process_exit(struct pros_process *process, int32_t exit_code);
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code);
/* Exclusive admission gate for thread-stack cleanup; release restores prior reap state. */
int process_thread_reap_begin(struct pros_process *process,
                              uint32_t *previous_reap_state);
void process_thread_reap_end(struct pros_process *process,
                             uint32_t previous_reap_state);
#if defined(PROSENJIT_TEST_BOOT)
void process_test_fail_next_root_vnode_put(void);
#endif
#if defined(PROS_PROCESS_TEST_HOOKS)
void process_test_fail_next_unregister_after_release(void);
/* Run the owner cleanup ledger for an unparented test fixture. */
int process_test_release_resources(struct pros_process *process);
#endif

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level);
/* Hidden NEW construction; commit requires a prepared first thread. */
int process_create_staged(struct pros_process *parent,
                          struct pros_process *child,
                          uint64_t pid,
                          uint32_t security_level);
int process_commit_staged(struct pros_process *child);
int process_abort_staged(struct pros_process *child);
/* Attach the currently published native root to an active process. */
int process_attach_published_root(struct pros_process *process);
/* Return owned root/cwd vnode references; caller must put both exactly once. */
/* Change cwd using the current process identity and its root-bounded VFS view. */
int process_chdir(struct pros_process *process, const char *path);
int process_vfs_context_acquire(struct pros_process *process,
                                struct pros_vfs_mount **mount_out,
                                struct pros_vfs_vnode **root_out,
                                struct pros_vfs_vnode **cwd_out);
int process_set_state(struct pros_process *process, uint32_t state);
/* Atomic quarantine transition serialized with process execution admission. */
int process_set_quarantined(struct pros_process *process, int quarantined);
uint32_t process_state(const struct pros_process *process);
uint64_t process_allowed_capabilities(const struct pros_process *process);
uint64_t process_allowed_syscalls(const struct pros_process *process);
uint64_t process_allowed_delegable_capabilities(const struct pros_process *process);
uint64_t process_allowed_delegable_syscalls(const struct pros_process *process);
/* One-shot kernel policy application for the root /init process only. */
int process_set_execution_authority(struct pros_process *process,
                                    uint64_t held_capabilities,
                                    uint64_t delegable_capabilities,
                                    uint64_t held_syscalls,
                                    uint64_t delegable_syscalls);
int process_set_syscall_policy(struct pros_process *process, uint64_t policy);
int process_apply_syscall_policy(struct pros_process *actor,
                                 struct pros_process *target,
                                 uint64_t policy);

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out);
int process_check_handle(const struct pros_process *process,
                         uint64_t handle,
                         uint64_t required_rights,
                         uint16_t expected_type);
/* Atomically validates a handle and returns one retained object reference. */
int process_acquire_handle(const struct pros_process *process,
                           uint64_t handle,
                           uint64_t required_rights,
                           uint16_t expected_type,
                           struct pros_object **object_out);
int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out);
int process_close_handle(struct pros_process *process, uint64_t handle);
uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights);
uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights);
uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights);
void process_set_current(struct pros_process *process);
/* Hold process admission while publishing a CPU-local current thread. */
int process_thread_publish_begin(const struct pros_process *process, uint64_t *flags_out);
void process_thread_publish_end(uint64_t flags);
/* Serialized execution lifecycle claims; no registry lock is held on return. */
int process_exec_load_begin(struct pros_process *process);
int process_exec_load_finish(struct pros_process *process, int success);
/* Fail closed when a load rollback cannot prove complete cleanup. */
int process_exec_load_poison(struct pros_process *process);
/* Permanently quarantine a live process after any uncertain execution cleanup. */
int process_exec_poison(struct pros_process *process);
int process_exec_unload_begin(struct pros_process *process);
int process_exec_unload_finish(struct pros_process *process, int success);
int process_exec_user_claim(struct pros_process *process);
int process_exec_user_finish(struct pros_process *process);
uint8_t process_exec_state(const struct pros_process *process);
#if defined(PROSENJIT_TEST_BOOT)
/* Deterministic AP/BSP barriers for the real N-18 execution races. */
void kernel_exec_race_after_user_claim(struct pros_process *process);
void kernel_exec_race_after_unload_claim(struct pros_process *process);
void kernel_exec_race_after_exit_claim(struct pros_process *process);
#endif
struct pros_process *process_current(void);
/* Pins the current process across a syscall or other multi-step operation. */
struct pros_process *process_current_retain(void);
/* Two-phase process-thread attachment; begin pins, commit lock gates publication. */
int process_thread_attach_begin(struct pros_process *process);
int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out);
/* Only thread_init_user may attach while the one-shot state is PUBLISHING. */
int process_thread_attach_begin_user(struct pros_process *process);
int process_thread_attach_lock_user(struct pros_process *process,
                                    uint64_t *irq_flags_out);
void process_thread_attach_unlock(uint64_t irq_flags);

#if defined(PROS_PROCESS_TEST_HOOKS)
uint64_t process_test_registry_lock(void);
void process_test_registry_unlock(uint64_t irq_flags);
uint32_t process_test_registry_lock_waiters(void);
int process_test_reap_claim(struct pros_process *parent,
                            struct pros_process *child);
void process_test_reap_unclaim(struct pros_process *child);
/* Add/remove a host-only remote CPU-current slot with a strong object pin. */
int process_test_set_remote_current(uint32_t slot,
                                    struct pros_process *process);
#endif

int process_selftest(void);

#endif
