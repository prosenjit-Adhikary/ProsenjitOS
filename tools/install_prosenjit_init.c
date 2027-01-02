#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "block.h"
#include "health.h"
#include "heap.h"
#include "init_manifest.h"
#include "prosenjitfs.h"
#include "process.h"
#include "security_file.h"
#include "vfs.h"

#define SECTOR_SIZE 512u
#define EXPECTED_PFS_LBA 2048u
#define EXPECTED_PFS_SECTORS 512u
#define MBR_PARTITION_TABLE_OFFSET 446u
#define MBR_PARTITION_ENTRY_SIZE 16u
#define INIT_IMAGE_MAX (16u * 1024u * 1024u)
#define IO_CHUNK 4096u

#define INIT_PATH "/init"
#define MANIFEST_PATH "/init.manifest"
#define INIT_STAGING_PATH "/.init.installing"
#define MANIFEST_STAGING_PATH "/.init.manifest.installing"

struct image_context {
    int fd;
    uint64_t first_lba;
    uint64_t sector_count;
};

/*
 * The image tool links the same freestanding filesystem/VFS implementation
 * used by the kernel. This host-only recorder is intentionally inert; it is
 * not part of any kernel build and cannot change the installer decision.
 */
int pros_health_record_filesystem(uint32_t source, uint32_t code,
                                  uint64_t value)
{
    (void)source;
    (void)code;
    (void)value;
    return 0;
}

void *kmalloc(uint64_t size)
{
    if (size > (uint64_t)SIZE_MAX)
        return 0;
    return malloc(size == 0u ? 1u : (size_t)size);
}

void kfree(void *address)
{
    free(address);
}

/*
 * Host installer policy: ordinary process-context VFS entry points have no
 * current process and must fail closed. All installer operations use the
 * explicit vfs_kernel_* entry points with kernel-owned credentials instead.
 * This stub is linked only into the host utility, never into the kernel.
 */
