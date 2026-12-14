#include "acpi_madt.h"

#define ACPI_SDT_HEADER_SIZE 36u
#define ACPI_MADT_FIXED_SIZE 44u

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4u) << 32);
}

static int checksum_valid(const uint8_t *bytes, size_t length)
{
    uint8_t sum = 0u;
    for (size_t i = 0u; i < length; ++i)
        sum = (uint8_t)(sum + bytes[i]);
    return sum == 0u;
}

static int iso_flags_valid(uint16_t flags)
{
    uint16_t polarity = flags & 0x3u;
    uint16_t trigger = (flags >> 2) & 0x3u;
    /* ACPI encodings 2 are reserved for both polarity and trigger. */
    return polarity != 2u && trigger != 2u && (flags & 0xFFF0u) == 0u;
}

static int cpu_add(struct pros_acpi_madt_info *info,
                   uint32_t uid, uint32_t apic_id, uint32_t flags,
                   uint8_t x2apic)
{
    if ((flags & ~(PROS_ACPI_MADT_CPU_ENABLED |
                   PROS_ACPI_MADT_CPU_ONLINE_CAPABLE)) != 0u)
        return PROS_ACPI_MADT_EFORMAT;
    for (uint32_t i = 0u; i < info->cpu_count; ++i) {
        if (info->cpus[i].apic_id == apic_id ||
            info->cpus[i].processor_uid == uid)
            return PROS_ACPI_MADT_EDUPLICATE;
    }
    if (info->cpu_count >= PROS_ACPI_MADT_MAX_CPUS)
        return PROS_ACPI_MADT_ENOSPC;
    struct pros_acpi_madt_cpu *cpu = &info->cpus[info->cpu_count++];
    cpu->processor_uid = uid;
    cpu->apic_id = apic_id;
    cpu->flags = flags;
    cpu->x2apic = x2apic;
    return PROS_ACPI_MADT_OK;
}

static int nmi_add(struct pros_acpi_madt_info *info, uint32_t processor_uid,
                   uint8_t all_processors, uint16_t flags, uint8_t lint)
{
    if (lint > 1u || all_processors > 1u || !iso_flags_valid(flags))
        return PROS_ACPI_MADT_EFORMAT;
    for (uint32_t i = 0u; i < info->nmi_count; ++i) {
        const struct pros_acpi_madt_nmi *nmi = &info->nmis[i];
        if (nmi->lint == lint &&
            (nmi->all_processors || all_processors ||
             nmi->processor_uid == processor_uid))
            return PROS_ACPI_MADT_EDUPLICATE;
    }
    if (info->nmi_count >= PROS_ACPI_MADT_MAX_NMIS)
        return PROS_ACPI_MADT_ENOSPC;
    struct pros_acpi_madt_nmi *nmi = &info->nmis[info->nmi_count++];
    nmi->processor_uid = processor_uid;
    nmi->flags = flags;
    nmi->lint = lint;
    nmi->all_processors = all_processors;
    return PROS_ACPI_MADT_OK;
}

int pros_acpi_madt_has_lint_nmi(const struct pros_acpi_madt_info *info,
                                uint32_t processor_uid, uint8_t lint)
{
    if (!info || lint > 1u || info->nmi_count > PROS_ACPI_MADT_MAX_NMIS)
        return 0;
    for (uint32_t i = 0u; i < info->nmi_count; ++i) {
        const struct pros_acpi_madt_nmi *nmi = &info->nmis[i];
        if (nmi->lint == lint &&
            (nmi->all_processors || nmi->processor_uid == processor_uid))
            return 1;
    }
    return 0;
}

