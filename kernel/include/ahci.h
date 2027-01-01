#ifndef PROSENJIT_AHCI_H
#define PROSENJIT_AHCI_H

#include <stdint.h>
#include "block.h"
#include "dma.h"
#include "pci.h"

#define PROS_AHCI_OK        0
#define PROS_AHCI_EINVAL   -1
#define PROS_AHCI_ENODEV   -2
#define PROS_AHCI_EIO      -3
#define PROS_AHCI_ETIMEOUT -4
#define PROS_AHCI_ENOTSUP  -5
#define PROS_AHCI_ENOMEM   -6
#define PROS_AHCI_EBUSY    -7
#define PROS_AHCI_ESTATE   -8

#define PROS_AHCI_MAX_PORTS 32u
#define PROS_AHCI_TRANSFER_SECTORS 128u
#define PROS_AHCI_TRANSFER_BYTES (PROS_AHCI_TRANSFER_SECTORS * 512u)

/*
 * UEFI PCI nodes contain Device and Function but no Bus field. The resolver
 * accepts only one direct PCI node followed by one direct-attach SATA node;
 * it requires a unique device/function match across the complete PCI scan.
 * Bridges, port multipliers, ATAPI LUNs and ambiguous paths fail closed.
 */
typedef int (*pros_ahci_pci_config_read_fn)(
    void *context, uint8_t bus, uint8_t slot, uint8_t function,
    uint8_t offset, uint32_t *value);

struct pros_ahci_location {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t port;
};

/* Returns the unique AHCI HBA and SATA port selected by a complete UEFI path. */
int pros_ahci_resolve_uefi_sata_path(
    const void *device_path, uint32_t device_path_size,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ahci_pci_config_read_fn read_config32, void *read_context,
    struct pros_ahci_location *location);

struct pros_ahci_controller;

/*
 * One port uses four permanently pinned DMA allocations while active:
 * 1-KiB command list, 256-byte received-FIS area, command table, and a
 * 64-KiB bounded bounce buffer. All DMA allocations are below the current
 * backend's 1-GiB identity-mapped limit.
 */
struct pros_ahci_port {
    struct pros_block_device block;
    struct pros_ahci_controller *controller;
    struct pros_dma_buffer command_list;
    struct pros_dma_buffer received_fis;
    struct pros_dma_buffer command_table;
    struct pros_dma_buffer data_buffer;
    uint64_t sector_count;
    uint8_t port_number;
    uint8_t lba48;
    uint8_t flush_command;
    uint8_t active;
    uint8_t faulted;
    uint8_t resources_live;
    volatile uint32_t io_lock;
};

struct pros_ahci_controller {
    struct pros_pci_device pci;
    struct pros_pci_mmio_bar mapped_bar;
    volatile uint32_t *registers;
    struct pros_dma_device dma_device;
    struct pros_ahci_port ports[PROS_AHCI_MAX_PORTS];
    uint32_t implemented_ports;
    uint32_t port_count;
    uint8_t ready;
    uint8_t reserved[3];
};

/*
 * Initialization owns PCI memory decode, the AHCI memory mapping and HBA
 * handoff/reset. It does not probe every disk. Probe only the SATA port
 * selected by a validated UEFI Device Path, then pass its block device to
 * pros_storage_mount_native_root().
 */
int pros_ahci_controller_init(
    struct pros_ahci_controller *controller,
    const struct pros_pci_device *device);
int pros_ahci_probe_port(struct pros_ahci_controller *controller,
                         uint8_t port_number,
                         struct pros_block_device **block_device);

/*
 * End-to-end UEFI storage selection: resolve one direct-attach SATA path,
 * revalidate its PCI AHCI HBA, probe only the selected port, and register the
 * resulting stable block device. The caller then passes it to
 * pros_storage_mount_native_root(). The controller object must have static or
 * otherwise mount-lifetime storage; it owns the block callbacks and DMA state.
 */
int pros_ahci_discover_uefi_boot_device(
    const void *device_path, uint32_t device_path_size,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ahci_pci_config_read_fn read_config32, void *read_context,
    struct pros_ahci_controller *controller,
    struct pros_block_device **block_device);

/*
 * Shutdown is permitted only after the caller unmounts the device and
 * guarantees no block I/O can be in flight. DMA is released only after the
 * port engine is stopped and the controller can no longer access the buffers.
 */
int pros_ahci_controller_shutdown(struct pros_ahci_controller *controller);

#endif
