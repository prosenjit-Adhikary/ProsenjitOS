/*
 * ProsenjitOS native package manager core (.pxapp format version 1).
 *
 * Freestanding C11: no libc, no heap. All file access goes through
 * struct pros_pkg_fs and all memory is supplied by the caller.
 * See docs/PACKAGE-MANAGER.md.
 */
#ifndef PROSENJIT_PKG_H
#define PROSENJIT_PKG_H

#include <stdint.h>

#define PROS_PKG_MAX_FILES      256u
#define PROS_PKG_MAX_DEPS        32u
#define PROS_PKG_MAX_PERMS       32u
#define PROS_PKG_MAX_INSTALLED   64u
#define PROS_PKG_MANIFEST_MAX (64u * 1024u)

#define PROS_PKG_ID_LEN      96u
#define PROS_PKG_VERSION_LEN 32u
#define PROS_PKG_KEYID_LEN   33u
#define PROS_PKG_PATH_LEN   241u
#define PROS_PKG_FSPATH_LEN 448u
#define PROS_PKG_IO_CHUNK (64u * 1024u)
#define PROS_PKG_STREAM_OPAQUE_WORDS 32u

/* Flags for pros_pkg_install(). */
#define PROS_PKG_ALLOW_NEW_PERMISSIONS 1u

enum pros_pkg_status {
    PROS_PKG_OK = 0,
    PROS_PKG_EINVAL = -1,      /* bad argument or malformed name */
    PROS_PKG_EFORMAT = -2,     /* malformed archive or manifest */
    PROS_PKG_EDIGEST = -3,     /* content does not match its digest */
    PROS_PKG_ETRUST = -4,      /* signature, key or trust policy failure */
    PROS_PKG_EDEP = -5,        /* missing, unsatisfied, cyclic or required */
    PROS_PKG_EDOWNGRADE = -6,  /* not newer than the installed version */
    PROS_PKG_EPUBLISHER = -7,  /* signing key differs from installed one */
    PROS_PKG_EPERMISSION = -8, /* update requests new permissions */
    PROS_PKG_ENOTFOUND = -9,
    PROS_PKG_ELIMIT = -10,
    PROS_PKG_EIO = -11,
    PROS_PKG_ECORRUPT = -12,   /* installed state is damaged */
    PROS_PKG_EBUSY = -13
};

/* Filesystem callback results. */
#define PROS_PKG_FS_OK     0
#define PROS_PKG_FS_NOENT  1
#define PROS_PKG_FS_ERROR (-1)

/*
 * Stream handles pin one opened file identity. Short positive reads are valid;
 * zero bytes means EOF. Implementations never follow links.
 */
struct pros_pkg_stream { uint64_t opaque[PROS_PKG_STREAM_OPAQUE_WORDS]; uint64_t size, position; };

/*
 * Required semantics:
 *  read   - whole regular file; metadata/small-file path only.
 *  stream - bounded reads from a stable opened file handle.
 *  write  - create or truncate exactly this path; durable after sync().
 *           A crash may leave it partial, but must not damage other files.
 *  No rename is needed: ProsenjitFS cannot rename over an existing file.
 *  mkdir  - OK if the directory already exists.
 *  remove - file or empty directory; NOENT if absent.
 *  lock   - exclusive writer lock; nonzero means busy.
 */
struct pros_pkg_fs {
    void *ctx;
    int (*read)(void *ctx, const char *path, uint8_t *buf, uint64_t cap, uint64_t *len);
    int (*read_open)(void *ctx,const char *path,struct pros_pkg_stream *stream);
    int (*read_next)(void *ctx,struct pros_pkg_stream *stream,uint8_t *buf,uint32_t cap,uint32_t *got);
    int (*read_close)(void *ctx,struct pros_pkg_stream *stream);
    int (*write)(void *ctx, const char *path, const uint8_t *data, uint64_t len, int executable);
    int (*mkdir)(void *ctx, const char *path);
    int (*remove)(void *ctx, const char *path);
    int (*sync)(void *ctx);
    int (*lock)(void *ctx);
    void (*unlock)(void *ctx);
};

struct pros_pkg_key {
    uint8_t public_key[32];
    const char *id_prefix; /* "com.example." (namespace) or an exact id */
    int revoked;
};

