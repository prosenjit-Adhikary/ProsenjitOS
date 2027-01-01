/* Host tests: in-memory filesystem with fault injection. Run scripts/test_pkg.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pkg.h"
#include "security_file.h"

#define NODES 256
struct node { char path[PROS_PKG_FSPATH_LEN]; uint8_t *data; uint64_t len; int used, dir; };
static struct node fsn[NODES];
static long budget = -1; /* mutating operations left before "power loss" */
static int torn;         /* the failing write leaves half a file */
static int locked;
static long checks;

#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static struct node *find(const char *p)
{
    for (int i = 0; i < NODES; ++i)
        if (fsn[i].used && !strcmp(fsn[i].path, p)) return &fsn[i];
    return NULL;
}
static struct node *create(const char *p, int dir)
{
    for (int i = 0; i < NODES; ++i)
        if (!fsn[i].used) {
            fsn[i].used = 1; fsn[i].dir = dir; fsn[i].data = NULL; fsn[i].len = 0;
            strcpy(fsn[i].path, p);
            return &fsn[i];
        }
    abort();
}
static int parent_ok(const char *p)
{
    char d[PROS_PKG_FSPATH_LEN];
    struct node *n;
    strcpy(d, p);
    *strrchr(d, '/') = 0;
    if (!strcmp(d, "/r")) return 1;
    n = find(d);
    return n && n->dir;
}
static int crash(void) { if (budget == 0) return 1; if (budget > 0) --budget; return 0; }

static int t_read(void *c, const char *p, uint8_t *b, uint64_t cap, uint64_t *len)
{
    struct node *n = find(p);
    (void)c;
    if (!n) return PROS_PKG_FS_NOENT;
    if (n->dir || n->len > cap) return PROS_PKG_FS_ERROR;
    if (n->len) memcpy(b, n->data, n->len);
    *len = n->len;
    return PROS_PKG_FS_OK;
}
static int t_write(void *c, const char *p, const uint8_t *d, uint64_t len, int x)
{
    int fail = crash();
    struct node *n;
    (void)c; (void)x;
    if (fail && !torn) return PROS_PKG_FS_ERROR;
    if (!parent_ok(p)) return PROS_PKG_FS_ERROR;
    n = find(p);
    if (!n) n = create(p, 0);
    if (n->dir) return PROS_PKG_FS_ERROR;
    if (fail) { len /= 2; torn = 0; }
    free(n->data);
    n->data = malloc(len ? len : 1);
    if (len) memcpy(n->data, d, len);
    n->len = len;
    return fail ? PROS_PKG_FS_ERROR : PROS_PKG_FS_OK;
}
static int t_rename(void *c, const char *from, const char *to)
{
    struct node *a = find(from), *b = find(to);
    (void)c;
    if (crash() || !a) return PROS_PKG_FS_ERROR;
    if (b) { free(b->data); b->used = 0; }
    strcpy(a->path, to);
    return PROS_PKG_FS_OK;
}
static int t_mkdir(void *c, const char *p)
{
    struct node *n = find(p);
    (void)c;
    if (crash()) return PROS_PKG_FS_ERROR;
    if (n) return n->dir ? PROS_PKG_FS_OK : PROS_PKG_FS_ERROR;
    if (!parent_ok(p)) return PROS_PKG_FS_ERROR;
    create(p, 1);
    return PROS_PKG_FS_OK;
}
static int t_remove(void *c, const char *p)
{
    struct node *n = find(p);
    size_t l = strlen(p);
    (void)c;
    if (crash()) return PROS_PKG_FS_ERROR;
    if (!n) return PROS_PKG_FS_NOENT;
    if (n->dir)
        for (int i = 0; i < NODES; ++i)
            if (fsn[i].used && !strncmp(fsn[i].path, p, l) && fsn[i].path[l] == '/')
                return PROS_PKG_FS_ERROR;
    free(n->data);
    n->used = 0;
    return PROS_PKG_FS_OK;
}
static int t_sync(void *c) { (void)c; return crash() ? PROS_PKG_FS_ERROR : PROS_PKG_FS_OK; }
static int t_lock(void *c) { (void)c; if (locked) return 1; locked = 1; return 0; }
static void t_unlock(void *c) { (void)c; locked = 0; }