struct pros_process *process_current(void)
{
    return 0;
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int transfer_image(struct pros_block_device *device, uint64_t lba,
                          uint32_t count, void *buffer, int is_write)
{
    struct image_context *ctx;
    uint64_t absolute_lba;
    uint64_t offset;
    uint64_t byte_count;
    size_t done = 0u;

    if (!device || !buffer || count == 0u || !device->private_data)
        return PROS_BLOCK_EINVAL;
    ctx = (struct image_context *)device->private_data;
    if (lba >= ctx->sector_count || (uint64_t)count > ctx->sector_count - lba ||
        ctx->first_lba > UINT64_MAX - lba)
        return PROS_BLOCK_EINVAL;
    absolute_lba = ctx->first_lba + lba;
    if (absolute_lba > (uint64_t)INT64_MAX / SECTOR_SIZE)
        return PROS_BLOCK_EINVAL;
    offset = absolute_lba * SECTOR_SIZE;
    byte_count = (uint64_t)count * SECTOR_SIZE;
    if (byte_count > (uint64_t)SIZE_MAX ||
        byte_count > (uint64_t)INT64_MAX - offset)
        return PROS_BLOCK_EINVAL;

    while (done < (size_t)byte_count) {
        ssize_t n = is_write
            ? pwrite(ctx->fd, (const uint8_t *)buffer + done,
                     (size_t)byte_count - done, (off_t)(offset + done))
            : pread(ctx->fd, (uint8_t *)buffer + done,
                    (size_t)byte_count - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return PROS_BLOCK_EIO;
        done += (size_t)n;
    }
    return PROS_BLOCK_OK;
}

static int image_read(struct pros_block_device *device, uint64_t lba,
                      uint32_t count, void *buffer)
{
    return transfer_image(device, lba, count, buffer, 0);
}

static int image_write(struct pros_block_device *device, uint64_t lba,
                       uint32_t count, const void *buffer)
{
    return transfer_image(device, lba, count, (void *)buffer, 1);
}

static int image_flush(struct pros_block_device *device)
{
    struct image_context *ctx;
    if (!device || !device->private_data)
        return PROS_BLOCK_EINVAL;
    ctx = (struct image_context *)device->private_data;
    return fsync(ctx->fd) == 0 ? PROS_BLOCK_OK : PROS_BLOCK_EIO;
}

int block_device_init(struct pros_block_device *device, uint32_t sector_size,
                      uint64_t sector_count, pros_block_read_fn read_fn,
                      pros_block_write_fn write_fn, void *private_data)
{
    if (!device || sector_size == 0u || sector_count == 0u || !read_fn)
        return PROS_BLOCK_EINVAL;
    device->sector_size = sector_size;
    device->sector_count = sector_count;
    device->read = read_fn;
    device->write = write_fn;
    device->flush = 0;
    device->private_data = private_data;
    return PROS_BLOCK_OK;
}

int block_device_read(struct pros_block_device *device, uint64_t lba,
                      uint32_t count, void *buffer)
{
    if (!device || !device->read || !buffer || count == 0u ||
        lba >= device->sector_count ||
        (uint64_t)count > device->sector_count - lba)
        return PROS_BLOCK_EINVAL;
    return device->read(device, lba, count, buffer);
}

int block_device_write(struct pros_block_device *device, uint64_t lba,
                       uint32_t count, const void *buffer)
{
    if (!device || !device->write || !buffer || count == 0u ||
        lba >= device->sector_count ||
        (uint64_t)count > device->sector_count - lba)
        return PROS_BLOCK_EINVAL;
    return device->write(device, lba, count, buffer);
}

int block_device_set_flush(struct pros_block_device *device,
                           pros_block_flush_fn flush_fn)
{
    if (!device || !flush_fn)
        return PROS_BLOCK_EINVAL;
    device->flush = flush_fn;
    return PROS_BLOCK_OK;
}

int block_device_flush(struct pros_block_device *device)
{
    if (!device)
        return PROS_BLOCK_EINVAL;
    return device->flush ? device->flush(device) : PROS_BLOCK_OK;
}

int block_device_lba_range_valid(const struct pros_block_device *device,
                                 uint64_t lba, uint32_t count)
{
    if (!device || count == 0u || lba >= device->sector_count ||
        (uint64_t)count > device->sector_count - lba)
        return PROS_BLOCK_EINVAL;
    return PROS_BLOCK_OK;
}

int block_device_lba_add(const struct pros_block_device *device, uint64_t base,
                         uint64_t offset, uint64_t *result)
{
    if (!device || !result || base >= device->sector_count ||
        offset > UINT64_MAX - base || base + offset >= device->sector_count)
        return PROS_BLOCK_EINVAL;
    *result = base + offset;
    return PROS_BLOCK_OK;
}

static int read_exact_file(const char *path, uint64_t maximum,
                           uint8_t **data_out, uint64_t *length_out)
{
    struct stat path_st, st;
    uint8_t *data = 0;
    uint64_t total = 0u;
    int fd = -1;
    int rc = -1;

    if (!path || !data_out || !length_out ||
        lstat(path, &path_st) != 0 || !S_ISREG(path_st.st_mode))
        return -1;
    fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_dev != path_st.st_dev || st.st_ino != path_st.st_ino ||
        st.st_size <= 0 || (uint64_t)st.st_size > maximum)
        goto out;
    data = (uint8_t *)malloc((size_t)st.st_size);
    if (!data)
        goto out;
    while (total < (uint64_t)st.st_size) {
        ssize_t n = read(fd, data + total, (size_t)((uint64_t)st.st_size - total));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            goto out;
        total += (uint64_t)n;
    }
    {
        uint8_t extra;
        ssize_t n;
        do {
            n = read(fd, &extra, 1u);
        } while (n < 0 && errno == EINTR);
        if (n != 0)
            goto out;
    }
    *data_out = data;
    *length_out = total;
    data = 0;
    rc = 0;
out:
    free(data);
    if (fd >= 0)
        close(fd);
    return rc;
}

static int validate_disk_layout(int fd, uint64_t *image_sectors_out)
{
    uint8_t mbr[SECTOR_SIZE];
    struct stat st;
    uint64_t image_sectors;
    int found = 0;

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        ((uint64_t)st.st_size % SECTOR_SIZE) != 0u ||
        pread(fd, mbr, sizeof(mbr), 0) != (ssize_t)sizeof(mbr) ||
        mbr[510] != 0x55u || mbr[511] != 0xAAu)
        return -1;
    image_sectors = (uint64_t)st.st_size / SECTOR_SIZE;
    if (image_sectors < EXPECTED_PFS_LBA + EXPECTED_PFS_SECTORS)
        return -1;

    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint8_t *entry = &mbr[MBR_PARTITION_TABLE_OFFSET +
                                    i * MBR_PARTITION_ENTRY_SIZE];
        uint8_t status = entry[0];
        uint8_t type = entry[4];
        uint32_t first_lba = read_le32(entry + 8u);
        uint32_t sectors = read_le32(entry + 12u);
        uint64_t end;

