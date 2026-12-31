#include "acpi_dmar.h"

#define ACPI_HEADER_SIZE 36u
#define DMAR_HEADER_SIZE 48u
#define DMAR_DRHD 0u
#define DMAR_RMRR 1u
#define DMAR_SCOPE_HEADER 6u

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4u) << 32);
}
static int checksum_ok(const uint8_t *p, size_t n)
{
    uint8_t sum = 0u;
    for (size_t i = 0; i < n; ++i) sum = (uint8_t)(sum + p[i]);
    return sum == 0u;
}

static int parse_scopes(const uint8_t *p, size_t length,
                        struct pros_dmar_info *info,
                        uint8_t *first, uint8_t *count)
{
    size_t off = 0u;
    uint16_t begin;
    if (!info || !first || !count || info->scope_count > PROS_DMAR_MAX_SCOPES)
        return PROS_DMAR_EINVAL;
    begin = info->scope_count;
    while (off < length) {
        struct pros_dmar_scope scope = {0};
        uint8_t n;
        if (length - off < DMAR_SCOPE_HEADER)
            return PROS_DMAR_EFORMAT;
        n = p[off + 1u];
        if (n < DMAR_SCOPE_HEADER || n > length - off ||
            ((n - DMAR_SCOPE_HEADER) & 1u) != 0u ||
            p[off + 2u] != 0u || p[off + 3u] != 0u ||
            info->scope_count >= PROS_DMAR_MAX_SCOPES)
            return PROS_DMAR_EFORMAT;
        scope.type = p[off];
        scope.enumeration_id = p[off + 4u];
        scope.start_bus = p[off + 5u];
        scope.path_count = (uint8_t)((n - DMAR_SCOPE_HEADER) / 2u);
        if (scope.type < 1u || scope.type > 5u ||
            scope.path_count > (sizeof(scope.path) / 2u))
            return PROS_DMAR_EFORMAT;
        for (uint8_t i = 0u; i < scope.path_count; ++i) {
            uint8_t dev = p[off + DMAR_SCOPE_HEADER + (size_t)i * 2u];
            uint8_t fn = p[off + DMAR_SCOPE_HEADER + (size_t)i * 2u + 1u];
            if (dev > 31u || fn > 7u)
                return PROS_DMAR_EFORMAT;
            scope.path[(size_t)i * 2u] = dev;
            scope.path[(size_t)i * 2u + 1u] = fn;
        }
        info->scopes[info->scope_count++] = scope;
        off += n;
    }
    if (off != length || info->scope_count - begin > UINT8_MAX)
        return PROS_DMAR_EFORMAT;
    *first = (uint8_t)begin;
    *count = (uint8_t)(info->scope_count - begin);
    return PROS_DMAR_OK;
}

