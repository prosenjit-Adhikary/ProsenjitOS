#ifndef PROSENJIT_INITRAMFS_H
#define PROSENJIT_INITRAMFS_H

#include <stddef.h>
#include <stdint.h>

#define PROS_INITRAMFS_OK       0
#define PROS_INITRAMFS_EINVAL  -1
#define PROS_INITRAMFS_EFORMAT -2
#define PROS_INITRAMFS_EOVERFLOW -3
#define PROS_INITRAMFS_ENOENT  -4
#define PROS_INITRAMFS_EEXIST  -5
#define PROS_INITRAMFS_ENOTSUP -6

#define PROS_INITRAMFS_MAGIC 0x4350494Fu /* CPIO */
#define PROS_INITRAMFS_MAX_SIZE (256ULL * 1024ULL * 1024ULL)
#define PROS_INITRAMFS_MAX_ENTRIES 4096u
#define PROS_INITRAMFS_PATH_MAX 4096u

enum pros_initramfs_node_type {
    PROS_INITRAMFS_FILE = 1,
    PROS_INITRAMFS_DIRECTORY = 2
};

/* All returned strings and file bytes borrow the immutable boot module. */
struct pros_initramfs {
    const uint8_t *archive;
    size_t archive_size;
    uint32_t entry_count;
    uint32_t magic;
};

struct pros_initramfs_entry {
    const char *name;
    const uint8_t *data;
    uint64_t size;
    uint32_t mode;
    enum pros_initramfs_node_type type;
};

int pros_initramfs_open(const void *archive, size_t archive_size,
                        struct pros_initramfs *out);
int pros_initramfs_lookup(const struct pros_initramfs *filesystem,
                          const char *path,
                          struct pros_initramfs_entry *out);
int pros_initramfs_next(const struct pros_initramfs *filesystem,
                        size_t *cursor,
                        struct pros_initramfs_entry *out);

#endif
