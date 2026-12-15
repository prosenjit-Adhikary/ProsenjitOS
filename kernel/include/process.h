#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include "object.h"
#include "address_space.h"
#include "../../include/abi/windows_process_parameters.h"
#include "../../include/abi/windows_pe.h"

#define PROS_PROCESS_WAITERS_MAX 32u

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

#define PROS_WIN_PROCESS_MODULE_MAX 31u /* registry reserves one slot for the EXE */
#define PROS_WIN_PROCESS_MODULE_NAME_MAX 64u

/* Stable kernel shadow for one admitted Windows DLL image. */
struct pros_win_process_module {
    char name[PROS_WIN_PROCESS_MODULE_NAME_MAX];
    uint64_t image_base;
    uint64_t image_size;
    uint64_t backing_physical;
    uint64_t backing_pages;
    struct pros_win_pe_image metadata;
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
    uint8_t owned_storage;
    uint8_t lifecycle_reserved[2];
    /* One retained process-object anchor per initialized process thread. */
    uint32_t thread_object_anchors;
    /* Coordinated waiters pin this process until their owner links drain. */
    uint32_t waitable_waiter_count;
    uint32_t waitable_waiter_refs;
    struct pros_wait_registration_link *waitable_waiters[PROS_PROCESS_WAITERS_MAX];
    struct pros_address_space address_space;
    uint64_t user_entry;
    uint64_t user_stack_top;
    /* Nonzero only after explicit Windows PEB mapping for this process. */
    uint64_t windows_peb_user_va;
    /* Process-owned PEB_LDR_DATA page, when the Windows loader is attached. */
    uint64_t windows_ldr_user_va;
    /* Process-owned normalized Windows RTL_USER_PROCESS_PARAMETERS mapping. */
    uint64_t windows_process_parameters_user_va;
    /* Retained contiguous PE image backing; released after address-space teardown. */
    uint64_t windows_image_backing_physical;
    uint64_t windows_image_backing_pages;
    struct pros_win_pe_image windows_image_metadata;
    /* Dynamically allocated bounded DLL shadow set; released after address-space teardown. */
    struct pros_win_process_module *windows_modules;
    uint32_t windows_module_count;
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
/* Kernel diagnostic: last process_wait failure checkpoint; zero on success. */
uint32_t process_wait_last_failure_stage(void);
int process_set_root_mount(struct pros_process *, struct pros_vfs_mount *);
/* Explicitly inherit only inheritable Windows HANDLEs and all Linux FDs. */
int process_inherit_guest_namespaces(struct pros_process *parent,
                                     struct pros_process *child);
/* Kernel-side DuplicateHandle authorization via a process HANDLE. */
uint64_t process_duplicate_guest_handle(
    struct pros_process *caller, uint64_t target_process_handle,
    uint64_t source_handle, uint32_t desired_access,
    uint8_t inheritable, uint8_t close_source);

/* Build and map a bounded normalized Windows process-parameters block.
 * Input buffers are kernel-owned UTF-16; mapping is reclaimed with the process. */
int process_attach_windows_parameters(
    struct pros_process *process, uint64_t parameters_user_va,
    const struct pros_win_process_parameters_input *input);

/* Map and initialize one process-shared Windows PEB; caller reserves its VA. */
int process_attach_windows_peb(struct pros_process *process,
                               uint64_t peb_user_va,
                               uint64_t image_base,
                               uint64_t ldr,
                               uint64_t process_parameters,
                               uint64_t process_heap,
                               uint32_t processor_count);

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
/* Windows AMD64 PE32+ spawn; startup builds process parameters, PEB,
 * per-thread TEB and an isolated initial user stack before publication. */
int process_spawn_windows(struct pros_process *parent,
                          struct pros_process *child,
                          struct pros_thread *thread,
                          uint64_t pid, uint64_t tid,
                          uint32_t security_level,
                          const uint8_t *image, uint64_t image_size,
                          const struct pros_file_admission_record *admission);
int process_spawn_abort(struct pros_process *child, struct pros_thread *thread);
/* Transfer ownership of an admitted DLL's stable contiguous PE shadow to a NEW process. */
int process_windows_module_attach(
    struct pros_process *process, const char *dll_name,
    uint64_t image_base, uint64_t image_size,
    uint64_t backing_physical, uint64_t backing_pages,
    const struct pros_win_pe_image *metadata);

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
/* Kernel-owned Windows PE32+ spawn using the same bounded descriptor pool. */
int process_spawn_windows_owned(
    struct pros_process *parent, uint32_t security_level,
    const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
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
int process_spawn_path_retry_cleanup(uint64_t cleanup_token);
int process_spawn_path_contract_selftest(void);
int process_owned_spawn_selftest(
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
/* Caller must hold a retained process-object reference; 1 signaled, 0 active, -1 invalid/revoked. */
int process_object_is_signaled(const struct pros_process *process);
const struct pros_wait_owner_ops *process_coordinated_wait_ops(void);
int process_waitable_service(void);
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

int process_selftest(void);

#endif
