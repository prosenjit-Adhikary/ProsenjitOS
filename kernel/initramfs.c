#include "initramfs.h"

#include <stdint.h>

#define NEWC_HEADER_SIZE 110u
#define NEWC_MAGIC "070701"
#define NEWC_TRAILER "TRAILER!!!"
#define NEWC_TYPE_MASK 0170000u
#define NEWC_TYPE_REG  0100000u
#define NEWC_TYPE_DIR  0040000u
#define NEWC_MODE_MASK 0177777u
#define NEWC_SPECIAL_BITS 07000u

static int parse_hex32(const uint8_t *text, uint32_t *value)
{
    uint32_t result = 0u;
    if (!text || !value)
        return 0;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint8_t c = text[i];
        uint32_t digit;
        if (c >= '0' && c <= '9')
            digit = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = (uint32_t)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F')
            digit = (uint32_t)(c - 'A') + 10u;
        else
            return 0;
        result = (result << 4) | digit;
    }
    *value = result;
    return 1;
}

static int align4(uint32_t value, uint32_t *aligned)
{
    if (!aligned || value > UINT32_MAX - 3u)
        return 0;
    *aligned = (value + 3u) & ~3u;
    return 1;
}

static int bytes_are_zero(const uint8_t *bytes, uint32_t length)
{
    if (!bytes)
        return length == 0u;
    for (uint32_t i = 0u; i < length; ++i)
        if (bytes[i] != 0u)
            return 0;
    return 1;
}

static int name_is_equal(const char *left, const char *right)
{
    uint32_t i = 0u;
    if (!left || !right)
        return 0;
    while (left[i] && right[i] && left[i] == right[i])
        ++i;
    return left[i] == right[i];
}

static int path_is_safe(const uint8_t *name, uint32_t length)
{
    uint32_t component_start = 0u;
    if (!name || length == 0u || length > PROS_INITRAMFS_MAX_PATH ||
        name[0] == '/' || name[length - 1u] == '/')
        return 0;

    for (uint32_t i = 0u; i <= length; ++i) {
        if (i != length) {
            uint8_t c = name[i];
            if (c < 0x20u || c == 0x7Fu || c == '\\' || c == ':')
                return 0;
            if (c != '/')
                continue;
        }

        uint32_t component_length = i - component_start;
        if (component_length == 0u ||
            (component_length == 1u && name[component_start] == '.') ||
            (component_length == 2u && name[component_start] == '.' &&
             name[component_start + 1u] == '.'))
            return 0;
        component_start = i + 1u;
    }
    return 1;
}

static int entry_name_duplicate(const struct pros_initramfs_entry *entries,
                                uint32_t count, const char *name)
{
    for (uint32_t i = 0u; i < count; ++i)
        if (name_is_equal(entries[i].name, name))
            return 1;
    return 0;
}

static int entry_inode_duplicate(const struct pros_initramfs_entry *entries,
                                 uint32_t count, uint32_t inode,
                                 uint32_t device_major,
                                 uint32_t device_minor)
{
    for (uint32_t i = 0u; i < count; ++i)
        if (entries[i].inode == inode &&
            entries[i].device_major == device_major &&
            entries[i].device_minor == device_minor)
            return 1;
    return 0;
}

int pros_initramfs_parse(const uint8_t *archive,
                         uint32_t archive_size,
                         struct pros_initramfs_entry *entries,
                         uint32_t entry_capacity,
                         struct pros_initramfs_view *out)
{
    uint32_t cursor = 0u;
    uint32_t entry_count = 0u;
    uint8_t trailer_seen = 0u;

    if (out) {
        out->archive = 0;
        out->archive_size = 0u;
        out->entries = 0;
        out->entry_count = 0u;
    }
    if (!archive || !entries || !out || entry_capacity == 0u)
        return PROS_INITRAMFS_EINVAL;
    if (archive_size == 0u ||
        archive_size > PROS_INITRAMFS_MAX_ARCHIVE_SIZE)
        return PROS_INITRAMFS_EOVERFLOW;
    if (entry_capacity > PROS_INITRAMFS_MAX_ENTRIES)
        entry_capacity = PROS_INITRAMFS_MAX_ENTRIES;

