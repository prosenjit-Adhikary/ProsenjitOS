/* Regression: truncating a multi-extent ProsenjitFS file must detach the entire freed tail. */
#include "../kernel/prosenjitfs.c"
#include <stdio.h>
#include <string.h>

static struct pfs_test_disk disk;
static struct pros_block_device device;
static struct pros_prosenjitfs fs;
static uint8_t payload[8192];

static int write_file(const char *path, uint32_t length,
                      uint32_t flags, int truncate_first)
{
    struct pros_vfs_file file = {0};
    uint32_t written = 0;
    int rc = vfs_kernel_file_open(&fs.mount, path, flags, &file);
    if (rc != PROS_VFS_OK)
        return rc;
    if (truncate_first)
        rc = vfs_file_truncate(&file, 0);
    if (rc == PROS_VFS_OK && length) {
        rc = vfs_file_write(&file, payload, length, &written);
        if (rc == PROS_VFS_OK && written != length)
            rc = PROS_VFS_EIO;
    }
    {
        int close_rc = vfs_file_close(&file);
        if (rc == PROS_VFS_OK)
            rc = close_rc;
    }
    return rc;
}

int main(void)
{
    const uint32_t create_flags = PROS_VFS_O_WRITE | PROS_VFS_O_CREATE;

    for (int gap = 0; gap < 2; ++gap) {
        memset(&disk, 0, sizeof(disk));
        pfs_zero(&fs, sizeof(fs));
        block_device_init(&device, 512, 512, pfs_test_read, pfs_test_write, &disk);
        block_device_set_flush(&device, pfs_test_flush);

        if (prosenjitfs_format(&device) != PROSENJITFS_OK ||
            prosenjitfs_mount(&fs, &device, 0) != PROSENJITFS_OK) {
            fprintf(stderr, "format/mount failed (gap=%d)\n", gap);
            return 1;
        }
        if (vfs_kernel_mkdir(&fs.mount, "/p") != PROS_VFS_OK ||
            write_file("/p/a", 352, create_flags, 0) != PROS_VFS_OK) {
            fprintf(stderr, "initial file setup failed (gap=%d)\n", gap);
            return 1;
        }
        if (gap && write_file("/p/b", 352, create_flags, 0) != PROS_VFS_OK) {
            fprintf(stderr, "fragmentation setup failed\n");
            return 1;
        }

        /* Grow a to two logical blocks; /p/b forces two extents in the gap case. */
        int grow_rc = write_file("/p/a", 648, create_flags, 1);
        int before = prosenjitfs_check_integrity(&fs);
        int truncate_rc = write_file("/p/a", 0, PROS_VFS_O_WRITE, 1);
        int after = prosenjitfs_check_integrity(&fs);

        printf("%s extents: grow=%d integrity_before=%d truncate=%d integrity_after=%d\n",
               gap ? "non-contiguous" : "contiguous",
               grow_rc, before, truncate_rc, after);
        if (grow_rc != PROS_VFS_OK || before != PROSENJITFS_OK ||
            truncate_rc != PROS_VFS_OK || after != PROSENJITFS_OK) {
            (void)prosenjitfs_unmount(&fs);
            return 1;
        }
        if (prosenjitfs_unmount(&fs) != PROSENJITFS_OK)
            return 1;
    }
    return 0;
}
