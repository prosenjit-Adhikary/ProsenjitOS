/*
 * Host (Linux) front end for the package manager core, for development and CI.
 * It is not the ProsenjitOS runtime service.
 *
 * pxpkg --root DIR [--key PUBHEX:PREFIX]... [--revoked PUBHEX]... [--dev]
 *       [--allow-new-permissions] COMMAND [ARG]
 * COMMAND: inspect|install FILE, remove|rollback|verify ID, list, recover
 */
#define _DEFAULT_SOURCE
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pkg.h"

#define MAX_IMAGE PROS_PKG_MAX_IMAGE_SIZE

static const char *root;
static int lock_fd = -1;

static int h_read(void *c, const char *path, uint8_t *buf, uint64_t cap, uint64_t *len)
{
    struct stat st;
    uint64_t n = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    (void)c;
    if (fd < 0) return errno == ENOENT ? PROS_PKG_FS_NOENT : PROS_PKG_FS_ERROR;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > cap) goto fail;
    while (n < (uint64_t)st.st_size) {
        ssize_t r = read(fd, buf + n, (size_t)((uint64_t)st.st_size - n));
        if (r <= 0) goto fail;
        n += (uint64_t)r;
    }
    close(fd);
    *len = n;
    return PROS_PKG_FS_OK;
fail:
    close(fd);
    return PROS_PKG_FS_ERROR;
}

static int h_write(void *c, const char *path, const uint8_t *d, uint64_t len, int exec)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                  exec ? 0755 : 0644);
    (void)c;
    if (fd < 0) return PROS_PKG_FS_ERROR;
    while (len) {
        ssize_t w = write(fd, d, (size_t)len);
        if (w <= 0) { close(fd); return PROS_PKG_FS_ERROR; }
        d += w;
        len -= (uint64_t)w;
    }
    if (fsync(fd)) { close(fd); return PROS_PKG_FS_ERROR; }
    return close(fd) ? PROS_PKG_FS_ERROR : PROS_PKG_FS_OK;
}

static int h_rename(void *c, const char *from, const char *to)
{
    (void)c;
    return rename(from, to) ? PROS_PKG_FS_ERROR : PROS_PKG_FS_OK;
}

static int h_mkdir(void *c, const char *path)
{
    struct stat st;
    (void)c;
    if (!mkdir(path, 0755)) return PROS_PKG_FS_OK;
    if (errno == EEXIST && !lstat(path, &st) && S_ISDIR(st.st_mode))
        return PROS_PKG_FS_OK;
    return PROS_PKG_FS_ERROR;
}

static int h_remove(void *c, const char *path)
{
    (void)c;
    if (!remove(path)) return PROS_PKG_FS_OK;
    return errno == ENOENT ? PROS_PKG_FS_NOENT : PROS_PKG_FS_ERROR;
}

static int h_sync(void *c)
{
    int fd, rc, saved_errno;
    (void)c;
    fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return PROS_PKG_FS_ERROR;
    rc = syncfs(fd); /* flushes file data and directory-entry changes on this filesystem */
    saved_errno = errno;
    if (close(fd) && rc == 0) rc = -1;
    errno = saved_errno;
    return rc == 0 ? PROS_PKG_FS_OK : PROS_PKG_FS_ERROR;
}

static int h_lock(void *c)
{
    char path[PROS_PKG_FSPATH_LEN + 8u];
    struct stat st;
    (void)c;
    snprintf(path, sizeof(path), "%s/lock", root);
    lock_fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock_fd < 0) return 1;
    if (fstat(lock_fd, &st) || !S_ISREG(st.st_mode) ||
        flock(lock_fd, LOCK_EX | LOCK_NB)) {
        close(lock_fd);
        lock_fd = -1;
        return 1;
    }
    return 0;
}

