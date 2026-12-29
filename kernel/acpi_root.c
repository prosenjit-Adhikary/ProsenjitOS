#include "acpi_root.h"
#include "abi/boot.h"

#define RSDP_RSDT_OFFSET 16u
#define RSDP_REVISION_OFFSET 15u
#define RSDP_XSDT_OFFSET 24u
#define ACPI_LENGTH_OFFSET 4u
#define ACPI_CHECKSUM_OFFSET 9u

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

static int map_table(pros_acpi_phys_reader reader, void *context,
                     uint64_t physical, const uint8_t **bytes,
                     uint32_t *length)
{
    const uint8_t *header = 0;
    const uint8_t *table = 0;
    uint32_t declared;

    /* ACPI table pointers are byte-addressed physical addresses. Do not
     * impose an undocumented alignment rule before the bounded reader can
     * validate the complete physical range and map it safely. */
    if (!physical)
        return PROS_ACPI_ROOT_ERANGE;
    if (reader(context, physical, PROS_ACPI_ROOT_HEADER_SIZE, &header) != 0 ||
        !header)
        return PROS_ACPI_ROOT_ERANGE;

    declared = read_le32(header + ACPI_LENGTH_OFFSET);
    if (declared < PROS_ACPI_ROOT_HEADER_SIZE ||
        declared > PROS_ACPI_ROOT_MAX_LENGTH)
        return PROS_ACPI_ROOT_EFORMAT;
    if (reader(context, physical, declared, &table) != 0 || !table)
        return PROS_ACPI_ROOT_ERANGE;
    if (!checksum_valid(table, declared))
        return PROS_ACPI_ROOT_ECHECKSUM;

    *bytes = table;
    *length = declared;
    return PROS_ACPI_ROOT_OK;
}

static int validate_root_table(pros_acpi_phys_reader reader,
                               void *reader_context, uint64_t root_phys,
                               uint8_t use_xsdt, const uint8_t **root,
                               uint32_t *root_length, uint32_t *entry_width,
                               uint32_t *entry_count)
{
    int rc = map_table(reader, reader_context, root_phys, root, root_length);
    if (rc != PROS_ACPI_ROOT_OK)
        return rc;

    if (use_xsdt) {
        if ((*root)[0] != 'X' || (*root)[1] != 'S' ||
            (*root)[2] != 'D' || (*root)[3] != 'T')
            return PROS_ACPI_ROOT_EFORMAT;
        *entry_width = 8u;
    } else {
        if ((*root)[0] != 'R' || (*root)[1] != 'S' ||
            (*root)[2] != 'D' || (*root)[3] != 'T')
            return PROS_ACPI_ROOT_EFORMAT;
        *entry_width = 4u;
    }

    if ((*root_length - PROS_ACPI_ROOT_HEADER_SIZE) % *entry_width != 0u)
        return PROS_ACPI_ROOT_EFORMAT;
    *entry_count = (*root_length - PROS_ACPI_ROOT_HEADER_SIZE) / *entry_width;
    if (*entry_count > PROS_ACPI_ROOT_MAX_ENTRIES)
        return PROS_ACPI_ROOT_ENOSPC;
    return PROS_ACPI_ROOT_OK;
}

int pros_acpi_find_madt(const void *rsdp, size_t rsdp_bytes,
                        pros_acpi_phys_reader reader, void *reader_context,
                        struct pros_acpi_root_result *out)
{
    const uint8_t *rsdp_bytes_ptr = (const uint8_t *)rsdp;
    const uint8_t *root = 0;
    struct pros_acpi_root_result result = {0};
    uint64_t root_phys;
    uint64_t rsdt_phys;
    uint64_t xsdt_phys = 0u;
    uint32_t root_length;
    uint32_t entry_width;
    uint32_t entry_count;
    uint8_t use_xsdt = 0u;
    int rc;

    if (!rsdp_bytes_ptr || !reader || !out)
        return PROS_ACPI_ROOT_EINVAL;
    if (pros_boot_v1_validate_rsdp(rsdp, rsdp_bytes) != 0)
        return PROS_ACPI_ROOT_EFORMAT;

    rsdt_phys = read_le32(rsdp_bytes_ptr + RSDP_RSDT_OFFSET);
    if (rsdp_bytes_ptr[RSDP_REVISION_OFFSET] >= 2u)
        xsdt_phys = read_le64(rsdp_bytes_ptr + RSDP_XSDT_OFFSET);

    if (xsdt_phys != 0u) {
        root_phys = xsdt_phys;
        use_xsdt = 1u;
        rc = validate_root_table(reader, reader_context, root_phys,
                                 use_xsdt, &root, &root_length,
                                 &entry_width, &entry_count);
        /* A present but invalid/unreadable XSDT must not hide a valid RSDT. */
        if (rc != PROS_ACPI_ROOT_OK && rsdt_phys != 0u) {
            root_phys = rsdt_phys;
            use_xsdt = 0u;
            rc = validate_root_table(reader, reader_context, root_phys,
                                     use_xsdt, &root, &root_length,
                                     &entry_width, &entry_count);
        }
    } else {
        root_phys = rsdt_phys;
        if (root_phys == 0u)
            return PROS_ACPI_ROOT_EFORMAT;
        rc = validate_root_table(reader, reader_context, root_phys,
                                 use_xsdt, &root, &root_length,
                                 &entry_width, &entry_count);
    }
    if (rc != PROS_ACPI_ROOT_OK)
        return rc;

