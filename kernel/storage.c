#include "storage.h"
#include "vfs_provider.h"
#include "ata_pio.h"
#include "prosenjitfs.h"
#include "abi/boot.h"
#include <stddef.h>


static int storage_fixed_ascii_eq(const uint8_t *field, uint32_t width,
                                  const char *value)
{
    uint32_t i = 0u;
    while (value[i] != '\0') {
        if (i >= width || field[i] != (uint8_t)value[i])
            return 0;
        ++i;
    }
    if (i >= width || field[i] != 0u)
        return 0;
    for (++i; i < width; ++i) {
        if (field[i] != 0u)
            return 0;
    }
    return 1;
}


int pros_storage_resolve_edd_locator(
    const struct pros_boot_v1_bios_edd_locator *locator,
    struct pros_ata_pio *ata_devices, uint32_t ata_count,
    struct pros_block_device **selected)
{
    const struct pros_boot_v1_bios_edd_locator *validated = 0;
    struct pros_ata_pio *candidate = 0;
    uint32_t matches = 0u;

    if (!locator || !selected || (!ata_devices && ata_count != 0u))
        return PROS_STORAGE_EINVAL;
    *selected = 0;
    if (pros_boot_v1_decode_bios_edd_locator(
            locator, sizeof(*locator), &validated) != 0)
        return PROS_STORAGE_EINVAL;

    for (uint32_t i = 0u; i < ata_count; ++i) {
        const struct pros_ata_device_identity *identity =
            &ata_devices[i].identity;
        if (identity->valid != 1u ||
            (identity->host_bus != PROS_ATA_IDENTITY_PCI &&
             identity->host_bus != PROS_ATA_IDENTITY_ISA) ||
            !ata_devices[i].block.read ||
            ata_devices[i].block.sector_size != validated->bytes_per_sector ||
            ata_devices[i].block.sector_count != validated->total_sectors)
            continue;
        candidate = &ata_devices[i];
        ++matches;
    }

    if (matches == 0u)
        return PROS_STORAGE_ENODEV;
    if (matches != 1u)
        return PROS_STORAGE_EAMBIGUOUS;

    *selected = &candidate->block;
    return PROS_STORAGE_OK;
}

int pros_storage_resolve_edd_path(
    const struct pros_boot_v1_bios_edd_path_locator *locator,
    struct pros_ata_pio *ata_devices, uint32_t ata_count,
    struct pros_block_device **selected)
{
    const struct pros_boot_v1_bios_edd_path_locator *validated = 0;
    struct pros_ata_pio *candidate = 0;
    uint32_t matches = 0u;

    if (!locator || !selected || (!ata_devices && ata_count != 0u))
        return PROS_STORAGE_EINVAL;
    *selected = 0;

    if (pros_boot_v1_decode_bios_edd_path_locator(
            locator, sizeof(*locator), &validated) != 0)
        return PROS_STORAGE_EINVAL;

    if (!storage_fixed_ascii_eq(validated->host_bus,
                                sizeof(validated->host_bus), "PCI") ||
        !storage_fixed_ascii_eq(validated->interface_type,
                                sizeof(validated->interface_type), "ATA"))
        return PROS_STORAGE_ENOTSUP;

    for (uint32_t i = 0u; i < ata_count; ++i) {
        const struct pros_ata_device_identity *identity =
            &ata_devices[i].identity;

        if (identity->valid != 1u ||
            identity->host_bus != PROS_ATA_IDENTITY_PCI ||
            identity->pci_bus != validated->interface_path[0] ||
            identity->pci_slot != validated->interface_path[1] ||
            identity->pci_function != validated->interface_path[2] ||
            identity->device != validated->device_path[0])
            continue;

        candidate = &ata_devices[i];
        ++matches;
    }

    if (matches == 0u)
        return PROS_STORAGE_ENODEV;
    /* Phoenix EDD 3.0 does not encode the IDE channel; never guess it. */
    if (matches != 1u)
        return PROS_STORAGE_EAMBIGUOUS;

