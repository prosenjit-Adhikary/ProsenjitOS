#include "ahci.h"

#include <stdio.h>
#include <string.h>

struct fake_pci {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint32_t id_word;
    uint32_t class_word;
    uint8_t fail_offset;
    uint32_t reads;
};

static int fake_read32(void *context, uint8_t bus, uint8_t slot,
                       uint8_t function, uint8_t offset, uint32_t *value)
{
    struct fake_pci *fake = (struct fake_pci *)context;
    if (!fake || !value || bus != fake->bus || slot != fake->slot ||
        function != fake->function)
        return PROS_PCI_ENODEV;
    ++fake->reads;
    if (offset == fake->fail_offset)
        return PROS_PCI_EIO;
    if (offset == 0x00u) {
        *value = fake->id_word;
        return PROS_PCI_OK;
    }
    if (offset == 0x08u) {
        *value = fake->class_word;
        return PROS_PCI_OK;
    }
    return PROS_PCI_EINVAL;
}

static void make_hba(struct pros_pci_device *device)
{
    memset(device, 0, sizeof(*device));
    device->bus = 2u;
    device->slot = 3u;
    device->function = 1u;
    device->vendor_id = 0x8086u;
    device->device_id = 0x2922u;
    device->class_code = 0x01u;
    device->subclass = 0x06u;
    device->prog_if = 0x01u;
}

static uint32_t make_path(uint8_t *path, uint16_t port,
                          uint16_t multiplier, uint16_t lun,
                          uint8_t include_partition)
{
    static const uint8_t acpi_root[] = {
        0x02u, 0x01u, 0x0Cu, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t pci[] = {
        0x01u, 0x01u, 0x06u, 0x00u, 1u, 3u
    };
    uint8_t sata[] = {
        0x03u, 0x12u, 0x0Au, 0x00u,
        (uint8_t)port, (uint8_t)(port >> 8),
        (uint8_t)multiplier, (uint8_t)(multiplier >> 8),
        (uint8_t)lun, (uint8_t)(lun >> 8)
    };
    uint8_t hard_drive[42] = {
        0x04u, 0x01u, 0x2Au, 0x00u
    };
    static const uint8_t end[] = {0x7Fu, 0xFFu, 0x04u, 0x00u};
    uint32_t offset = 0u;

    memcpy(path + offset, acpi_root, sizeof(acpi_root));
    offset += sizeof(acpi_root);
    memcpy(path + offset, pci, sizeof(pci));
    offset += sizeof(pci);
    memcpy(path + offset, sata, sizeof(sata));
    offset += sizeof(sata);
    if (include_partition) {
        memcpy(path + offset, hard_drive, sizeof(hard_drive));
        offset += sizeof(hard_drive);
    }
    memcpy(path + offset, end, sizeof(end));
    offset += sizeof(end);
    return offset;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
    uint8_t path[128];
    struct pros_pci_device devices[2];
    struct fake_pci fake = {
        .bus = 2u,
        .slot = 3u,
        .function = 1u,
        .id_word = 0x29228086u,
        .class_word = 0x01060100u,
        .fail_offset = 0xFFu
    };
    struct pros_ahci_location location = {0xAAu, 0xBBu, 0xCCu, 0xDDu};
    uint32_t size;

    make_hba(&devices[0]);
    size = make_path(path, 7u, 0xFFFFu, 0u, 1u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_OK);
    CHECK(location.bus == 2u && location.slot == 3u &&
          location.function == 1u && location.port == 7u);
    CHECK(fake.reads == 2u);

    /* The standard path may terminate directly at SATA or continue through
     * partition and file nodes. The HBA/port identity must stay the same. */
    location = (struct pros_ahci_location){0xAAu, 0xBBu, 0xCCu, 0xDDu};
    size = make_path(path, 0u, 0xFFFFu, 0u, 0u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_OK);
    CHECK(location.port == 0u);

    location = (struct pros_ahci_location){0xAAu, 0xBBu, 0xCCu, 0xDDu};
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size - 1u, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_EINVAL);
    CHECK(location.bus == 0xAAu && location.port == 0xDDu);

    /* Reserved port, unsupported multiplier, and ATAPI LUN are rejected. */
    size = make_path(path, 0xFFFFu, 0xFFFFu, 0u, 0u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_EINVAL);
    size = make_path(path, 32u, 0xFFFFu, 0u, 0u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_EINVAL);
    size = make_path(path, 1u, 0u, 0u, 0u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);
    size = make_path(path, 1u, 0xFFFFu, 1u, 0u);
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);

    /* Missing and ambiguous device/function matches fail closed. */
    size = make_path(path, 1u, 0xFFFFu, 0u, 0u);
    path[17u] = 4u; /* PCI Device number, absent from the inventory. */
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENODEV);
    size = make_path(path, 1u, 0xFFFFu, 0u, 0u);
    devices[1] = devices[0];
    devices[1].bus = 3u;
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 2u, fake_read32, &fake, &location) ==
        PROS_AHCI_EIO);

    /* An actual bridge chain is not misinterpreted as a direct PCI node. */
    size = make_path(path, 1u, 0xFFFFu, 0u, 0u);
    {
        uint8_t *second_pci = path + 18u;
        const uint8_t *end = path + size - 4u;
        const uint8_t pci_node[] = {0x01u, 0x01u, 0x06u, 0u, 2u, 4u};
        memmove(second_pci + sizeof(pci_node), second_pci,
                (size_t)(path + size - second_pci));
        memcpy(second_pci, pci_node, sizeof(pci_node));
        size += (uint32_t)sizeof(pci_node);
    }
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);

    /* Wrong controller type, stale class inventory, and config I/O fail. */
    size = make_path(path, 1u, 0xFFFFu, 0u, 0u);
    devices[1] = devices[0];
    devices[0].subclass = 0x01u;
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);
    devices[0].subclass = 0x06u;
    fake.class_word = 0x01060100u;
    devices[0].prog_if = 0x00u;
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);
    devices[0].prog_if = 0x01u;
    fake.class_word = 0x01060000u;
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_ENOTSUP);
    fake.class_word = 0x01060100u;
    fake.fail_offset = 0x08u;
    CHECK(pros_ahci_resolve_uefi_sata_path(
        path, size, devices, 1u, fake_read32, &fake, &location) ==
        PROS_AHCI_EIO);
    puts("UEFI SATA path and live AHCI BDF resolver tests passed");
    return 0;
}