    while (cursor < archive_size) {
        uint32_t fields[13];
        uint32_t name_offset, name_end, data_offset, data_end, next;
        uint32_t name_size, file_size, mode, inode;
        uint32_t device_major, device_minor, rdev_major, rdev_minor;
        uint32_t uid, gid, nlink, mtime;
        const uint8_t *name;
        uint32_t name_length;
        enum pros_initramfs_entry_type entry_type;

        if (archive_size - cursor < NEWC_HEADER_SIZE)
            return PROS_INITRAMFS_EBOUNDS;
        if (archive[cursor] != '0' || archive[cursor + 1u] != '7' ||
            archive[cursor + 2u] != '0' || archive[cursor + 3u] != '7' ||
            archive[cursor + 4u] != '0' || archive[cursor + 5u] != '1')
            return PROS_INITRAMFS_EFORMAT;

        for (uint32_t i = 0u; i < 13u; ++i) {
            if (!parse_hex32(archive + cursor + 6u + i * 8u, &fields[i]))
                return PROS_INITRAMFS_EFORMAT;
        }

        inode = fields[0];
        mode = fields[1];
        uid = fields[2];
        gid = fields[3];
        nlink = fields[4];
        mtime = fields[5];
        file_size = fields[6];
        device_major = fields[7];
        device_minor = fields[8];
        rdev_major = fields[9];
        rdev_minor = fields[10];
        name_size = fields[11];

        if (fields[12] != 0u || name_size < 2u ||
            name_size > PROS_INITRAMFS_MAX_PATH + 1u)
            return PROS_INITRAMFS_EFORMAT;

        name_offset = cursor + NEWC_HEADER_SIZE;
        if (name_size > archive_size - name_offset)
            return PROS_INITRAMFS_EBOUNDS;
        name_end = name_offset + name_size;
        name = archive + name_offset;
        if (name[name_size - 1u] != 0u)
            return PROS_INITRAMFS_EFORMAT;
        for (uint32_t i = 0u; i + 1u < name_size; ++i)
            if (name[i] == 0u)
                return PROS_INITRAMFS_EFORMAT;
        name_length = name_size - 1u;

        if (!align4(name_end, &data_offset) || data_offset > archive_size ||
            !bytes_are_zero(archive + name_end, data_offset - name_end))
            return PROS_INITRAMFS_EFORMAT;
        if (file_size > archive_size - data_offset)
            return PROS_INITRAMFS_EBOUNDS;
        data_end = data_offset + file_size;
        if (!align4(data_end, &next) || next > archive_size ||
            !bytes_are_zero(archive + data_end, next - data_end))
            return PROS_INITRAMFS_EFORMAT;

        if (name_length == sizeof(NEWC_TRAILER) - 1u) {
            uint32_t i;
            for (i = 0u; i < name_length; ++i)
                if (name[i] != (uint8_t)NEWC_TRAILER[i])
                    break;
            if (i == name_length) {
                if (trailer_seen || file_size != 0u || next != archive_size)
                    return PROS_INITRAMFS_EFORMAT;
                trailer_seen = 1u;
                cursor = next;
                break;
            }
        }

        if (trailer_seen || !path_is_safe(name, name_length))
            return PROS_INITRAMFS_EFORMAT;
        if ((mode & ~NEWC_MODE_MASK) != 0u ||
            (mode & NEWC_SPECIAL_BITS) != 0u ||
            rdev_major != 0u || rdev_minor != 0u)
            return PROS_INITRAMFS_EFORMAT;

        if ((mode & NEWC_TYPE_MASK) == NEWC_TYPE_REG) {
            if (nlink != 1u)
                return PROS_INITRAMFS_EFORMAT;
            entry_type = PROS_INITRAMFS_FILE;
        } else if ((mode & NEWC_TYPE_MASK) == NEWC_TYPE_DIR) {
            if (file_size != 0u || (nlink != 1u && nlink != 2u))
                return PROS_INITRAMFS_EFORMAT;
            entry_type = PROS_INITRAMFS_DIRECTORY;
        } else {
            /* Reject symlinks, devices, sockets, FIFOs, and hard-link forms. */
            return PROS_INITRAMFS_EFORMAT;
        }

        if (entry_count >= entry_capacity)
            return PROS_INITRAMFS_ENOSPC;
        if (entry_name_duplicate(entries, entry_count, (const char *)name) ||
            entry_inode_duplicate(entries, entry_count, inode,
                                  device_major, device_minor))
            return PROS_INITRAMFS_EFORMAT;

        entries[entry_count].name = (const char *)name;
        entries[entry_count].data = archive + data_offset;
        entries[entry_count].size = file_size;
        entries[entry_count].inode = inode;
        entries[entry_count].device_major = device_major;
        entries[entry_count].device_minor = device_minor;
        entries[entry_count].uid = uid;
        entries[entry_count].gid = gid;
        entries[entry_count].mode = mode;
        entries[entry_count].mtime = mtime;
        entries[entry_count].type = entry_type;
        ++entry_count;
        cursor = next;
    }

    if (!trailer_seen || cursor != archive_size)
        return PROS_INITRAMFS_EFORMAT;

    out->archive = archive;
    out->archive_size = archive_size;
    out->entries = entries;
    out->entry_count = entry_count;
    return PROS_INITRAMFS_OK;
}

int pros_initramfs_find(const struct pros_initramfs_view *view,
                        const char *absolute_path,
                        const struct pros_initramfs_entry **out)
{
    uint32_t length = 0u;
    if (out)
        *out = 0;
    if (!view || !view->archive || !view->entries ||
        !absolute_path || !out)
        return PROS_INITRAMFS_EINVAL;
    if (absolute_path[0] != '/')
        return PROS_INITRAMFS_EINVAL;
    if (absolute_path[1] == '\0')
        return PROS_INITRAMFS_ENOENT;
    while (absolute_path[length] != '\0') {
        if (length > PROS_INITRAMFS_MAX_PATH)
            return PROS_INITRAMFS_EOVERFLOW;
        ++length;
    }
    if (!path_is_safe((const uint8_t *)absolute_path + 1u, length - 1u))
        return PROS_INITRAMFS_EINVAL;
    for (uint32_t i = 0u; i < view->entry_count; ++i) {
        if (name_is_equal(view->entries[i].name, absolute_path + 1u)) {
            *out = &view->entries[i];
            return PROS_INITRAMFS_OK;
        }
    }
    return PROS_INITRAMFS_ENOENT;
}
