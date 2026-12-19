#include "acpi_discovery.h"

#define ACPI_SDT_HEADER_SIZE 36u
#define ACPI_ROOT_MAX_LENGTH (ACPI_SDT_HEADER_SIZE + \
    PROS_ACPI_MAX_ROOT_ENTRIES * 8u)
#define ACPI_SIG_APIC 0x43495041u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void copy_bytes(void *destination, const void *source, uint32_t length)
{
    uint8_t *d = (uint8_t *)destination;
    const uint8_t *s = (const uint8_t *)source;
    for (uint32_t i = 0u; i < length; ++i)
        d[i] = s[i];
}

static void clear_bytes(void *destination, uint32_t length)
{
    uint8_t *d = (uint8_t *)destination;
    for (uint32_t i = 0u; i < length; ++i)
        d[i] = 0u;
}

static int map_checked(const struct pros_acpi_physical_ops *ops,
                       uint64_t physical, uint64_t length,
                       const void **mapped)
{
    if (!ops->is_reserved(ops->context, physical, length))
        return PROS_ACPI_DISCOVERY_ERESERVED;
    if (ops->map_readonly(ops->context, physical, length, mapped) != 0 ||
        !*mapped)
        return PROS_ACPI_DISCOVERY_EMAP;
    return PROS_ACPI_DISCOVERY_OK;
}

static void unmap_checked(const struct pros_acpi_physical_ops *ops,
                          const void *mapped, uint64_t length)
{
    if (mapped)
        ops->unmap_readonly(ops->context, mapped, length);
}

int pros_acpi_discover(uint64_t rsdp_physical, uint32_t rsdp_length,
                       const struct pros_acpi_physical_ops *ops,
                       struct pros_acpi_discovery *out)
{
    struct pros_acpi_discovery result;
    struct pros_acpi_rsdp rsdp;
    struct pros_acpi_root root;
    const void *mapped = 0;
    uint8_t rsdp_copy[PROS_ACPI_MAX_RSDP_LENGTH];
    uint8_t sdt_header[ACPI_SDT_HEADER_SIZE];
    uint8_t root_copy[ACPI_ROOT_MAX_LENGTH];
    uint32_t root_length;
    int rc;

    if (!out)
        return PROS_ACPI_DISCOVERY_EINVAL;
    clear_bytes(out, (uint32_t)sizeof(*out));
    clear_bytes(&result, (uint32_t)sizeof(result));
    if (!ops || !ops->is_reserved || !ops->map_readonly ||
        !ops->unmap_readonly || rsdp_physical == 0u ||
        rsdp_length < 20u || rsdp_length > PROS_ACPI_MAX_RSDP_LENGTH)
        return PROS_ACPI_DISCOVERY_EINVAL;

    rc = map_checked(ops, rsdp_physical, rsdp_length, &mapped);
    if (rc != PROS_ACPI_DISCOVERY_OK)
        return rc;
    copy_bytes(rsdp_copy, mapped, rsdp_length);
    unmap_checked(ops, mapped, rsdp_length);
    mapped = 0;
    rc = pros_acpi_parse_rsdp(rsdp_copy, rsdp_length, &rsdp);
    if (rc != PROS_ACPI_OK)
        return PROS_ACPI_DISCOVERY_EFORMAT;
    if ((rsdp.root_address & 7u) != 0u)
        return PROS_ACPI_DISCOVERY_EFORMAT;

    rc = map_checked(ops, rsdp.root_address, ACPI_SDT_HEADER_SIZE, &mapped);
    if (rc != PROS_ACPI_DISCOVERY_OK)
        return rc;
    copy_bytes(sdt_header, mapped, ACPI_SDT_HEADER_SIZE);
    unmap_checked(ops, mapped, ACPI_SDT_HEADER_SIZE);
    mapped = 0;

    root_length = read_le32(sdt_header + 4u);
    if (root_length < ACPI_SDT_HEADER_SIZE ||
        root_length > ACPI_ROOT_MAX_LENGTH)
        return PROS_ACPI_DISCOVERY_EBOUNDS;
    if (read_le32(sdt_header) !=
        (rsdp.is_xsdt ? 0x54445358u : 0x54445352u))
        return PROS_ACPI_DISCOVERY_EFORMAT;

    rc = map_checked(ops, rsdp.root_address, root_length, &mapped);
    if (rc != PROS_ACPI_DISCOVERY_OK)
        return rc;
    copy_bytes(root_copy, mapped, root_length);
    unmap_checked(ops, mapped, root_length);
    mapped = 0;

    rc = pros_acpi_parse_root(root_copy, root_length, rsdp.is_xsdt, &root);
    if (rc != PROS_ACPI_OK)
        return PROS_ACPI_DISCOVERY_EFORMAT;
    result.is_xsdt = rsdp.is_xsdt;
    result.root_physical = rsdp.root_address;
    result.root_entry_count = root.entry_count;

    for (uint32_t i = 0u; i < root.entry_count; ++i) {
        uint64_t table_physical = root.entries[i];
        uint32_t table_length;
        uint32_t signature;

        if ((table_physical & 7u) != 0u)
            return PROS_ACPI_DISCOVERY_EFORMAT;
        rc = map_checked(ops, table_physical, ACPI_SDT_HEADER_SIZE, &mapped);
        if (rc != PROS_ACPI_DISCOVERY_OK)
            return rc;
        copy_bytes(sdt_header, mapped, ACPI_SDT_HEADER_SIZE);
        unmap_checked(ops, mapped, ACPI_SDT_HEADER_SIZE);
        mapped = 0;

        signature = read_le32(sdt_header);
        table_length = read_le32(sdt_header + 4u);
        if (table_length < ACPI_SDT_HEADER_SIZE ||
            table_length > PROS_ACPI_MAX_SDT_LENGTH)
            return PROS_ACPI_DISCOVERY_EBOUNDS;
        if (signature != ACPI_SIG_APIC)
            continue;
        if (result.has_madt)
            return PROS_ACPI_DISCOVERY_EDUPLICATE;
        if (table_length < 44u ||
            table_length > PROS_ACPI_MAX_MADT_LENGTH)
            return PROS_ACPI_DISCOVERY_EBOUNDS;

        rc = map_checked(ops, table_physical, table_length, &mapped);
        if (rc != PROS_ACPI_DISCOVERY_OK)
            return rc;
        rc = pros_acpi_parse_madt(mapped, table_length, &result.madt);
        unmap_checked(ops, mapped, table_length);
        mapped = 0;
        if (rc != PROS_ACPI_OK)
            return PROS_ACPI_DISCOVERY_EFORMAT;
        result.has_madt = 1u;
        result.madt_physical = table_physical;
        result.madt_length = table_length;
    }

    *out = result;
    return PROS_ACPI_DISCOVERY_OK;
}
