#ifndef PROSENJIT_PROCESS_H
#define PROSENJIT_PROCESS_H

#include <stdint.h>
#include <stdatomic.h>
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
    /* Registry-serialized admission gate for exclusive zombie reaping. */
    _Atomic uint32_t reaping;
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
/* Caller releases the retained object after use. */
struct pros_process *process_lookup_retain(uint64_t pid);
/*
 * Begin a process-thread publication transaction. On success the caller owns
 * process_registry_lock and must acquire thread_registry_lock next, publish
 * the thread, then release the process lock before the thread lock. This makes
 * attach atomic against process exit, state transition and final unregister.
 */
int process_thread_attach_lock(struct pros_process *process,
                               uint64_t *irq_flags_out);
void process_thread_attach_unlock(uint64_t irq_flags);
int process_register(struct pros_process *process);
int process_unregister(struct pros_process *process);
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
/* Switch this CPU's address space; returns -1 if CPU lookup/CR3 switch fails. */
int process_set_current(struct pros_process *process);
struct pros_process *process_current(void);
/* Caller releases the retained current-process object after use. */
struct pros_process *process_current_retain(void);

int process_selftest(void);

#if defined(PROS_PROCESS_TEST_HOOKS)
/* Host fixture only: hold/probe the production process-registry ticket lock. */
uint64_t process_test_registry_lock(void);
void process_test_registry_unlock(uint64_t irq_flags);
uint32_t process_test_registry_lock_waiters(void);
int process_test_reap_claim(struct pros_process *parent,
                            struct pros_process *child);
void process_test_reap_unclaim(struct pros_process *child);
#endif

#endif
