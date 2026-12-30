#include "driver_class.h"

int pros_driver_class_validate(enum pros_device_class class_id)
{
    return class_id <= PROS_DEVICE_CLASS_AUDIO ? PROS_DRIVER_OK
                                               : PROS_DRIVER_EINVAL;
}

int pros_driver_class_has_contract(enum pros_device_class class_id)
{
    switch (class_id) {
    case PROS_DEVICE_CLASS_INPUT:
    case PROS_DEVICE_CLASS_DISPLAY:
    case PROS_DEVICE_CLASS_NETWORK:
        return PROS_DRIVER_OK;
    case PROS_DEVICE_CLASS_STORAGE:
    case PROS_DEVICE_CLASS_SERIAL:
    case PROS_DEVICE_CLASS_USB:
    case PROS_DEVICE_CLASS_AUDIO:
        return PROS_DRIVER_ENOTSUP;
    case PROS_DEVICE_CLASS_OTHER:
    default:
        return PROS_DRIVER_EINVAL;
    }
}


/*
 * Hardware-ID capability catalogue. It describes known device classes and
 * actual implementation depth; matching a generic class entry never implies
 * that a usable physical driver has been installed or bound.
 */
static const struct pros_driver_hwid_entry driver_hwid_catalogue[] = {
    {
        "i8042 PS/2 keyboard",
        "Native platform INPUT driver; IRQ1 probe/remove lifecycle",
        { PROS_DRIVER_BUS_PLATFORM, 0x8042u, 0x0001u, 0x09u, 0x00u, 0x00u },
        PROS_DEVICE_CLASS_INPUT, PROS_DRIVER_HWID_NATIVE
    },
    {
        "PCI xHCI USB host controller",
        "Controller ownership/probe and USB MSC pieces; no complete HID enumeration",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x0Cu, 0x03u, 0x30u },
        PROS_DEVICE_CLASS_USB, PROS_DRIVER_HWID_PARTIAL
    },
    {
        "PCI Ethernet controller",
        "Class identification only; no production physical NIC driver",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x02u, 0u, 0u },
        PROS_DEVICE_CLASS_NETWORK, PROS_DRIVER_HWID_CLASS_ONLY
    },
    {
        "PCI AHCI SATA controller",
        "Class identification only; ATA PIO remains the implemented storage path",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x01u, 0x06u, 0x01u },
        PROS_DEVICE_CLASS_STORAGE, PROS_DRIVER_HWID_CLASS_ONLY
    },
    {
        "PCI NVMe controller",
        "Class identification only; no NVMe queue driver",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x01u, 0x08u, 0x02u },
        PROS_DEVICE_CLASS_STORAGE, PROS_DRIVER_HWID_CLASS_ONLY
    },
    {
        "PCI High Definition Audio controller",
        "Class identification only; no hardware audio driver",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x04u, 0x03u, 0x00u },
        PROS_DEVICE_CLASS_AUDIO, PROS_DRIVER_HWID_CLASS_ONLY
    },
    {
        "PCI VGA-compatible controller",
        "Class identification only; boot framebuffer is a separate firmware path",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x03u, 0x00u, 0x00u },
        PROS_DEVICE_CLASS_DISPLAY, PROS_DRIVER_HWID_CLASS_ONLY
    },
    {
        "PCI serial controller",
        "Class identification only; no generic UART PCI driver",
        { PROS_DRIVER_BUS_PCI, 0u, 0u, 0x07u, 0u, 0u },
        PROS_DEVICE_CLASS_SERIAL, PROS_DRIVER_HWID_CLASS_ONLY
    }
};

static int driver_hwid_field_matches(uint32_t expected, uint32_t actual)
{
    return expected == 0u || expected == actual;
}

static int driver_hwid_matches(const struct pros_driver_id *match,
                               const struct pros_driver_id *hwid)
{
    if (match->bus != hwid->bus)
        return 0;
    return driver_hwid_field_matches(match->vendor_id, hwid->vendor_id) &&
           driver_hwid_field_matches(match->device_id, hwid->device_id) &&
           driver_hwid_field_matches(match->class_code, hwid->class_code) &&
           driver_hwid_field_matches(match->subclass, hwid->subclass) &&
           driver_hwid_field_matches(match->prog_if, hwid->prog_if);
}