static void h_unlock(void *c)
{
    (void)c;
    if (lock_fd >= 0) close(lock_fd);
    lock_fd = -1;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_key(const char *text, struct pros_pkg_key *k, int revoked)
{
    size_t text_len;
    if (!text || !k) return 0;
    text_len = strlen(text);
    if (revoked ? text_len != 64u : text_len < 66u || text[64] != ':' ||
                                      text_len == 65u || text[65] == 0)
        return 0;
    for (uint32_t i = 0; i < 32u; ++i) {
        int hi = hex_value(text[i * 2u]);
        int lo = hex_value(text[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return 0;
        k->public_key[i] = (uint8_t)((hi << 4) | lo);
    }
    if (revoked) return 1;
    k->id_prefix = text + 65;
    return 1;
}

static uint8_t *load_image(const char *path, uint64_t *len)
{
    uint8_t *buf = malloc(MAX_IMAGE);
    if (buf && h_read(NULL, path, buf, MAX_IMAGE, len) == PROS_PKG_FS_OK) return buf;
    free(buf);
    return NULL;
}

int main(int argc, char **argv)
{
    static struct pros_pkg_workspace ws;
    static struct pros_pkg_key keys[32];
    struct pros_pkg_policy policy = { keys, 0, 0 };
    struct pros_pkg_fs fs = { NULL, h_read, h_write, h_rename, h_mkdir, h_remove,
                              h_sync, h_lock, h_unlock };
    struct pros_pkg_manager m = { &fs, &policy, &ws, NULL };
    uint32_t flags = 0;
    const char *cmd, *arg;
    int i, rc;

    for (i = 1; i < argc && argv[i][0] == '-'; ++i) {
        if (!strcmp(argv[i], "--dev")) policy.allow_unsigned_development = 1;
        else if (!strcmp(argv[i], "--allow-new-permissions"))
            flags |= PROS_PKG_ALLOW_NEW_PERMISSIONS;
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
        else if ((!strcmp(argv[i], "--key") || !strcmp(argv[i], "--revoked")) &&
                 i + 1 < argc && policy.key_count < PROS_PKG_MAX_TRUST_KEYS) {
            int revoked = !strcmp(argv[i], "--revoked");
            struct pros_pkg_key *k = &keys[policy.key_count++];
            k->revoked = revoked;
            ++i;
            if (!parse_key(argv[i], k, revoked)) goto usage;
        } else goto usage;
    }
    if (!root || i >= argc) goto usage;
    cmd = argv[i];
    arg = i + 1 < argc ? argv[i + 1] : NULL;
    m.root = root;
    ws.scratch_size = MAX_IMAGE;
    ws.scratch = malloc(MAX_IMAGE);
    if (!ws.scratch) return 1;

    if (arg && (!strcmp(cmd, "install") || !strcmp(cmd, "inspect"))) {
        uint64_t len = 0;
        uint8_t *image = load_image(arg, &len);
        if (!image) { fprintf(stderr, "pxpkg: cannot read %s\n", arg); return 1; }
        rc = !strcmp(cmd, "install") ? pros_pkg_install(&m, image, len, flags)
                                      : pros_pkg_inspect(&m, image, len);
        free(image);
    } else if (arg && !strcmp(cmd, "remove")) rc = pros_pkg_remove(&m, arg);
    else if (arg && !strcmp(cmd, "rollback")) rc = pros_pkg_rollback(&m, arg);
    else if (arg && !strcmp(cmd, "verify")) rc = pros_pkg_verify(&m, arg);
    else if (!strcmp(cmd, "recover")) rc = pros_pkg_recover(&m);
    else if (!strcmp(cmd, "list")) {
        rc = pros_pkg_list(&m);
        for (uint32_t n = 0; !rc && n < ws.db.count; ++n)
            printf("%s %s\n", ws.db.records[n].id, ws.db.records[n].current.version);
    } else goto usage;

    free(ws.scratch);
    if (rc) fprintf(stderr, "pxpkg: %s\n", pros_pkg_strerror(rc));
    return rc ? 1 : 0;
usage:
    fprintf(stderr, "usage: pxpkg --root DIR [--key PUBHEX:PREFIX] [--revoked PUBHEX] "
                    "[--dev] [--allow-new-permissions] inspect|install FILE | "
                    "remove|rollback|verify ID | list | recover\n");
    return 2;
}