        if (type == 0u && first_lba == 0u && sectors == 0u)
            continue;
        if ((status != 0u && status != 0x80u) || type == 0u ||
            first_lba == 0u || sectors == 0u)
            return -1;
        end = (uint64_t)first_lba + sectors;
        if (end > image_sectors)
            return -1;
        if (type == 0xDAu) {
            if (first_lba != EXPECTED_PFS_LBA ||
                sectors != EXPECTED_PFS_SECTORS || found)
                return -1;
            found = 1;
        } else if ((uint64_t)first_lba <
                       EXPECTED_PFS_LBA + EXPECTED_PFS_SECTORS &&
                   end > EXPECTED_PFS_LBA) {
            return -1;
        }
    }
    if (!found)
        return -1;
    *image_sectors_out = image_sectors;
    return 0;
}

/*
 * Count currently free data blocks from the mounted volume's validated
 * allocation bitmap. This is a read-only preflight: it prevents an image that
 * cannot fit from creating a partially written staging inode on the target.
 */
static int count_free_data_blocks(struct pros_prosenjitfs *fs,
                                  uint64_t *free_blocks_out)
{
    uint8_t bitmap[4096];
    uint64_t bits_per_block;
    uint64_t cached_bitmap = UINT64_MAX;
    uint64_t free_blocks = 0u;

    if (!fs || !free_blocks_out || !fs->mount.active ||
        !fs->mount.device || fs->sb.block_size < 512u ||
        fs->sb.block_size > sizeof(bitmap) ||
        (fs->sb.block_size & (fs->sb.block_size - 1u)) != 0u ||
        fs->mount.device->sector_size != fs->sb.block_size ||
        fs->sb.data_start >= fs->sb.total_blocks)
        return PROS_VFS_EINVAL;

    bits_per_block = (uint64_t)fs->sb.block_size * 8u;
    for (uint64_t block = fs->sb.data_start;
         block < fs->sb.total_blocks; ++block) {
        uint64_t bitmap_index = block / bits_per_block;
        if (bitmap_index >= fs->sb.block_bitmap_blocks ||
            fs->sb.block_bitmap_start > UINT64_MAX - bitmap_index)
            return PROS_VFS_ECORRUPT;
        if (bitmap_index != cached_bitmap) {
            uint64_t bitmap_lba = fs->sb.block_bitmap_start + bitmap_index;
            if (block_device_read(fs->mount.device, bitmap_lba, 1u,
                                  bitmap) != PROS_BLOCK_OK)
                return PROS_VFS_EIO;
            cached_bitmap = bitmap_index;
        }
        uint64_t bit = block % bits_per_block;
        if ((bitmap[bit >> 3] & (uint8_t)(1u << (bit & 7u))) == 0u) {
            if (free_blocks == UINT64_MAX)
                return PROS_VFS_EOVERFLOW;
            ++free_blocks;
        }
    }

    *free_blocks_out = free_blocks;
    return PROS_VFS_OK;
}