    if (candidate->block.sector_size != validated->bytes_per_sector ||
        candidate->block.sector_count != validated->total_sectors ||
        !candidate->block.read)
        return PROS_STORAGE_EIDENTITY;

    *selected = &candidate->block;
    return PROS_STORAGE_OK;
}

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

#define STORAGE_TEST_SECTORS 257u

struct storage_test_disk {
    uint8_t sectors[STORAGE_TEST_SECTORS * 512u];
};

static int storage_test_read(struct pros_block_device *device,
                             uint64_t lba, uint32_t count, void *buffer)
{
    struct storage_test_disk *disk =
        (struct storage_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= STORAGE_TEST_SECTORS ||
        count > STORAGE_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;

    for (uint32_t i = 0u; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] = disk->sectors[lba * 512u + i];

    return PROS_BLOCK_OK;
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

    if (!boot_device || !selected)
        return PROS_STORAGE_EINVAL;

    rc = storage_partition_table(boot_device, &table_type);
    if (rc != PROS_PARTITION_OK)
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;

    rc = storage_read_partitions(boot_device, table_type, partitions,
                                 PROS_STORAGE_MAX_VOLUMES,
                                 &partition_count);
    if (rc != PROS_PARTITION_OK)
        return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
               rc == PROS_PARTITION_ENOTSUP ? PROS_STORAGE_ENOTSUP :
               PROS_STORAGE_EINVAL;

    for (uint32_t i = 0u; i < partition_count; ++i) {
        struct pros_partition_device view;
        enum pros_filesystem_type filesystem = PROS_FS_UNKNOWN;

        rc = partition_device_init(&view, boot_device, &partitions[i]);
        if (rc != PROS_PARTITION_OK)
            return rc == PROS_PARTITION_EIO ? PROS_STORAGE_EIO :
                   PROS_STORAGE_EINVAL;

        /* Partitions smaller than the native v1 minimum cannot be root. */
        if (view.device.sector_count < PROSENJITFS_MIN_BLOCKS)
            continue;

        rc = vfs_probe_filesystem(&view.device, &filesystem);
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

        if (filesystem != PROS_FS_PROSENJIT)
            return PROS_STORAGE_ENOTSUP;

        candidate = partitions[i];
        ++native_count;
        if (native_count > 1u)
            return PROS_STORAGE_EAMBIGUOUS;
    }

    if (native_count == 0u)
        return PROS_STORAGE_ENOTSUP;

    *selected = candidate;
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


static void storage_test_edd_path_checksum(
    struct pros_boot_v1_bios_edd_path_locator *locator)
{
    uint8_t *path = (uint8_t *)locator +
        offsetof(struct pros_boot_v1_bios_edd_path_locator, path_signature);
    uint8_t sum = 0u;

    locator->path_checksum = 0u;
    for (uint32_t i = 0u; i + 1u < PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH; ++i)
        sum = (uint8_t)(sum + path[i]);
    locator->path_checksum = (uint8_t)(0u - sum);
}

static int storage_edd_resolver_selftest(struct storage_test_disk *disk)
{
    struct pros_ata_pio ata_devices[2] = {0};
    struct pros_boot_v1_bios_edd_locator bed1 = {0};
    struct pros_boot_v1_bios_edd_path_locator locator = {0};
    struct pros_block_device *selected = 0;

    if (!disk)
        return PROS_STORAGE_EINVAL;
    locator.magic = PROSENJIT_BOOT_BIOS_EDD_PATH_MAGIC;
    locator.size = (uint16_t)sizeof(locator);
    locator.version = 1u;
    locator.source = PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD;
    locator.bios_drive = 0x80u;
    locator.edd_version = 0x30u;
    locator.bytes_per_sector = 512u;
    locator.edd_features = 0x0005u;
    locator.total_sectors = STORAGE_TEST_SECTORS;
    locator.path_signature = PROSENJIT_BOOT_BIOS_EDD_PATH_SIGNATURE;
    locator.path_length = PROSENJIT_BOOT_BIOS_EDD_PATH_LENGTH;
    locator.host_bus[0] = 'P';
    locator.host_bus[1] = 'C';
    locator.host_bus[2] = 'I';
    locator.interface_type[0] = 'A';
    locator.interface_type[1] = 'T';
    locator.interface_type[2] = 'A';
    locator.interface_path[0] = 0u;
    locator.interface_path[1] = 1u;
    locator.interface_path[2] = 1u;
    locator.device_path[0] = 0u;
    storage_test_edd_path_checksum(&locator);

    for (uint32_t i = 0u; i < 2u; ++i) {
        if (block_device_init(&ata_devices[i].block, 512u,
                              STORAGE_TEST_SECTORS, storage_test_read, 0,
                              disk) != PROS_BLOCK_OK)
            return PROS_STORAGE_EIO;
        ata_devices[i].drive = 0u;
        ata_devices[i].identity.valid = 1u;
        ata_devices[i].identity.host_bus = PROS_ATA_IDENTITY_PCI;
        ata_devices[i].identity.pci_bus = 0u;
        ata_devices[i].identity.pci_slot = 1u;
        ata_devices[i].identity.pci_function = 1u;
        ata_devices[i].identity.channel = (uint8_t)i;
        ata_devices[i].identity.device = 0u;
    }

    bed1.magic = PROSENJIT_BOOT_BIOS_EDD_MAGIC;
    bed1.size = (uint16_t)sizeof(bed1);
    bed1.version = 1u;
    bed1.source = PROSENJIT_BOOT_DEVICE_SOURCE_BIOS_EDD;
    bed1.bios_drive = 0x80u;
    bed1.edd_version = 0x21u;
    bed1.bytes_per_sector = 512u;
    bed1.edd_features = 1u;
    bed1.total_sectors = STORAGE_TEST_SECTORS;

    /* BED1 has no PCI path; identical capacities must remain ambiguous. */
    if (pros_storage_resolve_edd_locator(&bed1, ata_devices, 2u,
                                         &selected) != PROS_STORAGE_EAMBIGUOUS ||
        selected != 0)
        return PROS_STORAGE_EIO;
    if (pros_storage_resolve_edd_locator(&bed1, ata_devices, 1u,
                                         &selected) != PROS_STORAGE_OK ||
        selected != &ata_devices[0].block)
        return PROS_STORAGE_EIO;
    ata_devices[0].block.sector_count = STORAGE_TEST_SECTORS - 1u;
    if (pros_storage_resolve_edd_locator(&bed1, ata_devices, 1u,
                                         &selected) != PROS_STORAGE_ENODEV)
        return PROS_STORAGE_EIO;
    ata_devices[0].block.sector_count = STORAGE_TEST_SECTORS;
    bed1.edd_version = 0x20u;
    if (pros_storage_resolve_edd_locator(&bed1, ata_devices, 1u,
                                         &selected) != PROS_STORAGE_EINVAL)
        return PROS_STORAGE_EIO;
    bed1.edd_version = 0x21u;

    /* Channel is absent from the Phoenix path: same BDF+device is ambiguous. */
    ata_devices[1].block.sector_count = STORAGE_TEST_SECTORS + 1u;
    if (pros_storage_resolve_edd_path(&locator, ata_devices, 2u,
                                      &selected) != PROS_STORAGE_EAMBIGUOUS ||
        selected != 0)
        return PROS_STORAGE_EIO;

    if (pros_storage_resolve_edd_path(&locator, ata_devices, 1u,
                                      &selected) != PROS_STORAGE_OK ||
        selected != &ata_devices[0].block)
        return PROS_STORAGE_EIO;

    ata_devices[0].block.sector_count = STORAGE_TEST_SECTORS - 1u;
    if (pros_storage_resolve_edd_path(&locator, ata_devices, 1u,
                                      &selected) != PROS_STORAGE_EIDENTITY ||
        selected != 0)
        return PROS_STORAGE_EIO;
    ata_devices[0].block.sector_count = STORAGE_TEST_SECTORS;

    locator.interface_path[1] = 2u;
    storage_test_edd_path_checksum(&locator);
    if (pros_storage_resolve_edd_path(&locator, ata_devices, 1u,
                                      &selected) != PROS_STORAGE_ENODEV)
        return PROS_STORAGE_EIO;

    locator.interface_path[1] = 1u;
    locator.interface_type[0] = 'S';
    locator.interface_type[1] = 'C';
    locator.interface_type[2] = 'S';
    locator.interface_type[3] = 'I';
    storage_test_edd_path_checksum(&locator);
    if (pros_storage_resolve_edd_path(&locator, ata_devices, 1u,
                                      &selected) != PROS_STORAGE_ENOTSUP)
        return PROS_STORAGE_EIO;

    locator.path_checksum ^= 1u;
    if (pros_storage_resolve_edd_path(&locator, ata_devices, 1u,
                                      &selected) != PROS_STORAGE_EINVAL)
        return PROS_STORAGE_EIO;

    return PROS_STORAGE_OK;
}



#define STORAGE_ROOT_TEST_SECTORS 1025u

struct storage_root_test_disk {
    uint8_t sectors[STORAGE_ROOT_TEST_SECTORS * 512u];
    uint64_t fail_read_lba;
};

static int storage_root_test_read(struct pros_block_device *device,
                                  uint64_t lba, uint32_t count, void *buffer)
{
    struct storage_root_test_disk *disk =
        (struct storage_root_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= STORAGE_ROOT_TEST_SECTORS ||
        count > STORAGE_ROOT_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;
    if (disk->fail_read_lba >= lba &&
        disk->fail_read_lba - lba < count)
        return PROS_BLOCK_EIO;

    for (uint32_t i = 0u; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] = disk->sectors[lba * 512u + i];

    return PROS_BLOCK_OK;
}

static int storage_root_test_write(struct pros_block_device *device,
                                   uint64_t lba, uint32_t count,
                                   const void *buffer)
{
    struct storage_root_test_disk *disk =
        (struct storage_root_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= STORAGE_ROOT_TEST_SECTORS ||
        count > STORAGE_ROOT_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;

    for (uint32_t i = 0u; i < count * 512u; ++i)
        disk->sectors[lba * 512u + i] =
            ((const uint8_t *)buffer)[i];

    return PROS_BLOCK_OK;
}

static int storage_root_test_flush(struct pros_block_device *device)
{
    return device && device->private_data
        ? PROS_BLOCK_OK : PROS_BLOCK_EINVAL;
}

static void storage_root_test_set_partition(struct storage_root_test_disk *disk,
                                            uint32_t index,
                                            uint32_t first_lba,
                                            uint32_t sectors)
{
    uint8_t *entry = disk->sectors + 446u + index * 16u;

    entry[4] = 0xDAu;
    entry[8] = (uint8_t)first_lba;
    entry[9] = (uint8_t)(first_lba >> 8);
    entry[10] = (uint8_t)(first_lba >> 16);
    entry[11] = (uint8_t)(first_lba >> 24);
    entry[12] = (uint8_t)sectors;
    entry[13] = (uint8_t)(sectors >> 8);
    entry[14] = (uint8_t)(sectors >> 16);
    entry[15] = (uint8_t)(sectors >> 24);
}

static int storage_native_root_selftest(void)
{
    static struct storage_root_test_disk disk;
    struct pros_block_device device;
    struct pros_partition partitions[2] = {
        {
            .first_lba = 1u,
            .sector_count = 512u,
            .mbr_type = 0xDAu,
            .table_type = PROS_PARTITION_MBR
        },
        {
            .first_lba = 513u,
            .sector_count = 512u,
            .mbr_type = 0xDAu,
            .table_type = PROS_PARTITION_MBR
        }
    };
    struct pros_partition selected = {
        .first_lba = 0xA5A5u,
        .sector_count = 0x5A5Au
    };
    struct pros_partition_device view;

    for (uint32_t i = 0u; i < sizeof(disk.sectors); ++i)
        disk.sectors[i] = 0u;

    disk.fail_read_lba = UINT64_MAX;
    disk.sectors[510] = 0x55u;
    disk.sectors[511] = 0xAAu;
    storage_root_test_set_partition(&disk, 0u, 1u, 512u);
    storage_root_test_set_partition(&disk, 1u, 513u, 512u);

    if (block_device_init(&device, 512u, STORAGE_ROOT_TEST_SECTORS,
                          storage_root_test_read, storage_root_test_write,
                          &disk) != PROS_BLOCK_OK ||
        block_device_set_flush(&device, storage_root_test_flush) !=
            PROS_BLOCK_OK)
        return -1;

    /* Empty media must leave the output untouched. */
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ENOTSUP ||
        selected.first_lba != 0xA5A5u ||
        selected.sector_count != 0x5A5Au)
        return -2;

    if (partition_device_init(&view, &device, &partitions[0]) !=
            PROS_PARTITION_OK ||
        prosenjitfs_format(&view.device) != PROSENJITFS_OK)
        return -3;

    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_OK ||
        selected.first_lba != partitions[0].first_lba ||
        selected.sector_count != partitions[0].sector_count)
        return -4;

    /* A later partition I/O failure must not be hidden by the first match. */
    disk.fail_read_lba = 513u;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EIO ||
        selected.first_lba != partitions[0].first_lba ||
        selected.sector_count != partitions[0].sector_count)
        return -5;

    disk.fail_read_lba = UINT64_MAX;
    if (partition_device_init(&view, &device, &partitions[1]) !=
            PROS_PARTITION_OK ||
        prosenjitfs_format(&view.device) != PROSENJITFS_OK)
        return -6;

    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EAMBIGUOUS ||
        selected.first_lba != partitions[0].first_lba ||
        selected.sector_count != partitions[0].sector_count)
        return -7;

    return PROS_STORAGE_OK;
}

