#include "ahci.h"
#include "paging.h"

#define AHCI_PCI_COMMAND_MEMORY 0x0002u
#define AHCI_PCI_COMMAND_MASTER 0x0004u
#define AHCI_ABAR_PROBE_BYTES 0x1000u
#define AHCI_ABAR_ALIGNMENT 0x400u
#define AHCI_REG_CAP 0x00u
#define AHCI_REG_GHC 0x04u
#define AHCI_REG_PI  0x0Cu
#define AHCI_REG_VS  0x10u
#define AHCI_REG_CAP2 0x24u

static uint32_t ahci_mmio_read32(uint64_t base, uint32_t offset)
{
    volatile const uint32_t *reg =
        (volatile const uint32_t *)(uintptr_t)(base + offset);
    uint32_t value = *reg;
    __asm__ volatile ("lfence" : : : "memory");
    return value;
}

int pros_ahci_is_controller(const struct pros_pci_device *device)
{
    if (!device || device->slot >= 32u || device->function >= 8u)
        return 0;
    return device->class_code == PROS_AHCI_PCI_CLASS &&
           device->subclass == PROS_AHCI_PCI_SUBCLASS &&
           device->prog_if == PROS_AHCI_PCI_PROGIF &&
           (device->header_type & 0x7Fu) == 0u;
}

int pros_ahci_validate_pci_command(uint16_t command)
{
    if ((command & AHCI_PCI_COMMAND_MEMORY) == 0u)
        return PROS_AHCI_EMEMORY_DISABLED;
    if ((command & AHCI_PCI_COMMAND_MASTER) != 0u)
        return PROS_AHCI_EDMA_ACTIVE;
    return PROS_AHCI_OK;
}

int pros_ahci_validate_live_identity(const struct pros_pci_device *device,
                                     uint32_t live_class_word,
                                     uint32_t live_header_word)
{
    uint8_t live_header_type = (uint8_t)((live_header_word >> 16) & 0x7Fu);
    if (!pros_ahci_is_controller(device))
        return PROS_AHCI_ENODEV;
    if ((uint8_t)(live_class_word >> 24) != device->class_code ||
        (uint8_t)(live_class_word >> 16) != device->subclass ||
        (uint8_t)(live_class_word >> 8) != device->prog_if ||
        live_header_type != (device->header_type & 0x7Fu) ||
        live_header_type != 0u)
        return PROS_AHCI_ENODEV;
    return PROS_AHCI_OK;
}

int pros_ahci_decode_hba(uint32_t capabilities, uint32_t ghc,
                         uint32_t implemented_ports, uint32_t version,
                         uint32_t capabilities2,
                         struct pros_ahci_hba_info *info)
{
    uint32_t port_field;
    uint32_t valid_port_mask;
    uint32_t ports;
    uint32_t slots;
    uint32_t major;
    uint32_t count = 0u;

    if (!info)
        return PROS_AHCI_EINVAL;
    *info = (struct pros_ahci_hba_info){0};

    if (capabilities == UINT32_MAX || ghc == UINT32_MAX ||
        version == UINT32_MAX || capabilities2 == UINT32_MAX)
        return PROS_AHCI_EIO;
    /* HR=1 means the HBA reset has not completed; do not consume its state. */
    if ((ghc & PROS_AHCI_GHC_HR) != 0u)
        return PROS_AHCI_ESTATE;
    if ((ghc & PROS_AHCI_GHC_AE) == 0u)
        return PROS_AHCI_EIO;

    port_field = capabilities & 0x1Fu;
    ports = port_field + 1u;
    slots = ((capabilities >> 8) & 0x1Fu) + 1u;
    major = (version >> 16) & 0xFFFFu;

    if (ports == 0u || ports > PROS_AHCI_MAX_PORTS ||
        slots == 0u || slots > 32u || major == 0u)
        return PROS_AHCI_EUNSUPPORTED;

    valid_port_mask = ports == 32u ? UINT32_MAX :
                      ((1u << ports) - 1u);
    if ((implemented_ports & ~valid_port_mask) != 0u)
        return PROS_AHCI_EIO;

    for (uint32_t bits = implemented_ports; bits != 0u; bits >>= 1)
        count += bits & 1u;
    if (count > ports)
        return PROS_AHCI_EUNSUPPORTED;

    info->capabilities = capabilities;
    info->capabilities2 = capabilities2;
    info->version = version;
    info->implemented_ports = implemented_ports;
    info->port_count = (uint8_t)count;
    info->command_slots = (uint8_t)slots;
    info->supports_64bit_dma =
        (uint8_t)((capabilities & PROS_AHCI_CAP_S64A) != 0u);
    info->supports_ncq =
        (uint8_t)((capabilities & PROS_AHCI_CAP_SNCQ) != 0u);
    return PROS_AHCI_OK;
}

static int ahci_assignment_matches_device(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment)
{
    return device && assignment &&
           assignment->bar_index == PROS_AHCI_ABAR_INDEX &&
           assignment->bus == device->bus &&
           assignment->slot == device->slot &&
           assignment->function == device->function &&
           assignment->vendor_id == device->vendor_id &&
           assignment->device_id == device->device_id;
}