/*
 * Every new non-empty file needs payload blocks, a directory-entry block and
 * at least one extent-metadata block. Keep four additional free blocks as a
 * conservative margin for namespace/extent metadata. Refuse before the first
 * filesystem mutation if the current volume cannot satisfy that lower bound.
 */
static int preflight_install_capacity(struct pros_prosenjitfs *fs,
                                      uint64_t image_length,
                                      uint64_t manifest_length,
                                      int need_image,
                                      int need_manifest)
{
    uint64_t free_blocks = 0u;
    uint64_t required_blocks = 4u;
    uint64_t block_size;
    int rc;

    if (!fs || (!need_image && !need_manifest))
        return PROS_VFS_OK;
    block_size = fs->sb.block_size;
    if (block_size == 0u)
        return PROS_VFS_ECORRUPT;

    if (need_image) {
        uint64_t image_blocks = image_length / block_size +
            ((image_length % block_size) != 0u ? 1u : 0u);
        if (image_blocks > UINT64_MAX - required_blocks - 2u)
            return PROS_VFS_EOVERFLOW;
        required_blocks += image_blocks + 2u;
    }
    if (need_manifest) {
        uint64_t manifest_blocks = manifest_length / block_size +
            ((manifest_length % block_size) != 0u ? 1u : 0u);
        if (manifest_blocks > UINT64_MAX - required_blocks - 2u)
            return PROS_VFS_EOVERFLOW;
        required_blocks += manifest_blocks + 2u;
    }

    rc = count_free_data_blocks(fs, &free_blocks);
    if (rc != PROS_VFS_OK)
        return rc;
    if (free_blocks < required_blocks) {
        fprintf(stderr,
                "refusing install: insufficient free ProsenjitFS blocks "
                "(need=%" PRIu64 ", available=%" PRIu64 ")\n",
                required_blocks, free_blocks);
        return PROS_VFS_ENOSPC;
    }
    return PROS_VFS_OK;
}

static int path_state(struct pros_prosenjitfs *fs, const char *path,
                      int *exists_out, enum pros_vfs_node_type *type_out)
{
    struct pros_vfs_vnode *vnode = 0;
    int rc;

    if (!fs || !path || !exists_out || !type_out)
        return PROS_VFS_EINVAL;
    *exists_out = 0;
    *type_out = PROS_VFS_NODE_UNKNOWN;
    rc = vfs_kernel_path_lookup(&fs->mount, path, &vnode);
    if (rc == PROS_VFS_ENOENT)
        return PROS_VFS_OK;
    if (rc != PROS_VFS_OK || !vnode)
        return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
    *exists_out = 1;
    *type_out = vnode->type;
    rc = vfs_vnode_put(vnode);
    return rc == PROS_VFS_OK ? PROS_VFS_OK : PROS_VFS_EIO;
}

