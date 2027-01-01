#include "storage.h"
#include "vfs_provider.h"
#include "include/prosenjitfs.h"
#include "rootfs.h"

static int storage_partition_table(struct pros_block_device *device,
                                   enum pros_partition_type *type)
{
    int rc = partition_probe(device, type);
    if (rc != PROS_PARTITION_OK)
        return rc;
    return PROS_PARTITION_OK;
}

static int storage_read_partitions(struct pros_block_device *device,
                                   enum pros_partition_type type,
                                   struct pros_partition *partitions,
                                   uint32_t capacity,
                                   uint32_t *count)
{
    if (type == PROS_PARTITION_MBR)
        return partition_read_mbr(device, partitions, capacity, count);
    if (type == PROS_PARTITION_GPT)
        return partition_read_gpt(device, partitions, capacity, count);
    return PROS_PARTITION_ENOTSUP;
}

int pros_storage_discover(struct pros_block_device *device,
                          struct pros_storage_volume *volumes,
                          uint32_t capacity,
                          uint32_t *count)
{
    struct pros_partition partitions[PROS_STORAGE_MAX_VOLUMES];
    enum pros_partition_type table_type;
    uint32_t partition_count = 0u;
    uint32_t found = 0u;
    int rc;

    if (!device || !volumes || !count || capacity == 0u ||
        capacity > PROS_STORAGE_MAX_VOLUMES)
        return PROS_STORAGE_EINVAL;

    *count = 0u;
    rc = storage_partition_table(device, &table_type);
    if (rc != PROS_PARTITION_OK)
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;

    rc = storage_read_partitions(device, table_type, partitions,
                                 PROS_STORAGE_MAX_VOLUMES, &partition_count);
    if (rc != PROS_PARTITION_OK)
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;

    for (uint32_t i = 0u; i < partition_count; ++i) {
        struct pros_partition_device view;
        enum pros_filesystem_type filesystem;
        struct pros_vfs_provider *provider = 0;

        rc = partition_device_init(&view, device, &partitions[i]);
        if (rc != PROS_PARTITION_OK)
            return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
                   PROS_STORAGE_EINVAL;

        rc = vfs_probe_filesystem(&view.device, &filesystem);
        if (rc == PROS_VFS_ENOSYS || rc == PROS_VFS_ENOENT) {
            int provider_rc = pros_vfs_provider_probe_device(
                &view.device, PROS_VFS_PROVIDER_PARTITION_AWARE, &provider);
            if (provider_rc == PROS_VFS_PROVIDER_NO_MATCH)
                continue;
            if (provider_rc != PROS_VFS_OK)
                return PROS_STORAGE_EIO;
            filesystem = PROS_FS_PROVIDER;
            rc = PROS_VFS_OK;
        }
        if (rc == PROS_VFS_EOVERFLOW)
            return PROS_STORAGE_EOVERFLOW;
        if (rc != PROS_VFS_OK)
            return PROS_STORAGE_EIO;

        if (filesystem != PROS_FS_PROSENJIT &&
            filesystem != PROS_FS_PROVIDER)
            return PROS_STORAGE_ENOTSUP;

        if (found >= capacity)
            return PROS_STORAGE_EOVERFLOW;

        volumes[found].parent_device = device;
        volumes[found].provider = provider;
        volumes[found].partition = partitions[i];
        /*
         * Rebuild the copied partition view in its final storage location.
         * partition_device_init() stores the view address in device.private_data;
         * copying the stack-local view would leave a dangling pointer.
         */
        rc = partition_device_init(&volumes[found].device, device,
                                   &volumes[found].partition);
        if (rc != PROS_PARTITION_OK)
            return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
                   PROS_STORAGE_EINVAL;
        volumes[found].filesystem = filesystem;
        ++found;
    }

    *count = found;
    return PROS_STORAGE_OK;
}

#define STORAGE_TEST_SECTORS 1025u

