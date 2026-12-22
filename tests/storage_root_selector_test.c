#include "storage.h"
#include "vfs.h"
#include "health.h"

#include <stdint.h>
#include <stdio.h>

#define ROOT_TEST_SECTORS 1025u

struct root_test_disk {
    uint8_t sectors[ROOT_TEST_SECTORS * 512u];
    uint64_t fail_read_lba;
};

static int root_test_read(struct pros_block_device *device, uint64_t lba,
                          uint32_t count, void *buffer)
{
    struct root_test_disk *disk =
        (struct root_test_disk *)device->private_data;

    if (!disk || !buffer || lba >= ROOT_TEST_SECTORS ||
        count > ROOT_TEST_SECTORS - lba)
        return PROS_BLOCK_EINVAL;
    if (disk->fail_read_lba >= lba &&
        disk->fail_read_lba - lba < count)
        return PROS_BLOCK_EIO;

    for (uint32_t i = 0u; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] = disk->sectors[lba * 512u + i];
    return PROS_BLOCK_OK;
}

static void root_test_set_partition(struct root_test_disk *disk,
                                    uint32_t index,
                                    uint32_t first_lba,
                                    uint32_t sectors)
{
    uint8_t *entry = disk->sectors + 446u + index * 16u;

    entry[4] = 0x83u;
    entry[8] = (uint8_t)first_lba;
    entry[9] = (uint8_t)(first_lba >> 8);
    entry[10] = (uint8_t)(first_lba >> 16);
    entry[11] = (uint8_t)(first_lba >> 24);
    entry[12] = (uint8_t)sectors;
    entry[13] = (uint8_t)(sectors >> 8);
    entry[14] = (uint8_t)(sectors >> 16);
    entry[15] = (uint8_t)(sectors >> 24);
}

static void root_test_mark_native(struct root_test_disk *disk,
                                  uint32_t partition_lba)
{
    static const uint8_t magic[8] = {
        'P', 'J', 'S', 'F', 'S', '0', '1', 0u
    };
    for (uint32_t i = 0u; i < sizeof(magic); ++i)
        disk->sectors[(uint64_t)partition_lba * 512u + i] = magic[i];
}

static void root_test_mark_provider(struct root_test_disk *disk,
                                    uint32_t partition_lba)
{
    static const uint8_t marker[8] = {
        'P', 'R', 'O', 'V', 'I', 'D', 'E', 'R'
    };
    for (uint32_t i = 0u; i < sizeof(marker); ++i)
        disk->sectors[(uint64_t)partition_lba * 512u + i] = marker[i];
}

static void root_test_mark_corrupt(struct root_test_disk *disk,
                                   uint32_t partition_lba)
{
    static const uint8_t damaged[8] = {
        'P', 'J', 'S', 'F', 'S', 'X', 'X', 0u
    };
    for (uint32_t i = 0u; i < sizeof(damaged); ++i)
        disk->sectors[(uint64_t)partition_lba * 512u + i] = damaged[i];
}

/* A narrow probe stub isolates selector policy; ProsenjitFS parsing has its
 * own production and adversarial test suite. */
int vfs_probe_filesystem(struct pros_block_device *device,
                         enum pros_filesystem_type *type)
{
    uint8_t sector[512];
    static const uint8_t magic[8] = {
        'P', 'J', 'S', 'F', 'S', '0', '1', 0u
    };
    uint32_t matching = 0u;

    if (!device || !type)
        return PROS_VFS_EINVAL;
    *type = PROS_FS_UNKNOWN;
    if (block_device_read(device, 0u, 1u, sector) != PROS_BLOCK_OK)
        return PROS_VFS_EIO;