static int ensure_vfs_file_mode(struct pros_prosenjitfs *fs,
                                  const char *path, uint16_t expected_mode)
{
    struct pros_vfs_vnode *vnode = 0;
    int rc;

    if (!fs || !path || (expected_mode & (uint16_t)~0777u) != 0u)
        return PROS_VFS_EINVAL;
    rc = vfs_kernel_path_lookup(&fs->mount, path, &vnode);
    if (rc != PROS_VFS_OK || !vnode)
        return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
    if (vnode->type != PROS_VFS_NODE_FILE || !vnode->metadata_valid) {
        (void)vfs_vnode_put(vnode);
        return PROS_VFS_EIO;
    }
    if (vnode->mode == expected_mode) {
        rc = vfs_vnode_put(vnode);
        return rc == PROS_VFS_OK ? PROS_VFS_OK : PROS_VFS_EIO;
    }
    rc = vfs_vnode_put(vnode);
    if (rc != PROS_VFS_OK)
        return PROS_VFS_EIO;

    rc = vfs_kernel_chmod(&fs->mount, path, expected_mode);
    if (rc != PROS_VFS_OK)
        return rc;

    vnode = 0;
    rc = vfs_kernel_path_lookup(&fs->mount, path, &vnode);
    if (rc != PROS_VFS_OK || !vnode)
        return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
    if (vnode->type != PROS_VFS_NODE_FILE || !vnode->metadata_valid ||
        vnode->mode != expected_mode)
        rc = PROS_VFS_EIO;
    else
        rc = PROS_VFS_OK;
    if (vfs_vnode_put(vnode) != PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    return rc;
}

static int verify_vfs_file(struct pros_prosenjitfs *fs, const char *path,
                           const uint8_t *expected, uint64_t expected_length)
{
    struct pros_vfs_file file = {0};
    uint8_t buffer[IO_CHUNK];
    uint64_t total = 0u;
    int rc = vfs_kernel_file_open(&fs->mount, path, PROS_VFS_O_READ, &file);

    if (rc != PROS_VFS_OK)
        return rc;
    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE ||
        file.vnode->size != expected_length) {
        (void)vfs_file_close(&file);
        return PROS_VFS_EIO;
    }
    while (total < expected_length) {
        uint32_t want = (uint32_t)((expected_length - total) > sizeof(buffer)
                                   ? sizeof(buffer) : expected_length - total);
        uint32_t got = 0u;
        rc = vfs_file_read(&file, buffer, want, &got);
        if (rc != PROS_VFS_OK || got == 0u || got > want ||
            memcmp(buffer, expected + total, got) != 0) {
            (void)vfs_file_close(&file);
            return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
        }
        total += got;
    }
    rc = vfs_file_close(&file);
    return rc == PROS_VFS_OK ? PROS_VFS_OK : rc;
}

static int create_and_verify_vfs_file(struct pros_prosenjitfs *fs,
                                      const char *path,
                                      const uint8_t *data, uint64_t length)
{
    struct pros_vfs_file file = {0};
    uint64_t total = 0u;
    int rc;

    rc = vfs_kernel_file_open(&fs->mount, path,
                              PROS_VFS_O_READ | PROS_VFS_O_WRITE |
                              PROS_VFS_O_CREATE, &file);
    if (rc != PROS_VFS_OK)
        return rc;
    while (total < length) {
        uint32_t want = (uint32_t)((length - total) > IO_CHUNK
                                   ? IO_CHUNK : length - total);
        uint32_t written = 0u;
        rc = vfs_file_write(&file, data + total, want, &written);
        if (rc != PROS_VFS_OK || written != want) {
            (void)vfs_file_close(&file);
            return rc == PROS_VFS_OK ? PROS_VFS_EIO : rc;
        }
        total += written;
    }
    rc = vfs_file_close(&file);
    if (rc != PROS_VFS_OK)
        return rc;
    return verify_vfs_file(fs, path, data, length);
}

static int cleanup_vfs_path(struct pros_prosenjitfs *fs, const char *path)
{
    int rc = vfs_kernel_unlink(&fs->mount, path);
    return rc == PROS_VFS_OK || rc == PROS_VFS_ENOENT
         ? PROS_VFS_OK : rc;
}