static int ahci_assignment_unchanged(
    const struct pros_pci_bar_assignment *before,
    const struct pros_pci_bar_assignment *after)
{
    return before && after &&
           before->base == after->base &&
           before->command == after->command &&
           before->vendor_id == after->vendor_id &&
           before->device_id == after->device_id &&
           before->bus == after->bus &&
           before->slot == after->slot &&
           before->function == after->function &&
           before->bar_index == after->bar_index &&
           before->is_io == after->is_io &&
           before->is_64bit == after->is_64bit &&
           before->prefetchable == after->prefetchable;
}

int pros_ahci_probe_pci(const struct pros_pci_device *device,
                        struct pros_ahci_hba_info *info)
{
    struct pros_pci_bar_assignment bar = {0};
    struct pros_pci_bar_assignment verify = {0};
    struct pros_pci_bar_assignment after = {0};
    struct pros_ahci_hba_info result = {0};
    uint64_t mapped = 0u;
    uint32_t live_class_word = 0u;
    uint32_t live_header_word = 0u;
    uint32_t after_class_word = 0u;
    uint32_t after_header_word = 0u;
    uint32_t capabilities;
    uint32_t ghc;
    uint32_t ports;
    uint32_t version;
    uint32_t capabilities2;
    int rc;

    if (!device || !info)
        return PROS_AHCI_EINVAL;
    *info = (struct pros_ahci_hba_info){0};
    if (!pros_ahci_is_controller(device))
        return PROS_AHCI_ENODEV;
    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x08u, &live_class_word) != PROS_PCI_OK ||
        pci_config_read32(device->bus, device->slot, device->function,
                          0x0Cu, &live_header_word) != PROS_PCI_OK)
        return PROS_AHCI_EIO;
    if (pros_ahci_validate_live_identity(device, live_class_word,
                                         live_header_word) != PROS_AHCI_OK)
        return PROS_AHCI_ENODEV;

    rc = pci_read_bar_assignment(device, PROS_AHCI_ABAR_INDEX, &bar);
    if (rc != PROS_PCI_OK)
        return rc == PROS_PCI_EUNSUPPORTED ?
               PROS_AHCI_EUNSUPPORTED : PROS_AHCI_EIO;

    if (!ahci_assignment_matches_device(device, &bar) || bar.is_io ||
        bar.is_64bit || bar.prefetchable || bar.base == 0u ||
        (bar.base & (AHCI_ABAR_ALIGNMENT - 1u)) != 0u ||
        bar.base > UINT64_MAX - AHCI_ABAR_PROBE_BYTES)
        return PROS_AHCI_EIO;

    /* Never take over a controller whose DMA may already be active. */
    rc = pros_ahci_validate_pci_command(bar.command);
    if (rc != PROS_AHCI_OK)
        return rc;

    rc = pci_read_bar_assignment(device, PROS_AHCI_ABAR_INDEX, &verify);
    if (rc != PROS_PCI_OK || !ahci_assignment_matches_device(device, &verify) ||
        !ahci_assignment_unchanged(&bar, &verify))
        return PROS_AHCI_EIO;

    if (paging_map_mmio_region(bar.base, AHCI_ABAR_PROBE_BYTES, &mapped) != 0)
        return PROS_AHCI_EIO;

    capabilities = ahci_mmio_read32(mapped, AHCI_REG_CAP);
    ghc = ahci_mmio_read32(mapped, AHCI_REG_GHC);
    ports = ahci_mmio_read32(mapped, AHCI_REG_PI);
    version = ahci_mmio_read32(mapped, AHCI_REG_VS);
    capabilities2 = ahci_mmio_read32(mapped, AHCI_REG_CAP2);

    /* Recheck PCI resource identity while the read-only MMIO mapping is live.
     * Always unmap before reporting an unstable or unreadable BAR snapshot. */
    rc = pci_read_bar_assignment(device, PROS_AHCI_ABAR_INDEX, &after);
    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x08u, &after_class_word) != PROS_PCI_OK ||
        pci_config_read32(device->bus, device->slot, device->function,
                          0x0Cu, &after_header_word) != PROS_PCI_OK)
        rc = PROS_AHCI_EIO;
    paging_unmap_mmio_region(mapped, AHCI_ABAR_PROBE_BYTES);
    mapped = 0u;
    if (rc != PROS_PCI_OK || !ahci_assignment_matches_device(device, &after) ||
        !ahci_assignment_unchanged(&bar, &after) ||
        pros_ahci_validate_live_identity(device, after_class_word,
                                         after_header_word) != PROS_AHCI_OK)
        return PROS_AHCI_EIO;

    rc = pros_ahci_decode_hba(capabilities, ghc, ports, version,
                              capabilities2, &result);
    if (rc != PROS_AHCI_OK)
        return rc;

    result.abar_physical = bar.base;
    result.bus = device->bus;
    result.slot = device->slot;
    result.function = device->function;
    *info = result;
    return PROS_AHCI_OK;
}
