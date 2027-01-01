#include "uefi_loader.h"



static void efi_copy(void *destination, const void *source, size_t bytes)
{
    uint8_t *d = destination;
    const uint8_t *s = source;
    for (size_t i = 0u; i < bytes; ++i)
        d[i] = s[i];
}

static void efi_zero(void *destination, size_t bytes)
{
    uint8_t *d = destination;
    for (size_t i = 0u; i < bytes; ++i)
        d[i] = 0u;
}

#define EFI_DP_TYPE_END 0x7fu
#define EFI_DP_SUBTYPE_END_INSTANCE 0x01u
#define EFI_DP_SUBTYPE_END_ENTIRE 0xffu
#define EFI_DP_NODE_HEADER_BYTES 4u

struct efi_interval {
    uint64_t base;
    uint64_t end;
    uint32_t type;
};

static int u64_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out || b > UINT64_MAX - a)
        return -1;
    *out = a + b;
    return 0;
}

static int u64_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out || (a != 0u && b > UINT64_MAX / a))
        return -1;
    *out = a * b;
    return 0;
}

static void interval_swap(struct efi_interval *a, struct efi_interval *b)
{
    struct efi_interval t = *a;
    *a = *b;
    *b = t;
}

/* In-place heapsort keeps the freestanding producer independent of libc qsort. */
static void interval_sift_down(struct efi_interval *items, size_t root,
                               size_t count)
{
    for (;;) {
        size_t child = root * 2u + 1u;
        size_t largest = root;
        if (child < count &&
            items[child].base > items[largest].base)
            largest = child;
        if (child + 1u < count &&
            items[child + 1u].base > items[largest].base)
            largest = child + 1u;
        if (largest == root)
            return;
        interval_swap(&items[root], &items[largest]);
        root = largest;
    }
}

static void interval_sort(struct efi_interval *items, size_t count)
{
    if (count < 2u)
        return;
    for (size_t start = count / 2u; start != 0u; --start)
        interval_sift_down(items, start - 1u, count);
    for (size_t end = count; end > 1u; --end) {
        interval_swap(&items[0], &items[end - 1u]);
        interval_sift_down(items, 0u, end - 1u);
    }
}

static int efi_type_to_boot(uint32_t efi_type, uint64_t attributes,
                            uint32_t *boot_type)
{
    if (!boot_type)
        return -1;
    if ((attributes & PROS_EFI_MEMORY_RUNTIME_ATTRIBUTE) != 0u) {
        *boot_type = PROSENJIT_BOOT_MEMORY_RESERVED;
        return 0;
    }
    switch (efi_type) {
    case PROS_EFI_MEMORY_LOADER_CODE:
    case PROS_EFI_MEMORY_LOADER_DATA:
    case PROS_EFI_MEMORY_BOOT_SERVICES_CODE:
    case PROS_EFI_MEMORY_BOOT_SERVICES_DATA:
    case PROS_EFI_MEMORY_CONVENTIONAL:
        *boot_type = PROSENJIT_BOOT_MEMORY_USABLE;
        return 0;
    case PROS_EFI_MEMORY_ACPI_RECLAIM:
        *boot_type = PROSENJIT_BOOT_MEMORY_ACPI_RECLAIM;
        return 0;
    case PROS_EFI_MEMORY_ACPI_NVS:
        *boot_type = PROSENJIT_BOOT_MEMORY_ACPI_NVS;
        return 0;
    default:
        /* Runtime, MMIO, persistent, unaccepted and unknown types stay reserved. */
        *boot_type = PROSENJIT_BOOT_MEMORY_RESERVED;
        return 0;
    }
}

static int append_entry(struct pros_boot_v1_mmap_entry *output,
                        size_t output_capacity, size_t *count,
                        uint64_t base, uint64_t end, uint32_t type)
{
    if (end <= base)
        return 0;
    if (*count != 0u) {
        struct pros_boot_v1_mmap_entry *last = &output[*count - 1u];
        uint64_t last_end;
        if (u64_add(last->base, last->length, &last_end) != 0)
            return -1;
        if (last_end == base && last->type == type &&
            last->attributes == 0u) {
            last->length = end - last->base;
            return 0;
        }
    }
    if (*count >= output_capacity)
        return -1;
    output[*count].base = base;
    output[*count].length = end - base;
    output[*count].type = type;
    output[*count].attributes = 0u;
    ++*count;
    return 0;
}