int pros_acpi_madt_find_lint_nmi(const struct pros_acpi_madt_info *info,
                                 uint32_t processor_uid, uint8_t lint,
                                 uint16_t *flags_out)
{
    uint8_t found = 0u;
    uint16_t flags = 0u;
    if (!info || !flags_out || lint > 1u ||
        info->nmi_count > PROS_ACPI_MADT_MAX_NMIS)
        return -1;
    for (uint32_t i = 0u; i < info->nmi_count; ++i) {
        const struct pros_acpi_madt_nmi *nmi = &info->nmis[i];
        if (nmi->lint > 1u || nmi->all_processors > 1u ||
            !iso_flags_valid(nmi->flags))
            return -1;
        if (nmi->lint != lint ||
            (!nmi->all_processors && nmi->processor_uid != processor_uid))
            continue;
        if (found)
            return -1;
        found = 1u;
        flags = nmi->flags;
    }
    if (found)
        *flags_out = flags;
    return found ? 1 : 0;
}

int pros_acpi_madt_parse(const void *table, size_t available_bytes,
                         struct pros_acpi_madt_info *out)
{
    const uint8_t *bytes = (const uint8_t *)table;
    struct pros_acpi_madt_info parsed = {0};
    uint32_t length;

    if (!bytes || !out) return PROS_ACPI_MADT_EINVAL;
    if (available_bytes < ACPI_MADT_FIXED_SIZE)
        return PROS_ACPI_MADT_EBOUNDS;
    if (bytes[0] != 'A' || bytes[1] != 'P' ||
        bytes[2] != 'I' || bytes[3] != 'C')
        return PROS_ACPI_MADT_EFORMAT;

    length = read_le32(bytes + 4u);
    if (length < ACPI_MADT_FIXED_SIZE ||
        length > PROS_ACPI_MADT_MAX_LENGTH)
        return PROS_ACPI_MADT_EFORMAT;
    if ((size_t)length > available_bytes)
        return PROS_ACPI_MADT_EBOUNDS;
    if (!checksum_valid(bytes, length))
        return PROS_ACPI_MADT_ECHECKSUM;

    parsed.local_apic_address = read_le32(bytes + ACPI_SDT_HEADER_SIZE);
    parsed.flags = read_le32(bytes + ACPI_SDT_HEADER_SIZE + 4u);
    if (parsed.local_apic_address == 0u ||
        (parsed.local_apic_address & 0xFFFu) != 0u ||
        (parsed.flags & ~PROS_ACPI_MADT_FLAG_PCAT_COMPAT) != 0u)
        return PROS_ACPI_MADT_EFORMAT;