static uint32_t driver_hwid_specificity(const struct pros_driver_id *match)
{
    return (match->vendor_id != 0u ? 64u : 0u) +
           (match->device_id != 0u ? 64u : 0u) +
           (match->class_code != 0u ? 16u : 0u) +
           (match->subclass != 0u ? 8u : 0u) +
           (match->prog_if != 0u ? 4u : 0u);
}

uint32_t pros_driver_hwid_count(void)
{
    return (uint32_t)(sizeof(driver_hwid_catalogue) /
                      sizeof(driver_hwid_catalogue[0]));
}

int pros_driver_hwid_get(uint32_t index, struct pros_driver_hwid_entry *out)
{
    if (!out || index >= pros_driver_hwid_count())
        return PROS_DRIVER_EINVAL;
    *out = driver_hwid_catalogue[index];
    return PROS_DRIVER_OK;
}

int pros_driver_hwid_lookup(const struct pros_driver_id *hwid,
                            struct pros_driver_hwid_entry *out)
{
    uint32_t best = 0u;
    int found = 0;
    if (!hwid || !out || hwid->bus == PROS_DRIVER_BUS_NONE)
        return PROS_DRIVER_EINVAL;

    for (uint32_t i = 0u; i < pros_driver_hwid_count(); ++i) {
        const struct pros_driver_hwid_entry *candidate =
            &driver_hwid_catalogue[i];
        uint32_t score;
        if (!driver_hwid_matches(&candidate->match, hwid))
            continue;
        score = driver_hwid_specificity(&candidate->match);
        if (!found || score > best) {
            *out = *candidate;
            best = score;
            found = 1;
        }
    }
    return found ? PROS_DRIVER_OK : PROS_DRIVER_ENODEV;
}

int pros_driver_hwid_selftest(void)
{
    struct pros_driver_hwid_entry entry;
    struct pros_driver_id hwid = {
        PROS_DRIVER_BUS_PLATFORM, 0x8042u, 0x0001u, 0x09u, 0x00u, 0x00u
    };
    if (pros_driver_hwid_lookup(&hwid, &entry) != PROS_DRIVER_OK ||
        entry.class_id != PROS_DEVICE_CLASS_INPUT ||
        entry.support != PROS_DRIVER_HWID_NATIVE)
        return -1;

    hwid = (struct pros_driver_id) {
        PROS_DRIVER_BUS_PCI, 0x1B36u, 0x000Du, 0x0Cu, 0x03u, 0x30u
    };
    if (pros_driver_hwid_lookup(&hwid, &entry) != PROS_DRIVER_OK ||
        entry.class_id != PROS_DEVICE_CLASS_USB ||
        entry.support != PROS_DRIVER_HWID_PARTIAL)
        return -2;

    hwid = (struct pros_driver_id) {
        PROS_DRIVER_BUS_PCI, 0x144Du, 0xA808u, 0x01u, 0x08u, 0x02u
    };
    if (pros_driver_hwid_lookup(&hwid, &entry) != PROS_DRIVER_OK ||
        entry.class_id != PROS_DEVICE_CLASS_STORAGE ||
        entry.support != PROS_DRIVER_HWID_CLASS_ONLY)
        return -3;

    hwid = (struct pros_driver_id) {
        PROS_DRIVER_BUS_PCI, 0x10ECu, 0x8168u, 0x02u, 0x00u, 0x00u
    };
    if (pros_driver_hwid_lookup(&hwid, &entry) != PROS_DRIVER_OK ||
        entry.class_id != PROS_DEVICE_CLASS_NETWORK ||
        entry.support != PROS_DRIVER_HWID_CLASS_ONLY)
        return -4;

    hwid = (struct pros_driver_id) {
        PROS_DRIVER_BUS_PCI, 0xFFFFu, 0xFFFFu, 0xFFu, 0xFFu, 0xFFu
    };
    if (pros_driver_hwid_lookup(&hwid, &entry) != PROS_DRIVER_ENODEV)
        return -5;

    if (pros_driver_hwid_get(pros_driver_hwid_count(), &entry) !=
        PROS_DRIVER_EINVAL)
        return -6;
    return PROS_DRIVER_OK;
}