static int install_files(struct pros_prosenjitfs *fs,
                         const uint8_t *image, uint64_t image_length,
                         const uint8_t manifest[PROS_INIT_MANIFEST_BYTES])
{
    int final_init = 0, final_manifest = 0;
    int temp_init = 0, temp_manifest = 0;
    int published_manifest = 0;
    enum pros_vfs_node_type type = PROS_VFS_NODE_UNKNOWN;
    int rc;

    rc = path_state(fs, INIT_PATH, &final_init, &type);
    if (rc != PROS_VFS_OK)
        return rc;
    if (final_init) {
        rc = path_state(fs, MANIFEST_PATH, &final_manifest, &type);
        if (rc != PROS_VFS_OK || !final_manifest ||
            type != PROS_VFS_NODE_FILE)
            return PROS_VFS_EEXIST;
        if (verify_vfs_file(fs, INIT_PATH, image, image_length) != PROS_VFS_OK ||
            verify_vfs_file(fs, MANIFEST_PATH, manifest,
                            PROS_INIT_MANIFEST_BYTES) != PROS_VFS_OK)
            return PROS_VFS_EEXIST;
        rc = ensure_vfs_file_mode(fs, INIT_PATH, 0755u);
        return rc == PROS_VFS_OK ? PROS_VFS_OK : rc;
    }

    rc = path_state(fs, MANIFEST_PATH, &final_manifest, &type);
    if (rc != PROS_VFS_OK)
        return rc;
    if (final_manifest) {
        if (type != PROS_VFS_NODE_FILE ||
            verify_vfs_file(fs, MANIFEST_PATH, manifest,
                            PROS_INIT_MANIFEST_BYTES) != PROS_VFS_OK)
            return PROS_VFS_EEXIST;
    }

    {
        enum pros_vfs_node_type init_stage_type = PROS_VFS_NODE_UNKNOWN;
        enum pros_vfs_node_type manifest_stage_type = PROS_VFS_NODE_UNKNOWN;

        rc = path_state(fs, INIT_STAGING_PATH, &temp_init,
                        &init_stage_type);
        if (rc != PROS_VFS_OK)
            return rc;
        rc = path_state(fs, MANIFEST_STAGING_PATH, &temp_manifest,
                        &manifest_stage_type);
        if (rc != PROS_VFS_OK)
            return rc;

        if (temp_init &&
            (init_stage_type != PROS_VFS_NODE_FILE ||
             verify_vfs_file(fs, INIT_STAGING_PATH, image,
                             image_length) != PROS_VFS_OK))
            return PROS_VFS_EEXIST;
        if (temp_manifest &&
            (manifest_stage_type != PROS_VFS_NODE_FILE ||
             verify_vfs_file(fs, MANIFEST_STAGING_PATH, manifest,
                             PROS_INIT_MANIFEST_BYTES) != PROS_VFS_OK))
            return PROS_VFS_EEXIST;

        rc = preflight_install_capacity(
            fs, image_length, PROS_INIT_MANIFEST_BYTES,
            !temp_init, !final_manifest && !temp_manifest);
        if (rc != PROS_VFS_OK)
            return rc;
    }

    if (!temp_init) {
        rc = create_and_verify_vfs_file(fs, INIT_STAGING_PATH,
                                        image, image_length);
        if (rc != PROS_VFS_OK) {
            int cleanup_rc = cleanup_vfs_path(fs, INIT_STAGING_PATH);
            if (cleanup_rc != PROS_VFS_OK)
                fprintf(stderr,
                        "failed to remove incomplete /init staging file: %d\\n",
                        cleanup_rc);
            return rc;
        }
        temp_init = 1;
    }
    if (!temp_manifest && !final_manifest) {
        rc = create_and_verify_vfs_file(fs, MANIFEST_STAGING_PATH,
                                        manifest,
                                        PROS_INIT_MANIFEST_BYTES);
        if (rc != PROS_VFS_OK) {
            int cleanup_rc = cleanup_vfs_path(fs, MANIFEST_STAGING_PATH);
            if (cleanup_rc != PROS_VFS_OK)
                fprintf(stderr,
                        "failed to remove incomplete /init.manifest staging file: %d\\n",
                        cleanup_rc);
            return rc;
        }
        temp_manifest = 1;
    }

    /* The kernel's executable authorization path requires execute bits. */
    rc = ensure_vfs_file_mode(fs, INIT_STAGING_PATH, 0755u);
    if (rc != PROS_VFS_OK)
        return rc;

    /*
     * The verified manifest is published before /init. The exact /init name
     * is the final commit point, so a power loss before the last rename leaves
     * no executable path for the kernel loader to start.
     */
    if (!final_manifest) {
        rc = vfs_kernel_rename(&fs->mount, MANIFEST_STAGING_PATH,
                               MANIFEST_PATH);
        if (rc != PROS_VFS_OK)
            return rc;
        temp_manifest = 0;
        final_manifest = 1;
        published_manifest = 1;
    }
    if (temp_init) {
        rc = vfs_kernel_rename(&fs->mount, INIT_STAGING_PATH, INIT_PATH);
        if (rc != PROS_VFS_OK) {
            int rollback_rc = PROS_VFS_OK;
            if (published_manifest)
                rollback_rc = cleanup_vfs_path(fs, MANIFEST_PATH);
            fprintf(stderr,
                    "failed to publish /init (%d); newly-published manifest rollback=%d\n",
                    rc, rollback_rc);
            return rc;
        }
        temp_init = 0;
    }
    if (temp_manifest) {
        rc = cleanup_vfs_path(fs, MANIFEST_STAGING_PATH);
        if (rc != PROS_VFS_OK)
            return rc;
        temp_manifest = 0;
    }

    if (verify_vfs_file(fs, INIT_PATH, image, image_length) != PROS_VFS_OK ||
        verify_vfs_file(fs, MANIFEST_PATH, manifest,
                        PROS_INIT_MANIFEST_BYTES) != PROS_VFS_OK)
        return PROS_VFS_EIO;
    return PROS_VFS_OK;
}