struct storage_test_disk {
    uint8_t sectors[STORAGE_TEST_SECTORS * 512u];
    uint64_t fail_read_lba;
    uint32_t fail_read_lba_skip;
};

static int storage_test_read(struct pros_block_device *device,
                             uint64_t lba, uint32_t count, void *buffer)
{
    struct storage_test_disk *disk =
        (struct storage_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= STORAGE_TEST_SECTORS ||
        count > STORAGE_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;
    if (disk->fail_read_lba >= lba &&
        disk->fail_read_lba - lba < count) {
        if (disk->fail_read_lba_skip != 0u)
            --disk->fail_read_lba_skip;
        else
            return PROS_BLOCK_EIO;
    }

    for (uint32_t i = 0u; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] = disk->sectors[lba * 512u + i];

    return PROS_BLOCK_OK;
}

static int storage_test_write(struct pros_block_device *device,
                              uint64_t lba, uint32_t count,
                              const void *buffer)
{
    struct storage_test_disk *disk =
        (struct storage_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= STORAGE_TEST_SECTORS ||
        count > STORAGE_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;
    for (uint32_t i = 0u; i < count * 512u; ++i)
        disk->sectors[lba * 512u + i] = ((const uint8_t *)buffer)[i];
    return PROS_BLOCK_OK;
}

static int storage_test_flush(struct pros_block_device *device)
{
    return device && device->private_data ? PROS_BLOCK_OK : PROS_BLOCK_EINVAL;
}

static void storage_test_set_mbr_partition(struct storage_test_disk *disk,
                                           uint32_t index,
                                           uint32_t first_lba,
                                           uint32_t sectors)
{
    uint8_t *entry = disk->sectors + 446u + index * 16u;
    entry[4] = 0x0Bu;
    entry[8] = (uint8_t)first_lba;
    entry[9] = (uint8_t)(first_lba >> 8);
    entry[10] = (uint8_t)(first_lba >> 16);
    entry[11] = (uint8_t)(first_lba >> 24);
    entry[12] = (uint8_t)sectors;
    entry[13] = (uint8_t)(sectors >> 8);
    entry[14] = (uint8_t)(sectors >> 16);
    entry[15] = (uint8_t)(sectors >> 24);
}

static uint32_t storage_root_last_stage;
static int storage_root_last_error;

uint32_t pros_storage_root_last_stage(void)
{
    return storage_root_last_stage;
}

int pros_storage_root_last_error(void)
{
    return storage_root_last_error;
}

static struct pros_prosenjitfs storage_native_root_fs;
static struct pros_partition_device storage_native_root_partition;
/* 0=idle, 1=mounting, 2=published, 3=draining, 4=rollback, 5/6/8=teardown owner, 7=finalize retry. */
static volatile uint32_t storage_native_root_state;

static int storage_prosenjitfs_error(int rc)
{
    if (rc == PROSENJITFS_EINVAL) return PROS_STORAGE_EINVAL;
    if (rc == PROSENJITFS_EBUSY) return PROS_STORAGE_EBUSY;
    if (rc == PROSENJITFS_ECORRUPT) return PROS_STORAGE_ECORRUPT;
    if (rc == PROSENJITFS_EOVERFLOW) return PROS_STORAGE_EOVERFLOW;
    if (rc == PROSENJITFS_ENOTSUP) return PROS_STORAGE_ENOTSUP;
    return PROS_STORAGE_EIO;
}

int pros_storage_mount_native_root(struct pros_block_device *boot_device)
{
    struct pros_partition selected;
    struct pros_rootfs_snapshot snapshot = {0};
    struct pros_vfs_vnode *root_check = 0;
    uint32_t expected = 0u;
    int rc;

    if (!boot_device)
        return PROS_STORAGE_EINVAL;
    if (!__atomic_compare_exchange_n(&storage_native_root_state, &expected,
                                     1u, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return PROS_STORAGE_EBUSY;

    rc = pros_storage_select_native_root(boot_device, &selected);
    if (rc != PROS_STORAGE_OK) {
        __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
        return rc;
    }

    rc = partition_device_init(&storage_native_root_partition, boot_device,
                               &selected);
    if (rc != PROS_PARTITION_OK) {
        __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               PROS_STORAGE_EINVAL;
    }

    rc = prosenjitfs_mount(&storage_native_root_fs,
                           &storage_native_root_partition.device, 0u);
    if (rc != PROSENJITFS_OK) {
        __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
        return storage_prosenjitfs_error(rc);
    }

    rc = pros_rootfs_publish(&storage_native_root_fs.mount);
    if (rc != PROS_ROOTFS_OK) {
        int unmount_rc = prosenjitfs_unmount(&storage_native_root_fs);
        __atomic_store_n(&storage_native_root_state,
                         unmount_rc == PROSENJITFS_OK ? 0u : 4u,
                         __ATOMIC_RELEASE);
        return unmount_rc == PROSENJITFS_OK
             ? PROS_STORAGE_EIO : storage_prosenjitfs_error(unmount_rc);
    }

    __atomic_store_n(&storage_native_root_state, 2u, __ATOMIC_RELEASE);

    /* Prove that an owned global snapshot can perform a real root lookup. */
    rc = pros_rootfs_snapshot_acquire(&snapshot);
    if (rc == PROS_ROOTFS_OK) {
        rc = vfs_kernel_path_lookup(snapshot.mount, "/", &root_check);
        if (rc == PROS_VFS_OK &&
            (!root_check || root_check != snapshot.root ||
             root_check->mount != snapshot.mount ||
             root_check->type != PROS_VFS_NODE_DIRECTORY))
            rc = PROS_VFS_ECORRUPT;
    }
    if (root_check && vfs_vnode_put(root_check) != PROS_VFS_OK)
        rc = PROS_VFS_EIO;
    if (snapshot.active &&
        pros_rootfs_snapshot_release(&snapshot) != PROS_ROOTFS_OK)
        rc = PROS_VFS_EIO;
    if (rc != PROS_VFS_OK) {
        (void)pros_storage_unmount_native_root();
        return PROS_STORAGE_EIO;
    }

    return PROS_STORAGE_OK;
}

int pros_storage_unmount_native_root(void)
{
    uint32_t state;
    uint32_t expected;
    uint32_t operation_state;

    for (;;) {
        state = __atomic_load_n(&storage_native_root_state, __ATOMIC_ACQUIRE);
        if (state == 0u)
            return PROS_STORAGE_ENODEV;
        if (state == 1u || state == 5u || state == 6u || state == 8u)
            return PROS_STORAGE_EBUSY;

        if (state == 2u || state == 3u)
            operation_state = 5u; /* Serialize unpublish + filesystem drain. */
        else if (state == 4u)
            operation_state = 6u; /* Retry rollback after publish failure. */
        else if (state == 7u)
            operation_state = 8u; /* Retry rootfs drain finalization only. */
        else
            return PROS_STORAGE_EINVAL;

        expected = state;
        if (__atomic_compare_exchange_n(&storage_native_root_state, &expected,
                                        operation_state, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }

    if (operation_state == 6u) {
        int rc = prosenjitfs_unmount(&storage_native_root_fs);
        if (rc != PROSENJITFS_OK) {
            __atomic_store_n(&storage_native_root_state, 4u,
                             __ATOMIC_RELEASE);
            return storage_prosenjitfs_error(rc);
        }
        __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
        return PROS_STORAGE_OK;
    }

    if (operation_state == 8u) {
        if (pros_rootfs_complete_unmount(&storage_native_root_fs.mount) !=
            PROS_ROOTFS_OK) {
            __atomic_store_n(&storage_native_root_state, 7u,
                             __ATOMIC_RELEASE);
            return PROS_STORAGE_EIO;
        }
        __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
        return PROS_STORAGE_OK;
    }

    if (pros_rootfs_unpublish(&storage_native_root_fs.mount) !=
        PROS_ROOTFS_OK) {
        __atomic_store_n(&storage_native_root_state, 3u, __ATOMIC_RELEASE);
        return PROS_STORAGE_EIO;
    }

    {
        int rc = prosenjitfs_unmount(&storage_native_root_fs);
        if (rc != PROSENJITFS_OK) {
            __atomic_store_n(&storage_native_root_state, 3u,
                             __ATOMIC_RELEASE);
            return storage_prosenjitfs_error(rc);
        }
    }
    if (pros_rootfs_complete_unmount(&storage_native_root_fs.mount) !=
        PROS_ROOTFS_OK) {
        __atomic_store_n(&storage_native_root_state, 7u, __ATOMIC_RELEASE);
        return PROS_STORAGE_EIO;
    }

    __atomic_store_n(&storage_native_root_state, 0u, __ATOMIC_RELEASE);
    return PROS_STORAGE_OK;
}


int pros_storage_select_native_root(struct pros_block_device *boot_device,
                                    struct pros_partition *selected)
{
    struct pros_partition partitions[PROS_STORAGE_MAX_VOLUMES];
    struct pros_partition candidate;
    enum pros_partition_type table_type;
    uint32_t partition_count = 0u;
    uint32_t native_count = 0u;
    int rc;

    storage_root_last_stage = 0u;
    storage_root_last_error = PROS_STORAGE_EINVAL;
    if (!boot_device || !selected)
        return PROS_STORAGE_EINVAL;

    storage_root_last_stage = 1u;
    rc = storage_partition_table(boot_device, &table_type);
    if (rc != PROS_PARTITION_OK) {
        storage_root_last_error = rc;
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;
    }
    storage_root_last_stage = 2u;

    rc = storage_read_partitions(boot_device, table_type, partitions,
                                 PROS_STORAGE_MAX_VOLUMES,
                                 &partition_count);
    if (rc != PROS_PARTITION_OK) {
        storage_root_last_error = rc;
        storage_root_last_stage = 3u;
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;
    }
    storage_root_last_stage = 4u;

    for (uint32_t i = 0u; i < partition_count; ++i) {
        struct pros_partition_device view;
        enum pros_filesystem_type filesystem = PROS_FS_UNKNOWN;

        storage_root_last_stage = 10u + i;
        rc = partition_device_init(&view, boot_device, &partitions[i]);
        if (rc != PROS_PARTITION_OK) {
            storage_root_last_error = rc;
            return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
                   PROS_STORAGE_EINVAL;
        }

        /* Partitions smaller than the native v1 minimum cannot be root. */
        if (view.device.sector_count < PROSENJITFS_MIN_BLOCKS)
            continue;

        storage_root_last_stage = 20u + i;
        rc = vfs_probe_filesystem(&view.device, &filesystem);
        storage_root_last_error = rc;
        if (rc == PROS_VFS_ENOSYS || rc == PROS_VFS_ENOENT)
            continue;
        if (rc == PROS_VFS_ECORRUPT)
            return PROS_STORAGE_ECORRUPT;
        if (rc == PROS_VFS_EIO)
            return PROS_STORAGE_EIO;
        if (rc == PROS_VFS_EOVERFLOW)
            return PROS_STORAGE_EOVERFLOW;
        if (rc != PROS_VFS_OK)
            return PROS_STORAGE_EINVAL;

        /* A valid non-native partition is not a root candidate; keep scanning
         * because a later partition may contain the unique native filesystem. */
        if (filesystem != PROS_FS_PROSENJIT)
            continue;

        candidate = partitions[i];
        ++native_count;
        if (native_count > 1u)
            return PROS_STORAGE_EAMBIGUOUS;
    }

    if (native_count == 0u) {
        storage_root_last_stage = 30u;
        storage_root_last_error = PROS_STORAGE_ENOTSUP;
        return PROS_STORAGE_ENOTSUP;
    }

    *selected = candidate;
    storage_root_last_stage = 31u;
    storage_root_last_error = PROS_STORAGE_OK;
    return PROS_STORAGE_OK;
}


int pros_storage_mount_volume(struct pros_storage_volume *volume,
                              struct pros_vfs_mount *mount,
                              uint8_t read_only)
{
    if (!volume || !mount)
        return PROS_STORAGE_EINVAL;
    if (volume->filesystem != PROS_FS_PROVIDER || !volume->provider ||
        !volume->parent_device)
        return PROS_STORAGE_ENOTSUP;

    return pros_vfs_provider_mount_device(volume->provider, mount,
                                          volume->parent_device,
                                          &volume->device,
                                          &volume->partition, read_only) ==
                   PROS_VFS_OK
               ? PROS_STORAGE_OK : PROS_STORAGE_EIO;
}


int pros_storage_unmount_volume(struct pros_vfs_mount *mount)
{
    if (!mount || !mount->provider)
        return PROS_STORAGE_EINVAL;
    return pros_vfs_provider_unmount_device(mount) == PROS_VFS_OK
               ? PROS_STORAGE_OK : PROS_STORAGE_EIO;
}

int pros_storage_selftest(void)
{
    static struct storage_test_disk disk;
    struct pros_block_device device;
    struct pros_partition_device view;
    struct pros_partition selected;
    struct pros_partition expected;
    struct pros_storage_volume volumes[2];
    uint32_t count = 0u;

    for (uint32_t i = 0u; i < sizeof(disk.sectors); ++i)
        disk.sectors[i] = 0u;

    disk.fail_read_lba = UINT64_MAX;
    disk.sectors[510] = 0x55u;
    disk.sectors[511] = 0xAAu;
    storage_test_set_mbr_partition(&disk, 0u, 1u, 512u);
    storage_test_set_mbr_partition(&disk, 1u, 513u, 512u);

    if (block_device_init(&device, 512u, STORAGE_TEST_SECTORS,
                          storage_test_read, storage_test_write,
                          &disk) != PROS_BLOCK_OK ||
        block_device_set_flush(&device, storage_test_flush) != PROS_BLOCK_OK)
        return -1;

    /* FAT32-signature-only media is not admitted as a native root. */
    {
        uint8_t fat_boot_sector[512] = {0};
        fat_boot_sector[82] = 'F';
        fat_boot_sector[83] = 'A';
        fat_boot_sector[84] = 'T';
        fat_boot_sector[85] = '3';
        fat_boot_sector[86] = '2';
        fat_boot_sector[510] = 0x55u;
        fat_boot_sector[511] = 0xAAu;
        if (block_device_write(&device, 1u, 1u, fat_boot_sector) !=
            PROS_BLOCK_OK)
            return -2;
    }
    if (pros_storage_discover(&device, volumes, 2u, &count) !=
            PROS_STORAGE_OK || count != 0u)
        return -3;

    selected.first_lba = 0xA5A5u;
    selected.sector_count = 0x5A5Au;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ENOTSUP ||
        selected.first_lba != 0xA5A5u ||
        selected.sector_count != 0x5A5Au)
        return -4;

    /* Exercise the production ProsenjitFS formatter/probe, not a stub. */
    expected.first_lba = 1u;
    expected.sector_count = 512u;
    expected.mbr_type = 0x0Bu;
    expected.table_type = PROS_PARTITION_MBR;
    for (uint32_t i = 0u; i < sizeof(expected.type_guid); ++i)
        expected.type_guid[i] = 0u;
    if (partition_device_init(&view, &device, &expected) != PROS_PARTITION_OK ||
        prosenjitfs_format(&view.device) != PROSENJITFS_OK)
        return -5;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_OK ||
        selected.first_lba != expected.first_lba ||
        selected.sector_count != expected.sector_count)
        return -6;

    /* A later-partition I/O error cannot be hidden by an earlier match. */
    disk.fail_read_lba = 513u;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EIO ||
        selected.first_lba != 1u ||
        selected.sector_count != 512u)
        return -7;
    disk.fail_read_lba = UINT64_MAX;

    /*
     * A damaged native signature must not be downgraded to "unsupported"
     * and hidden by another valid candidate on the same boot device.
     */
    {
        uint8_t damaged[512] = { 'P', 'J', 'S', 'F', 'S', '0', '1', 0u };
        if (block_device_write(&device, 513u, 1u, damaged) != PROS_BLOCK_OK ||
            block_device_write(&device, 514u, 1u, damaged) != PROS_BLOCK_OK)
            return -8;
    }
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ECORRUPT ||
        selected.first_lba != 1u ||
        selected.sector_count != 512u)
        return -9;

    /* Two production-formatted native candidates must be rejected. */
    expected.first_lba = 513u;
    if (partition_device_init(&view, &device, &expected) != PROS_PARTITION_OK ||
        prosenjitfs_format(&view.device) != PROSENJITFS_OK)
        return -10;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EAMBIGUOUS ||
        selected.first_lba != 1u ||
        selected.sector_count != 512u)
        return -11;


    /*
     * Exercise the production mount/publication teardown path with a real
     * ProsenjitFS image. Keep one root snapshot across the first unmount:
     * unpublish must close new admissions while the existing snapshot pins
     * the mount, then permit teardown after that exact token is released.
     */
    {
        uint8_t empty_sector[512] = {0};
        struct pros_rootfs_snapshot held_snapshot = {0};

        /*
         * Formatting the second partition writes redundant superblocks at
         * partition-relative blocks 0 and 1 (device LBAs 513 and 514).
         * Clear both copies: a valid backup-only copy is intentionally
         * sufficient for ProsenjitFS discovery and would otherwise leave a
         * second root candidate, making the mount test ambiguous.
         */
        if (block_device_write(&device, 513u, 1u, empty_sector) !=
                PROS_BLOCK_OK ||
            block_device_write(&device, 514u, 1u, empty_sector) !=
                PROS_BLOCK_OK)
            return -12;
        if (pros_storage_select_native_root(&device, &selected) !=
                PROS_STORAGE_OK ||
            selected.first_lba != 1u ||
            selected.sector_count != 512u)
            return -20;

        /*
         * Fail the second read of the selected partition's primary
         * superblock: selection has already succeeded, so this exercises
         * the mount-failure rollback path rather than selector rejection.
         * A failed mount must leave no globally published root and must
         * release the storage mount state so a clean retry can succeed.
         */
        disk.fail_read_lba = 1u;
        disk.fail_read_lba_skip = 1u;
        if (pros_storage_mount_native_root(&device) != PROS_STORAGE_EIO)
            return -21;
        if (pros_rootfs_snapshot_acquire(&held_snapshot) !=
            PROS_ROOTFS_ENOENT)
            return -22;
        disk.fail_read_lba = UINT64_MAX;
        disk.fail_read_lba_skip = 0u;

        if (pros_storage_mount_native_root(&device) != PROS_STORAGE_OK)
            return -13;
        if (pros_storage_mount_native_root(&device) != PROS_STORAGE_EBUSY)
            return -14;
        if (pros_rootfs_snapshot_acquire(&held_snapshot) != PROS_ROOTFS_OK)
            return -15;
        if (pros_storage_unmount_native_root() != PROS_STORAGE_EBUSY)
            return -16;
        if (pros_rootfs_snapshot_release(&held_snapshot) != PROS_ROOTFS_OK)
            return -17;
        if (pros_storage_unmount_native_root() != PROS_STORAGE_OK)
            return -18;
        if (pros_rootfs_snapshot_acquire(&held_snapshot) != PROS_ROOTFS_ENOENT)
            return -19;
    }

    return PROS_STORAGE_OK;
}
