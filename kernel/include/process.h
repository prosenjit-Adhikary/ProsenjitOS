#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include "object.h"
#include "address_space.h"

struct pros_thread;
struct pros_vfs_mount;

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
    /* Retained root mount inherited by children until final reap. */
    struct pros_vfs_mount *root_mount;
    uint8_t fs_identity_reserved[3];
    uint32_t state;
    int32_t exit_code;
    uint64_t capability_policy;
    uint64_t syscall_policy;
    uint8_t quarantined;
    uint8_t quarantine_previous_state;
    uint8_t security_reserved[6];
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
int process_register(struct pros_process *process);
int process_unregister(struct pros_process *process);
int process_exit(struct pros_process *process, int32_t exit_code);
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code);
int process_set_root_mount(struct pros_process *, struct pros_vfs_mount *);

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level);
/* Prepare and atomically publish a runnable native ELF process. */
int process_spawn(struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc);
/* Retry cleanup of an unpublished process after a spawn rollback rejection. */
int process_spawn_abort(struct pros_process *child, struct pros_thread *thread);
/*
 * Kernel-owned bounded process/thread descriptors for future user ABI entry.
 * pid_out reports the attempted PID. If rollback quarantines the unpublished
 * descriptor, process_spawn_owned_retry_abort() may retry its teardown.
 */
int process_spawn_owned(struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t *pid_out);
int process_spawn_owned_retry_abort(uint64_t pid);

/*
 * Open, authorize, snapshot and spawn an ELF image from the caller's root
 * mount. Images are bounded by the kernel heap staging budget (8 MiB).
 * If provider close fails, cleanup_token_out identifies the retained stable
 * handle slot; retry it with process_spawn_path_retry_cleanup().
 */
#define PROS_PROCESS_EXEC_IMAGE_MAX (8ULL * 1024ULL * 1024ULL)
int process_spawn_path_owned(struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out);
int process_spawn_path_retry_cleanup(uint64_t cleanup_token);
int process_spawn_path_contract_selftest(void);
uint32_t process_owned_slots_in_use(void);
/* Resolve the stable owned thread paired with a published kernel-owned PID. */
struct pros_thread *process_owned_thread_lookup(uint64_t pid);
int process_owned_spawn_selftest(struct pros_process *parent);
int process_owned_spawn_lifecycle_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc);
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
struct pros_process *process_current(void);

int process_selftest(void);

#endif