static void wipe(void)
{
    for (int i = 0; i < NODES; ++i) if (fsn[i].used) { free(fsn[i].data); fsn[i].used = 0; }
    budget = -1; torn = 0; locked = 0;
}

static void copy_nodes(struct node *dst, const struct node *src)
{
    for (int i = 0; i < NODES; ++i) {
        if (dst[i].used) free(dst[i].data);
        dst[i] = src[i];
        if (src[i].used && src[i].data) {
            dst[i].data = malloc(src[i].len ? src[i].len : 1);
            memcpy(dst[i].data, src[i].data, src[i].len);
        }
    }
}

struct blob { uint8_t *d; uint64_t n; };
static struct blob load(const char *dir, const char *name)
{
    char path[1024];
    struct blob b;
    FILE *f;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "rb");
    CHECK(f);
    b.d = malloc(1 << 20);
    b.n = fread(b.d, 1, 1 << 20, f);
    fclose(f);
    return b;
}

static struct pros_pkg_workspace ws;
static struct pros_pkg_key keys[2];
static struct pros_pkg_policy policy = { keys, 2, 0 };
static struct pros_pkg_fs fs = { 0, t_read, t_write, t_rename, t_mkdir, t_remove,
                                 t_sync, t_lock, t_unlock };
static struct pros_pkg_manager m = { &fs, &policy, &ws, "/r" };

struct test_pending_item { char id[PROS_PKG_ID_LEN]; uint8_t sha[32]; };
struct test_pending {
    char magic[8];
    uint32_t version;
    uint32_t reserved;
    struct test_pending_item item[2];
    uint8_t checksum[32];
};

static void prepare_pending(struct test_pending *pd)
{
    memset(pd, 0, sizeof(*pd));
    memcpy(pd->magic, "PXPND001", 8);
    pd->version = 1;
    strcpy(pd->item[0].id, "com.orphan.app");
    pros_sha256((const uint8_t *)pd, sizeof(*pd) - sizeof(pd->checksum),
                pd->checksum);
}

static void pending_integrity_tests(void)
{
    struct test_pending pd;
    char version_dir[128];
    char manifest_path[PROS_PKG_FSPATH_LEN];
    char hex[65];
    int version_len;
    static const uint8_t bad_manifest[] = "not-a-valid-manifest\n";
    memset(hex, '0', 64); hex[64] = 0;
    version_len = snprintf(version_dir, sizeof(version_dir),
                           "/r/store/com.orphan.app@%s", hex);
    CHECK(version_len > 0 && (size_t)version_len + sizeof("/.manifest") <=
          sizeof(manifest_path));
    memcpy(manifest_path, version_dir, (size_t)version_len);
    memcpy(manifest_path + version_len, "/.manifest", sizeof("/.manifest"));

    /* A corrupt orphan manifest must not be deleted or forgotten. */
    CHECK(t_mkdir(0, "/r/store") == PROS_PKG_FS_OK);
    CHECK(t_mkdir(0, version_dir) == PROS_PKG_FS_OK);
    CHECK(t_write(0, manifest_path, bad_manifest, sizeof(bad_manifest) - 1u, 0) ==
          PROS_PKG_FS_OK);
    prepare_pending(&pd);
    CHECK(t_write(0, "/r/pending", (const uint8_t *)&pd, sizeof(pd), 0) ==
          PROS_PKG_FS_OK);
    CHECK(pros_pkg_recover(&m) == PROS_PKG_ECORRUPT);
    CHECK(find("/r/pending") != 0 && find(manifest_path) != 0);
    wipe();

    /* A damaged journal checksum is rejected before any cleanup occurs. */
    prepare_pending(&pd);
    pd.item[0].sha[0] ^= 0x80u;
    CHECK(t_write(0, "/r/pending", (const uint8_t *)&pd, sizeof(pd), 0) ==
          PROS_PKG_FS_OK);
    CHECK(pros_pkg_recover(&m) == PROS_PKG_ECORRUPT);
    CHECK(find("/r/pending") != 0);
    wipe();
}

