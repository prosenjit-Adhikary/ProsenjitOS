#include "acpi.h"

#define ACPI_SDT_HEADER_SIZE 36u
#define ACPI_MADT_FIXED_SIZE 44u
#define ACPI_SIG_APIC 0x43495041u /* "APIC" little-endian */

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64(const uint8_t *p)
{
    return (uint64_t)read_u32(p) | ((uint64_t)read_u32(p + 4) << 32);
}

static int all_zero(const uint8_t *p, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        if (p[i] != 0u)
            return 0;
    return 1;
}

static int valid_override_flags(uint16_t flags)
{
    uint16_t polarity = (uint16_t)(flags & 3u);
    uint16_t trigger = (uint16_t)((flags >> 2) & 3u);
    return polarity != 2u && trigger != 2u && (flags & 0xFFF0u) == 0u;
}

static int parse_processor(struct pros_acpi_madt *madt, uint32_t uid,
                           uint32_t apic_id, uint32_t flags)
{
    if ((flags & ~3u) != 0u)
        return PROS_ACPI_EFORMAT;
    for (uint32_t i = 0; i < madt->processor_count; ++i) {
        if (madt->processors[i].uid == uid ||
            madt->processors[i].apic_id == apic_id)
            return PROS_ACPI_EFORMAT;
    }
    if (madt->processor_count >= PROS_ACPI_MAX_PROCESSORS)
        return PROS_ACPI_ENOSPC;
    struct pros_acpi_processor *p =
        &madt->processors[madt->processor_count++];
    p->uid = uid;
    p->apic_id = apic_id;
    p->flags = flags;
    return PROS_ACPI_OK;
}

static int parse_ioapic(struct pros_acpi_madt *madt, const uint8_t *entry)
{
    struct pros_acpi_ioapic item;
    if (entry[2] != 12u || entry[3] != 0u)
        return PROS_ACPI_EFORMAT;
    item.id = entry[2];
    if (entry[3] != 0u)
        return PROS_ACPI_EFORMAT;
    item.address = read_u32(entry + 4);
    item.gsi_base = read_u32(entry + 8);
    if (item.address == 0u || (item.address & 0xFFFu) != 0u)
        return PROS_ACPI_EFORMAT;
    for (uint32_t i = 0; i < madt->ioapic_count; ++i) {
        const struct pros_acpi_ioapic *old = &madt->ioapics[i];
        if (old->id == item.id || old->address == item.address ||
            old->gsi_base == item.gsi_base)
            return PROS_ACPI_EFORMAT;
    }
    if (madt->ioapic_count >= PROS_ACPI_MAX_IOAPICS)
        return PROS_ACPI_ENOSPC;
    madt->ioapics[madt->ioapic_count++] = item;
    return PROS_ACPI_OK;
}

static int parse_override(struct pros_acpi_madt *madt,
                          const uint8_t *entry)
{
    struct pros_acpi_interrupt_override item;
    if (entry[2] != 10u || !valid_override_flags(read_u16(entry + 8)))
        return PROS_ACPI_EFORMAT;
    item.bus = entry[4];
    item.source = entry[5];
    item.gsi = read_u32(entry + 4);
    item.flags = read_u16(entry + 8);
    for (uint32_t i = 0; i < madt->override_count; ++i) {
        const struct pros_acpi_interrupt_override *old =
            &madt->overrides[i];
        if (old->bus == item.bus && old->source == item.source)
            return PROS_ACPI_EFORMAT;
    }
    if (madt->override_count >= PROS_ACPI_MAX_OVERRIDES)
        return PROS_ACPI_ENOSPC;
    madt->overrides[madt->override_count++] = item;
    return PROS_ACPI_OK;
}

int pros_acpi_parse_madt(const void *table, uint32_t available,
                         struct pros_acpi_madt *out)
{
    const uint8_t *bytes = (const uint8_t *)table;
    struct pros_acpi_madt parsed = {0};
    uint32_t length;
    uint8_t checksum = 0u;

    if (!table || !out)
        return PROS_ACPI_EINVAL;
    for (uint32_t i = 0; i < sizeof(*out); ++i)
        ((uint8_t *)out)[i] = 0u;

    if (available < ACPI_MADT_FIXED_SIZE)
        return PROS_ACPI_EBOUNDS;
    if (read_u32(bytes) != ACPI_SIG_APIC)
        return PROS_ACPI_EFORMAT;
    length = read_u32(bytes + 4);
    if (length < ACPI_MADT_FIXED_SIZE || length > available)
        return PROS_ACPI_EBOUNDS;
    for (uint32_t i = 0; i < length; ++i)
        checksum = (uint8_t)(checksum + bytes[i]);
    if (checksum != 0u)
        return PROS_ACPI_ECHECKSUM;

    parsed.local_apic_address = read_u32(bytes + ACPI_SDT_HEADER_SIZE);
    parsed.flags = read_u32(bytes + ACPI_SDT_HEADER_SIZE + 4u);
    if (parsed.local_apic_address == 0u ||
        (parsed.local_apic_address & 0xFFFu) != 0u ||
        (parsed.flags & ~1u) != 0u)
        return PROS_ACPI_EFORMAT;

    uint32_t offset = ACPI_MADT_FIXED_SIZE;
    uint8_t lapic_override_seen = 0u;
    while (offset < length) {
        const uint8_t *entry = bytes + offset;
        uint8_t type, size;
        int rc = PROS_ACPI_OK;
        if (length - offset < 2u)
            return PROS_ACPI_EBOUNDS;
        type = entry[0];
        size = entry[1];
        if (size < 2u || (uint32_t)size > length - offset)
            return PROS_ACPI_EBOUNDS;

        switch (type) {
        case 0u: /* Processor Local APIC */
            if (size != 8u || (entry[3] & ~3u) != 0u)
                return PROS_ACPI_EFORMAT;
            rc = parse_processor(&parsed, entry[2], entry[3], read_u32(entry + 4));
            break;
        case 1u: /* I/O APIC */
            if (size != 12u)
                return PROS_ACPI_EFORMAT;
            rc = parse_ioapic(&parsed, entry);
            break;
        case 2u: /* Interrupt Source Override */
            if (size != 10u)
                return PROS_ACPI_EFORMAT;
            rc = parse_override(&parsed, entry);
            break;
        case 5u: /* Local APIC Address Override */
            if (size != 12u || !all_zero(entry + 2, 2u) ||
                lapic_override_seen)
                return PROS_ACPI_EFORMAT;
            lapic_override_seen = 1u;
            parsed.local_apic_address = read_u64(entry + 4);
            if (parsed.local_apic_address == 0u ||
                (parsed.local_apic_address & 0xFFFu) != 0u)
                return PROS_ACPI_EFORMAT;
            break;
        case 9u: /* Processor Local x2APIC */
            if (size != 16u || read_u16(entry + 2) != 0u ||
                (read_u32(entry + 8) & ~3u) != 0u)
                return PROS_ACPI_EFORMAT;
            rc = parse_processor(&parsed, read_u32(entry + 12),
                                read_u32(entry + 4), read_u32(entry + 8));
            break;
        default:
            /* Unknown records are safely skipped using their validated size. */
            break;
        }
        if (rc != PROS_ACPI_OK)
            return rc;
        offset += size;
    }

    if (offset != length)
        return PROS_ACPI_EBOUNDS;
    *out = parsed;
    return PROS_ACPI_OK;
}
