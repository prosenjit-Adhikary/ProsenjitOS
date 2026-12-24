#include "initramfs.h"

#define NEWC_HEADER_SIZE 110u
#define NEWC_MAGIC "070701"
#define NEWC_REGULAR 0100000u
#define NEWC_DIRECTORY 0040000u
#define NEWC_COMPONENT_MAX 255u

struct newc_record {
    const char *name;
    const uint8_t *data;
    uint32_t name_size;
    uint32_t file_size;
    uint32_t mode;
    uint32_t links;
    size_t next_offset;
    uint8_t trailer;
};

static int add_size(size_t a, size_t b, size_t *out)
{
    if (!out || b > SIZE_MAX - a)
        return 0;
    *out = a + b;
    return 1;
}

static int align4_size(size_t value, size_t *out)
{
    if (!out || value > SIZE_MAX - 3u)
        return 0;
    *out = (value + 3u) & ~(size_t)3u;
    return 1;
}

static int read_hex32(const uint8_t *bytes, uint32_t *out)
{
    uint32_t value = 0u;
    if (!bytes || !out)
        return 0;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint8_t c = bytes[i];
        uint32_t digit;
        if (c >= '0' && c <= '9')
            digit = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = (uint32_t)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F')
            digit = (uint32_t)(c - 'A') + 10u;
        else
            return 0;
        value = (value << 4) | digit;
    }
    *out = value;
    return 1;
}

static int path_valid(const char *name, uint32_t length)
{
    uint32_t component_start = 0u;
    if (!name || length == 0u || length > PROS_INITRAMFS_PATH_MAX ||
        name[0] == '/' || name[length - 1u] == '/')
        return 0;

    for (uint32_t i = 0u; i < length; ++i) {
        uint8_t c = (uint8_t)name[i];
        if (c == 0u || c == '\\' || c < 0x20u || c == 0x7Fu)
            return 0;
        if (c == '/') {
            uint32_t component_length = i - component_start;
            if (component_length == 0u ||
                component_length > NEWC_COMPONENT_MAX ||
                (component_length == 1u && name[component_start] == '.') ||
                (component_length == 2u && name[component_start] == '.' &&
                 name[component_start + 1u] == '.'))
                return 0;
            component_start = i + 1u;
        }
    }

    uint32_t last_length = length - component_start;
    if (last_length == 0u || last_length > NEWC_COMPONENT_MAX ||
        (last_length == 1u && name[component_start] == '.') ||
        (last_length == 2u && name[component_start] == '.' &&
         name[component_start + 1u] == '.'))
        return 0;
    return 1;
}

static int record_parse(const uint8_t *archive, size_t archive_size,
                        size_t offset, struct newc_record *out)
{
    uint32_t fields[13];
    size_t name_start, name_end, data_start, data_end, next;
    uint32_t name_length;

    if (!archive || !out || offset > archive_size ||
        archive_size - offset < NEWC_HEADER_SIZE)
        return PROS_INITRAMFS_EFORMAT;
    for (uint32_t i = 0u; i < 6u; ++i)
        if (archive[offset + i] != (uint8_t)NEWC_MAGIC[i])
            return PROS_INITRAMFS_EFORMAT;
    for (uint32_t i = 0u; i < 13u; ++i)
        if (!read_hex32(archive + offset + 6u + i * 8u, &fields[i]))
            return PROS_INITRAMFS_EFORMAT;

    /* newc check is reserved and must be zero; names always include NUL. */
    if (fields[12] != 0u || fields[11] < 2u ||
        fields[11] > PROS_INITRAMFS_PATH_MAX + 1u)
        return PROS_INITRAMFS_EFORMAT;
    if (!add_size(offset, NEWC_HEADER_SIZE, &name_start) ||
        !add_size(name_start, fields[11], &name_end) ||
        name_end > archive_size ||
        !align4_size(name_end, &data_start) ||
        data_start > archive_size ||
        !add_size(data_start, fields[6], &data_end) ||
        data_end > archive_size ||
        !align4_size(data_end, &next) ||
        next > archive_size)
        return PROS_INITRAMFS_EOVERFLOW;

    name_length = fields[11] - 1u;
    if (archive[name_end - 1u] != 0u)
        return PROS_INITRAMFS_EFORMAT;
    for (uint32_t i = 0u; i < name_length; ++i)
        if (archive[name_start + i] == 0u)
            return PROS_INITRAMFS_EFORMAT;

    out->name = (const char *)(archive + name_start);
    out->data = archive + data_start;
    out->name_size = fields[11];
    out->file_size = fields[6];
    out->mode = fields[1];
    out->links = fields[4];
    out->next_offset = next;
    out->trailer = 0u;

    if (name_length == 10u) {
        static const char trailer_name[] = "TRAILER!!!";
        uint32_t i;
        for (i = 0u; i < 10u; ++i)
            if (out->name[i] != trailer_name[i])
                break;
        if (i == 10u) {
            if (out->file_size != 0u)
                return PROS_INITRAMFS_EFORMAT;
            out->trailer = 1u;
            return PROS_INITRAMFS_OK;
        }
    }

    if (!path_valid(out->name, name_length) || out->links == 0u)
        return PROS_INITRAMFS_EFORMAT;

    uint32_t kind = out->mode & 0170000u;
    if (kind == NEWC_REGULAR) {
        if (out->links != 1u)
            return PROS_INITRAMFS_ENOTSUP;
    } else if (kind == NEWC_DIRECTORY) {
        if (out->file_size != 0u)
            return PROS_INITRAMFS_EFORMAT;
    } else {
        /* Symlinks and device nodes are intentionally not trusted at boot. */
        return PROS_INITRAMFS_ENOTSUP;
    }
    return PROS_INITRAMFS_OK;
}

