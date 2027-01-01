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

static struct pros_boot_v1_uefi_path_locator *make_uefi_locator(
    uint8_t *storage, uint32_t capacity, uint8_t channel, uint8_t unit,
    uint8_t include_hd)
{
    struct pros_boot_v1_uefi_path_locator *locator =
        (struct pros_boot_v1_uefi_path_locator *)storage;
    uint8_t *p = locator->path_bytes;
    uint32_t offset = 0u;

    memset(storage, 0, capacity);
    /* PciRoot(0), PNP0A03. */
    p[offset++] = 0x02u; p[offset++] = 0x01u;
    p[offset++] = 12u; p[offset++] = 0u;
    p[offset++] = 0xD0u; p[offset++] = 0x41u;
    p[offset++] = 0x03u; p[offset++] = 0x0Au;
    offset += 4u; /* UID 0. */

    /* QEMU PC/PIIX IDE path observed under OVMF: Pci(1,1). */
    p[offset++] = 0x01u; p[offset++] = 0x01u;
    p[offset++] = 6u; p[offset++] = 0u;
    p[offset++] = 1u; p[offset++] = 1u;

    /* ATAPI primary/secondary, master/slave, LUN 0. */
    p[offset++] = 0x03u; p[offset++] = 0x01u;
    p[offset++] = 8u; p[offset++] = 0u;
    p[offset++] = channel; p[offset++] = unit;
    p[offset++] = 0u; p[offset++] = 0u;

    if (include_hd) {
        p[offset++] = 0x04u; p[offset++] = 0x01u;
        p[offset++] = 42u; p[offset++] = 0u;
        offset += 38u;
    }

    p[offset++] = 0x7fu; p[offset++] = 0xffu;
    p[offset++] = 4u; p[offset++] = 0u;

    locator->magic = PROSENJIT_BOOT_UEFI_PATH_MAGIC;
    locator->size = (uint16_t)(sizeof(*locator) + offset);
    locator->version = 1u;
    locator->source = PROSENJIT_BOOT_DEVICE_SOURCE_UEFI;
    locator->path_size = (uint16_t)offset;
    locator->reserved = 0u;
    locator->flags = 0u;
    return locator;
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

    /*
     * UEFI device-path resolution is restricted to a direct-root PCI IDE
     * compatibility controller. Exercise both channels/units and malformed,
     * ambiguous, native-mode, stale-inventory and unsupported topology cases.
     */
    {
        uint8_t storage[sizeof(struct pros_boot_v1_uefi_path_locator) + 96u];
        struct pros_boot_v1_uefi_path_locator *uefi;
        struct pros_pci_device uefi_device;
        struct fake_pci_config uefi_fake = {
            .bus = 0u, .slot = 1u, .function = 1u,
            .id_word = 0x70108086u,
            .class_word = 0x01018A00u,
            .fail_offset = 0xFFFFFFFFu
        };
        uint16_t uefi_io = 0xAAAAu;
        uint8_t uefi_drive = 0xAAu;

        make_device(&uefi_device, 0x8Au);
        uefi_device.bus = 0u;
        uefi_device.slot = 1u;
        uefi_device.function = 1u;
        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 1u, 1u);
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_OK);
        CHECK(uefi_io == 0x1F0u && uefi_drive == 1u &&
              uefi_fake.reads == 2u);

        /* Reject a firmware path that points at a different live PCI BDF. */
        uefi_fake.reads = 0u;
        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 1u, 0u);
        uefi->path_bytes[12u + 5u] = 3u;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENODEV);

        uefi_fake.reads = 0u;
        uefi = make_uefi_locator(storage, sizeof(storage), 1u, 0u, 0u);
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_OK);
        CHECK(uefi_io == 0x170u && uefi_drive == 0u);

        /* Messaging subtype 2 is SCSI (not ATA) and must be rejected. */
        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 1u, 0u);
        uefi->path_bytes[12u + 6u + 1u] = 0x02u;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENOTSUP);

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        uefi->path_bytes[4] = 0x11u; /* Not PNP0A03/PNP0A08. */
        uefi_io = 0xAAAAu; uefi_drive = 0xAAu;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENOTSUP);
        CHECK(uefi_io == 0xAAAAu && uefi_drive == 0xAAu);

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        /* ATAPI LUN is the final two bytes of its node. */
        uefi->path_bytes[12u + 6u + 6u] = 1u;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENOTSUP);

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        uefi->path_bytes[12u + 6u + 4u] = 0u;
        /* A SATA/unknown controller path must not be treated as IDE. */
        uefi->path_bytes[12u + 6u + 1u] = 0x12u;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENOTSUP);
        uefi = make_uefi_locator(storage, sizeof(storage), 1u, 0u, 0u);
        uefi_fake.class_word = 0x01010E00u; /* Secondary channel in native mode. */
        uefi_device.prog_if = 0x0Eu;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_ENOTSUP);
        uefi_fake.class_word = 0x01018A00u;
        uefi_device.prog_if = 0x8Au;

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        uefi->path_size--;
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_EINVAL);

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        uefi->path_bytes[uefi->path_size - 3u] = 0x01u; /* End Instance is ambiguous. */
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 1u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_EINVAL);

        uefi = make_uefi_locator(storage, sizeof(storage), 0u, 0u, 0u);
        CHECK(pros_ata_pio_resolve_uefi_ide(
            uefi, &uefi_device, 0u, fake_read32, &uefi_fake,
            &uefi_io, &uefi_drive) == PROS_ATA_EINVAL);
    }

    puts("EDD3 and bounded UEFI PCI IDE/ATAPI resolver tests passed");
    return 0;
}
