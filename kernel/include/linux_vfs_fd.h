#ifndef PROSENJIT_LINUX_VFS_FD_H
#define PROSENJIT_LINUX_VFS_FD_H

#include <stdint.h>
#include "object.h"
#include "spinlock.h"
#include "vfs.h"

enum pros_linux_vfs_description_state {
    PROS_LINUX_VFS_DESC_LIVE = 1u,
    PROS_LINUX_VFS_DESC_CLOSING = 2u,
    PROS_LINUX_VFS_DESC_CLOSED = 3u
};

/*
 * One shared Linux open-file-description. The object header is first so the
 * pointer can be stored in the existing generic FD entry without exposing
 * this kernel address to the guest. All counters/state are protected by lock.
 */
struct pros_linux_vfs_description {
    struct pros_object object;
    struct pros_vfs_file file;
    struct pros_spinlock lock;
    uint32_t descriptor_refs;
    uint32_t operation_pins;
    uint32_t state;
    /* Serializes the unlocked provider-close callback across re-entry. */
    uint32_t close_attempt;
};

int pros_linux_vfs_description_open(
    struct pros_vfs_mount *mount, const char *path, uint32_t open_flags,
    struct pros_linux_vfs_description **description_out);
int pros_linux_vfs_description_create(
    struct pros_vfs_file *opened_file,
    struct pros_linux_vfs_description **description_out);
int pros_linux_vfs_description_retain_descriptor(
    struct pros_linux_vfs_description *description);
#define PROS_LINUX_VFS_CLOSE_NONFINAL 1
#define PROS_LINUX_VFS_CLOSE_FINAL 2
int pros_linux_vfs_description_close_begin(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_close_finish(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_close_commit(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_release_descriptor(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_operation_begin(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_operation_end(
    struct pros_linux_vfs_description *description);
int pros_linux_vfs_description_read(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read);
int pros_linux_vfs_description_read_commit(
    struct pros_linux_vfs_description *description,
    void *buffer, uint32_t length, uint32_t *bytes_read,
    pros_vfs_read_commit_fn commit, void *context);
int pros_linux_vfs_description_write(
    struct pros_linux_vfs_description *description,
    const void *buffer, uint32_t length, uint32_t *bytes_written);
int pros_linux_vfs_description_seek(
    struct pros_linux_vfs_description *description, uint64_t position);
int pros_linux_vfs_description_selftest(void);

struct pros_linux_fd_table;
/* Process lifecycle self-test fixture: installs one VFS FD whose first close fails. */
int pros_linux_vfs_process_teardown_test_install(
    struct pros_linux_fd_table *table, struct pros_vfs_mount *mount);
uint32_t pros_linux_vfs_process_teardown_test_close_calls(void);

#endif
