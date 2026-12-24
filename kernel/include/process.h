#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include "object.h"
#include "address_space.h"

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

struct pros_thread;
struct pros_vfs_mount;
struct pros_file_admission_record;

enum pros_process_spawn_test_failpoint {
    PROS_PROCESS_SPAWN_FAIL_NONE = 0,
    PROS_PROCESS_SPAWN_FAIL_AFTER_INIT = 1,
    PROS_PROCESS_SPAWN_FAIL_AFTER_ADMISSION = 2,
    PROS_PROCESS_SPAWN_FAIL_AFTER_ELF_LOAD = 3,
    PROS_PROCESS_SPAWN_FAIL_AFTER_THREAD_INIT = 4,
    PROS_PROCESS_SPAWN_FAIL_AFTER_USER_FRAME = 5,
    PROS_PROCESS_SPAWN_FAIL_BEFORE_ENQUEUE = 6,
    PROS_PROCESS_SPAWN_FAIL_AFTER_ENQUEUE = 7,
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
    /* Retained root mount inherited by children until final resource release. */
    struct pros_vfs_mount *root_mount;
    uint8_t fs_identity_reserved[3];
    uint32_t state;
    int32_t exit_code;
    uint64_t capability_policy;
    uint64_t syscall_policy;
    uint8_t quarantined;
    uint8_t quarantine_previous_state;
    uint8_t security_reserved[6];
    /* UP teardown token held while retryable provider cleanup runs unlocked. */
    uint8_t teardown_busy;
    uint8_t termination_reserved;
    uint8_t lifecycle_reserved[6];
    struct pros_address_space address_space;
    uint64_t user_entry;
    uint64_t user_stack_top;
    struct pros_handle_table handles;
    struct pros_win_handle_table *windows_handles;
    struct pros_linux_fd_table *linux_fds;
    struct pros_process *parent;
    struct pros_process *next;
};

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level);
int process_manager_init(void);
struct pros_process *process_lookup(uint64_t pid);
int process_register(struct pros_process *process);
int process_unregister(struct pros_process *process);
int process_exit(struct pros_process *process, int32_t exit_code);
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code);
int process_wait_user(struct pros_process *parent, uint64_t pid,
                      const struct pros_address_space *user_space,
                      uint64_t user_exit_code);
int process_set_root_mount(struct pros_process *, struct pros_vfs_mount *);
/* Explicitly inherit only inheritable Windows HANDLEs and all Linux FDs. */
int process_inherit_guest_namespaces(struct pros_process *parent,
                                     struct pros_process *child);
/* Kernel-side DuplicateHandle authorization via a process HANDLE. */
uint64_t process_duplicate_guest_handle(
    struct pros_process *caller, uint64_t target_process_handle,
    uint64_t source_handle, uint32_t desired_access,
    uint8_t inheritable, uint8_t close_source);

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level);
int process_spawn(struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const struct pros_file_admission_record *admission,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc);
int process_spawn_with_control_channel(
    struct pros_process *parent, struct pros_process *child,
    struct pros_thread *thread, uint64_t pid, uint64_t tid,
    uint32_t security_level, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    uint64_t control_to_child_handle,
    uint64_t control_from_child_handle);
int process_spawn_abort(struct pros_process *child, struct pros_thread *thread);

/*
 * Kernel-owned bounded process/thread descriptors for future user ABI entry.
 * The admission record is bound to the exact image bytes by process_spawn().
 */
int process_spawn_owned(struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const struct pros_file_admission_record *admission,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t *pid_out);
int process_spawn_owned_with_control_channel(
    struct pros_process *parent, uint32_t security_level,
    const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    uint64_t control_to_child_handle, uint64_t control_from_child_handle,
    uint64_t *pid_out);
int process_spawn_owned_retry_abort(uint64_t pid);
uint32_t process_owned_slots_in_use(void);
/* Read-only lookup of a published kernel-owned process/thread pair. */
struct pros_thread *process_owned_thread_lookup(uint64_t pid);

/*
 * Snapshot a bounded executable image from the parent's retained root mount.
 * A nonzero cleanup token means provider close or mount-release cleanup is
 * still pending and must be retried with process_spawn_path_retry_cleanup().
 */
#define PROS_PROCESS_EXEC_IMAGE_MAX (8ULL * 1024ULL * 1024ULL)
int process_spawn_path_owned(struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out);
int process_spawn_path_owned_with_control_channel(
                             struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t control_to_child_handle,
                             uint64_t control_from_child_handle,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out);
int process_spawn_path_retry_cleanup(uint64_t cleanup_token);
/* Userspace retry is bound to the active parent process that owns the token. */
int process_spawn_path_retry_cleanup_owned(struct pros_process *parent,
                                           uint64_t cleanup_token);
/* Force-stop one direct child; descendants must already be gone. */
int process_terminate_child(struct pros_process *parent, uint64_t pid,
                            int32_t exit_code);
#define PROS_PROCESS_USER_SPAWN_EFAULT -100
#define PROS_PROCESS_USER_SPAWN_EINVAL -101
#define PROS_PROCESS_USER_SPAWN_E2BIG  -102
#define PROS_PROCESS_USER_SPAWN_ENOMEM -103
int process_spawn_user_request(struct pros_process *parent,
                               const struct pros_address_space *user_space,
                               uint64_t user_request,
                               uint64_t *pid_out,
                               uint64_t *cleanup_token_out);
int process_spawn_path_contract_selftest(void);
int process_owned_spawn_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission);
int process_owned_spawn_control_channel_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission);
int process_owned_spawn_lifecycle_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc);

/* One-shot kernel self-test hook; never exposed through the user ABI. */
void process_spawn_test_fail_once(
    enum pros_process_spawn_test_failpoint failpoint);
void process_register_test_fail_once(void);
/* True only when no process-registry/lifecycle IRQ critical section is held. */
int process_vfs_callback_context_safe(void);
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
/* Returns one strong operation reference; caller must object_release() it. */
int process_acquire_handle(const struct pros_process *process,
                           uint64_t handle,
                           uint64_t required_rights,
                           uint16_t expected_type,
                           struct pros_object **object_out);
int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out);
/* Requires ADMIN in both the process policy and the supplied handle. */
int process_revoke_handle(struct pros_process *process, uint64_t handle);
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
struct pros_process *process_current(void);

/*
 * UP kernel-fixture resource accounting. This snapshot is deliberately not a
 * userspace ABI and must not be used as an SMP synchronization primitive.
 */
struct pros_process_test_resource_snapshot {
    uint32_t registered_processes;
    uint32_t native_handles;
    uint32_t owned_process_slots;
    uint32_t owned_ipc_channels;
};
int process_test_resource_snapshot(
    struct pros_process_test_resource_snapshot *snapshot);
/* Excludes one process's handles while retaining it in process totals. */
int process_test_resource_snapshot_excluding_handles(
    const struct pros_process *excluded_process,
    struct pros_process_test_resource_snapshot *snapshot);

int process_selftest(void);

#endif
