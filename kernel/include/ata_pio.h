#ifndef PROSENJIT_ATA_PIO_H
#define PROSENJIT_ATA_PIO_H

#include <stdint.h>
#include "block.h"
#include "abi/boot.h"
#include "pci.h"

#define PROS_ATA_OK        0
#define PROS_ATA_ENODEV   -1
#define PROS_ATA_EINVAL   -2
#define PROS_ATA_EIO      -3
#define PROS_ATA_ETIMEOUT -4
#define PROS_ATA_ENOTSUP  -5

#define PROS_ATA_TRACE_DEPTH 64u

struct pros_ata_trace_event {
    uint64_t lba;
    uint32_t count;
    uint8_t write;
};

struct pros_ata_io_ops {
    void (*out8)(void *context, uint16_t port, uint8_t value);
    uint8_t (*in8)(void *context, uint16_t port);
    uint16_t (*in16)(void *context, uint16_t port);
    void (*out16)(void *context, uint16_t port, uint16_t value);
};

struct pros_ata_pio {
    struct pros_block_device block;
    uint16_t io_base;
    uint16_t ctrl_base;
    uint8_t drive;
    uint8_t lba48;
    uint8_t flush_command;
    volatile uint32_t io_lock; /* Fail-fast serialization for ATA task-file I/O. */
    struct pros_ata_trace_event trace[PROS_ATA_TRACE_DEPTH];
    uint32_t trace_count;
    uint32_t trace_head;
    /* NULL selects native x86 port I/O; tests may supply per-device ops. */
    const struct pros_ata_io_ops *io_ops;
    void *io_context;
};

void pros_ata_pio_trace_reset(struct pros_ata_pio *ata);
int pros_ata_pio_trace_find(const struct pros_ata_pio *ata, uint64_t lba,
                            uint8_t write, uint64_t *trace_lba,
                            uint32_t *trace_count);

/* Probe a BIOS EDD-matched legacy ATA channel and master/slave unit. */
typedef int (*pros_ata_pci_config_read_fn)(void *context, uint8_t bus,
                                           uint8_t slot, uint8_t function,
                                           uint8_t offset, uint32_t *value);
/* Resolve EDD3 ISA/ATA task-file bases directly, or EDD3 PCI/ATA paths only
 * against a unique, live, compatibility-mode IDE controller. Outputs remain
 * untouched on failure; ISA paths do not require a PCI inventory. */
int pros_ata_pio_resolve_edd3_legacy(
    const struct pros_boot_v1_bios_edd_path_locator *locator,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ata_pci_config_read_fn read_config32, void *read_context,
    uint16_t *io_base, uint8_t *drive);
/*
 * Resolve the narrowly supported UEFI PciRoot -> PCI IDE -> ATAPI device path.
 * Only a direct bus-0 compatibility-mode IDE controller and LUN 0 are
 * supported. Unknown nodes, bridges, native-mode channels, AHCI and NVMe
 * fail closed; output arguments are untouched on failure.
 */
int pros_ata_pio_resolve_uefi_atapi(
    const struct pros_boot_v1_uefi_path_locator *locator,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ata_pci_config_read_fn read_config32, void *read_context,
    uint16_t *io_base, uint8_t *drive);
int pros_ata_pio_probe_legacy(struct pros_ata_pio *ata,
                              uint16_t io_base, uint8_t drive);
/* Compatibility probe: primary-channel master. */
int pros_ata_pio_probe(struct pros_ata_pio *ata);
int pros_ata_pio_selftest(void);

#endif
