#include "acpi_boot.h"
#include "abi/boot.h"

#define MB2_TAG_END 0u
#define MB2_TAG_ACPI_OLD 14u
#define MB2_TAG_ACPI_NEW 15u
#define MB2_TAG_HEADER_SIZE 8u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int pros_acpi_rsdp_from_multiboot2(const void *info, size_t available_bytes,
                                   void *out, size_t out_capacity,
                                   size_t *out_size)
{
    const uint8_t *bytes = (const uint8_t *)info;
    const uint8_t *selected = 0;
    size_t selected_size = 0u;
    uint32_t total_size, offset = 8u, tags = 0u;
    uint8_t seen_old = 0u, seen_new = 0u, seen_end = 0u;

    if (!bytes || !out || !out_size || out_capacity == 0u)
        return PROS_ACPI_MB2_EINVAL;
    if (available_bytes < 16u)
        return PROS_ACPI_MB2_EFORMAT;

    total_size = read_le32(bytes);
    if (read_le32(bytes + 4u) != 0u ||
        total_size < 16u ||
        total_size > PROS_ACPI_MB2_MAX_INFO_SIZE ||
        total_size > available_bytes)
        return PROS_ACPI_MB2_EFORMAT;

    while (offset < total_size) {
        uint32_t type, size, aligned_size;
        const uint8_t *payload;
        size_t payload_size;
        int rsdp_rc;

        if (total_size - offset < MB2_TAG_HEADER_SIZE)
            return PROS_ACPI_MB2_EFORMAT;
        type = read_le32(bytes + offset);
        size = read_le32(bytes + offset + 4u);
        if (size < MB2_TAG_HEADER_SIZE || size > total_size - offset)
            return PROS_ACPI_MB2_EFORMAT;
        if (++tags > PROS_ACPI_MB2_MAX_TAGS)
            return PROS_ACPI_MB2_ENOSPC;

        if (type == MB2_TAG_END) {
            if (size != MB2_TAG_HEADER_SIZE ||
                offset + size != total_size)
                return PROS_ACPI_MB2_EFORMAT;
            offset += size;
            seen_end = 1u;
            break;
        }

        if (type == MB2_TAG_ACPI_OLD || type == MB2_TAG_ACPI_NEW) {
            payload = bytes + offset + MB2_TAG_HEADER_SIZE;
            payload_size = size - MB2_TAG_HEADER_SIZE;
            if (payload_size > PROS_ACPI_MB2_MAX_RSDP_SIZE)
                return PROS_ACPI_MB2_EFORMAT;
            rsdp_rc = pros_boot_v1_validate_rsdp(payload, payload_size);
            if (rsdp_rc != 0)
                return rsdp_rc == -4 || rsdp_rc == -6
                    ? PROS_ACPI_MB2_ECHECKSUM : PROS_ACPI_MB2_EFORMAT;

            if (type == MB2_TAG_ACPI_OLD) {
                if (seen_old || payload_size != 20u || payload[15] != 0u)
                    return PROS_ACPI_MB2_EFORMAT;
                seen_old = 1u;
                if (!seen_new) {
                    selected = payload;
                    selected_size = payload_size;
                }
            } else {
                if (seen_new || payload_size < 36u || payload[15] < 2u)
                    return PROS_ACPI_MB2_EFORMAT;
                seen_new = 1u;
                selected = payload;
                selected_size = payload_size;
            }
        }

        if (size > UINT32_MAX - 7u)
            return PROS_ACPI_MB2_EFORMAT;
        aligned_size = (size + 7u) & ~7u;
        if (aligned_size > total_size - offset)
            return PROS_ACPI_MB2_EFORMAT;
        offset += aligned_size;
    }

    if (offset != total_size || !seen_end)
        return PROS_ACPI_MB2_EFORMAT;
    if (!selected)
        return PROS_ACPI_MB2_ENOTFOUND;
    if (selected_size > out_capacity)
        return PROS_ACPI_MB2_ENOSPC;

    for (size_t i = 0u; i < selected_size; ++i)
        ((uint8_t *)out)[i] = selected[i];
    *out_size = selected_size;
    return PROS_ACPI_MB2_OK;
}