int pros_acpi_dmar_parse(const void *table, size_t available,
                         struct pros_dmar_info *out)
{
    const uint8_t *p = (const uint8_t *)table;
    struct pros_dmar_info result = {0};
    uint32_t length;
    size_t off;
    if (!p || !out || available < DMAR_HEADER_SIZE)
        return PROS_DMAR_EINVAL;
    if (p[0] != 'D' || p[1] != 'M' || p[2] != 'A' || p[3] != 'R')
        return PROS_DMAR_EFORMAT;
    length = rd32(p + 4u);
    if (length < DMAR_HEADER_SIZE || length > available)
        return PROS_DMAR_EFORMAT;
    if (!checksum_ok(p, length))
        return PROS_DMAR_ECHECKSUM;
    if ((p[37u] & 0xFCu) != 0u)
        return PROS_DMAR_EFORMAT;
    /* ACPI DMAR has ten reserved bytes after Host Address Width and Flags. */
    for (size_t i = 38u; i < DMAR_HEADER_SIZE; ++i)
        if (p[i] != 0u)
            return PROS_DMAR_EFORMAT;
    result.host_address_width = p[36u];
    result.interrupt_remapping = (uint8_t)((p[37u] >> 0) & 1u);
    result.x2apic_opt_out = (uint8_t)((p[37u] >> 1) & 1u);
    if (result.host_address_width > 63u)
        return PROS_DMAR_EFORMAT;
    off = DMAR_HEADER_SIZE;
    while (off < length) {
        uint16_t type, n;
        const uint8_t *entry = p + off;
        if (length - off < 4u)
            return PROS_DMAR_EFORMAT;
        type = rd16(entry);
        n = rd16(entry + 2u);
        if (n < 4u || n > length - off)
            return PROS_DMAR_EFORMAT;
        if (type == DMAR_DRHD) {
            struct pros_dmar_unit unit = {0};
            if (n < 16u)
                return PROS_DMAR_EFORMAT;
            if (result.unit_count >= PROS_DMAR_MAX_UNITS)
                return PROS_DMAR_ENOSPC;
            if ((entry[4u] & 0xFEu) != 0u || entry[5u] != 0u)
                return PROS_DMAR_EFORMAT;
            unit.include_all = (uint8_t)(entry[4u] & 1u);
            unit.segment = rd16(entry + 6u);
            unit.register_base = rd64(entry + 8u);
            if (unit.register_base == 0u ||
                (unit.register_base & 0xFFFu) != 0u)
                return PROS_DMAR_EFORMAT;
            for (uint8_t i = 0u; i < result.unit_count; ++i) {
                if (result.units[i].segment == unit.segment &&
                    result.units[i].register_base == unit.register_base)
                    return PROS_DMAR_EDUPLICATE;
                if (unit.include_all &&
                    result.units[i].segment == unit.segment &&
                    result.units[i].include_all)
                    return PROS_DMAR_EDUPLICATE;
            }
            if (parse_scopes(entry + 16u, n - 16u, &result,
                             &unit.scope_first, &unit.scope_count) != PROS_DMAR_OK)
                return PROS_DMAR_EFORMAT;
            result.units[result.unit_count++] = unit;
        } else if (type == DMAR_RMRR) {
            struct pros_dmar_rmrr rmrr = {0};
            if (n < 24u)
                return PROS_DMAR_EFORMAT;
            if (result.rmrr_count >= PROS_DMAR_MAX_RMRR)
                return PROS_DMAR_ENOSPC;
            if (entry[4u] != 0u || entry[5u] != 0u)
                return PROS_DMAR_EFORMAT;
            rmrr.segment = rd16(entry + 6u);
            rmrr.base = rd64(entry + 8u);
            rmrr.limit = rd64(entry + 16u);
            if (rmrr.base > rmrr.limit ||
                (rmrr.base & 0xFFFu) != 0u ||
                (rmrr.limit & 0xFFFu) != 0xFFFu)
                return PROS_DMAR_EFORMAT;
            if (parse_scopes(entry + 24u, n - 24u, &result,
                             &rmrr.scope_first, &rmrr.scope_count) != PROS_DMAR_OK)
                return PROS_DMAR_EFORMAT;
            result.rmrr[result.rmrr_count++] = rmrr;
        }
        /* Unknown structures are skipped only after strict length validation. */
        off += n;
    }
    if (off != length || result.unit_count == 0u)
        return PROS_DMAR_EFORMAT;
    *out = result;
    return PROS_DMAR_OK;
}

int pros_acpi_dmar_discover(uint64_t physical, pros_dmar_phys_reader reader,
                            void *reader_context, struct pros_dmar_info *out)
{
    const uint8_t *header = 0, *table = 0;
    uint32_t length;
    if (!physical || !reader || !out)
        return PROS_DMAR_EINVAL;
    if (reader(reader_context, physical, ACPI_HEADER_SIZE, &header) != 0 ||
        !header)
        return PROS_DMAR_EFORMAT;
    if (header[0] != 'D' || header[1] != 'M' ||
        header[2] != 'A' || header[3] != 'R')
        return PROS_DMAR_EFORMAT;
    length = rd32(header + 4u);
    if (length < DMAR_HEADER_SIZE || length > 1024u * 1024u)
        return PROS_DMAR_EFORMAT;
    if (reader(reader_context, physical, length, &table) != 0 || !table)
        return PROS_DMAR_EFORMAT;
    return pros_acpi_dmar_parse(table, length, out);
}
