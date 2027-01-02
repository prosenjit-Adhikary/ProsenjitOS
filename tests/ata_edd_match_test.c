#include "ata_pio.h"

#include <stdio.h>
#include <string.h>

struct fake_pci_config {
    uint8_t bus, slot, function;
    uint32_t id_word;
    uint32_t class_word;
    uint32_t fail_offset;
    uint32_t reads;
};

static int fake_read32(void *context, uint8_t bus, uint8_t slot,
                       uint8_t function, uint8_t offset, uint32_t *value)
{
    struct fake_pci_config *fake = (struct fake_pci_config *)context;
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

static void make_locator(struct pros_boot_v1_bios_edd_path_locator *locator,
                         uint8_t channel, uint8_t drive)
{
    memset(locator, 0, sizeof(*locator));
    memcpy(locator->host_bus, "PCI", 4u);
    memcpy(locator->interface_type, "ATA", 4u);
    locator->interface_path[0] = 2u;
    locator->interface_path[1] = 3u;
    locator->interface_path[2] = 1u;
    locator->interface_path[3] = channel;
    locator->device_path[0] = drive;
}

static void make_isa_locator(struct pros_boot_v1_bios_edd_path_locator *locator,
                              uint16_t io_base, uint8_t drive)
{
    memset(locator, 0, sizeof(*locator));
    memcpy(locator->host_bus, "ISA", 4u);
    memcpy(locator->interface_type, "ATA", 4u);
    locator->interface_path[0] = (uint8_t)io_base;
    locator->interface_path[1] = (uint8_t)(io_base >> 8);
    locator->device_path[0] = drive;
}

static void make_device(struct pros_pci_device *device, uint8_t prog_if)
{
    memset(device, 0, sizeof(*device));
    device->bus = 2u;
    device->slot = 3u;
    device->function = 1u;
    device->vendor_id = 0x8086u;
    device->device_id = 0x7010u;
    device->class_code = 0x01u;
    device->subclass = 0x01u;
    device->prog_if = prog_if;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)


static uint32_t make_uefi_atapi_path(uint8_t *path, uint8_t channel,
                                     uint8_t unit)
{
    static const uint8_t acpi_root[] = {
        0x02u, 0x01u, 0x0Cu, 0x00u, /* ACPI root-bridge node */
        0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t pci[] = {
        0x01u, 0x01u, 0x06u, 0x00u, 1u, 3u
    };
    uint8_t atapi[] = {
        0x03u, 0x01u, 0x08u, 0x00u, channel, unit, 0u, 0u
    };
    static const uint8_t end[] = {0x7Fu, 0xFFu, 0x04u, 0x00u};
    uint32_t offset = 0u;

    memcpy(path + offset, acpi_root, sizeof(acpi_root));
    offset += sizeof(acpi_root);
    memcpy(path + offset, pci, sizeof(pci));
    offset += sizeof(pci);
    memcpy(path + offset, atapi, sizeof(atapi));
    offset += sizeof(atapi);
    memcpy(path + offset, end, sizeof(end));
    offset += sizeof(end);
    return offset;
}

static uint32_t make_uefi_sata_path(uint8_t *path)
{
    static const uint8_t acpi_root[] = {
        0x02u, 0x01u, 0x0Cu, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t pci[] = {
        0x01u, 0x01u, 0x06u, 0x00u, 1u, 3u
    };
    static const uint8_t sata[] = {
        0x03u, 0x12u, 0x0Au, 0x00u,
        0u, 0u, 0xFFu, 0xFFu, 0u, 0u
    };
    static const uint8_t end[] = {0x7Fu, 0xFFu, 0x04u, 0x00u};
    uint32_t offset = 0u;
    memcpy(path + offset, acpi_root, sizeof(acpi_root));
    offset += sizeof(acpi_root);
    memcpy(path + offset, pci, sizeof(pci));
    offset += sizeof(pci);
    memcpy(path + offset, sata, sizeof(sata));
    offset += sizeof(sata);
    memcpy(path + offset, end, sizeof(end));
    offset += sizeof(end);
    return offset;
}

int main(void)
{
    struct pros_boot_v1_bios_edd_path_locator locator;
    struct pros_pci_device devices[2];
    struct fake_pci_config fake = {
        .bus = 2u, .slot = 3u, .function = 1u,
        .id_word = 0x70108086u,
        .class_word = 0x01018A00u,
        .fail_offset = 0xFFFFFFFFu
    };
    uint16_t io_base = 0xAAAAu;
    uint8_t drive = 0xAAu;
    uint8_t uefi_path[64];
    uint32_t uefi_path_size;

    /*
     * UEFI Device Path ATAPI node: only a unique direct PCI compatibility-IDE
     * controller and LUN 0 may resolve to the native ATA task-file backend.
     */
    make_device(&devices[0], 0x8Au);
    fake.class_word = 0x01018A00u;
    fake.reads = 0u;
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x1F0u && drive == 0u && fake.reads == 2u);

    fake.reads = 0u;
    uefi_path_size = make_uefi_atapi_path(uefi_path, 1u, 1u);
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x170u && drive == 1u && fake.reads == 2u);

    io_base = 0xAAAAu; drive = 0xAAu;
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size - 1u, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_EINVAL);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);

    /* An unsupported multi-instance path and malformed node sizes reject. */
    uefi_path[uefi_path_size - 4u + 1u] = 0x01u;
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENOTSUP);
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    uefi_path[12u + 2u] = 3u;
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_EINVAL);
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    uefi_path[12u + 6u + 6u] = 1u; /* Nonzero ATAPI LUN. */
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENOTSUP);
    uefi_path_size = make_uefi_atapi_path(uefi_path, 2u, 0u);
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENOTSUP);
    uefi_path_size = make_uefi_sata_path(uefi_path);
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENOTSUP);

    /* A missing or ambiguous controller, stale inventory, native mode or
     * failed config read never changes the caller's output fields. */
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    uefi_path[12u + 5u] = 4u; /* PCI device number not present in inventory. */
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENODEV);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);
    uefi_path_size = make_uefi_atapi_path(uefi_path, 0u, 0u);
    devices[1] = devices[0];
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 2u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_EIO);
    devices[0].prog_if = 0x89u;
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_EIO);
    devices[0].prog_if = 0x8Bu;
    fake.class_word = 0x01018B00u; /* Primary channel in native mode. */
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_ENOTSUP);
    devices[0].prog_if = 0x8Au;
    fake.class_word = 0x01018A00u;
    fake.fail_offset = 0x08u;
    CHECK(pros_ata_pio_resolve_uefi_atapi_path(
        uefi_path, uefi_path_size, devices, 1u, fake_read32, &fake,
        &io_base, &drive) == PROS_ATA_EIO);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);
    fake.fail_offset = 0xFFFFFFFFu;

    /* ISA EDD3 reports the actual legacy task-file base, not a guessed
     * PCI channel. Both conventional channels must resolve without PCI reads. */
    make_isa_locator(&locator, 0x1F0u, 0u);
    locator.host_bus[3] = (uint8_t)' ';
    memset(locator.interface_type + 3u, ' ', 5u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, 0, 0u, 0, 0, &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x1F0u && drive == 0u);
    make_isa_locator(&locator, 0x170u, 1u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, 0, 0u, 0, 0, &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x170u && drive == 1u);
    io_base = 0xAAAAu; drive = 0xAAu;
    make_isa_locator(&locator, 0x1E8u, 0u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, 0, 0u, 0, 0, &io_base, &drive) == PROS_ATA_ENOTSUP);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);
    make_isa_locator(&locator, 0x1F0u, 0u);
    locator.interface_path[7] = 1u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, 0, 0u, 0, 0, &io_base, &drive) == PROS_ATA_EINVAL);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);
    make_isa_locator(&locator, 0x1F0u, 0u);
    locator.device_path[7] = 1u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, 0, 0u, 0, 0, &io_base, &drive) == PROS_ATA_EINVAL);

    /* UEFI resolver checks above intentionally performed their own PCI reads. */
    fake.reads = 0u;
    make_device(&devices[0], 0x8Au); /* Compat channels + bus-master capability. */
    make_locator(&locator, 0u, 0u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x1F0u && drive == 0u && fake.reads == 2u);

    /* SeaBIOS uses space-padded fixed-width EDD3 identifiers. */
    locator.host_bus[3] = (uint8_t)' ';
    memset(locator.interface_type + 3u, ' ', 5u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x1F0u && drive == 0u);
    fake.reads = 0u;
    make_locator(&locator, 1u, 1u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_OK);
    CHECK(io_base == 0x170u && drive == 1u && fake.reads == 2u);
    locator.interface_path[7] = 1u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EINVAL);
    make_locator(&locator, 1u, 1u);
    locator.device_path[1] = 1u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EINVAL);
    make_locator(&locator, 1u, 1u);

    /* A native-mode channel is never silently redirected to compatibility I/O. */
    fake.class_word = 0x01010E00u;
    devices[0].prog_if = 0x0Eu;
    make_locator(&locator, 1u, 0u);
    io_base = 0xAAAAu; drive = 0xAAu;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_ENOTSUP);
    CHECK(io_base == 0xAAAAu && drive == 0xAAu);

    /* Stale inventory and wrong live class are rejected. */
    fake.class_word = 0x01018A00u;
    devices[0].prog_if = 0x89u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EIO);
    devices[0].prog_if = 0x8Au;
    fake.class_word = 0x01028A00u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_ENOTSUP);
    fake.class_word = 0x01018A00u;

    /* Missing BDF, duplicate BDF, and identity changes fail closed. */
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 0u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EINVAL);
    devices[1] = devices[0];
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 2u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EIO);
    fake.id_word = 0x70118086u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_ENODEV);
    fake.id_word = 0x70108086u;

    /* PCI config read failure and malformed path data preserve outputs. */
    fake.fail_offset = 0x08u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EIO);
    fake.fail_offset = 0xFFFFFFFFu;
    locator.interface_path[3] = 2u;
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_EINVAL);
    locator.interface_path[3] = 0u;
    memcpy(locator.interface_type, "AHCI", 4u);
    CHECK(pros_ata_pio_resolve_edd3_legacy(
        &locator, devices, 1u, fake_read32, &fake, &io_base, &drive) == PROS_ATA_ENOTSUP);

    puts("EDD3 and UEFI legacy-IDE path resolver tests passed");
    return 0;
}