static int archive_walk(const uint8_t *archive, size_t archive_size,
                        const char *target,
                        struct pros_initramfs_entry *found,
                        uint32_t *count_out)
{
    size_t cursor = 0u;
    uint32_t count = 0u;
    uint32_t target_length = 0u;
    uint8_t found_once = 0u;

    if (!archive || !count_out)
        return PROS_INITRAMFS_EINVAL;
    *count_out = 0u;
    if (target) {
        while (target_length <= PROS_INITRAMFS_PATH_MAX &&
               target[target_length] != '\0')
            ++target_length;
        if (target_length > PROS_INITRAMFS_PATH_MAX ||
            !path_valid(target, target_length))
            return PROS_INITRAMFS_EINVAL;
    }

    while (cursor < archive_size) {
        struct newc_record record;
        int rc = record_parse(archive, archive_size, cursor, &record);
        if (rc != PROS_INITRAMFS_OK)
            return rc;
        if (record.trailer) {
            if (record.next_offset != archive_size)
                return PROS_INITRAMFS_EFORMAT;
            *count_out = count;
            return target && !found_once ? PROS_INITRAMFS_ENOENT
                                         : PROS_INITRAMFS_OK;
        }
        if (count >= PROS_INITRAMFS_MAX_ENTRIES)
            return PROS_INITRAMFS_EOVERFLOW;
        ++count;

        if (target) {
            if (target_length == record.name_size - 1u) {
                uint32_t i;
                for (i = 0u; i < target_length; ++i)
                    if (target[i] != record.name[i])
                        break;
                if (i == target_length) {
                    if (found_once)
                        return PROS_INITRAMFS_EEXIST;
                    found_once = 1u;
                    if (found) {
                        found->name = record.name;
                        found->data = record.data;
                        found->size = record.file_size;
                        found->mode = record.mode & 0777u;
                        found->type = ((record.mode & 0170000u) ==
                                       NEWC_DIRECTORY)
                            ? PROS_INITRAMFS_DIRECTORY : PROS_INITRAMFS_FILE;
                    }
                }
            }
        }
        if (record.next_offset <= cursor)
            return PROS_INITRAMFS_EFORMAT;
        cursor = record.next_offset;
    }
    return PROS_INITRAMFS_EFORMAT;
}

int pros_initramfs_open(const void *archive, size_t archive_size,
                        struct pros_initramfs *out)
{
    uint32_t count = 0u;
    int rc;
    if (!archive || !out || archive_size < NEWC_HEADER_SIZE ||
        archive_size > PROS_INITRAMFS_MAX_SIZE)
        return PROS_INITRAMFS_EINVAL;
    out->archive = 0;
    out->archive_size = 0u;
    out->entry_count = 0u;
    out->magic = 0u;

    rc = archive_walk((const uint8_t *)archive, archive_size, 0, 0, &count);
    if (rc != PROS_INITRAMFS_OK)
        return rc;
    out->archive = (const uint8_t *)archive;
    out->archive_size = archive_size;
    out->entry_count = count;
    out->magic = PROS_INITRAMFS_MAGIC;
    return PROS_INITRAMFS_OK;
}

int pros_initramfs_lookup(const struct pros_initramfs *filesystem,
                          const char *path,
                          struct pros_initramfs_entry *out)
{
    uint32_t count = 0u;
    struct pros_initramfs_entry result = {0};
    int rc;
    if (!filesystem || filesystem->magic != PROS_INITRAMFS_MAGIC ||
        !filesystem->archive || filesystem->archive_size > PROS_INITRAMFS_MAX_SIZE ||
        !out || !path)
        return PROS_INITRAMFS_EINVAL;
    out->name = 0;
    out->data = 0;
    out->size = 0u;
    out->mode = 0u;
    out->type = 0;
    rc = archive_walk(filesystem->archive, filesystem->archive_size,
                      path, &result, &count);
    if (rc == PROS_INITRAMFS_OK) {
        if (count != filesystem->entry_count)
            return PROS_INITRAMFS_EFORMAT;
        *out = result;
    }
    return rc;
}

int pros_initramfs_next(const struct pros_initramfs *filesystem,
                        size_t *cursor,
                        struct pros_initramfs_entry *out)
{
    struct newc_record record;
    int rc;
    if (!filesystem || filesystem->magic != PROS_INITRAMFS_MAGIC ||
        !filesystem->archive ||
        filesystem->archive_size > PROS_INITRAMFS_MAX_SIZE ||
        !cursor || !out || *cursor > filesystem->archive_size)
        return PROS_INITRAMFS_EINVAL;
    out->name = 0;
    out->data = 0;
    out->size = 0u;
    out->mode = 0u;
    out->type = 0;
    if (*cursor == filesystem->archive_size)
        return PROS_INITRAMFS_ENOENT;

    rc = record_parse(filesystem->archive, filesystem->archive_size,
                      *cursor, &record);
    if (rc != PROS_INITRAMFS_OK)
        return rc;
    *cursor = record.next_offset;
    if (record.trailer)
        return PROS_INITRAMFS_ENOENT;

    out->name = record.name;
    out->data = record.data;
    out->size = record.file_size;
    out->mode = record.mode & 0777u;
    out->type = ((record.mode & 0170000u) == NEWC_DIRECTORY)
        ? PROS_INITRAMFS_DIRECTORY : PROS_INITRAMFS_FILE;
    return PROS_INITRAMFS_OK;
}