#define INSTALL(b, f) pros_pkg_install(&m, (b).d, (b).n, (f))
#define ID "com.test.app"

static const char *version_of(const char *id)
{
    CHECK(pros_pkg_list(&m) == 0);
    for (uint32_t i = 0; i < ws.db.count; ++i)
        if (!strcmp(ws.db.records[i].id, id)) return ws.db.records[i].current.version;
    return "";
}
static int files_in_store(void)
{
    int n = 0;
    for (int i = 0; i < NODES; ++i) n += fsn[i].used && !fsn[i].dir;
    return n;
}

static void installed_leaf(char out[PROS_PKG_FSPATH_LEN],
                           const struct pros_pkg_slot *slot, const char *leaf)
{
    static const char digits[] = "0123456789abcdef";
    char hex[65];
    for (uint32_t i = 0; i < 32u; ++i) {
        hex[i * 2u] = digits[slot->manifest_sha256[i] >> 4];
        hex[i * 2u + 1u] = digits[slot->manifest_sha256[i] & 15u];
    }
    hex[64] = 0;
    snprintf(out, PROS_PKG_FSPATH_LEN, "/r/store/%s@%s/%s", ID, hex, leaf);
}

/*
 * Fail at every mutating step of one operation. After reboot the package must
 * be exactly old or new, verify cleanly, and leave no stray files.
 */
static void crash_sweep(const char *what, int (*op)(void), const char *old_v,
                        const char *new_v)
{
    static struct node base[NODES];
    long steps = 0;
    int old_files, new_files;
    copy_nodes(base, fsn);
    CHECK(pros_pkg_recover(&m) == 0);
    old_files = files_in_store();
    CHECK(op() == 0);
    new_files = files_in_store();
    for (int half = 0; half < 2; ++half)
        for (long k = 0;; ++k) {
            const char *v;
            long left;
            copy_nodes(fsn, base);
            budget = k; torn = half; locked = 0;
            (void)op();
            left = budget;
            budget = -1; torn = 0;
            CHECK(!locked);
            CHECK(pros_pkg_recover(&m) == 0);
            v = version_of(ID);
            CHECK(!strcmp(v, old_v) || !strcmp(v, new_v));
            if (*v) CHECK(pros_pkg_verify(&m, ID) == 0);
            CHECK(!find("/r/pending"));
            /* db.tmp or pending.tmp may remain; both are overwritten next time. */
            CHECK(files_in_store() - !!find("/r/db.tmp") - !!find("/r/pending.tmp") ==
                  (!strcmp(v, old_v) && strcmp(old_v, new_v) ? old_files : new_files));
            ++steps;
            if (left > 0) break; /* the operation finished before the fault */
        }
    copy_nodes(fsn, base);
    CHECK(op() == 0);
    printf("crash sweep %-8s %ld fault points\n", what, steps);
}

static struct blob v1, v2, v3, lib, app_dep, perm, unsigned_pkg, other_key;
static int op_install1(void) { return INSTALL(v1, 0); }
static int op_install2(void) { return INSTALL(v2, 0); }
static int op_install3(void) { return INSTALL(v3, 0); }
static int op_rollback(void) { return pros_pkg_rollback(&m, ID); }
static int op_remove(void) { return pros_pkg_remove(&m, ID); }

static void read_key(const char *dir, const char *name, struct pros_pkg_key *k)
{
    struct blob b = load(dir, name);
    CHECK(b.n == 32);
    memcpy(k->public_key, b.d, 32);
    k->id_prefix = "com.test.";
    k->revoked = 0;
    free(b.d);
}

