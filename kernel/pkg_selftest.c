/*
 * Separately exercises the freestanding package core through a test-only VFS
 * adapter on a scratch ProsenjitFS volume, including injected write loss
 * during install, upgrade, rollback and removal. This is not the production
 * package-service test: kernel/package_manager.c also runs a test-boot-only
 * lifecycle check against the actually published native RootFS.
 * Both paths are linked only into PROSENJIT_TEST_BOOT images.
 */
#include "block.h"
#include "heap.h"
#include "pkg.h"
#include "pkg_fixtures.h"
#include "pkg_selftest.h"
#include "prosenjitfs.h"
#include "vfs.h"

#define SECTOR 512u
#define SECTORS 2048u
#define DISK_BYTES (SECTOR * SECTORS)
#define SCRATCH_BYTES (16u * 1024u)
#define FAULTS_PER_OPERATION 48u

struct disk { uint8_t *data; uint32_t writes, limit; };

static void bytes_copy(uint8_t *d, const uint8_t *s, uint64_t n)
{
    while (n--) *d++ = *s++;
}

static int disk_read(struct pros_block_device *dev, uint64_t lba, uint32_t count,
                     void *buffer)
{
    struct disk *d = dev->private_data;
    if (lba >= SECTORS || count > SECTORS - lba) return PROS_BLOCK_EINVAL;
    bytes_copy(buffer, d->data + lba * SECTOR, (uint64_t)count * SECTOR);
    return PROS_BLOCK_OK;
}

/* Power loss: every sector after "limit" is silently lost. */
static int disk_write(struct pros_block_device *dev, uint64_t lba, uint32_t count,
                      const void *buffer)
{
    struct disk *d = dev->private_data;
    if (lba >= SECTORS || count > SECTORS - lba) return PROS_BLOCK_EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        if (d->writes++ < d->limit)
            bytes_copy(d->data + (lba + i) * SECTOR,
                       (const uint8_t *)buffer + (uint64_t)i * SECTOR, SECTOR);
    }
    return PROS_BLOCK_OK;
}

static int disk_flush(struct pros_block_device *dev) { (void)dev; return PROS_BLOCK_OK; }

/* ---- struct pros_pkg_fs over the kernel VFS ---- */

struct vfs_ctx { struct pros_vfs_mount *mount; int locked; };

static int v_read(void *ctx, const char *path, uint8_t *buf, uint64_t cap, uint64_t *len)
{
    struct vfs_ctx *c = ctx;
    struct pros_vfs_file file = {0};
    uint64_t total = 0;
    uint32_t got = 0;
    uint8_t extra;
    int rc = vfs_kernel_file_open(c->mount, path, PROS_VFS_O_READ, &file);
    if (rc == PROS_VFS_ENOENT) return PROS_PKG_FS_NOENT;
    if (rc != PROS_VFS_OK) return PROS_PKG_FS_ERROR;
    for (;;) {
        uint64_t room = cap - total;
        if (room > 0x1000u) room = 0x1000u;
        rc = vfs_file_read(&file, room ? buf + total : &extra,
                           room ? (uint32_t)room : 1u, &got);
        if (rc != PROS_VFS_OK || (!room && got)) {
            (void)vfs_file_close(&file);
            return PROS_PKG_FS_ERROR;
        }
        if (!got) break;
        total += got;
    }
    if (vfs_file_close(&file) != PROS_VFS_OK) return PROS_PKG_FS_ERROR;
    *len = total;
    return PROS_PKG_FS_OK;
}