    for (uint32_t i = 0u; i < sizeof(magic); ++i)
        if (sector[i] == magic[i])
            ++matching;
    if (matching == sizeof(magic)) {
        *type = PROS_FS_PROSENJIT;
        return PROS_VFS_OK;
    }
    if (sector[0] == 'P' && sector[1] == 'R' &&
        sector[2] == 'O' && sector[3] == 'V' &&
        sector[4] == 'I' && sector[5] == 'D' &&
        sector[6] == 'E' && sector[7] == 'R') {
        *type = PROS_FS_PROVIDER;
        return PROS_VFS_OK;
    }
    if (sector[0] == 'P' && sector[1] == 'J' && sector[2] == 'S' &&
        sector[3] == 'F' && sector[4] == 'S')
        return PROS_VFS_ECORRUPT;
    return PROS_VFS_ENOSYS;
}

/* block.c records failures through the kernel health interface. */
int pros_health_record(uint32_t severity, uint32_t category,
                       uint32_t source, uint32_t code, uint64_t value)
{
    (void)severity;
    (void)category;
    (void)source;
    (void)code;
    (void)value;
    return 0;
}

int main(void)
{
    static struct root_test_disk disk;
    struct pros_block_device device;
    struct pros_partition selected = {
        .first_lba = 0xA5A5u,
        .sector_count = 0x5A5Au
    };

    for (uint32_t i = 0u; i < sizeof(disk.sectors); ++i)
        disk.sectors[i] = 0u;
    disk.fail_read_lba = UINT64_MAX;
    disk.sectors[510] = 0x55u;
    disk.sectors[511] = 0xAAu;
    root_test_set_partition(&disk, 0u, 1u, 512u);
    root_test_set_partition(&disk, 1u, 513u, 512u);

    if (block_device_init(&device, 512u, ROOT_TEST_SECTORS,
                          root_test_read, 0, &disk) != PROS_BLOCK_OK)
        return 1;

    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ENOTSUP ||
        selected.first_lba != 0xA5A5u ||
        selected.sector_count != 0x5A5Au)
        return 2;

    /* A provider filesystem before the native partition must be skipped. */
    root_test_mark_provider(&disk, 1u);
    root_test_mark_native(&disk, 513u);
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_OK ||
        selected.first_lba != 513u || selected.sector_count != 512u)
        return 3;

    /* Two native candidates remain ambiguous, never first-match wins. */
    root_test_mark_native(&disk, 1u);
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EAMBIGUOUS)
        return 4;
    for (uint32_t i = 0u; i < 8u; ++i)
        disk.sectors[(uint64_t)513u * 512u + i] = 0u;
    /* A compatibility-filesystem signature alone is never a native root. */
    disk.sectors[512u] = 'F';
    disk.sectors[513u] = 'A';
    disk.sectors[514u] = 'T';
    disk.sectors[515u] = '3';
    disk.sectors[516u] = '2';
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ENOTSUP ||
        selected.first_lba != 0xA5A5u ||
        selected.sector_count != 0x5A5Au)
        return 7;

    root_test_mark_native(&disk, 1u);
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_OK ||
        selected.first_lba != 1u || selected.sector_count != 512u)
        return 5;

    disk.fail_read_lba = 513u;
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_EIO ||
        selected.first_lba != 1u || selected.sector_count != 512u)
        return 6;
    disk.fail_read_lba = UINT64_MAX;

    root_test_mark_native(&disk, 513u);
    {
        int ambiguity_rc = pros_storage_select_native_root(&device, &selected);
        if (ambiguity_rc != PROS_STORAGE_EAMBIGUOUS ||
            selected.first_lba != 1u || selected.sector_count != 512u) {
            fprintf(stderr,
                    "native-root ambiguity regression: rc=%d expected=%d selected=%llu/%llu stage=%u probe=%d\\n",
                    ambiguity_rc, PROS_STORAGE_EAMBIGUOUS,
                    (unsigned long long)selected.first_lba,
                    (unsigned long long)selected.sector_count,
                    pros_storage_root_last_stage(),
                    pros_storage_root_last_error());
            return 7;
        }
    }

    root_test_mark_corrupt(&disk, 513u);
    if (pros_storage_select_native_root(&device, &selected) !=
            PROS_STORAGE_ECORRUPT ||
        selected.first_lba != 1u || selected.sector_count != 512u)
        return 8;

    return 0;
}
