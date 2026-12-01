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

static void release_mapping(pros_acpi_phys_unmap unmap, void *context,
                             struct pros_acpi_phys_mapping *mapping,
                             size_t length)
{
    if (!mapping) return;
    if (mapping->bytes || mapping->token)
        unmap(context, mapping, length);
    mapping->bytes = 0;
    mapping->token = 0u;
}

static int map_table(pros_acpi_phys_map map, pros_acpi_phys_unmap unmap,
                     void *context, uint64_t physical,
                     struct pros_acpi_phys_mapping *table_mapping,
                     uint32_t *length)
{
    struct pros_acpi_phys_mapping header_mapping = {0};
    uint32_t declared;
    int rc;

    if (!physical || !table_mapping || !length)
        return PROS_ACPI_ROOT_ERANGE;
    table_mapping->bytes = 0;
    table_mapping->token = 0u;
    rc = map(context, physical, PROS_ACPI_ROOT_HEADER_SIZE, &header_mapping);
    if (rc != 0 || !header_mapping.bytes) {
        release_mapping(unmap, context, &header_mapping,
                        PROS_ACPI_ROOT_HEADER_SIZE);
        return PROS_ACPI_ROOT_ERANGE;
    }

    declared = read_le32(header_mapping.bytes + ACPI_LENGTH_OFFSET);
    release_mapping(unmap, context, &header_mapping,
                    PROS_ACPI_ROOT_HEADER_SIZE);
    if (declared < PROS_ACPI_ROOT_HEADER_SIZE ||
        declared > PROS_ACPI_ROOT_MAX_LENGTH)
        return PROS_ACPI_ROOT_EFORMAT;

    rc = map(context, physical, declared, table_mapping);
    if (rc != 0 || !table_mapping->bytes) {
        release_mapping(unmap, context, table_mapping, declared);
        return PROS_ACPI_ROOT_ERANGE;
    }
    if (!checksum_valid(table_mapping->bytes, declared)) {
        release_mapping(unmap, context, table_mapping, declared);
        return PROS_ACPI_ROOT_ECHECKSUM;
    }

    *length = declared;
    return PROS_ACPI_ROOT_OK;
}

int pros_acpi_find_madt(const void *rsdp, size_t rsdp_bytes,
                        pros_acpi_phys_map map, pros_acpi_phys_unmap unmap,
                        void *reader_context,
                        struct pros_acpi_root_result *out)
{
    const uint8_t *rsdp_bytes_ptr = (const uint8_t *)rsdp;
    struct pros_acpi_phys_mapping root_mapping = {0};
    struct pros_acpi_phys_mapping candidate_header = {0};
    struct pros_acpi_phys_mapping candidate_mapping = {0};
    struct pros_acpi_root_result result = {0};
    const uint8_t *root;
    uint64_t root_phys;
    uint32_t root_length = 0u;
    uint32_t candidate_mapping_length = 0u;
    uint32_t entry_width;
    uint32_t entry_count;
    uint8_t use_xsdt = 0u;
    int rc;

    if (!rsdp_bytes_ptr || !map || !unmap || !out)
        return PROS_ACPI_ROOT_EINVAL;
    if (pros_boot_v1_validate_rsdp(rsdp, rsdp_bytes) != 0)
        return PROS_ACPI_ROOT_EFORMAT;

    if (rsdp_bytes_ptr[RSDP_REVISION_OFFSET] >= 2u) {
        root_phys = read_le64(rsdp_bytes_ptr + RSDP_XSDT_OFFSET);
        if (root_phys != 0u) {
            use_xsdt = 1u;
        } else {
            root_phys = read_le32(rsdp_bytes_ptr + RSDP_RSDT_OFFSET);
        }
    } else {
        root_phys = read_le32(rsdp_bytes_ptr + RSDP_RSDT_OFFSET);
    }
    if (!root_phys)
        return PROS_ACPI_ROOT_EFORMAT;

    rc = map_table(map, unmap, reader_context, root_phys,
                   &root_mapping, &root_length);
    if (rc != PROS_ACPI_ROOT_OK)
        goto cleanup;
    root = root_mapping.bytes;

    if (use_xsdt) {
        if (root[0] != 'X' || root[1] != 'S' ||
            root[2] != 'D' || root[3] != 'T') {
            rc = PROS_ACPI_ROOT_EFORMAT;
            goto cleanup;
        }
        entry_width = 8u;
    } else {
        if (root[0] != 'R' || root[1] != 'S' ||
            root[2] != 'D' || root[3] != 'T') {
            rc = PROS_ACPI_ROOT_EFORMAT;
            goto cleanup;
        }
        entry_width = 4u;
    }

    if ((root_length - PROS_ACPI_ROOT_HEADER_SIZE) % entry_width != 0u) {
        rc = PROS_ACPI_ROOT_EFORMAT;
        goto cleanup;
    }
    entry_count = (root_length - PROS_ACPI_ROOT_HEADER_SIZE) / entry_width;
    if (entry_count > PROS_ACPI_ROOT_MAX_ENTRIES) {
        rc = PROS_ACPI_ROOT_ENOSPC;
        goto cleanup;
    }

    for (uint32_t i = 0u; i < entry_count; ++i) {
        uint64_t candidate_phys;
        int is_madt;

        if (use_xsdt) {
            candidate_phys = read_le64(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                        (size_t)i * entry_width);
        } else {
            candidate_phys = read_le32(root + PROS_ACPI_ROOT_HEADER_SIZE +
                                       (size_t)i * entry_width);
        }
        if (!candidate_phys) {
            rc = PROS_ACPI_ROOT_ERANGE;
            goto cleanup;
        }

        rc = map(reader_context, candidate_phys, PROS_ACPI_ROOT_HEADER_SIZE,
                 &candidate_header);
        if (rc != 0 || !candidate_header.bytes) {
            release_mapping(unmap, reader_context, &candidate_header,
                            PROS_ACPI_ROOT_HEADER_SIZE);
            rc = PROS_ACPI_ROOT_ERANGE;
            goto cleanup;
        }
        is_madt = candidate_header.bytes[0] == 'A' &&
                  candidate_header.bytes[1] == 'P' &&
                  candidate_header.bytes[2] == 'I' &&
                  candidate_header.bytes[3] == 'C';
        release_mapping(unmap, reader_context, &candidate_header,
                        PROS_ACPI_ROOT_HEADER_SIZE);
        if (!is_madt)
            continue;

        rc = map_table(map, unmap, reader_context, candidate_phys,
                       &candidate_mapping, &candidate_mapping_length);
        if (rc != PROS_ACPI_ROOT_OK)
            goto cleanup;
        if (candidate_mapping_length < 44u) {
            rc = PROS_ACPI_ROOT_EFORMAT;
            goto cleanup;
        }

        result.root_table_phys = root_phys;
        result.madt_phys = candidate_phys;
        result.root_table_length = root_length;
        result.madt_length = candidate_mapping_length;
        result.used_xsdt = use_xsdt;
        rc = PROS_ACPI_ROOT_OK;
        goto cleanup;
    }

    rc = PROS_ACPI_ROOT_ENOTFOUND;

cleanup:
    release_mapping(unmap, reader_context, &candidate_header,
                    PROS_ACPI_ROOT_HEADER_SIZE);
    release_mapping(unmap, reader_context, &candidate_mapping,
                    candidate_mapping_length);
    release_mapping(unmap, reader_context, &root_mapping, root_length);
    if (rc == PROS_ACPI_ROOT_OK)
        *out = result;
    return rc;
}
