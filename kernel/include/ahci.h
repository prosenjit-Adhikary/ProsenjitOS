#ifndef PROSENJIT_AHCI_H
#define PROSENJIT_AHCI_H

#include <stdint.h>
#include "pci.h"

#define PROS_AHCI_OK          0
#define PROS_AHCI_EINVAL     -1
#define PROS_AHCI_ENODEV     -2
#define PROS_AHCI_EUNSUPPORTED -3
#define PROS_AHCI_EIO        -4
#define PROS_AHCI_ESTATE     -5
#define PROS_AHCI_EMEMORY_DISABLED -6
#define PROS_AHCI_EDMA_ACTIVE      -7

#define PROS_AHCI_MAX_PORTS 32u
#define PROS_AHCI_PCI_CLASS  0x01u
#define PROS_AHCI_PCI_SUBCLASS 0x06u
#define PROS_AHCI_PCI_PROGIF 0x01u
#define PROS_AHCI_ABAR_INDEX 5u
#define PROS_AHCI_GHC_AE     0x80000000u
#define PROS_AHCI_GHC_HR     0x00000001u
#define PROS_AHCI_CAP_S64A   0x80000000u
#define PROS_AHCI_CAP_SNCQ   0x40000000u

struct pros_ahci_hba_info {
    uint64_t abar_physical;
    uint32_t capabilities;
    uint32_t capabilities2;
    uint32_t version;
    uint32_t implemented_ports;
    uint8_t port_count;
    uint8_t command_slots;
    uint8_t supports_64bit_dma;
    uint8_t supports_ncq;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
};

/* Validate read-only PCI Command prerequisites; never changes PCI state. */
int pros_ahci_validate_pci_command(uint16_t command);

/* Exact cached PCI class match; no vendor-specific matching or mode switching. */
int pros_ahci_is_controller(const struct pros_pci_device *device);
/* Revalidate live class/subclass/ProgIF and header-type config registers. */
int pros_ahci_validate_live_identity(const struct pros_pci_device *device,
                                     uint32_t live_class_word,
                                     uint32_t live_header_word);

/* Pure validation of the read-only HBA register snapshot. */
int pros_ahci_decode_hba(uint32_t capabilities, uint32_t ghc,
                         uint32_t implemented_ports, uint32_t version,
                         uint32_t capabilities2,
                         struct pros_ahci_hba_info *info);

/*
 * Read-only controller admission. Requires firmware-enabled MMIO decode and
 * bus mastering disabled. Maps only the first ABAR page, reads global HBA
 * registers, then unmaps. It never starts command engines or enables DMA/IRQs.
 */
int pros_ahci_probe_pci(const struct pros_pci_device *device,
                        struct pros_ahci_hba_info *info);

#endif
