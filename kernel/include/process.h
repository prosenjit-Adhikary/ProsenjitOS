#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include <stdatomic.h>
#include "object.h"
#include "address_space.h"

struct pros_vfs_mount;
struct pros_vfs_vnode;
struct pros_vfs_file;

/* RETRYABLE keeps process admission closed after a bounded CPU-quiescence timeout. */
enum pros_process_reap_state {
    PROS_PROCESS_REAP_IDLE = 0,
    PROS_PROCESS_REAP_ACTIVE = 1,
    PROS_PROCESS_REAP_RETRYABLE = 2,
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
    int32_t exit_code;
    uint64_t capability_policy;
    uint64_t syscall_policy;
    _Atomic uint8_t quarantined;
    uint8_t quarantine_previous_state;
    /* Atomic one-shot native execution lifecycle; EMPTY is zero-init. */
    _Atomic uint8_t exec_state;
    /* Non-visible while a new child is being fully constructed and admitted. */
    _Atomic uint8_t spawn_staged;
    _Atomic uint8_t exit_work_queued;
    uint8_t security_reserved[3];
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
    /* Exclusive direct-child waiter; protected by process_registry_lock. */
    struct pros_thread *waiter_thread;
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
#define PROS_PROCESS_WAIT_BLOCKED 1
int process_wait_block_current(struct pros_process *parent, uint64_t pid,
                               struct pros_thread *thread,
                               int32_t *exit_code, uint8_t *blocked_out);
void process_cancel_child_wait(struct pros_thread *thread);
int process_spawn_path(struct pros_process *parent,
                       const char *image_path,
                       const char *manifest_path,
                       const char *const *argv, uint32_t argc,
                       const char *const *envp, uint32_t envc,
                       uint64_t *pid_out, uint64_t *cleanup_token_out);
int process_spawn_cleanup_retry(struct pros_process *parent, uint64_t token);
int process_terminate_child(struct pros_process *parent,
                            uint64_t pid, int32_t exit_code);
int process_loader_worker_init(void);
int process_request_user_exit(struct pros_process *process, int32_t exit_code);
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code);

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level);
/* Attach the currently published native root to an active process. */
int process_attach_published_root(struct pros_process *process);
/* Return owned root/cwd vnode references; caller must put both exactly once. */
/* Change cwd using the current process identity and its root-bounded VFS view. */
int process_chdir(struct pros_process *process, const char *path);
/* Open a directory in the current process root/cwd; caller owns dir storage. */
struct pros_vfs_dir;
int process_dir_open(struct pros_process *process, const char *path,
                     struct pros_vfs_dir *dir);
/* Open an existing file in the current process root/cwd; caller owns file storage. */
int process_file_open(struct pros_process *process, const char *path,
                      uint32_t flags, struct pros_vfs_file *file);
int process_mkdir(struct pros_process *process, const char *path);
int process_unlink(struct pros_process *process, const char *path);
int process_rmdir(struct pros_process *process, const char *path);
int process_vfs_context_acquire(struct pros_process *process,
                                struct pros_vfs_mount **mount_out,
                                struct pros_vfs_vnode **root_out,
                                struct pros_vfs_vnode **cwd_out);
int process_set_state(struct pros_process *process, uint32_t state);
uint32_t process_state(const struct pros_process *process);
uint64_t process_allowed_capabilities(const struct pros_process *process);
uint64_t process_allowed_syscalls(const struct pros_process *process);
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
struct pros_process *process_current(void);
/* Pins the current process across a syscall or other multi-step operation. */
struct pros_process *process_current_retain(void);
/* Two-phase process-thread attachment; begin pins, commit lock gates publication. */
/* Serialized native execution lifecycle transitions. */
int process_exec_load_begin(struct pros_process *process);
int process_exec_load_finish(struct pros_process *process, int success);
int process_exec_load_poison(struct pros_process *process);
int process_exec_unload_begin(struct pros_process *process);
int process_exec_unload_finish(struct pros_process *process, int success);
int process_exec_poison(struct pros_process *process);
int process_exec_user_claim(struct pros_process *process);
int process_exec_user_finish(struct pros_process *process);
uint8_t process_exec_state(const struct pros_process *process);

int process_thread_attach_begin(struct pros_process *process);
int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out);
/* Restricted admission path for the single first CPL3 thread. */
int process_thread_attach_begin_user(struct pros_process *process);
int process_thread_attach_lock_user(struct pros_process *process,
                                    uint64_t *irq_flags_out);
void process_thread_attach_unlock(uint64_t irq_flags);

#if defined(PROS_PROCESS_TEST_HOOKS)
void process_test_exit_worker_enable(void);
int process_test_exit_queue_push(struct pros_process *process, int32_t exit_code);
int process_test_exit_queue_pop(struct pros_process **process_out,
                                int32_t *exit_code_out);
uint64_t process_test_registry_lock(void);
void process_test_registry_unlock(uint64_t irq_flags);
uint32_t process_test_registry_lock_waiters(void);
int process_test_reap_claim(struct pros_process *parent,
                            struct pros_process *child);
void process_test_reap_unclaim(struct pros_process *child);
/* Inject one pre-unlink failure after process resources have been released. */
void process_test_fail_next_unregister(void);
/* Add/remove a host-only remote CPU-current slot with a strong object pin. */
int process_test_set_remote_current(uint32_t slot,
                                    struct pros_process *process);
#endif

int process_selftest(void);

#endif
