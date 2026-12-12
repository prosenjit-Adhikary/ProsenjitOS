#include "acpi.h"

#define MADT_FIXED 44u
#define MADT_MAX (1024u * 1024u)
#define ACPI_PHYS_LIMIT (1ULL << 52)

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int sum_ok(const uint8_t *p, size_t n)
{
    uint8_t sum = 0u;
    for (size_t i = 0u; i < n; ++i)
        sum = (uint8_t)(sum + p[i]);
    return sum == 0u;
}

static int add_cpu(struct pros_acpi_madt *m, uint32_t id)
{
    for (uint32_t i = 0u; i < m->cpu_count; ++i)
        if (m->cpu_apic_ids[i] == id)
            return -1;
    if (m->cpu_count == PROS_ACPI_MAX_CPUS)
        return -1;
    m->cpu_apic_ids[m->cpu_count++] = id;
    return 0;
}

static int valid_lapic_address(uint64_t address)
{
    return address != 0u && address < ACPI_PHYS_LIMIT &&
           (address & 0xfffu) == 0u;
}

int pros_acpi_parse_madt(const void *table, size_t available,
                         struct pros_acpi_madt *out)
{
    const uint8_t *b = (const uint8_t *)table;
    struct pros_acpi_madt parsed = {0};
    uint32_t length;
    size_t offset;
    int lapic_override_seen = 0;

    if (!b || !out || available < MADT_FIXED || available > MADT_MAX)
        return -1;
    if (b[0] != 'A' || b[1] != 'P' || b[2] != 'I' || b[3] != 'C')
        return -2;

    length = rd32(b + 4);
    if (length != available || length < MADT_FIXED ||
        !sum_ok(b, length))
        return -3;

    parsed.lapic_address = rd32(b + 36);
    parsed.flags = rd32(b + 40);
    /* MADT flags currently define only PCAT_COMPAT (bit zero). */
    if ((parsed.flags & ~1u) != 0u ||
        !valid_lapic_address(parsed.lapic_address))
        return -4;

    for (offset = MADT_FIXED; offset < length;) {
        const uint8_t *entry = b + offset;
        uint8_t type;
        uint8_t entry_length;

        if (length - offset < 2u)
            return -5;
        type = entry[0];
        entry_length = entry[1];
        if (entry_length < 2u || entry_length > length - offset)
            return -5;

        if (type == 0u) {
            uint32_t flags;
            if (entry_length != 8u)
                return -6;
            flags = rd32(entry + 4);
            if ((flags & ~3u) != 0u)
                return -6;
            if ((flags & 3u) != 0u && add_cpu(&parsed, entry[3]) != 0)
                return -7;
        } else if (type == 1u) {
            uint32_t address;
            uint32_t gsi_base;
            if (entry_length != 12u || entry[3] != 0u ||
                parsed.ioapic_count == PROS_ACPI_MAX_IOAPICS)
                return -8;

            address = rd32(entry + 4);
            gsi_base = rd32(entry + 8);
            if (address == 0u || (address & 0xfffu) != 0u)
                return -8;

            for (uint32_t i = 0u; i < parsed.ioapic_count; ++i) {
                if (parsed.ioapics[i].id == entry[2] ||
                    parsed.ioapics[i].address == address ||
                    parsed.ioapics[i].gsi_base == gsi_base)
                    return -8;
            }

            parsed.ioapics[parsed.ioapic_count].id = entry[2];
            parsed.ioapics[parsed.ioapic_count].address = address;
            parsed.ioapics[parsed.ioapic_count].gsi_base = gsi_base;
            ++parsed.ioapic_count;
        } else if (type == 5u) {
            uint64_t address;
            if (entry_length != 12u || entry[2] != 0u ||
                entry[3] != 0u || lapic_override_seen)
                return -9;
            address = rd64(entry + 4);
            if (!valid_lapic_address(address))
                return -9;
            parsed.lapic_address = address;
            lapic_override_seen = 1;
        } else if (type == 9u) {
            uint32_t flags;
            if (entry_length != 16u || entry[2] != 0u ||
                entry[3] != 0u)
                return -10;
            flags = rd32(entry + 8);
            if ((flags & ~3u) != 0u)
                return -10;
            if ((flags & 3u) != 0u &&
                add_cpu(&parsed, rd32(entry + 4)) != 0)
                return -11;
        }

        /* Unknown records are skipped only after strict length validation. */
        offset += entry_length;
    }

    if (offset != length || parsed.cpu_count == 0u)
        return -12;

    *out = parsed;
    return 0;
}