    size_t offset = ACPI_MADT_FIXED_SIZE;
    uint8_t lapic_override_seen = 0u;
    uint32_t entry_count = 0u;
    while (offset < (size_t)length) {
        if (++entry_count > PROS_ACPI_MADT_MAX_ENTRIES)
            return PROS_ACPI_MADT_ENOSPC;
        if ((size_t)length - offset < 2u)
            return PROS_ACPI_MADT_EBOUNDS;
        const uint8_t *entry = bytes + offset;
        uint8_t type = entry[0];
        uint8_t entry_length = entry[1];
        if (entry_length < 2u)
            return PROS_ACPI_MADT_EFORMAT;
        if ((size_t)entry_length > (size_t)length - offset)
            return PROS_ACPI_MADT_EBOUNDS;

        int rc = PROS_ACPI_MADT_OK;
        switch (type) {
        case 0u: /* Processor Local APIC */
            if (entry_length != 8u)
                return PROS_ACPI_MADT_EFORMAT;
            rc = cpu_add(&parsed, entry[2], entry[3],
                         read_le32(entry + 4u), 0u);
            break;
        case 1u: /* I/O APIC */
            if (entry_length != 12u || entry[3] != 0u)
                return PROS_ACPI_MADT_EFORMAT;
            if (parsed.ioapic_count >= PROS_ACPI_MADT_MAX_IOAPICS)
                return PROS_ACPI_MADT_ENOSPC;
            {
                uint8_t id = entry[2];
                uint32_t address = read_le32(entry + 4u);
                uint32_t gsi = read_le32(entry + 8u);
                if (address == 0u || (address & 0xFFFu) != 0u)
                    return PROS_ACPI_MADT_EFORMAT;
                for (uint32_t i = 0u; i < parsed.ioapic_count; ++i)
                    if (parsed.ioapics[i].id == id ||
                        parsed.ioapics[i].address == address ||
                        parsed.ioapics[i].gsi_base == gsi)
                        return PROS_ACPI_MADT_EDUPLICATE;
                struct pros_acpi_madt_ioapic *io =
                    &parsed.ioapics[parsed.ioapic_count++];
                io->id = id;
                io->address = address;
                io->gsi_base = gsi;
            }
            break;
        case 2u: /* Interrupt Source Override */
            if (entry_length != 10u)
                return PROS_ACPI_MADT_EFORMAT;
            if (entry[2] != 0u || entry[3] >= 16u ||
                !iso_flags_valid(read_le16(entry + 8u)))
                return PROS_ACPI_MADT_EFORMAT;
            if (parsed.iso_count >= PROS_ACPI_MADT_MAX_ISO)
                return PROS_ACPI_MADT_ENOSPC;
            for (uint32_t i = 0u; i < parsed.iso_count; ++i)
                if (parsed.isos[i].source == entry[3])
                    return PROS_ACPI_MADT_EDUPLICATE;
            parsed.isos[parsed.iso_count].bus = entry[2];
            parsed.isos[parsed.iso_count].source = entry[3];
            parsed.isos[parsed.iso_count].gsi = read_le32(entry + 4u);
            parsed.isos[parsed.iso_count].flags = read_le16(entry + 8u);
            ++parsed.iso_count;
            break;
        case 4u: /* Processor Local APIC NMI. */
            if (entry_length != 6u)
                return PROS_ACPI_MADT_EFORMAT;
            rc = nmi_add(&parsed, entry[2], (uint8_t)(entry[2] == 0xFFu),
                         read_le16(entry + 3u), entry[5]);
            break;
        case 5u: /* 64-bit Local APIC Address Override */
            if (entry_length != 12u || read_le16(entry + 2u) != 0u ||
                lapic_override_seen)
                return PROS_ACPI_MADT_EFORMAT;
            lapic_override_seen = 1u;
            parsed.local_apic_address = read_le64(entry + 4u);
            if (parsed.local_apic_address == 0u ||
                (parsed.local_apic_address & 0xFFFu) != 0u)
                return PROS_ACPI_MADT_EFORMAT;
            break;
        case 9u: /* Processor Local x2APIC */
            if (entry_length != 16u || read_le16(entry + 2u) != 0u)
                return PROS_ACPI_MADT_EFORMAT;
            rc = cpu_add(&parsed, read_le32(entry + 12u),
                         read_le32(entry + 4u), read_le32(entry + 8u), 1u);
            break;
        case 10u: /* Local x2APIC NMI. */
            if (entry_length != 12u || entry[9] != 0u ||
                entry[10] != 0u || entry[11] != 0u)
                return PROS_ACPI_MADT_EFORMAT;
            {
                uint32_t uid = read_le32(entry + 4u);
                rc = nmi_add(&parsed, uid,
                             (uint8_t)(uid == UINT32_MAX),
                             read_le16(entry + 2u), entry[8]);
            }
            break;
        default:
            /* Unknown entries are length-delimited and safely skippable. */
            break;
        }
        if (rc != PROS_ACPI_MADT_OK) return rc;
        offset += entry_length;
    }

    if (offset != (size_t)length || parsed.cpu_count == 0u)
        return PROS_ACPI_MADT_EFORMAT;
    for (uint32_t i = 0u; i < parsed.nmi_count; ++i) {
        if (parsed.nmis[i].all_processors)
            continue;
        uint8_t uid_found = 0u;
        for (uint32_t j = 0u; j < parsed.cpu_count; ++j)
            if (parsed.cpus[j].processor_uid == parsed.nmis[i].processor_uid)
                uid_found = 1u;
        if (!uid_found)
            return PROS_ACPI_MADT_EFORMAT;
    }
    *out = parsed;
    return PROS_ACPI_MADT_OK;
}