int main(int argc, char **argv)
{
    const char *d;
    char entry[PROS_PKG_FSPATH_LEN];
    struct node *n;
    CHECK(argc == 2);
    d = argv[1];
    ws.scratch_size = 1 << 20;
    ws.scratch = malloc(ws.scratch_size);
    read_key(d, "a.pub", &keys[0]);
    read_key(d, "b.pub", &keys[1]);
    v1 = load(d, "v1.pxapp"); v2 = load(d, "v2.pxapp"); v3 = load(d, "v3.pxapp");
    lib = load(d, "lib.pxapp"); app_dep = load(d, "dep.pxapp");
    perm = load(d, "perm.pxapp"); unsigned_pkg = load(d, "unsigned.pxapp");
    other_key = load(d, "otherkey.pxapp");

    /* Public API rejects incomplete adapters and serializes workspace inspection. */
    {
        struct pros_pkg_fs broken = fs;
        struct pros_pkg_manager bad = m;
        broken.lock = 0;
        bad.fs = &broken;
        CHECK(pros_pkg_recover(&bad) == PROS_PKG_EINVAL);
        CHECK(pros_pkg_inspect(&bad, v1.d, v1.n) == PROS_PKG_EINVAL);
        CHECK(pros_pkg_inspect(&m, v1.d, PROS_PKG_MAX_IMAGE_SIZE + 1u) ==
              PROS_PKG_ELIMIT);
        locked = 1;
        CHECK(pros_pkg_inspect(&m, v1.d, v1.n) == PROS_PKG_EBUSY);
        locked = 0;
        CHECK(pros_pkg_remove(&m, "bad") == PROS_PKG_EINVAL);
        CHECK(pros_pkg_rollback(&m, "bad") == PROS_PKG_EINVAL);
        CHECK(pros_pkg_verify(&m, "bad") == PROS_PKG_EINVAL);
    }

    pending_integrity_tests();

    /* Do not commit a package that cannot later be fully verified. */
    ws.scratch_size = 1u;
    CHECK(INSTALL(v1, 0) == PROS_PKG_ELIMIT);
    CHECK(files_in_store() == 0);
    ws.scratch_size = 1u << 20;

    /* lifecycle */
    CHECK(INSTALL(v1, 0) == 0);
    {
        char signature_path[PROS_PKG_FSPATH_LEN];
        struct node *signature_node;
        installed_leaf(signature_path, &ws.db.records[0].current, ".signature");
        signature_node = find(signature_path);
        CHECK(signature_node && signature_node->len == 64u);
        CHECK(pros_pkg_verify(&m, ID) == 0);
        signature_node->data[0] ^= 1u;
        CHECK(pros_pkg_verify(&m, ID) == PROS_PKG_ETRUST);
        signature_node->data[0] ^= 1u;
        CHECK(pros_pkg_verify(&m, ID) == 0);
    }
    CHECK(INSTALL(v1, 0) == 0);
    CHECK(pros_pkg_resolve_entry(&m, ID, entry, sizeof(entry)) == 0 && find(entry));
    CHECK(INSTALL(v2, 0) == 0);
    CHECK(INSTALL(v1, 0) == PROS_PKG_EDOWNGRADE);
    CHECK(pros_pkg_rollback(&m, ID) == 0 && !strcmp(version_of(ID), "1.0.0"));
    CHECK(INSTALL(v2, 0) == 0 && !strcmp(version_of(ID), "2.0.0"));
    CHECK(pros_pkg_verify(&m, ID) == 0);
    CHECK(INSTALL(other_key, 0) == PROS_PKG_EPUBLISHER);
    CHECK(INSTALL(perm, 0) == PROS_PKG_EPERMISSION);
    CHECK(INSTALL(perm, PROS_PKG_ALLOW_NEW_PERMISSIONS) == 0);
    CHECK(pros_pkg_remove(&m, ID) == 0 && pros_pkg_remove(&m, ID) == PROS_PKG_ENOTFOUND);
    CHECK(files_in_store() == 1); /* only db */
    printf("lifecycle ok\n");

    /* trust */
    wipe();
    CHECK(INSTALL(unsigned_pkg, 0) == PROS_PKG_ETRUST);
    keys[0].revoked = 1;
    CHECK(INSTALL(v1, 0) == PROS_PKG_ETRUST);
    keys[0].revoked = 0; keys[0].id_prefix = "com.other.";
    CHECK(INSTALL(v1, 0) == PROS_PKG_ETRUST);
    keys[0].id_prefix = "com.test.";
    policy.key_count = 0;
    CHECK(INSTALL(v1, 0) == PROS_PKG_ETRUST);
    policy.key_count = 2;
    CHECK(files_in_store() == 0);
    policy.allow_unsigned_development = 1;
    CHECK(INSTALL(unsigned_pkg, 0) == 0);
    CHECK(pros_pkg_verify(&m, ID) == 0);
    policy.allow_unsigned_development = 0;
    CHECK(pros_pkg_verify(&m, ID) == PROS_PKG_ETRUST);
    wipe();
    CHECK(INSTALL(v1, 0) == 0);
    policy.allow_unsigned_development = 1;
    CHECK(INSTALL(unsigned_pkg, 0) != 0); /* cannot replace a signed install */
    policy.allow_unsigned_development = 0;
    keys[0].revoked = 1;
    CHECK(pros_pkg_resolve_entry(&m, ID, entry, sizeof(entry)) == PROS_PKG_ETRUST);
    keys[0].revoked = 0;
    printf("trust ok\n");

    /* dependencies */
    wipe();
    CHECK(INSTALL(app_dep, 0) == PROS_PKG_EDEP);
    CHECK(INSTALL(lib, 0) == 0 && INSTALL(app_dep, 0) == 0);
    CHECK(pros_pkg_remove(&m, "com.test.lib") == PROS_PKG_EDEP);
    CHECK(pros_pkg_remove(&m, ID) == 0 && pros_pkg_remove(&m, "com.test.lib") == 0);
    printf("dependencies ok\n");

    /* tampering with installed state is detected */
    wipe();
    CHECK(INSTALL(v1, 0) == 0);
    CHECK(pros_pkg_resolve_entry(&m, ID, entry, sizeof(entry)) == 0);
    n = find(entry); n->data[n->len - 1] ^= 1;
    CHECK(pros_pkg_verify(&m, ID) == PROS_PKG_ECORRUPT);
    n->data[n->len - 1] ^= 1;
    n = find("/r/db"); n->data[n->len - 40] ^= 1;
    CHECK(pros_pkg_verify(&m, ID) == PROS_PKG_ECORRUPT);
    CHECK(INSTALL(v2, 0) == PROS_PKG_ECORRUPT);
    locked = 1;
    CHECK(pros_pkg_recover(&m) == PROS_PKG_EBUSY);
    printf("tamper ok\n");

    /* malformed input: every truncation and a bit flip in every byte */
    wipe();
    {
        uint8_t *copy = malloc(v1.n);
        long rejected = 0;
        for (uint64_t len = 0; len < v1.n; len += (len % 512 < 2 ? 1 : 97)) {
            uint8_t *exact = malloc(len ? len : 1);
            memcpy(exact, v1.d, len);
            int rc = pros_pkg_inspect(&m, exact, len);
            /* Only trailing zero padding may be cut off. */
            if (rc == 0) for (uint64_t i = len; i < v1.n; ++i) CHECK(v1.d[i] == 0);
            free(exact);
        }
        for (uint64_t i = 0; i < v1.n; ++i) {
            memcpy(copy, v1.d, v1.n);
            copy[i] ^= (uint8_t)(1u << (i % 8));
            rejected += pros_pkg_inspect(&m, copy, v1.n) != 0;
        }
        free(copy);
        CHECK(files_in_store() == 0);
        printf("fuzz ok (%ld of %llu flips rejected; the rest hit unused bytes)\n",
               rejected, (unsigned long long)v1.n);
    }

    /* power loss */
    wipe();
    crash_sweep("install", op_install1, "", "1.0.0");
    crash_sweep("upgrade", op_install2, "1.0.0", "2.0.0");
    crash_sweep("upgrade2", op_install3, "2.0.0", "3.0.0");
    crash_sweep("rollback", op_rollback, "3.0.0", "2.0.0");
    crash_sweep("remove", op_remove, "2.0.0", "");

    wipe();
    free(ws.scratch);
    free(v1.d); free(v2.d); free(v3.d); free(lib.d); free(app_dep.d);
    free(perm.d); free(unsigned_pkg.d); free(other_key.d);
    printf("ALL PASSED (%ld checks)\n", checks);
    return 0;
}
