#ifndef PROSENJIT_PCI_H
#define PROSENJIT_PCI_H

#include <stdint.h>

#define PROS_PCI_OK 0
#define PROS_PCI_EINVAL -1
#define PROS_PCI_ENOSPC -2
#define PROS_PCI_EUNSUPPORTED -3
#define PROS_PCI_EIO -4
#define PROS_PCI_ENODEV -5
#define PROS_PCI_ENOCAP -6
#define PROS_PCI_EQUARANTINED -7
#define PROS_PCI_MAX_DEVICES 256u

#define PROS_PCI_USB_UHCI 1u
#define PROS_PCI_USB_OHCI 2u
#define PROS_PCI_USB_EHCI 3u
#define PROS_PCI_USB_XHCI 4u

#define PROS_PCI_IDE_CLASS 0x01u
#define PROS_PCI_IDE_SUBCLASS 0x01u

struct pros_pci_ide_interface {
    uint8_t primary_native_mode;
    uint8_t primary_switchable;
    uint8_t secondary_native_mode;
    uint8_t secondary_switchable;
    uint8_t bus_master_capable;
};

struct pros_pci_ide_channel_resources {
    uint16_t command_port;
    uint16_t control_port;
    uint8_t native_mode;
};


struct pros_pci_device {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t header_type;
};

struct pros_pci_bar {
    uint64_t base;
    uint64_t size;
    uint8_t is_io;
    uint8_t is_64bit;
    uint8_t prefetchable;
};

/* Read-only programmed BAR identity; intentionally carries no size/extent. */
struct pros_pci_bar_assignment {
    uint64_t base;
    uint16_t command;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t bar_index;
    uint8_t is_io;
    uint8_t is_64bit;
    uint8_t prefetchable;
};

/* Read-only PCI MSI/MSI-X capability metadata; no interrupt state is changed. */
struct pros_pci_interrupt_caps {
    uint8_t msi_present;
    uint8_t msi_enabled;
    uint8_t msi_64bit;
    uint8_t msi_mask_capable;
    uint16_t msi_max_vectors;
    uint8_t msix_present;
    uint8_t msix_enabled;
    uint8_t msix_function_mask;
    uint16_t msix_table_size;
    uint8_t msix_table_bir;
    uint32_t msix_table_offset;
    uint8_t msix_pba_bir;
    uint32_t msix_pba_offset;
};

struct pros_pci_mmio_bar {
    uint64_t physical_address;
    uint64_t virtual_address;
    uint64_t size;
};

int pci_config_read32(uint8_t bus, uint8_t slot, uint8_t function,
                      uint8_t offset, uint32_t *value);
int pci_config_write32(uint8_t bus, uint8_t slot, uint8_t function,
                       uint8_t offset, uint32_t value);
int pci_scan(struct pros_pci_device *devices, uint32_t capacity,
             uint32_t *count);
/* Find a conventional PCI capability; returns its config-space offset. */
int pci_find_capability(const struct pros_pci_device *device,
                        uint8_t capability_id, uint8_t *offset);
/* Read-only MSI/MSI-X discovery; this does not enable interrupt delivery. */
int pci_get_interrupt_capabilities(
    const struct pros_pci_device *device,
    struct pros_pci_interrupt_caps *caps);
/* Read current BAR assignment without writing config space; no extent is implied. */
int pci_read_bar_assignment(const struct pros_pci_device *device,
                            uint8_t bar_index,
                            struct pros_pci_bar_assignment *assignment);
/* Decode PCI IDE ProgIF capability without changing controller mode. */
int pci_ide_interface_decode(const struct pros_pci_device *device,
                             struct pros_pci_ide_interface *interface_info);
/* Decode compatibility/native channel ports from read-only assigned BARs. */
int pci_ide_channel_resources_decode(
    const struct pros_pci_ide_interface *interface_info, uint8_t primary,
    const struct pros_pci_bar_assignment *command_bar,
    const struct pros_pci_bar_assignment *control_bar,
    struct pros_pci_ide_channel_resources *resources);

/* Explicit proof required before the destructive BAR sizing transaction. */
struct pros_pci_quiesce_proof {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t ownership_claimed;
    uint8_t bus_master_disabled;
    uint8_t device_halted;
};
/* Restore failure quarantines the BDF for the remainder of boot. */
int pci_get_bar_quiesced(const struct pros_pci_device *device,
                         uint8_t bar_index,
                         const struct pros_pci_quiesce_proof *proof,
                         struct pros_pci_bar *bar);
/* Enable memory decoding without granting bus-master DMA permission. */
int pci_enable_memory_space(const struct pros_pci_device *device);
/* Map an already validated BAR resource snapshot; does not re-size the BAR. */
int pci_map_mmio_bar_resource(const struct pros_pci_device *device,
                              const struct pros_pci_bar *bar,
                              struct pros_pci_mmio_bar *mapped);
/* Map a page-aligned window within a previously sized BAR without mapping its unused extent. */
int pci_map_mmio_bar_range(const struct pros_pci_device *device,
                           uint8_t bar_index, const struct pros_pci_bar *bar,
                           uint64_t offset, uint64_t length,
                           struct pros_pci_mmio_bar *mapped);
/* Map only the AHCI 1.3 Generic Host Control register prefix (00h..2Bh).
 * This does not establish the full ABAR extent or permit port-register access. */
int pci_map_ahci_global_registers(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment,
    struct pros_pci_mmio_bar *mapped);
/* Map only the first NVMe register page from a read-only BAR0 snapshot. */
int pci_map_nvme_register_page(const struct pros_pci_device *device,
                               const struct pros_pci_bar_assignment *assignment,
                               struct pros_pci_mmio_bar *mapped);
/* Map only the first xHCI bootstrap page from a read-only assigned BAR snapshot. */
int pci_map_mmio_bar_bootstrap_page(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment,
    struct pros_pci_mmio_bar *mapped);
void pci_unmap_mmio_bar(struct pros_pci_mmio_bar *mapped);
/* Toggle bus-master DMA permission while preserving other PCI command bits. */
int pci_enable_bus_master(const struct pros_pci_device *device);
int pci_disable_bus_master(const struct pros_pci_device *device);
/* Enable the PCI memory-space and bus-master command bits for a device. */
int pci_enable_memory_and_bus_master(const struct pros_pci_device *device);
/* Classify a PCI USB host controller by class/subclass/programming interface. */
int pci_usb_controller_type(const struct pros_pci_device *device,
                            uint8_t *controller_type);
int pci_selftest(void);

#ifdef PROSENJIT_HOST_TEST
struct pros_pci_config_test_backend {
    int (*read32)(void *context, uint8_t bus, uint8_t slot,
                  uint8_t function, uint8_t offset, uint32_t *value);
    int (*write32)(void *context, uint8_t bus, uint8_t slot,
                   uint8_t function, uint8_t offset, uint32_t value);
    void *context;
};
int pci_host_test_set_config_backend(
    const struct pros_pci_config_test_backend *backend);
#endif

#endif
