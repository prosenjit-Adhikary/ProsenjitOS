#ifndef PROSENJIT_STORAGE_H
#define PROSENJIT_STORAGE_H

#include <stdint.h>
#include "block.h"
#include "partition.h"
#include "vfs.h"

#define PROS_STORAGE_OK        0
#define PROS_STORAGE_EINVAL   -1
#define PROS_STORAGE_EIO      -2
#define PROS_STORAGE_EOVERFLOW -3
#define PROS_STORAGE_ENOTSUP -4
#define PROS_STORAGE_ENODEV -5
#define PROS_STORAGE_EAMBIGUOUS -6
#define PROS_STORAGE_EIDENTITY -7
#define PROS_STORAGE_ECORRUPT -8
#define PROS_STORAGE_EBUSY -9

#define PROS_STORAGE_MAX_VOLUMES 8u

struct pros_vfs_provider;
struct pros_ata_pio;
struct pros_boot_v1_bios_edd_locator;
struct pros_boot_v1_bios_edd_path_locator;

/*
 * Keep discovered volume entries at a stable address: the embedded partition
 * block-device view stores a back-pointer to its containing view object.
 */
struct pros_storage_volume {
    struct pros_block_device *parent_device;
    struct pros_vfs_provider *provider;
    struct pros_partition partition;
    struct pros_partition_device device;
    enum pros_filesystem_type filesystem;
};

int pros_storage_discover(struct pros_block_device *device,
                          struct pros_storage_volume *volumes,
                          uint32_t capacity,
                          uint32_t *count);
/* Resolve an untrusted Phoenix EDD 3.0 PCI/ATA path to one probed device. */
/* BED1 has no path: accept only one capacity/sector-size match. */
int pros_storage_resolve_edd_locator(
    const struct pros_boot_v1_bios_edd_locator *locator,
    struct pros_ata_pio *ata_devices, uint32_t ata_count,
    struct pros_block_device **selected);
int pros_storage_resolve_edd_path(
    const struct pros_boot_v1_bios_edd_path_locator *locator,
    struct pros_ata_pio *ata_devices, uint32_t ata_count,
    struct pros_block_device **selected);

/* Candidate selector only; caller owns boot-device identity/authenticity. */
int pros_storage_select_native_root(struct pros_block_device *boot_device,
                                    struct pros_partition *selected);
/* Mount and publish the selected native root; snapshots pin its vnode lifetime. */
int pros_storage_mount_native_root(struct pros_block_device *boot_device);
int pros_storage_unmount_native_root(void);
uint32_t pros_storage_root_last_stage(void);
int pros_storage_root_last_error(void);

int pros_storage_mount_volume(struct pros_storage_volume *,
                              struct pros_vfs_mount *, uint8_t read_only);
int pros_storage_unmount_volume(struct pros_vfs_mount *);
int pros_storage_selftest(void);

#endif