    for (uint32_t i = 0u; i < entry_count; ++i) {
        uint64_t candidate_phys;
        const uint8_t *candidate_header = 0;
        const uint8_t *candidate = 0;
        uint32_t candidate_length;

        if (use_xsdt) {
            candidate_phys = read_le64(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                       (size_t)i * entry_width);
        } else {
            candidate_phys = read_le32(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                       (size_t)i * entry_width);
        }
        if (!candidate_phys)
            return PROS_ACPI_ROOT_ERANGE;
        if (reader(reader_context, candidate_phys,
                   PROS_ACPI_ROOT_HEADER_SIZE, &candidate_header) != 0 ||
            !candidate_header)
            return PROS_ACPI_ROOT_ERANGE;

        if (candidate_header[0] != 'A' || candidate_header[1] != 'P' ||
            candidate_header[2] != 'I' || candidate_header[3] != 'C')
            continue;

        rc = map_table(reader, reader_context, candidate_phys,
                       &candidate, &candidate_length);
        if (rc != PROS_ACPI_ROOT_OK)
            return rc;
        if (candidate_length < 44u)
            return PROS_ACPI_ROOT_EFORMAT;

        result.root_table_phys = root_phys;
        result.madt_phys = candidate_phys;
        result.root_table_length = root_length;
        result.madt_length = candidate_length;
        result.used_xsdt = use_xsdt;
        *out = result;
        return PROS_ACPI_ROOT_OK;
    }

    return PROS_ACPI_ROOT_ENOTFOUND;
}

int pros_acpi_find_table(const void *rsdp, size_t rsdp_bytes,
                         pros_acpi_phys_reader reader, void *reader_context,
                         const char signature[4],
                         struct pros_acpi_table_result *out)
{
    const uint8_t *rsdp_bytes_ptr = (const uint8_t *)rsdp;
    const uint8_t *root = 0;
    struct pros_acpi_table_result result = {0};
    uint64_t root_phys;
    uint64_t rsdt_phys;
    uint64_t xsdt_phys = 0u;
    uint32_t root_length;
    uint32_t entry_width;
    uint32_t entry_count;
    uint8_t use_xsdt = 0u;
    uint32_t matches = 0u;
    int rc;

    if (!rsdp_bytes_ptr || !reader || !signature || !out)
        return PROS_ACPI_ROOT_EINVAL;
    if (pros_boot_v1_validate_rsdp(rsdp, rsdp_bytes) != 0)
        return PROS_ACPI_ROOT_EFORMAT;

    rsdt_phys = read_le32(rsdp_bytes_ptr + RSDP_RSDT_OFFSET);
    if (rsdp_bytes_ptr[RSDP_REVISION_OFFSET] >= 2u)
        xsdt_phys = read_le64(rsdp_bytes_ptr + RSDP_XSDT_OFFSET);

    if (xsdt_phys != 0u) {
        root_phys = xsdt_phys;
        use_xsdt = 1u;
        rc = validate_root_table(reader, reader_context, root_phys,
                                 use_xsdt, &root, &root_length,
                                 &entry_width, &entry_count);
        if (rc != PROS_ACPI_ROOT_OK && rsdt_phys != 0u) {
            root_phys = rsdt_phys;
            use_xsdt = 0u;
            rc = validate_root_table(reader, reader_context, root_phys,
                                     use_xsdt, &root, &root_length,
                                     &entry_width, &entry_count);
        }
    } else {
        root_phys = rsdt_phys;
        if (root_phys == 0u)
            return PROS_ACPI_ROOT_EFORMAT;
        rc = validate_root_table(reader, reader_context, root_phys,
                                 use_xsdt, &root, &root_length,
                                 &entry_width, &entry_count);
    }
    if (rc != PROS_ACPI_ROOT_OK)
        return rc;

    for (uint32_t i = 0u; i < entry_count; ++i) {
        uint64_t candidate_phys;
        const uint8_t *candidate_header = 0;
        const uint8_t *candidate = 0;
        uint32_t candidate_length;

        if (use_xsdt) {
            candidate_phys = read_le64(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                       (size_t)i * entry_width);
        } else {
            candidate_phys = read_le32(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                       (size_t)i * entry_width);
        }
        if (!candidate_phys)
            return PROS_ACPI_ROOT_ERANGE;
        if (reader(reader_context, candidate_phys,
                   PROS_ACPI_ROOT_HEADER_SIZE, &candidate_header) != 0 ||
            !candidate_header)
            return PROS_ACPI_ROOT_ERANGE;
        if (candidate_header[0] != (uint8_t)signature[0] ||
            candidate_header[1] != (uint8_t)signature[1] ||
            candidate_header[2] != (uint8_t)signature[2] ||
            candidate_header[3] != (uint8_t)signature[3])
            continue;

        if (++matches > 1u)
            return PROS_ACPI_ROOT_EDUPLICATE;
        rc = map_table(reader, reader_context, candidate_phys,
                       &candidate, &candidate_length);
        if (rc != PROS_ACPI_ROOT_OK)
            return rc;
        result.root_table_phys = root_phys;
        result.table_phys = candidate_phys;
        result.root_table_length = root_length;
        result.table_length = candidate_length;
        result.used_xsdt = use_xsdt;
    }

    if (matches == 0u)
        return PROS_ACPI_ROOT_ENOTFOUND;
    *out = result;
    return PROS_ACPI_ROOT_OK;
}