static int v_write(void *ctx, const char *path, const uint8_t *data, uint64_t len,
                   int executable)
{
    struct vfs_ctx *c = ctx;
    struct pros_vfs_file file = {0};
    uint64_t done = 0;
    int rc = vfs_kernel_file_open(c->mount, path,
                                  PROS_VFS_O_WRITE | PROS_VFS_O_CREATE, &file);
    (void)executable; /* mode is applied by the future package service */
    if (rc != PROS_VFS_OK) return PROS_PKG_FS_ERROR;
    rc = vfs_file_truncate(&file, 0);
    while (rc == PROS_VFS_OK && done < len) {
        uint64_t n = len - done > 0x1000u ? 0x1000u : len - done;
        uint32_t wrote = 0;
        rc = vfs_file_write(&file, data + done, (uint32_t)n, &wrote);
        if (rc == PROS_VFS_OK && !wrote) rc = PROS_VFS_EIO;
        done += wrote;
    }
    if (vfs_file_close(&file) != PROS_VFS_OK) rc = PROS_VFS_EIO;
    return rc == PROS_VFS_OK ? PROS_PKG_FS_OK : PROS_PKG_FS_ERROR;
}

static int v_mkdir(void *ctx, const char *path)
{
    struct vfs_ctx *c = ctx;
    int rc = vfs_kernel_mkdir(c->mount, path);
    return rc == PROS_VFS_OK || rc == PROS_VFS_EEXIST ? PROS_PKG_FS_OK
                                                      : PROS_PKG_FS_ERROR;
}

static int v_remove(void *ctx, const char *path)
{
    struct vfs_ctx *c = ctx;
    int rc = vfs_kernel_unlink(c->mount, path);
    if (rc == PROS_VFS_OK) return PROS_PKG_FS_OK;
    if (rc == PROS_VFS_ENOENT) return PROS_PKG_FS_NOENT;
    rc = vfs_kernel_rmdir(c->mount, path);
    if (rc == PROS_VFS_OK) return PROS_PKG_FS_OK;
    return rc == PROS_VFS_ENOENT ? PROS_PKG_FS_NOENT : PROS_PKG_FS_ERROR;
}

static int v_sync(void *ctx)
{
    struct vfs_ctx *c = ctx;
    return block_device_flush(c->mount->device) == PROS_BLOCK_OK ? PROS_PKG_FS_OK
                                                                 : PROS_PKG_FS_ERROR;
}

static int v_lock(void *ctx)
{
    struct vfs_ctx *c = ctx;
    return __atomic_exchange_n(&c->locked, 1, __ATOMIC_ACQUIRE);
}

static void v_unlock(void *ctx)
{
    struct vfs_ctx *c = ctx;
    __atomic_store_n(&c->locked, 0, __ATOMIC_RELEASE);
}

/* ---- acceptance ---- */

enum operation { OP_INSTALL, OP_UPGRADE, OP_ROLLBACK, OP_REMOVE, OP_COUNT };

static struct disk disk;
static struct pros_block_device device;
static struct pros_prosenjitfs fs;
static struct vfs_ctx context;
static struct pros_pkg_manager manager;

static int run(enum operation op)
{
    switch (op) {
    case OP_INSTALL:
        return pros_pkg_install(&manager, pkg_fixture_v1, sizeof(pkg_fixture_v1), 0);
    case OP_UPGRADE:
        return pros_pkg_install(&manager, pkg_fixture_v2, sizeof(pkg_fixture_v2), 0);
    case OP_ROLLBACK:
        return pros_pkg_rollback(&manager, "com.test.app");
    default:
        return pros_pkg_remove(&manager, "com.test.app");
    }
}

/* Major version installed, 0 if absent, -1 on any error. */
static int installed(void)
{
    if (pros_pkg_list(&manager) != PROS_PKG_OK) return -1;
    if (!manager.ws->db.count) return 0;
    return manager.ws->db.records[0].current.version[0] - '0';
}

static int remount(void)
{
    context.locked = 0;
    if (prosenjitfs_unmount(&fs) != PROSENJITFS_OK) return -1;
    disk.limit = 0xffffffffu;
    return prosenjitfs_mount(&fs, &device, 0u) == PROSENJITFS_OK ? 0 : -1;
}

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)