int main(int argc, char **argv)
{
    struct stat disk_path_st, disk_st;
    struct image_context context;
    struct pros_block_device partition;
    struct pros_prosenjitfs fs = {0};
    struct pros_init_manifest parsed_manifest = {0};
    uint8_t *image = 0, *manifest_data = 0;
    uint64_t image_length = 0u, manifest_length = 0u, image_sectors = 0u;
    int disk_fd = -1;
    int mounted = 0;
    int rc = 1;

    if (argc != 4) {
        fprintf(stderr,
                "usage: %s disposable-native-disk.img init.elf init.manifest\n",
                argv[0]);
        return 2;
    }
    if (read_exact_file(argv[2], INIT_IMAGE_MAX, &image, &image_length) != 0 ||
        read_exact_file(argv[3], PROS_INIT_MANIFEST_BYTES,
                        &manifest_data, &manifest_length) != 0 ||
        manifest_length != PROS_INIT_MANIFEST_BYTES) {
        fprintf(stderr,
                "refusing invalid input: /init must be 1..16 MiB and manifest exactly %u bytes\n",
                PROS_INIT_MANIFEST_BYTES);
        goto out;
    }

    {
        int manifest_rc = pros_init_manifest_parse(
            manifest_data, manifest_length, &parsed_manifest);
        if (manifest_rc != PROS_INIT_MANIFEST_OK) {
            fprintf(stderr,
                    "refusing input: INIT_IMAGE manifest structure is invalid (%d)\\n",
                    manifest_rc);
            goto out;
        }
        if (parsed_manifest.abi_major != PROS_INIT_ABI_MAJOR ||
            parsed_manifest.abi_minor > PROS_INIT_ABI_MINOR) {
            fprintf(stderr,
                    "refusing input: INIT_IMAGE ABI is unsupported\\n");
            goto out;
        }
        if (!pros_init_manifest_matches_image(&parsed_manifest, image,
                                              image_length)) {
            fprintf(stderr,
                    "refusing input: INIT_IMAGE image digest mismatch\\n");
            goto out;
        }
        manifest_rc = pros_init_manifest_verify(&parsed_manifest, image,
                                                image_length);
        if (manifest_rc != PROS_INIT_MANIFEST_OK) {
            if (manifest_rc == PROS_INIT_MANIFEST_ESIGNATURE)
                fprintf(stderr, "Ed25519 signature is invalid\\n");
            else
                fprintf(stderr,
                        "refusing input: INIT_IMAGE authentication failed (%d)\\n",
                        manifest_rc);
            goto out;
        }
    }

    if (lstat(argv[1], &disk_path_st) != 0 ||
        !S_ISREG(disk_path_st.st_mode)) {
        fprintf(stderr, "refusing non-regular or unavailable disk image\n");
        goto out;
    }
    disk_fd = open(argv[1], O_RDWR | O_NOFOLLOW);
    if (disk_fd < 0 || fstat(disk_fd, &disk_st) != 0 ||
        !S_ISREG(disk_st.st_mode) ||
        disk_st.st_dev != disk_path_st.st_dev ||
        disk_st.st_ino != disk_path_st.st_ino) {
        fprintf(stderr, "unable to safely open disposable disk image\n");
        goto out;
    }
    if (validate_disk_layout(disk_fd, &image_sectors) != 0) {
        fprintf(stderr, "refusing disk image with invalid MBR/ProsenjitFS partition layout\n");
        goto out;
    }
    if ((image != 0 && fstat(disk_fd, &disk_st) == 0) &&
        ((argv[2] && stat(argv[2], &disk_path_st) == 0 &&
          disk_path_st.st_dev == disk_st.st_dev &&
          disk_path_st.st_ino == disk_st.st_ino) ||
         (argv[3] && stat(argv[3], &disk_path_st) == 0 &&
          disk_path_st.st_dev == disk_st.st_dev &&
          disk_path_st.st_ino == disk_st.st_ino))) {
        fprintf(stderr, "refusing to use the disk image as an input file\n");
        goto out;
    }

    context.fd = disk_fd;
    context.first_lba = EXPECTED_PFS_LBA;
    context.sector_count = EXPECTED_PFS_SECTORS;
    if (block_device_init(&partition, SECTOR_SIZE, context.sector_count,
                          image_read, image_write, &context) != PROS_BLOCK_OK ||
        block_device_set_flush(&partition, image_flush) != PROS_BLOCK_OK) {
        fprintf(stderr, "failed to initialize image block device\n");
        goto out;
    }

    if (prosenjitfs_mount(&fs, &partition, 0u) != PROSENJITFS_OK) {
        fprintf(stderr, "refusing image: ProsenjitFS mount/recovery failed\n");
        goto out;
    }
    mounted = 1;
    if (prosenjitfs_check_integrity(&fs) != PROSENJITFS_OK) {
        fprintf(stderr, "refusing image: ProsenjitFS integrity check failed\n");
        goto out;
    }

    rc = install_files(&fs, image, image_length, manifest_data);
    if (rc != PROS_VFS_OK) {
        fprintf(stderr, "ProsenjitFS INIT_IMAGE installation failed: %d\n", rc);
        rc = 1;
        goto out;
    }
    if (prosenjitfs_check_integrity(&fs) != PROSENJITFS_OK) {
        fprintf(stderr, "ProsenjitFS integrity check failed after installation\n");
        rc = 1;
        goto out;
    }
    if (prosenjitfs_unmount(&fs) != PROSENJITFS_OK) {
        fprintf(stderr, "ProsenjitFS unmount/flush failed\n");
        mounted = 0;
        rc = 1;
        goto out;
    }
    mounted = 0;
    if (fsync(disk_fd) != 0) {
        fprintf(stderr, "native disk image fsync failed\n");
        goto out;
    }

    printf("ProsenjitFS /init executable mode: 0755 verified.\n");
    printf("Owner-signed /init and /init.manifest installed and byte-verified.\n");
    printf("INIT_IMAGE release sequence: %" PRIu64 "\n",
           parsed_manifest.release_sequence);
    printf("ProsenjitFS partition: LBA %u + %u sectors; disk sectors=%" PRIu64 "\n",
           EXPECTED_PFS_LBA, EXPECTED_PFS_SECTORS, image_sectors);
    rc = 0;
out:
    if (mounted) {
        if (prosenjitfs_unmount(&fs) != PROSENJITFS_OK)
            fprintf(stderr, "warning: ProsenjitFS unmount failed during cleanup\n");
    }
    if (disk_fd >= 0)
        close(disk_fd);
    free(image);
    free(manifest_data);
    return rc;
}