/* The policy comes from the OS, never from a package. Zeroed = trust nothing. */
struct pros_pkg_policy {
    const struct pros_pkg_key *keys;
    uint32_t key_count;
    int allow_unsigned_development;
};

struct pros_pkg_file {
    char path[PROS_PKG_PATH_LEN];
    uint8_t sha256[32];
    uint64_t size;
};

struct pros_pkg_dep {
    char id[PROS_PKG_ID_LEN];
    char constraint[PROS_PKG_VERSION_LEN + 2];
};

struct pros_pkg_manifest {
    char id[PROS_PKG_ID_LEN];
    char version[PROS_PKG_VERSION_LEN];
    char key_id[PROS_PKG_KEYID_LEN]; /* empty when unsigned */
    char entry_point[PROS_PKG_PATH_LEN];
    char name[129];
    char publisher[129];
    uint32_t dep_count, perm_count, file_count;
    struct pros_pkg_dep deps[PROS_PKG_MAX_DEPS];
    char perms[PROS_PKG_MAX_PERMS][65];
    struct pros_pkg_file files[PROS_PKG_MAX_FILES];
};

struct pros_pkg_slot {
    char version[PROS_PKG_VERSION_LEN];
    char key_id[PROS_PKG_KEYID_LEN];
    uint8_t manifest_sha256[32];
    uint8_t present;
    uint8_t reserved[2];
};

struct pros_pkg_record {
    char id[PROS_PKG_ID_LEN];
    struct pros_pkg_slot current, previous;
};

struct pros_pkg_db {
    uint32_t count;
    struct pros_pkg_record records[PROS_PKG_MAX_INSTALLED];
};

/*
 * Working memory (a few hundred KiB): allocate statically or on the heap,
 * not on a stack. "scratch" is a fixed-size I/O/hash buffer independent of payload size.
 */
struct pros_pkg_workspace {
    struct pros_pkg_db db, next;
    struct pros_pkg_manifest incoming, other, gc;
    uint8_t manifest_bytes[PROS_PKG_MANIFEST_MAX];
    uint8_t db_bytes[sizeof(struct pros_pkg_db) + 128u];
    uint8_t *scratch;
    uint64_t scratch_size;
};

struct pros_pkg_manager {
    const struct pros_pkg_fs *fs;
    const struct pros_pkg_policy *policy;
    struct pros_pkg_workspace *ws;
    const char *root; /* existing directory, e.g. "/var/pkg" */
};

/* Validate a package image (structure, digests, signature). Writes nothing. */
int pros_pkg_inspect(const struct pros_pkg_manager *m, const uint8_t *image,
                     uint64_t length);
int pros_pkg_install(const struct pros_pkg_manager *m, const uint8_t *image,
                     uint64_t length, uint32_t flags);
int pros_pkg_remove(const struct pros_pkg_manager *m, const char *id);
int pros_pkg_rollback(const struct pros_pkg_manager *m, const char *id);
/* Finish or discard an interrupted transaction. Safe to call at every boot. */
int pros_pkg_recover(const struct pros_pkg_manager *m);
/* Re-check trust and every installed byte. */
int pros_pkg_verify(const struct pros_pkg_manager *m, const char *id);
/*
 * Atomically verify a signed package and copy its exact entry image plus
 * NATIVE_APP v2 sidecar while the package-store lock is held. Both outputs
 * are caller-owned snapshots; no path lookup is needed after unlock.
 */
#define PROS_PKG_NATIVE_APP_MANIFEST_PATH "payload/meta/application.manifest"
#define PROS_PKG_NATIVE_APP_MANIFEST_BYTES 192u
int pros_pkg_read_native_app(const struct pros_pkg_manager *m, const char *id,
                             uint8_t *image_out, uint64_t image_capacity,
                             uint64_t *image_length_out,
                             uint8_t *manifest_out, uint64_t manifest_capacity,
                             uint64_t *manifest_length_out);
/* Verify, then return the entry executable path (for diagnostics only). */
int pros_pkg_resolve_entry(const struct pros_pkg_manager *m, const char *id,
                           char *out, uint64_t capacity);
/* Snapshot of installed packages in m->ws->db. */
int pros_pkg_list(const struct pros_pkg_manager *m);

void pros_pkg_key_id(const uint8_t public_key[32], char out[PROS_PKG_KEYID_LEN]);
const char *pros_pkg_strerror(int status);

#endif
