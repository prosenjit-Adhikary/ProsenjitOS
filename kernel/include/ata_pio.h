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
    /* Shared by both units on one IDE channel; NULL uses io_lock. */
    volatile uint32_t *channel_lock;
    uint8_t transport_bus;
    uint8_t transport_slot;
    uint8_t transport_function;
    uint8_t transport_channel;
    uint8_t transport_device;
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
/* Probe an explicitly assigned, validated IDE channel and device. */
int pros_ata_pio_probe_at(struct pros_ata_pio *ata, uint16_t io_base,
                          uint16_t ctrl_base, uint8_t drive);
int pros_ata_pio_probe_at_shared(struct pros_ata_pio *ata, uint16_t io_base,
                                 uint16_t ctrl_base, uint8_t drive,
                                 volatile uint32_t *channel_lock);
typedef int (*pros_ata_pci_bar_read_fn)(
    void *context, const struct pros_pci_device *device, uint8_t bar_index,
    struct pros_pci_bar_assignment *assignment);
typedef int (*pros_ata_pci_probe_fn)(void *context, struct pros_ata_pio *ata,
                                     uint16_t command_port,
                                     uint16_t control_port, uint8_t drive);
/* One-shot discovery core; callbacks permit deterministic host fixtures. */
int pros_ata_pio_discover_pci_with_ops(
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ata_pci_config_read_fn read_config32, void *config_context,
    pros_ata_pci_bar_read_fn read_bar, void *bar_context,
    pros_ata_pci_probe_fn probe, void *probe_context,
    struct pros_ata_pio *devices, uint32_t capacity, uint32_t *count);
/* Production wrapper: bounded PCI scan, read-only BAR assignment and PIO IDENTIFY. */
int pros_ata_pio_discover_pci(struct pros_ata_pio *devices,
                              uint32_t capacity, uint32_t *count);
/* Match an EDD3 PCI locator to exactly one independently discovered ATA unit. */
int pros_ata_pio_match_edd3_pci_device(
    const struct pros_boot_v1_bios_edd_path_locator *locator,
    struct pros_ata_pio *devices, uint32_t count,
    struct pros_ata_pio **matched);
int pros_ata_pio_probe_legacy(struct pros_ata_pio *ata,
                              uint16_t io_base, uint8_t drive);
/* Compatibility probe: primary-channel master. */
int pros_ata_pio_probe(struct pros_ata_pio *ata);
int pros_ata_pio_selftest(void);

#endif
