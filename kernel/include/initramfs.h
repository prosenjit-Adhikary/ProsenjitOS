#ifndef PROSENJIT_INITRAMFS_H
#define PROSENJIT_INITRAMFS_H

#include <stdint.h>

#define PROS_INITRAMFS_MAX_ARCHIVE_SIZE (16u * 1024u * 1024u)
#define PROS_INITRAMFS_MAX_ENTRIES 256u
#define PROS_INITRAMFS_MAX_PATH 255u

#define PROS_INITRAMFS_OK 0
#define PROS_INITRAMFS_EINVAL -1
#define PROS_INITRAMFS_EFORMAT -2
#define PROS_INITRAMFS_EBOUNDS -3
#define PROS_INITRAMFS_ENOSPC -4
#define PROS_INITRAMFS_ENOENT -5
#define PROS_INITRAMFS_EOVERFLOW -6

enum pros_initramfs_entry_type {
    PROS_INITRAMFS_FILE = 1,
    PROS_INITRAMFS_DIRECTORY = 2
};

/* Entry names and data borrow bytes from the caller-owned archive buffer. */
struct pros_initramfs_entry {
    const char *name;
    const uint8_t *data;
    uint32_t size;
    uint32_t inode;
    uint32_t device_major;
    uint32_t device_minor;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    uint32_t mtime;
    enum pros_initramfs_entry_type type;
};

struct pros_initramfs_view {
    const uint8_t *archive;
    uint32_t archive_size;
    struct pros_initramfs_entry *entries;
    uint32_t entry_count;
};

/*
 * Parse a strict, read-only "newc" CPIO archive without allocation.
 * The caller supplies the bounded entry array and retains the archive bytes
 * for the lifetime of the returned view. This validates structure only:
 * it does not establish trust or authorize executable loading.
 */
int pros_initramfs_parse(const uint8_t *archive,
                         uint32_t archive_size,
                         struct pros_initramfs_entry *entries,
                         uint32_t entry_capacity,
                         struct pros_initramfs_view *out);

/* Resolve an absolute VFS-style path such as "/etc/init.conf". */
int pros_initramfs_find(const struct pros_initramfs_view *view,
                        const char *absolute_path,
                        const struct pros_initramfs_entry **out);

int pros_initramfs_selftest(void);

#endif