static int acceptance(uint8_t *snapshot, uint32_t *fault_points)
{
    static const int before[OP_COUNT] = { 0, 1, 2, 1 };
    static const int after[OP_COUNT] = { 1, 2, 1, 0 };
    char entry[PROS_PKG_FSPATH_LEN];

    CHECK(prosenjitfs_format(&device) == PROSENJITFS_OK);
    CHECK(prosenjitfs_mount(&fs, &device, 0u) == PROSENJITFS_OK);
    context.mount = &fs.mount;
    CHECK(vfs_kernel_mkdir(&fs.mount, "/pkg") == PROS_VFS_OK);

    for (uint32_t op = 0; op < OP_COUNT; ++op) {
        uint32_t writes, stride;
        bytes_copy(snapshot, disk.data, DISK_BYTES);
        disk.writes = 0;
        CHECK(run((enum operation)op) == PROS_PKG_OK);
        writes = disk.writes;
        stride = writes / FAULTS_PER_OPERATION + 1u;
        for (uint32_t limit = 0; limit < writes; limit += stride) {
            int now;
            CHECK(prosenjitfs_unmount(&fs) == PROSENJITFS_OK);
            bytes_copy(disk.data, snapshot, DISK_BYTES);
            CHECK(prosenjitfs_mount(&fs, &device, 0u) == PROSENJITFS_OK);
            disk.writes = 0;
            disk.limit = limit;
            (void)run((enum operation)op);
            CHECK(remount() == 0);
            CHECK(pros_pkg_recover(&manager) == PROS_PKG_OK);
            now = installed();
            CHECK(now == before[op] || now == after[op]);
            if (now)
                CHECK(pros_pkg_verify(&manager, "com.test.app") == PROS_PKG_OK);
            ++*fault_points;
        }
        /* Redo without faults and require the result to survive a remount. */
        CHECK(prosenjitfs_unmount(&fs) == PROSENJITFS_OK);
        bytes_copy(disk.data, snapshot, DISK_BYTES);
        CHECK(prosenjitfs_mount(&fs, &device, 0u) == PROSENJITFS_OK);
        CHECK(run((enum operation)op) == PROS_PKG_OK);
        CHECK(remount() == 0);
        CHECK(installed() == after[op]);
        if (after[op]) {
            CHECK(pros_pkg_resolve_entry(&manager, "com.test.app", entry,
                                         sizeof(entry)) == PROS_PKG_OK);
        }
        /* OP_REMOVE expects version 1, as left by OP_ROLLBACK. */
    }
    CHECK(prosenjitfs_unmount(&fs) == PROSENJITFS_OK);
    return 0;
}

int pros_pkg_selftest(uint32_t *fault_points)
{
    static struct pros_pkg_key key;
    static struct pros_pkg_policy policy;
    static const struct pros_pkg_fs ops = {
        .ctx = &context,
        .read = v_read,
        .write = v_write,
        .mkdir = v_mkdir,
        .remove = v_remove,
        .sync = v_sync,
        .lock = v_lock,
        .unlock = v_unlock
    };
    struct pros_pkg_workspace *ws = kmalloc(sizeof(*ws));
    uint8_t *scratch = kmalloc(SCRATCH_BYTES);
    uint8_t *snapshot = kmalloc(DISK_BYTES);
    int rc = __LINE__;

    *fault_points = 0;
    disk.data = kmalloc(DISK_BYTES);
    disk.limit = 0xffffffffu;
    if (ws && scratch && snapshot && disk.data) {
        for (uint64_t i = 0; i < DISK_BYTES; ++i) disk.data[i] = 0;
        bytes_copy(key.public_key, pkg_fixture_pub, 32u);
        key.id_prefix = "com.test.";
        policy.keys = &key;
        policy.key_count = 1;
        ws->scratch = scratch;
        ws->scratch_size = SCRATCH_BYTES;
        manager.fs = &ops;
        manager.policy = &policy;
        manager.ws = ws;
        manager.root = "/pkg";
        if (block_device_init(&device, SECTOR, SECTORS, disk_read, disk_write,
                              &disk) == PROS_BLOCK_OK &&
            block_device_set_flush(&device, disk_flush) == PROS_BLOCK_OK)
            rc = acceptance(snapshot, fault_points);
    }
    if (disk.data) kfree(disk.data);
    if (snapshot) kfree(snapshot);
    if (scratch) kfree(scratch);
    if (ws) kfree(ws);
    return rc;
}
