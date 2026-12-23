#ifndef PROSENJIT_ATA_PIO_H
#define PROSENJIT_ATA_PIO_H

#include <stdint.h>
#include "block.h"

#define PROS_ATA_OK        0
#define PROS_ATA_ENODEV   -1
#define PROS_ATA_EINVAL   -2
#define PROS_ATA_EIO      -3
#define PROS_ATA_ETIMEOUT -4
#define PROS_ATA_ENOTSUP  -5
#define PROS_ATA_ENOSPC   -6

/* Reserve half of the 16-entry block registry for non-ATA transports. */
#define PROS_ATA_MAX_DISCOVERED_DEVICES 8u
#define PROS_ATA_IDENTITY_NONE 0u
#define PROS_ATA_IDENTITY_PCI  1u
#define PROS_ATA_IDENTITY_ISA  2u

struct pros_ata_device_identity {
    uint8_t valid;
    uint8_t host_bus;
    uint8_t pci_bus;
    uint8_t pci_slot;
    uint8_t pci_function;
    uint8_t channel;
    uint8_t device;
};

#define PROS_ATA_TRACE_DEPTH 64u

struct pros_pci_device;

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
    struct pros_ata_device_identity identity;
    uint8_t lba48;
    uint8_t flush_command;
    volatile uint32_t io_lock; /* Fail-fast serialization for ATA task-file I/O. */
    uint32_t last_io_stage;
    int32_t last_io_error;
    uint8_t last_io_status;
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

/* Probe one explicitly selected legacy/native IDE channel and device. */
int pros_ata_pio_probe_at(struct pros_ata_pio *ata, uint16_t io_base,
                          uint16_t ctrl_base, uint8_t drive);
/* Compatibility wrapper: primary channel, master device. */
int pros_ata_pio_probe(struct pros_ata_pio *ata);
int pros_ata_pio_set_pci_identity(struct pros_ata_pio *ata, uint8_t bus,
                                  uint8_t slot, uint8_t function,
                                  uint8_t channel);
/* Fails closed with PROS_ATA_ENOTSUP until read-only PCI resources exist. */
int pros_ata_pio_discover_pci(const struct pros_pci_device *pci_devices,
                              uint32_t pci_count,
                              struct pros_ata_pio *ata_devices,
                              uint32_t capacity, uint32_t *found);
int pros_ata_pio_selftest(void);

#endif