int pros_efi_memory_map_normalize(
    const void *raw_map, size_t raw_map_bytes,
    size_t descriptor_size, uint32_t descriptor_version,
    uint64_t physical_limit,
    const struct pros_efi_reserved_range *reserved, size_t reserved_count,
    struct pros_boot_v1_mmap_entry *output, size_t output_capacity,
    size_t *output_count)
{
    static struct efi_interval intervals[PROS_EFI_MEMORY_DESCRIPTOR_MAX_COUNT];
    size_t count, produced = 0u;
    uint64_t usable_bytes = 0u;

    if (output_count)
        *output_count = 0u;
    if (!raw_map || !output || !output_count || output_capacity == 0u ||
        raw_map_bytes == 0u ||
        descriptor_version != PROS_EFI_MEMORY_DESCRIPTOR_VERSION ||
        descriptor_size < PROS_EFI_MEMORY_DESCRIPTOR_MIN_SIZE ||
        (descriptor_size & 7u) != 0u ||
        ((uintptr_t)raw_map & 7u) != 0u ||
        raw_map_bytes % descriptor_size != 0u ||
        physical_limit < (1ULL << 32) ||
        reserved_count > PROS_EFI_RESERVED_RANGE_MAX_COUNT ||
        (reserved_count != 0u && !reserved))
        return -1;

    count = raw_map_bytes / descriptor_size;
    if (count == 0u || count > PROS_EFI_MEMORY_DESCRIPTOR_MAX_COUNT)
        return -1;

    for (size_t i = 0u; i < count; ++i) {
        struct pros_efi_memory_descriptor_v1 d;
        uint64_t length, end;
        const uint8_t *src = (const uint8_t *)raw_map + i * descriptor_size;
        efi_copy(&d, src, sizeof(d));
        if (d.number_of_pages == 0u ||
            (d.physical_start & (PROS_EFI_PAGE_SIZE - 1u)) != 0u ||
            u64_mul(d.number_of_pages, PROS_EFI_PAGE_SIZE, &length) != 0 ||
            u64_add(d.physical_start, length, &end) != 0 ||
            d.physical_start >= physical_limit || end > physical_limit)
            return -1;
        intervals[i].base = d.physical_start;
        intervals[i].end = end;
        if (efi_type_to_boot(d.type, d.attribute, &intervals[i].type) != 0)
            return -1;
    }

    interval_sort(intervals, count);
    for (size_t i = 1u; i < count; ++i) {
        if (intervals[i].base < intervals[i - 1u].end)
            return -1;
    }

    /* Validate and order caller-owned retained allocations. Small fixed bound. */
    for (size_t i = 0u; i < reserved_count; ++i) {
        uint64_t end;
        if (reserved[i].length == 0u ||
            u64_add(reserved[i].base, reserved[i].length, &end) != 0 ||
            reserved[i].base >= physical_limit || end > physical_limit)
            return -1;
        for (size_t j = i + 1u; j < reserved_count; ++j) {
            uint64_t other_end;
            if (reserved[j].length == 0u ||
                u64_add(reserved[j].base, reserved[j].length,
                        &other_end) != 0 ||
                reserved[j].base >= physical_limit ||
                other_end > physical_limit)
                return -1;
        }
    }

    for (size_t i = 0u; i < count; ++i) {
        uint64_t cursor = intervals[i].base;
        const uint64_t end = intervals[i].end;
        const uint32_t base_type = intervals[i].type;
        if (base_type != PROSENJIT_BOOT_MEMORY_USABLE) {
            if (append_entry(output, output_capacity, &produced,
                             cursor, end, base_type) != 0)
                return -1;
            continue;
        }

        while (cursor < end) {
            uint64_t next_reserved_start = end;
            uint64_t next_reserved_end = end;
            for (size_t r = 0u; r < reserved_count; ++r) {
                uint64_t r_end;
                (void)u64_add(reserved[r].base, reserved[r].length, &r_end);
                if (reserved[r].base <= cursor && cursor < r_end) {
                    next_reserved_start = cursor;
                    next_reserved_end = r_end < end ? r_end : end;
                    break;
                }
                if (reserved[r].base > cursor && reserved[r].base < next_reserved_start)
                    next_reserved_start = reserved[r].base;
            }
            if (next_reserved_start > cursor) {
                if (append_entry(output, output_capacity, &produced,
                                 cursor, next_reserved_start,
                                 PROSENJIT_BOOT_MEMORY_USABLE) != 0)
                    return -1;
                usable_bytes += next_reserved_start - cursor;
                cursor = next_reserved_start;
            } else {
                if (next_reserved_end <= cursor)
                    return -1;
                if (append_entry(output, output_capacity, &produced,
                                 cursor, next_reserved_end,
                                 PROSENJIT_BOOT_MEMORY_RESERVED) != 0)
                    return -1;
                cursor = next_reserved_end;
            }
        }
    }

    if (usable_bytes == 0u || produced == 0u)
        return -1;
    *output_count = produced;
    return 0;
}

