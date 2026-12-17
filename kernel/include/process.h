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

struct pros_vfs_vnode;
struct pros_vfs_mount;
struct pros_vfs_file;
struct pros_vfs_dir;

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
    uint32_t state;
    int32_t exit_code;
    uint64_t capability_policy;
    uint64_t syscall_policy;
    uint8_t quarantined;
    uint8_t quarantine_previous_state;
    /* Set while final reap owns the last process reference. */
    uint8_t reaping;
    uint8_t exec_authorized; /* one-shot kernel admission for initial CPL3 launch */
    uint8_t security_reserved[4];
    struct pros_address_space address_space;
    /* Owned vnode reference pins the process root mount against unmount. */
    struct pros_vfs_vnode *root_vnode;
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
/* Returns an active process with a retained object reference; caller releases it. */
struct pros_process *process_lookup_retain(uint64_t pid);
int process_register(struct pros_process *process);
int process_unregister(struct pros_process *process);
/* Atomically pins an active process against final unregister/reap. */
int process_authorization_retain(struct pros_process *process);
int process_exit(struct pros_process *process, int32_t exit_code);
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code);

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level);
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
/* Kernel-only root assignment; returned mount is borrowed while process lives. */
int process_set_root(struct pros_process *process, struct pros_vfs_mount *mount);
struct pros_vfs_mount *process_root_mount(const struct pros_process *process);
/* Current-process-only VFS operations, always rooted at that process's root. */
int process_vfs_path_lookup(struct pros_process *process, const char *path,
                            struct pros_vfs_vnode **result);
int process_vfs_file_open(struct pros_process *process, const char *path,
                          uint32_t flags, struct pros_vfs_file *file);
int process_vfs_dir_open(struct pros_process *process, const char *path,
                         struct pros_vfs_dir *directory);
int process_root_lifetime_selftest(struct pros_vfs_mount *mount);

void process_set_current(struct pros_process *process);
struct pros_process *process_current(void);

int process_selftest(void);

#endif
