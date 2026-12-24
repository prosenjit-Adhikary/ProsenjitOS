#include "partition.h"

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_le64(uint8_t *p, uint64_t value)
{
    put_le32(p, (uint32_t)value);
    put_le32(p + 4u, (uint32_t)(value >> 32));
}

/* GPT specifies the reflected IEEE CRC-32 polynomial, not CRC32C. */
static uint32_t partition_crc32_update(uint32_t crc,
                                       const uint8_t *data,
                                       uint32_t length)
{
    for (uint32_t i = 0u; i < length; ++i) {
        crc ^= data[i];
        for (uint32_t bit = 0u; bit < 8u; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc;
}

static uint32_t partition_crc32(const uint8_t *data, uint32_t length)
{
    return partition_crc32_update(0xFFFFFFFFu, data, length) ^ 0xFFFFFFFFu;
}

/* Number of logical sectors needed to cover an entry starting at offset. */
static uint32_t partition_gpt_entry_sector_count(uint32_t offset,
                                                  uint32_t entry_size,
                                                  uint32_t sector_size)
{
    uint64_t span;
    uint64_t sectors;
    if (sector_size != PROS_PARTITION_SUPPORTED_SECTOR_SIZE ||
        offset >= sector_size || entry_size == 0u ||
        entry_size > PROS_PARTITION_MAX_GPT_ENTRY_SIZE)
        return 0u;
    span = (uint64_t)offset + entry_size;
    sectors = (span + sector_size - 1u) / sector_size;
    return sectors <= UINT32_MAX ? (uint32_t)sectors : 0u;
}

static void partition_test_gpt_update_crcs(uint8_t *media,
                                            uint32_t entry_count,
                                            uint32_t entry_size)
{
    uint32_t entry_bytes = entry_count * entry_size;
    uint8_t *header = media + 512u;
    uint8_t *backup = media + 15u * 512u;
    for (uint32_t i = 0u; i < entry_bytes; ++i)
        media[13u * 512u + i] = media[2u * 512u + i];
    put_le32(header + 88u, partition_crc32(media + 2u * 512u, entry_bytes));
    put_le32(header + 16u, 0u);
    put_le32(header + 16u, partition_crc32(header, le32(header + 12u)));
    for (uint32_t i = 0u; i < 512u; ++i)
        backup[i] = header[i];
    backup[24u] = 15u;
    backup[32u] = 1u;
    backup[72u] = 13u;
    put_le32(backup + 88u, partition_crc32(media + 13u * 512u, entry_bytes));
    put_le32(backup + 16u, 0u);
    put_le32(backup + 16u, partition_crc32(backup, le32(backup + 12u)));
}

static void partition_test_gpt_update_backup_header_crc(uint8_t *media)
{
    uint8_t *backup = media + 15u * 512u;
    put_le32(backup + 16u, 0u);
    put_le32(backup + 16u, partition_crc32(backup, le32(backup + 12u)));
}

int partition_probe(struct pros_block_device *device,
                    enum pros_partition_type *table_type)
{
    uint8_t sector[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    enum pros_partition_type detected = PROS_PARTITION_MBR;
    if (!device || !table_type || device->sector_size != PROS_PARTITION_SUPPORTED_SECTOR_SIZE)
        return PROS_PARTITION_EINVAL;
    if (block_device_read(device, 0, 1, sector) != PROS_BLOCK_OK)
        return PROS_PARTITION_EIO;
    if (le16(sector + 510) != 0xAA55)
        return PROS_PARTITION_ENOTSUP;
    uint32_t protective_entries = 0u;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t *entry = sector + 446 + i * 16;
        uint8_t type = entry[4];
        uint32_t first_lba = le32(entry + 8u);
        uint32_t sector_count = le32(entry + 12u);
        if (type == 0xEEu) {
            uint64_t expected_count;
            uint8_t header[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
            ++protective_entries;
            if (device->sector_count < 2u)
                return PROS_PARTITION_EINVAL;
            expected_count = device->sector_count - 1u;
            if (expected_count > UINT32_MAX)
                expected_count = UINT32_MAX;
            /* A protective MBR is a single, inactive entry covering the disk. */
            if (entry[0] != 0u || first_lba != 1u ||
                sector_count != (uint32_t)expected_count)
                return PROS_PARTITION_EINVAL;
            if (block_device_read(device, 1, 1, header) != PROS_BLOCK_OK)
                return PROS_PARTITION_EIO;
            if (header[0] == 'E' && header[1] == 'F' && header[2] == 'I' &&
                header[3] == ' ' && header[4] == 'P' && header[5] == 'A' &&
                header[6] == 'R' && header[7] == 'T')
                detected = PROS_PARTITION_GPT;
            else
                return PROS_PARTITION_EINVAL;
        }
    }
    if (protective_entries > 1u)
        return PROS_PARTITION_EINVAL;
    if (protective_entries == 1u) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            const uint8_t *entry = sector + 446u + i * 16u;
            if (entry[4] != 0xEEu &&
                (entry[0] != 0u || entry[4] != 0u ||
                 le32(entry + 8u) != 0u ||
                 le32(entry + 12u) != 0u))
                return PROS_PARTITION_EINVAL;
        }
    }
    *table_type = detected;
    return PROS_PARTITION_OK;
}

static void partition_clear_results(struct pros_partition *partitions,
                                     uint32_t count)
{
    if (!partitions)
        return;
    for (uint32_t i = 0u; i < count; ++i) {
        partitions[i].first_lba = 0u;
        partitions[i].sector_count = 0u;
        partitions[i].mbr_type = 0u;
        partitions[i].table_type = PROS_PARTITION_NONE;
        for (uint32_t b = 0u; b < 16u; ++b)
            partitions[i].type_guid[b] = 0u;
    }
}

int partition_read_mbr(struct pros_block_device *device,
                       struct pros_partition *partitions,
                       uint32_t capacity, uint32_t *count)
{
    uint8_t sector[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    uint32_t found = 0;
    if (!device || !partitions || !count || capacity == 0 || device->sector_size != PROS_PARTITION_SUPPORTED_SECTOR_SIZE)
        return PROS_PARTITION_EINVAL;
    *count = 0u;
    /* Keep every failed scan from exposing stale entries from an older scan. */
    partition_clear_results(partitions, capacity);
    if (block_device_read(device, 0, 1, sector) != PROS_BLOCK_OK)
        return PROS_PARTITION_EIO;
    if (le16(sector + 510) != 0xAA55)
        return PROS_PARTITION_ENOTSUP;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t *entry = sector + 446 + i * 16;
        uint32_t first = le32(entry + 8);
        uint32_t sectors = le32(entry + 12);
        uint8_t type = entry[4];

        /* The MBR status byte is exactly 0x00 (inactive) or 0x80 (bootable). */
        if (entry[0] != 0u && entry[0] != 0x80u) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        if (type == 0u) {
            /* An unused entry may not carry an LBA range. */
            if (first != 0u || sectors != 0u) {
                partition_clear_results(partitions, found);
                return PROS_PARTITION_EINVAL;
            }
            continue;
        }
        if (sectors == 0u || first == 0u ||
            first >= device->sector_count ||
            (uint64_t)sectors > device->sector_count - first) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        /* Primary MBR extents must not overlap one another. */
        for (uint32_t previous = 0u; previous < found; ++previous) {
            uint64_t previous_end =
                partitions[previous].first_lba +
                partitions[previous].sector_count;
            uint64_t current_end = (uint64_t)first + sectors;
            if ((uint64_t)first < previous_end &&
                partitions[previous].first_lba < current_end) {
                partition_clear_results(partitions, found);
                return PROS_PARTITION_EINVAL;
            }
        }
        if (found == capacity) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        partitions[found].first_lba = first;
        partitions[found].sector_count = sectors;
        partitions[found].mbr_type = type;
        partitions[found].table_type = PROS_PARTITION_MBR;
        for (uint32_t b = 0; b < 16; ++b)
            partitions[found].type_guid[b] = 0;
        ++found;
    }
    *count = found;
    return PROS_PARTITION_OK;
}

int partition_read_gpt(struct pros_block_device *device,
                       struct pros_partition *partitions,
                       uint32_t capacity, uint32_t *count)
{
    uint8_t header[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    uint8_t backup_header[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    uint8_t entry[PROS_PARTITION_MAX_GPT_ENTRY_READ_SECTORS *
                 PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    uint64_t entries_lba;
    uint64_t backup_entries_lba;
    uint32_t revision;
    uint32_t header_size;
    uint32_t entry_count;
    uint32_t entry_size;
    uint32_t found = 0;
    uint64_t current_lba;
    uint64_t backup_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint32_t expected_header_crc;
    uint32_t expected_entries_crc;
    uint8_t disk_guid_nonzero = 0u;
    uint32_t crc_state;
    uint8_t crc_sector[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
    if (!device || !partitions || !count || capacity == 0 || device->sector_size != PROS_PARTITION_SUPPORTED_SECTOR_SIZE)
        return PROS_PARTITION_EINVAL;
    *count = 0u;
    /*
     * Never leave entries from a previous successful scan visible after a
     * later failed scan. Clear the full caller-provided output capacity
     * before any I/O or validation that can fail.
     */
    partition_clear_results(partitions, capacity);
    if (block_device_read(device, 1, 1, header) != PROS_BLOCK_OK)
        return PROS_PARTITION_EIO;
    if (header[0] != 'E' || header[1] != 'F' || header[2] != 'I' || header[3] != ' ' ||
        header[4] != 'P' || header[5] != 'A' || header[6] != 'R' || header[7] != 'T')
        return PROS_PARTITION_ENOTSUP;
    revision = le32(header + 8u);
    header_size = le32(header + 12u);
    current_lba = le64(header + 24);
    backup_lba = le64(header + 32);
    first_usable_lba = le64(header + 40);
    last_usable_lba = le64(header + 48);
    entries_lba = le64(header + 72);
    entry_count = le32(header + 80);
    entry_size = le32(header + 84);
    if (revision < 0x00010000u || header_size < 92u ||
        header_size > device->sector_size || le32(header + 20u) != 0u ||
        current_lba != 1u || device->sector_count < 3u ||
        backup_lba != device->sector_count - 1u ||
        first_usable_lba < 2u || first_usable_lba > last_usable_lba ||
        last_usable_lba >= backup_lba ||
        entry_count == 0u ||
        entry_count > PROS_PARTITION_MAX_GPT_ENTRIES ||
        entry_size < 128u ||
        entry_size > PROS_PARTITION_MAX_GPT_ENTRY_SIZE ||
        (entry_size & 7u) != 0u || entries_lba < 2u ||
        entries_lba >= device->sector_count)
        return PROS_PARTITION_EINVAL;

    /* Validate the GPT header CRC with its checksum field treated as zero. */
    expected_header_crc = le32(header + 16u);
    put_le32(header + 16u, 0u);
    if (partition_crc32(header, header_size) != expected_header_crc)
        return PROS_PARTITION_EINVAL;
    put_le32(header + 16u, expected_header_crc);

    /* GPT disk GUID is required and must not be the all-zero nil GUID. */
    for (uint32_t i = 0u; i < 16u; ++i)
        disk_guid_nonzero |= header[56u + i];
    if (disk_guid_nonzero == 0u)
        return PROS_PARTITION_EINVAL;

    uint64_t entry_bytes = (uint64_t)entry_count * entry_size;
    uint64_t entry_sectors = entry_bytes / device->sector_size;
    if (entry_bytes % device->sector_size != 0u)
        ++entry_sectors;
    if (entry_sectors == 0u ||
        entry_sectors > device->sector_count - entries_lba ||
        entries_lba >= first_usable_lba ||
        entry_sectors > first_usable_lba - entries_lba)
        return PROS_PARTITION_EINVAL;

    /* Require both GPT copies to validate and agree; degraded recovery is
       deferred until the root-selection API can enforce read-only health. */
    if (block_device_read(device, backup_lba, 1u, backup_header) != PROS_BLOCK_OK)
        return PROS_PARTITION_EIO;
    if (backup_header[0] != 'E' || backup_header[1] != 'F' ||
        backup_header[2] != 'I' || backup_header[3] != ' ' ||
        backup_header[4] != 'P' || backup_header[5] != 'A' ||
        backup_header[6] != 'R' || backup_header[7] != 'T')
        return PROS_PARTITION_EINVAL;
    if (le32(backup_header + 8u) != revision ||
        le32(backup_header + 12u) != header_size ||
        le32(backup_header + 20u) != 0u ||
        le64(backup_header + 24u) != backup_lba ||
        le64(backup_header + 32u) != current_lba ||
        le64(backup_header + 40u) != first_usable_lba ||
        le64(backup_header + 48u) != last_usable_lba ||
        le32(backup_header + 80u) != entry_count ||
        le32(backup_header + 84u) != entry_size)
        return PROS_PARTITION_EINVAL;
    for (uint32_t i = 0u; i < 16u; ++i)
        if (backup_header[56u + i] != header[56u + i])
            return PROS_PARTITION_EINVAL;
    expected_header_crc = le32(backup_header + 16u);
    put_le32(backup_header + 16u, 0u);
    if (partition_crc32(backup_header, header_size) != expected_header_crc)
        return PROS_PARTITION_EINVAL;
    put_le32(backup_header + 16u, expected_header_crc);

    if (entry_sectors > backup_lba)
        return PROS_PARTITION_EINVAL;
    backup_entries_lba = le64(backup_header + 72u);
    if (backup_entries_lba < last_usable_lba + 1u ||
        backup_entries_lba > backup_lba ||
        entry_sectors > backup_lba - backup_entries_lba ||
        backup_entries_lba < entries_lba + entry_sectors)
        return PROS_PARTITION_EINVAL;

    /* Validate backup array CRC and compare every declared byte. */
    crc_state = 0xFFFFFFFFu;
    for (uint64_t offset = 0u; offset < entry_bytes;) {
        uint32_t bytes = (uint32_t)(entry_bytes - offset);
        uint64_t lba;
        if (bytes > device->sector_size)
            bytes = device->sector_size;
        if (block_device_lba_add(device, backup_entries_lba,
                                 offset / device->sector_size, &lba) != PROS_BLOCK_OK ||
            block_device_read(device, lba, 1u, crc_sector) != PROS_BLOCK_OK)
            return PROS_PARTITION_EIO;
        crc_state = partition_crc32_update(crc_state, crc_sector, bytes);
        offset += bytes;
    }
    if ((crc_state ^ 0xFFFFFFFFu) != le32(backup_header + 88u))
        return PROS_PARTITION_EINVAL;
    for (uint64_t offset = 0u; offset < entry_bytes;) {
        uint8_t primary_sector[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
        uint8_t backup_sector[PROS_PARTITION_SUPPORTED_SECTOR_SIZE];
        uint64_t primary_lba, backup_lba_entry;
        uint32_t bytes = (uint32_t)(entry_bytes - offset);
        if (bytes > device->sector_size)
            bytes = device->sector_size;
        if (block_device_lba_add(device, entries_lba,
                                 offset / device->sector_size, &primary_lba) != PROS_BLOCK_OK ||
            block_device_lba_add(device, backup_entries_lba,
                                 offset / device->sector_size, &backup_lba_entry) != PROS_BLOCK_OK ||
            block_device_read(device, primary_lba, 1u, primary_sector) != PROS_BLOCK_OK ||
            block_device_read(device, backup_lba_entry, 1u, backup_sector) != PROS_BLOCK_OK)
            return PROS_PARTITION_EIO;
        for (uint32_t i = 0u; i < bytes; ++i)
            if (primary_sector[i] != backup_sector[i])
                return PROS_PARTITION_EINVAL;
        offset += bytes;
    }

    /*
     * Check the complete entry-array CRC before publishing any parsed entries.
     * Stream one sector at a time so large, otherwise valid arrays do not
     * require an unbounded allocation.
     */
    expected_entries_crc = le32(header + 88u);
    crc_state = 0xFFFFFFFFu;
    for (uint64_t offset = 0u; offset < entry_bytes;) {
        uint64_t lba;
        uint32_t bytes = (uint32_t)(entry_bytes - offset);
        if (bytes > device->sector_size)
            bytes = device->sector_size;
        if (block_device_lba_add(device, entries_lba,
                                 offset / device->sector_size,
                                 &lba) != PROS_BLOCK_OK ||
            block_device_read(device, lba, 1u, crc_sector) != PROS_BLOCK_OK)
            return PROS_PARTITION_EIO;
        crc_state = partition_crc32_update(crc_state, crc_sector, bytes);
        offset += bytes;
    }
    if ((crc_state ^ 0xFFFFFFFFu) != expected_entries_crc)
        return PROS_PARTITION_EINVAL;
    /* Scan the complete bounded entry array; never hide partitions past capacity. */
    for (uint32_t i = 0; i < entry_count; ++i) {
        uint64_t byte_offset = (uint64_t)i * entry_size;
        uint64_t lba;
        uint32_t offset = (uint32_t)(byte_offset % device->sector_size);
        if (block_device_lba_add(device, entries_lba,
                                 byte_offset / device->sector_size,
                                 &lba) != PROS_BLOCK_OK) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        uint32_t sectors_to_read = partition_gpt_entry_sector_count(
            offset, entry_size, device->sector_size);
        if (sectors_to_read == 0u ||
            sectors_to_read > sizeof(entry) / device->sector_size ||
            !block_device_lba_range_valid(device, lba, sectors_to_read)) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        if (block_device_read(device, lba, sectors_to_read, entry) != PROS_BLOCK_OK) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EIO;
        }
        uint8_t empty = 1;
        for (uint32_t b = 0; b < 16; ++b)
            if (entry[offset + b] != 0) { empty = 0; break; }
        if (empty)
            continue;
        uint64_t first_lba = le64(entry + offset + 32);
        uint64_t last_lba = le64(entry + offset + 40);
        if (last_lba < first_lba || first_lba < first_usable_lba ||
            last_lba > last_usable_lba || last_lba >= device->sector_count) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        /* Distinct GPT entries may not describe overlapping disk extents. */
        {
            uint64_t current_end = last_lba + 1u;
            for (uint32_t previous = 0u; previous < found; ++previous) {
                uint64_t previous_end =
                    partitions[previous].first_lba +
                    partitions[previous].sector_count;
                if (first_lba < previous_end &&
                    partitions[previous].first_lba < current_end) {
                    partition_clear_results(partitions, found);
                    return PROS_PARTITION_EINVAL;
                }
            }
        }
        if (found == capacity) {
            partition_clear_results(partitions, found);
            return PROS_PARTITION_EINVAL;
        }
        partitions[found].first_lba = first_lba;
        partitions[found].sector_count = last_lba - first_lba + 1u;
        partitions[found].mbr_type = 0;
        partitions[found].table_type = PROS_PARTITION_GPT;
        for (uint32_t b = 0; b < 16; ++b)
            partitions[found].type_guid[b] = entry[offset + b];
        ++found;
    }
    *count = found;
    return PROS_PARTITION_OK;
}

static void partition_trace_record(struct pros_partition_device *view,
                                    uint64_t local_lba, uint64_t parent_lba,
                                    uint32_t count, uint8_t write)
{
    struct pros_partition_trace_event *event;
    if (!view)
        return;
    event = &view->trace[view->trace_head];
    event->local_lba = local_lba;
    event->parent_lba = parent_lba;
    event->count = count;
    event->write = write;
    view->trace_head = (view->trace_head + 1u) % PROS_PARTITION_TRACE_DEPTH;
    if (view->trace_count < PROS_PARTITION_TRACE_DEPTH)
        ++view->trace_count;
}

void partition_trace_reset(struct pros_partition_device *view)
{
    if (!view)
        return;
    view->trace_count = 0u;
    view->trace_head = 0u;
}

int partition_trace_find(const struct pros_partition_device *view, uint64_t lba,
                         uint8_t write, uint64_t *parent_lba,
                         uint32_t *trace_count)
{
    if (!view || !parent_lba || !trace_count)
        return PROS_PARTITION_EINVAL;
    for (uint32_t n = 0u; n < view->trace_count; ++n) {
        uint32_t index = (view->trace_head + PROS_PARTITION_TRACE_DEPTH - 1u - n) %
                         PROS_PARTITION_TRACE_DEPTH;
        const struct pros_partition_trace_event *event = &view->trace[index];
        if (event->write == write && lba >= event->local_lba &&
            lba - event->local_lba < event->count) {
            if (block_device_lba_add(view->parent, event->parent_lba,
                                     lba - event->local_lba,
                                     parent_lba) != PROS_BLOCK_OK)
                return PROS_PARTITION_EINVAL;
            *trace_count = event->count;
            return PROS_PARTITION_OK;
        }
    }
    return PROS_PARTITION_ENOTSUP;
}

static int partition_device_read(struct pros_block_device *device,
                                 uint64_t lba, uint32_t count, void *buffer)
{
    struct pros_partition_device *view;
    if (!device || !buffer || !device->private_data)
        return PROS_BLOCK_EINVAL;
    view = (struct pros_partition_device *)device->private_data;
    if (!view->parent || !block_device_lba_range_valid(device, lba, count))
        return PROS_BLOCK_EINVAL;
    uint64_t parent_lba;
    if (block_device_lba_add(view->parent, view->first_lba, lba,
                             &parent_lba) != PROS_BLOCK_OK ||
        !block_device_lba_range_valid(view->parent, parent_lba, count))
        return PROS_BLOCK_EINVAL;
    partition_trace_record(view, lba, parent_lba, count, 0u);
    return block_device_read(view->parent, parent_lba, count, buffer);
}

static int partition_device_flush(struct pros_block_device *device)
{
    struct pros_partition_device *view;
    if (!device || !device->private_data)
        return PROS_BLOCK_EINVAL;
    view = (struct pros_partition_device *)device->private_data;
    if (!view->parent)
        return PROS_BLOCK_EINVAL;
    return block_device_flush(view->parent);
}

static int partition_device_write(struct pros_block_device *device,
                                  uint64_t lba, uint32_t count,
                                  const void *buffer)
{
    struct pros_partition_device *view;
    if (!device || !buffer || !device->private_data)
        return PROS_BLOCK_EINVAL;
    view = (struct pros_partition_device *)device->private_data;
    if (!view->parent || !view->parent->write ||
        !block_device_lba_range_valid(device, lba, count))
        return PROS_BLOCK_EINVAL;
    uint64_t parent_lba;
    if (block_device_lba_add(view->parent, view->first_lba, lba,
                             &parent_lba) != PROS_BLOCK_OK ||
        !block_device_lba_range_valid(view->parent, parent_lba, count))
        return PROS_BLOCK_EINVAL;
    partition_trace_record(view, lba, parent_lba, count, 1u);
    return block_device_write(view->parent, parent_lba, count, buffer);
}

int partition_device_init(struct pros_partition_device *view,
                          struct pros_block_device *parent,
                          const struct pros_partition *partition)
{
    /*
     * Validate every condition that can make block_device_init() fail before
     * touching the caller-owned view. A missing parent read callback would
     * otherwise create a view that can never service reads.
     */
    if (!view || !parent || !partition || !parent->read ||
        parent->sector_size == 0u || partition->sector_count == 0u ||
        partition->first_lba >= parent->sector_count ||
        partition->sector_count > parent->sector_count - partition->first_lba)
        return PROS_PARTITION_EINVAL;
    view->parent = parent;
    view->first_lba = partition->first_lba;
    partition_trace_reset(view);
    if (block_device_init(&view->device, parent->sector_size,
                          partition->sector_count, partition_device_read,
                          parent->write ? partition_device_write : 0, view) !=
        PROS_BLOCK_OK)
        return PROS_PARTITION_EINVAL;
    if (parent->flush &&
        block_device_set_flush(&view->device, partition_device_flush) != PROS_BLOCK_OK)
        return PROS_PARTITION_EINVAL;
    return PROS_PARTITION_OK;
}

static uint8_t partition_test_media[16 * 512];
static uint64_t partition_test_fail_lba = UINT64_MAX;
static uint32_t partition_test_read_calls;
static uint8_t partition_test_large_media[64u * 512u];

static int partition_test_large_read(struct pros_block_device *device,
                                     uint64_t lba, uint32_t count,
                                     void *buffer)
{
    if (!device || device->sector_size != 512u || !buffer ||
        lba >= 64u || count == 0u || count > 64u - lba)
        return PROS_BLOCK_EINVAL;
    for (uint32_t i = 0u; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] =
            partition_test_large_media[lba * 512u + i];
    return PROS_BLOCK_OK;
}

/*
 * Exercise a 1016-byte GPT entry that starts at offset 504. It spans three
 * 512-byte sectors and fills the 1536-byte scratch capacity exactly.
 */
static int partition_test_three_sector_gpt_entry(void)
{
    struct pros_block_device device;
    struct pros_partition partitions[2];
    uint32_t count = 0u;
    uint8_t *media = partition_test_large_media;
    uint8_t *header = media + 512u;
    uint8_t *backup = media + 63u * 512u;
    uint8_t *entries = media + 2u * 512u;
    uint8_t *backup_entries = media + 59u * 512u;
    const uint32_t entry_count = 2u;
    const uint32_t entry_size = 1016u;
    const uint32_t entry_bytes = entry_count * entry_size;

    for (uint32_t i = 0u; i < sizeof(partition_test_large_media); ++i)
        media[i] = 0u;

    media[446u + 4u] = 0xEEu;
    put_le32(media + 446u + 8u, 1u);
    put_le32(media + 446u + 12u, 63u);
    media[510u] = 0x55u;
    media[511u] = 0xAAu;

    header[0] = 'E'; header[1] = 'F'; header[2] = 'I'; header[3] = ' ';
    header[4] = 'P'; header[5] = 'A'; header[6] = 'R'; header[7] = 'T';
    put_le32(header + 8u, 0x00010000u);
    put_le32(header + 12u, 92u);
    put_le64(header + 24u, 1u);
    put_le64(header + 32u, 63u);
    put_le64(header + 40u, 6u);
    put_le64(header + 48u, 57u);
    header[56u] = 0xA5u;
    put_le64(header + 72u, 2u);
    put_le32(header + 80u, entry_count);
    put_le32(header + 84u, entry_size);

    /* Entry zero is empty. Entry one starts at byte offset 504 in LBA 3. */
    entries[entry_size] = 0x11u;
    put_le64(entries + entry_size + 32u, 6u);
    put_le64(entries + entry_size + 40u, 7u);
    put_le32(header + 88u, partition_crc32(entries, entry_bytes));
    put_le32(header + 16u, 0u);
    put_le32(header + 16u, partition_crc32(header, 92u));

    for (uint32_t i = 0u; i < entry_bytes; ++i)
        backup_entries[i] = entries[i];
    for (uint32_t i = 0u; i < 512u; ++i)
        backup[i] = header[i];
    put_le64(backup + 24u, 63u);
    put_le64(backup + 32u, 1u);
    put_le64(backup + 72u, 59u);
    put_le32(backup + 88u, partition_crc32(backup_entries, entry_bytes));
    put_le32(backup + 16u, 0u);
    put_le32(backup + 16u, partition_crc32(backup, 92u));

    if (block_device_init(&device, 512u, 64u,
                          partition_test_large_read, 0, 0) != PROS_BLOCK_OK ||
        partition_probe(&device, &(enum pros_partition_type){0}) !=
            PROS_PARTITION_OK ||
        partition_read_gpt(&device, partitions, 2u, &count) !=
            PROS_PARTITION_OK ||
        count != 1u || partitions[0].first_lba != 6u ||
        partitions[0].sector_count != 2u ||
        partitions[0].type_guid[0] != 0x11u)
        return -1;
    return 0;
}

static int partition_test_read(struct pros_block_device *device,
                               uint64_t lba, uint32_t count, void *buffer)
{
    ++partition_test_read_calls;
    if (!buffer || !device || device->sector_size != PROS_PARTITION_SUPPORTED_SECTOR_SIZE ||
        lba >= 16u || count > 16u - lba)
        return PROS_BLOCK_EINVAL;
    if (partition_test_fail_lba >= lba &&
        partition_test_fail_lba - lba < count)
        return PROS_BLOCK_EIO;
    for (uint32_t i = 0; i < count * 512u; ++i)
        ((uint8_t *)buffer)[i] = partition_test_media[lba * 512u + i];
    return PROS_BLOCK_OK;
}

static int partition_test_write(struct pros_block_device *device,
                                uint64_t lba, uint32_t count,
                                const void *buffer)
{
    (void)device;
    if (!buffer || lba >= 16u || count > 16u - lba)
        return PROS_BLOCK_EINVAL;
    for (uint32_t i = 0; i < count * 512u; ++i)
        partition_test_media[lba * 512u + i] = ((const uint8_t *)buffer)[i];
    return PROS_BLOCK_OK;
}

int partition_selftest(void)
{
    struct pros_block_device parent;
    struct pros_partition_device view;
    struct pros_partition part;
    uint8_t buffer[512];
    struct pros_partition partitions[4];

    for (uint32_t i = 0; i < sizeof(partition_test_media); ++i)
        partition_test_media[i] = 0;
    partition_test_media[510] = 0x55;
    partition_test_media[511] = 0xAA;
    partition_test_media[446 + 4] = 0x0Bu;
    partition_test_media[446 + 8] = 1u;
    partition_test_media[446 + 12] = 2u;

    if (block_device_init(&parent, 512, 4, partition_test_read,
                          partition_test_write, 0) != PROS_BLOCK_OK)
        return -1;

    /* Check exact 1-, 2-, and 3-sector spans at the supported geometry boundary. */
    if (partition_gpt_entry_sector_count(0u, 128u, 512u) != 1u ||
        partition_gpt_entry_sector_count(304u, 304u, 512u) != 2u ||
        partition_gpt_entry_sector_count(504u, 1016u, 512u) != 3u ||
        partition_gpt_entry_sector_count(511u, 1024u, 512u) != 3u ||
        partition_gpt_entry_sector_count(504u, 1025u, 512u) != 0u ||
        partition_gpt_entry_sector_count(512u, 128u, 512u) != 0u ||
        partition_gpt_entry_sector_count(0u, 128u, 4096u) != 0u)
        return -48;

    /*
     * The block layer accepts non-zero logical sector sizes generally, but
     * this parser has fixed 512-byte wire buffers. A 4Kn device must be
     * rejected before any callback can write 4096 bytes into those buffers.
     */
    {
        struct pros_block_device four_kn = parent;
        enum pros_partition_type unchanged_type = PROS_PARTITION_GPT;
        uint32_t unchanged_count = 0xA5A5A5A5u;
        uint32_t reads_before = partition_test_read_calls;
        four_kn.sector_size = 4096u;
        if (partition_probe(&four_kn, &unchanged_type) !=
                PROS_PARTITION_EINVAL ||
            unchanged_type != PROS_PARTITION_GPT ||
            partition_read_mbr(&four_kn, partitions, 1u,
                               &unchanged_count) != PROS_PARTITION_EINVAL ||
            unchanged_count != 0xA5A5A5A5u ||
            partition_read_gpt(&four_kn, partitions, 1u,
                               &unchanged_count) != PROS_PARTITION_EINVAL ||
            unchanged_count != 0xA5A5A5A5u ||
            partition_test_read_calls != reads_before)
            return -47;
    }

    /* Failed reads must not leave stale partition counts or probe results. */
    {
        struct pros_partition failed_partitions[2];
        uint32_t failed_count = 0xA5A5A5A5u;
        enum pros_partition_type failed_type = PROS_PARTITION_GPT;
        partition_test_fail_lba = 0u;
        if (partition_read_mbr(&parent, failed_partitions, 2u,
                               &failed_count) != PROS_PARTITION_EIO ||
            failed_count != 0u)
            return -10;
        partition_test_fail_lba = UINT64_MAX;
        failed_count = 0xA5A5A5A5u;
        partition_test_media[446u + 4u] = 0xEEu;
        /* Keep the protective extent valid so the injected LBA 1 read fails. */
        partition_test_media[446u + 12u] = 3u;
        partition_test_fail_lba = 1u;
        if (partition_probe(&parent, &failed_type) != PROS_PARTITION_EIO ||
            failed_type != PROS_PARTITION_GPT)
            return -11;
        partition_test_fail_lba = UINT64_MAX;
        partition_test_media[446u + 4u] = 0x0Bu;
        partition_test_media[446u + 12u] = 2u;
    }

    /*
     * Failed partition-view initialization must not mutate caller state.
     * Exercise both failure conditions that block_device_init() would
     * otherwise discover only after the view has already been modified.
     */
    {
        struct pros_partition_device rejected_view;
        struct pros_block_device invalid_parent = parent;
        struct pros_partition candidate = {0};
        candidate.first_lba = 1u;
        candidate.sector_count = 2u;
        for (uint32_t i = 0u; i < sizeof(rejected_view); ++i)
            ((uint8_t *)&rejected_view)[i] = 0xA5u;
        rejected_view.parent = &parent;
        rejected_view.first_lba = UINT64_MAX;
        rejected_view.trace_count = 17u;
        rejected_view.trace_head = 9u;
        rejected_view.device.sector_size = 0xA5A5A5A5u;
        rejected_view.device.sector_count = UINT64_MAX;
        rejected_view.device.read = partition_test_read;
        rejected_view.device.write = partition_test_write;
        rejected_view.device.flush = 0;
        rejected_view.device.private_data = &rejected_view;

        invalid_parent.sector_size = 0u;
        if (partition_device_init(&rejected_view, &invalid_parent, &candidate) !=
                PROS_PARTITION_EINVAL ||
            rejected_view.parent != &parent ||
            rejected_view.first_lba != UINT64_MAX ||
            rejected_view.trace_count != 17u ||
            rejected_view.trace_head != 9u ||
            rejected_view.device.sector_size != 0xA5A5A5A5u ||
            rejected_view.device.sector_count != UINT64_MAX ||
            rejected_view.device.read != partition_test_read ||
            rejected_view.device.write != partition_test_write ||
            rejected_view.device.flush != 0 ||
            rejected_view.device.private_data != &rejected_view)
            return -8;

        invalid_parent = parent;
        invalid_parent.read = 0;
        if (partition_device_init(&rejected_view, &invalid_parent, &candidate) !=
                PROS_PARTITION_EINVAL ||
            rejected_view.parent != &parent ||
            rejected_view.first_lba != UINT64_MAX ||
            rejected_view.trace_count != 17u ||
            rejected_view.trace_head != 9u ||
            rejected_view.device.sector_size != 0xA5A5A5A5u ||
            rejected_view.device.sector_count != UINT64_MAX ||
            rejected_view.device.read != partition_test_read ||
            rejected_view.device.write != partition_test_write ||
            rejected_view.device.flush != 0 ||
            rejected_view.device.private_data != &rejected_view)
            return -9;
    }
    uint32_t count = 0;
    if (partition_read_mbr(&parent, partitions, 4, &count) !=
            PROS_PARTITION_OK ||
        count != 1u || partitions[0].first_lba != 1u ||
        partitions[0].sector_count != 2u)
        return -1;
    /* A later invalid MBR entry must not expose earlier partial results. */
    partition_test_media[446u + 16u + 4u] = 0x83u;
    partition_test_media[446u + 16u + 8u] = 0xFFu;
    partition_test_media[446u + 16u + 12u] = 0xFFu;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].first_lba != 0u ||
        partitions[0].sector_count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -13;
    partition_test_media[446u + 16u + 4u] = 0u;
    partition_test_media[446u + 16u + 8u] = 0u;
    partition_test_media[446u + 16u + 12u] = 0u;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_OK || count != 1u)
        return -14;

    /* Reject invalid boot status without publishing partial partition data. */
    partition_test_media[446u] = 0x7Fu;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -16;
    partition_test_media[446u] = 0u;

    /* A type-zero entry carrying an extent is malformed, not an empty slot. */
    partition_test_media[446u + 4u] = 0u;
    partition_test_media[446u + 8u] = 1u;
    partition_test_media[446u + 12u] = 2u;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -17;
    partition_test_media[446u + 4u] = 0x0Bu;

    /* Reject overlapping primary entries, even when both ranges are in-bounds. */
    partition_test_media[446u + 16u + 4u] = 0x83u;
    partition_test_media[446u + 16u + 8u] = 2u;
    partition_test_media[446u + 16u + 12u] = 1u;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -18;
    partition_test_media[446u + 16u + 4u] = 0u;
    partition_test_media[446u + 16u + 8u] = 0u;
    partition_test_media[446u + 16u + 12u] = 0u;

    /* Valid active/inactive boot flags remain accepted. */
    partition_test_media[446u] = 0x80u;
    if (partition_read_mbr(&parent, partitions, 4u, &count) !=
            PROS_PARTITION_OK || count != 1u)
        return -19;
    partition_test_media[446u] = 0u;
    part = partitions[0];
    if (partition_device_init(&view, &parent, &part) != PROS_PARTITION_OK)
        return -1;
    if (block_device_read(&view.device, 0, 1, buffer) != PROS_BLOCK_OK)
        return -1;
    if (buffer[0] != partition_test_media[512])
        return -1;
    {
        uint64_t translated = 0u;
        uint32_t trace_count = 0u;
        if (partition_trace_find(&view, 0u, 0u, &translated,
                                 &trace_count) != PROS_PARTITION_OK ||
            translated != 1u || trace_count != 1u)
            return -2;
        if (block_device_read(&view.device, 1u, 1u, buffer) != PROS_BLOCK_OK ||
            partition_trace_find(&view, 1u, 0u, &translated,
                                 &trace_count) != PROS_PARTITION_OK ||
            translated != 2u)
            return -3;
    }
    if (block_device_read(&view.device, 2, 1, buffer) != PROS_BLOCK_EINVAL)
        return -40;

    /*
     * GPT regression: exercise an entry that crosses a sector boundary.
     * A 304-byte entry starts at offset 304, so its tail is in the next
     * sector and must be read as a two-sector span.
     */
    static uint8_t gpt_media[16u * 512u];
    for (uint32_t i = 0u; i < sizeof(gpt_media); ++i)
        gpt_media[i] = 0u;
    gpt_media[512u + 0u] = 'E';
    gpt_media[512u + 1u] = 'F';
    gpt_media[512u + 2u] = 'I';
    gpt_media[512u + 3u] = ' ';
    gpt_media[512u + 4u] = 'P';
    gpt_media[512u + 5u] = 'A';
    gpt_media[512u + 6u] = 'R';
    gpt_media[512u + 7u] = 'T';
    gpt_media[446u + 4u] = 0xEEu;
    put_le32(gpt_media + 446u + 8u, 1u);
    put_le32(gpt_media + 446u + 12u, 15u);
    gpt_media[510u] = 0x55u;
    gpt_media[511u] = 0xAAu;
    put_le32(gpt_media + 512u + 8u, 0x00010000u);
    gpt_media[512u + 12u] = 92u;
    gpt_media[512u + 24u] = 1u;
    gpt_media[512u + 32u] = 15u;
    gpt_media[512u + 40u] = 4u;
    gpt_media[512u + 48u] = 10u;
    gpt_media[512u + 56u] = 0xA5u;
    gpt_media[512u + 72u] = 2u;
    gpt_media[512u + 80u] = 2u;
    put_le32(gpt_media + 512u + 84u, 304u);
    gpt_media[2u * 512u + 304u] = 0x11u;
    /* Device has 16 sectors: usable LBAs 4..10, partition spans 4..5. */
    gpt_media[2u * 512u + 336u] = 4u;
    gpt_media[2u * 512u + 344u] = 5u;
    partition_test_gpt_update_crcs(gpt_media, 2u, 304u);

    struct pros_block_device gpt_parent;
    if (block_device_init(&gpt_parent, 512u, 16u, partition_test_read, 0, 0) !=
        PROS_BLOCK_OK)
        return -2;
    /*
     * Reuse the callback's media backing by copying the GPT image into the
     * existing test medium before probing.
     */
    for (uint32_t i = 0u; i < sizeof(gpt_media); ++i) {
        if (i < sizeof(partition_test_media))
            partition_test_media[i] = gpt_media[i];
    }
    enum pros_partition_type gpt_type = PROS_PARTITION_NONE;
    if (partition_probe(&gpt_parent, &gpt_type) != PROS_PARTITION_OK ||
        gpt_type != PROS_PARTITION_GPT)
        return -3;

    /* Protective MBR must start at LBA 1 and cover the device extent. */
    put_le32(partition_test_media + 446u + 8u, 2u);
    if (partition_probe(&gpt_parent, &gpt_type) != PROS_PARTITION_EINVAL)
        return -42;
    put_le32(partition_test_media + 446u + 8u, 1u);
    put_le32(partition_test_media + 446u + 12u, 6u);
    if (partition_probe(&gpt_parent, &gpt_type) != PROS_PARTITION_EINVAL)
        return -43;
    put_le32(partition_test_media + 446u + 12u, 15u);
    partition_test_media[446u + 16u + 4u] = 0x83u;
    put_le32(partition_test_media + 446u + 16u + 8u, 4u);
    put_le32(partition_test_media + 446u + 16u + 12u, 2u);
    if (partition_probe(&gpt_parent, &gpt_type) != PROS_PARTITION_EINVAL)
        return -44;
    partition_test_media[446u + 16u + 4u] = 0u;
    put_le32(partition_test_media + 446u + 16u + 8u, 0u);
    put_le32(partition_test_media + 446u + 16u + 12u, 0u);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_OK ||
        count != 1u || partitions[0].first_lba != 4u ||
        partitions[0].sector_count != 2u ||
        partitions[0].type_guid[0] != 0x11u)
        return -41;

    /*
     * A caller capacity smaller than the number of non-empty GPT entries
     * must fail closed. The previous loop stopped as soon as capacity was
     * reached and silently hid later partitions, which could conceal a
     * second native-root candidate from the root selector.
     */
    put_le32(partition_test_media + 512u + 80u, 3u);
    partition_test_media[3u * 512u + 96u] = 0x22u;
    partition_test_media[3u * 512u + 96u + 32u] = 6u;
    partition_test_media[3u * 512u + 96u + 40u] = 7u;
    partition_test_gpt_update_crcs(partition_test_media, 3u, 304u);
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 1u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].first_lba != 0u ||
        partitions[0].sector_count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -46;

    /* Restore the two-entry fixture for the remaining validation tests. */
    partition_test_media[3u * 512u + 96u] = 0u;
    partition_test_media[3u * 512u + 96u + 32u] = 0u;
    partition_test_media[3u * 512u + 96u + 40u] = 0u;
    put_le32(partition_test_media + 512u + 80u, 2u);
    partition_test_gpt_update_crcs(partition_test_media, 2u, 304u);

    /*
     * GPT entry arrays are attacker-controlled input. Reject counts above
     * the explicit parser work budget before computing/reading the array.
     */
    put_le32(partition_test_media + 512u + 80u,
             PROS_PARTITION_MAX_GPT_ENTRIES + 1u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -47;
    put_le32(partition_test_media + 512u + 80u, 2u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));

    /* A checksum-valid GPT header with a nil disk GUID is invalid. */
    partition_test_media[512u + 56u] = 0u;
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -45;
    partition_test_media[512u + 56u] = 0xA5u;
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));

    /* Reject non-primary geometry, reserved bits, and misaligned entry sizes. */
    put_le32(partition_test_media + 512u + 32u, 6u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -22;
    put_le32(partition_test_media + 512u + 32u, 15u);
    put_le32(partition_test_media + 512u + 20u, 1u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -23;
    put_le32(partition_test_media + 512u + 20u, 0u);
    put_le32(partition_test_media + 512u + 84u, 129u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -24;
    put_le32(partition_test_media + 512u + 84u, 304u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));

    /*
     * Two checksum-valid, individually in-range entries that overlap must be
     * rejected, and the first parsed entry must not leak through on failure.
     */
    partition_test_media[2u * 512u] = 0x22u;
    partition_test_media[2u * 512u + 32u] = 4u;
    partition_test_media[2u * 512u + 40u] = 5u;
    partition_test_gpt_update_crcs(partition_test_media, 2u, 304u);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -25;
    partition_test_media[2u * 512u] = 0u;
    partition_test_media[2u * 512u + 32u] = 0u;
    partition_test_media[2u * 512u + 40u] = 0u;
    partition_test_gpt_update_crcs(partition_test_media, 2u, 304u);

    /* Header and entry-array checksums are independently enforced. */
    partition_test_media[512u + 20u] ^= 0x01u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -20;
    partition_test_media[512u + 20u] ^= 0x01u;
    partition_test_media[2u * 512u + 304u + 16u] ^= 0x01u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -21;
    partition_test_media[2u * 512u + 304u + 16u] ^= 0x01u;

    /*
     * A valid primary copy cannot hide a corrupt backup; conversely, a valid
     * backup cannot be used as an implicit recovery source when primary CRC
     * validation fails. Both cases must leave the complete output cleared.
     */
    partitions[3].first_lba = UINT64_MAX;
    partitions[3].sector_count = UINT64_MAX;
    partitions[3].table_type = PROS_PARTITION_GPT;
    partition_test_media[15u * 512u + 16u] ^= 0x01u;
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE ||
        partitions[3].first_lba != 0u ||
        partitions[3].sector_count != 0u ||
        partitions[3].table_type != PROS_PARTITION_NONE)
        return -48;
    partition_test_media[15u * 512u + 16u] ^= 0x01u;

    /* Backup-only validity is not accepted: corrupt the primary header CRC. */
    partition_test_media[512u + 16u] ^= 0x01u;
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE ||
        partitions[3].table_type != PROS_PARTITION_NONE)
        return -60;
    partition_test_media[512u + 16u] ^= 0x01u;

    /* Backup entry array may not intrude into the usable-LBA region. */
    partition_test_media[15u * 512u + 72u] = 10u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE ||
        partitions[3].table_type != PROS_PARTITION_NONE)
        return -61;
    partition_test_media[15u * 512u + 72u] = 13u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    partition_test_media[13u * 512u + 304u + 16u] ^= 0x01u;
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -49;
    partition_test_media[13u * 512u + 304u + 16u] ^= 0x01u;

    /* Valid-CRC backup metadata that conflicts with primary must fail closed. */
    partition_test_media[15u * 512u + 32u] = 2u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -51;
    partition_test_media[15u * 512u + 32u] = 1u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    partition_test_media[15u * 512u + 56u] ^= 0x01u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -52;
    partition_test_media[15u * 512u + 56u] ^= 0x01u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    partition_test_media[15u * 512u + 48u] = 9u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -53;
    partition_test_media[15u * 512u + 48u] = 10u;
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    put_le32(partition_test_media + 15u * 512u + 84u, 128u);
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -54;
    put_le32(partition_test_media + 15u * 512u + 84u, 304u);
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    /* Both arrays have valid CRCs but differ in contents: reject the pair. */
    partition_test_media[13u * 512u + 304u + 20u] ^= 0x01u;
    put_le32(partition_test_media + 15u * 512u + 88u,
             partition_crc32(partition_test_media + 13u * 512u, 608u));
    partition_test_gpt_update_backup_header_crc(partition_test_media);
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -55;
    partition_test_media[13u * 512u + 304u + 20u] ^= 0x01u;
    put_le32(partition_test_media + 15u * 512u + 88u,
             partition_crc32(partition_test_media + 13u * 512u, 608u));
    partition_test_gpt_update_backup_header_crc(partition_test_media);

    partition_test_fail_lba = 13u;
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EIO || count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -59;
    partition_test_fail_lba = UINT64_MAX;

    partition_test_fail_lba = 15u;
    count = 0xA5A5A5A5u;
    {
        int injected_rc = partition_read_gpt(&gpt_parent, partitions, 4u, &count);
        if (injected_rc != PROS_PARTITION_EIO)
            return -56;
        if (count != 0u)
            return -57;
        if (partitions[0].table_type != PROS_PARTITION_NONE)
            return -58;
    }
    partition_test_fail_lba = UINT64_MAX;

    /* Failure while reading a later GPT entry clears earlier output slots. */
    partition_test_fail_lba = 3u;
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EIO || count != 0u ||
        partitions[0].first_lba != 0u ||
        partitions[0].sector_count != 0u ||
        partitions[0].table_type != PROS_PARTITION_NONE)
        return -15;
    partition_test_fail_lba = UINT64_MAX;

    /* A GPT header read failure must clear the caller's previous count. */
    count = 0xA5A5A5A5u;
    partition_test_fail_lba = 1u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EIO || count != 0u)
        return -12;
    partition_test_fail_lba = UINT64_MAX;

    /* Reject a partition extent outside the GPT usable-LBA range. */
    partition_test_media[2u * 512u + 336u] = 1u;
    partition_test_gpt_update_crcs(partition_test_media, 2u, 304u);
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -5;
    partition_test_media[2u * 512u + 336u] = 2u;
    partition_test_gpt_update_crcs(partition_test_media, 2u, 304u);

    /* Reject an entry array extending beyond the device with a valid header CRC. */
    put_le32(partition_test_media + 512u + 80u, 0xFFu);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -6;

    /* Restore a valid entry count, then reject an empty entry array. */
    put_le32(partition_test_media + 512u + 80u, 0u);
    put_le32(partition_test_media + 512u + 16u, 0u);
    put_le32(partition_test_media + 512u + 16u,
             partition_crc32(partition_test_media + 512u, 92u));
    count = 0xA5A5A5A5u;
    if (partition_read_gpt(&gpt_parent, partitions, 4u, &count) !=
            PROS_PARTITION_EINVAL || count != 0u)
        return -7;

    if (partition_test_three_sector_gpt_entry() != 0)
        return -62;

    return PROS_PARTITION_OK;
}