int pros_storage_selftest(void)
{
    static struct storage_test_disk disk;
    struct pros_block_device device;
    struct pros_storage_volume volumes[2];
    uint32_t count = 0u;

    for (uint32_t i = 0u; i < sizeof(disk.sectors); ++i)
        disk.sectors[i] = 0u;

    /* Valid MBR signature. */
    disk.sectors[510] = 0x55u;
    disk.sectors[511] = 0xAAu;

    /* One partition: type 0x0B, start LBA 1, length 256 sectors. */
    disk.sectors[446 + 4] = 0x0Bu;
    disk.sectors[446 + 8] = 1u;
    disk.sectors[446 + 12] = 0u;
    disk.sectors[446 + 13] = 1u;
    disk.sectors[446 + 14] = 0u;
    disk.sectors[446 + 15] = 0u;

    if (block_device_init(&device, 512u, STORAGE_TEST_SECTORS,
                           storage_test_read, 0, &disk) != PROS_BLOCK_OK)
        return -1;

    /*
     * Compatibility filesystem probes are intentionally absent from the
     * kernel. A partition with enough sectors but no ProsenjitFS superblock
     * must therefore produce no supported storage volume.
     */
    if (pros_storage_discover(&device, volumes, 2u, &count) !=
            PROS_STORAGE_OK || count != 0u)
        return -2;

    if (storage_edd_resolver_selftest(&disk) != PROS_STORAGE_OK)
        return -3;

    if (storage_native_root_selftest() != PROS_STORAGE_OK)
        return -4;

    return PROS_STORAGE_OK;
}
