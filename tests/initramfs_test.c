#include "initramfs.h"

#include <stdio.h>
#include <string.h>

#define ARCHIVE_CAPACITY 4096u
static uint8_t archive[ARCHIVE_CAPACITY];

static void hex32(uint8_t *out, uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0u; i < 8u; ++i)
        out[i] = (uint8_t)digits[(value >> ((7u - i) * 4u)) & 0xFu];
}

static size_t append_entry(size_t cursor, const char *name, uint32_t mode,
                           const uint8_t *data, uint32_t data_size,
                           uint32_t links)
{
    uint32_t name_size = (uint32_t)strlen(name) + 1u;
    uint32_t fields[13] = {
        1u, mode, 0u, 0u, links, 0u, data_size,
        0u, 0u, 0u, 0u, name_size, 0u
    };
    memcpy(archive + cursor, "070701", 6u);
    for (uint32_t i = 0u; i < 13u; ++i)
        hex32(archive + cursor + 6u + i * 8u, fields[i]);
    cursor += 110u;
    memcpy(archive + cursor, name, name_size);
    cursor += name_size;
    cursor = (cursor + 3u) & ~(size_t)3u;
    if (data_size)
        memcpy(archive + cursor, data, data_size);
    cursor += data_size;
    return (cursor + 3u) & ~(size_t)3u;
}

static size_t make_archive(void)
{
    static const uint8_t payload[] = "native initramfs test";
    size_t cursor = 0u;
    memset(archive, 0, sizeof(archive));
    cursor = append_entry(cursor, "etc", 0040755u, 0, 0u, 2u);
    cursor = append_entry(cursor, "etc/prosenjitos-boot-handoff.txt",
                          0100644u, payload, sizeof(payload) - 1u, 1u);
    cursor = append_entry(cursor, "TRAILER!!!", 0u, 0, 0u, 1u);
    return cursor;
}

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

int main(void)
{
    struct pros_initramfs fs;
    struct pros_initramfs_entry entry;
    size_t size = make_archive();

    CHECK(pros_initramfs_open(archive, size, &fs) == PROS_INITRAMFS_OK);
    CHECK(fs.entry_count == 2u);
    {
        size_t cursor = 0u;
        uint32_t iterated = 0u;
        int next_rc;
        while ((next_rc = pros_initramfs_next(&fs, &cursor, &entry)) ==
               PROS_INITRAMFS_OK)
            ++iterated;
        CHECK(iterated == fs.entry_count);
        CHECK(next_rc == PROS_INITRAMFS_ENOENT);
    }
    CHECK(pros_initramfs_lookup(&fs, "etc", &entry) == PROS_INITRAMFS_OK);
    CHECK(entry.type == PROS_INITRAMFS_DIRECTORY && entry.size == 0u);
    CHECK(pros_initramfs_lookup(
              &fs, "etc/prosenjitos-boot-handoff.txt", &entry) ==
          PROS_INITRAMFS_OK);
    CHECK(entry.type == PROS_INITRAMFS_FILE);
    CHECK(entry.size == sizeof("native initramfs test") - 1u);
    CHECK(memcmp(entry.data, "native initramfs test", entry.size) == 0);
    CHECK(pros_initramfs_lookup(&fs, "etc/missing", &entry) ==
          PROS_INITRAMFS_ENOENT);
    CHECK(pros_initramfs_lookup(&fs, "../etc", &entry) ==
          PROS_INITRAMFS_EINVAL);

    /* Duplicate names are rejected when that path is resolved. */
    size = 0u;
    size = append_entry(size, "same", 0100644u,
                        (const uint8_t *)"a", 1u, 1u);
    size = append_entry(size, "same", 0100644u,
                        (const uint8_t *)"b", 1u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) == PROS_INITRAMFS_OK);
    CHECK(pros_initramfs_lookup(&fs, "same", &entry) ==
          PROS_INITRAMFS_EEXIST);

    /* Path traversal, symlinks, malformed hex, and truncated data fail closed. */
    size = 0u;
    size = append_entry(size, "../escape", 0100644u,
                        (const uint8_t *)"x", 1u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) != PROS_INITRAMFS_OK);

    size = 0u;
    size = append_entry(size, "link", 0120777u,
                        (const uint8_t *)"target", 6u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_ENOTSUP);

    size = make_archive();
    archive[6] = 'z';
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EFORMAT);
    size = make_archive();
    CHECK(pros_initramfs_open(archive, size - 1u, &fs) !=
          PROS_INITRAMFS_OK);
    CHECK(pros_initramfs_open(archive, PROS_INITRAMFS_MAX_SIZE + 1u, &fs) ==
          PROS_INITRAMFS_EINVAL);

    /* Header arithmetic and reserved-field corruption must fail closed. */
    size = make_archive();
    hex32(archive + 54u, 0xFFFFFFFFu); /* first record c_filesize */
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EOVERFLOW);

    size = make_archive();
    hex32(archive + 102u, 1u); /* c_check is reserved in newc */
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EFORMAT);

    /* Unsupported hard links, directory payloads, and device nodes reject. */
    size = 0u;
    size = append_entry(size, "hardlink", 0100644u,
                        (const uint8_t *)"x", 1u, 2u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_ENOTSUP);

    size = 0u;
    size = append_entry(size, "bad-dir", 0040755u,
                        (const uint8_t *)"x", 1u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EFORMAT);

    size = 0u;
    size = append_entry(size, "device", 0020600u, 0, 0u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_ENOTSUP);

    /* Backslash paths and bytes after the trailer are never admitted. */
    size = 0u;
    size = append_entry(size, "bad\\path", 0100644u,
                        (const uint8_t *)"x", 1u, 1u);
    size = append_entry(size, "TRAILER!!!", 0u, 0, 0u, 1u);
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EFORMAT);

    size = make_archive();
    archive[size] = 0u;
    ++size;
    CHECK(pros_initramfs_open(archive, size, &fs) ==
          PROS_INITRAMFS_EFORMAT);

    puts("native newc initramfs parser tests passed");
    return 0;
}