int pros_efi_device_path_encode(
    const void *device_path, size_t device_path_bytes,
    void *output, size_t output_capacity, size_t *output_bytes)
{
    const uint8_t *path = device_path;
    uint8_t *out = output;
    size_t offset = 0u;
    size_t total;
    int terminal_seen = 0;

    if (output_bytes)
        *output_bytes = 0u;
    if (!path || !out || !output_bytes ||
        device_path_bytes < EFI_DP_NODE_HEADER_BYTES ||
        device_path_bytes > PROSENJIT_BOOT_UEFI_PATH_MAX ||
        device_path_bytes > UINT16_MAX ||
        output_capacity < 16u ||
        device_path_bytes > output_capacity - 16u)
        return -1;

    while (offset < device_path_bytes) {
        uint16_t node_length;
        uint8_t type, subtype;
        if (device_path_bytes - offset < EFI_DP_NODE_HEADER_BYTES)
            return -1;
        type = path[offset];
        subtype = path[offset + 1u];
        node_length = (uint16_t)path[offset + 2u] |
                      ((uint16_t)path[offset + 3u] << 8);
        if (node_length < EFI_DP_NODE_HEADER_BYTES ||
            node_length > device_path_bytes - offset ||
            terminal_seen)
            return -1;
        if (type == EFI_DP_TYPE_END) {
            if (subtype != EFI_DP_SUBTYPE_END_ENTIRE ||
                node_length != EFI_DP_NODE_HEADER_BYTES ||
                offset + node_length != device_path_bytes)
                return -1;
            terminal_seen = 1;
        } else if (subtype == EFI_DP_SUBTYPE_END_INSTANCE) {
            /* UEP1 carries one complete path instance, never a multi-path list. */
            return -1;
        }
        offset += node_length;
    }
    if (!terminal_seen || offset != device_path_bytes)
        return -1;

    total = 16u + device_path_bytes;
    efi_zero(out, total);
    out[0] = (uint8_t)(PROSENJIT_BOOT_UEFI_PATH_MAGIC & 0xffu);
    out[1] = (uint8_t)((PROSENJIT_BOOT_UEFI_PATH_MAGIC >> 8) & 0xffu);
    out[2] = (uint8_t)((PROSENJIT_BOOT_UEFI_PATH_MAGIC >> 16) & 0xffu);
    out[3] = (uint8_t)((PROSENJIT_BOOT_UEFI_PATH_MAGIC >> 24) & 0xffu);
    out[4] = (uint8_t)(total & 0xffu);
    out[5] = (uint8_t)((total >> 8) & 0xffu);
    out[6] = 1u;
    out[7] = PROSENJIT_BOOT_DEVICE_SOURCE_UEFI;
    out[8] = (uint8_t)(device_path_bytes & 0xffu);
    out[9] = (uint8_t)((device_path_bytes >> 8) & 0xffu);
    efi_copy(out + 16u, path, device_path_bytes);
    *output_bytes = total;
    return 0;
}
