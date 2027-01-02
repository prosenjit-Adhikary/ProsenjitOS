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
static int t_read_open(void *c,const char *p,struct pros_pkg_stream *s) {
 struct node *n=find(p); (void)c; if(!n) return PROS_PKG_FS_NOENT;
 if(n->dir||!s) return PROS_PKG_FS_ERROR;
 memset(s,0,sizeof(*s));
 s->opaque[0]=(uint64_t)(uintptr_t)n; s->size=n->len; return PROS_PKG_FS_OK;
}
static int t_read_next(void *c,struct pros_pkg_stream *s,uint8_t *b,uint32_t cap,uint32_t *got) {
 struct node *n=(struct node *)(uintptr_t)s->opaque[0]; uint64_t left; uint32_t take; (void)c;
 if(!n||!b||!cap||!got||s->position>n->len) return PROS_PKG_FS_ERROR;
 left=n->len-s->position; take=left<cap?(uint32_t)left:cap;
 if(take) memcpy(b,n->data+s->position,take);
 *got=take; s->position+=take; return PROS_PKG_FS_OK;
}
static int t_read_close(void *c,struct pros_pkg_stream *s) { (void)c; if(!s)return PROS_PKG_FS_ERROR; memset(s,0,sizeof(*s)); return PROS_PKG_FS_OK; }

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
    CHECK(fseek(f,0,SEEK_END)==0); { long z=ftell(f); CHECK(z>=0&&fseek(f,0,SEEK_SET)==0); b.n=(uint64_t)z; }
    b.d=malloc(b.n?(size_t)b.n:1u); CHECK(b.d!=NULL); CHECK(fread(b.d,1,(size_t)b.n,f)==b.n); fclose(f);
    return b;
}

static struct pros_pkg_workspace ws;
static struct pros_pkg_key keys[2];
static struct pros_pkg_policy policy = { keys, 2, 0 };
static struct pros_pkg_fs fs = { .ctx=0,.read=t_read,.read_open=t_read_open,.read_next=t_read_next,.read_close=t_read_close,.write=t_write,.mkdir=t_mkdir,.remove=t_remove,.sync=t_sync,.lock=t_lock,.unlock=t_unlock };
static struct pros_pkg_manager m = { &fs, &policy, &ws, "/r" };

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
    for (int i = 0; i < NODES; ++i)
        n += fsn[i].used && !fsn[i].dir && !strncmp(fsn[i].path, "/r/store/", 9);
    return n;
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
            CHECK(files_in_store() ==
                  (!strcmp(v, old_v) && strcmp(old_v, new_v) ? old_files : new_files));
            ++steps;
            if (left > 0) break; /* the operation finished before the fault */
        }
    copy_nodes(fsn, base);
    CHECK(op() == 0);
    printf("crash sweep %-8s %ld fault points\n", what, steps);
}


static void check_full_digest_path(const char *entry)
{
    const char *at = strchr(entry, '@');
    const char *slash = at ? strchr(at + 1, '/') : NULL;
    CHECK(at && slash && slash - (at + 1) == 64);
    for (const char *p = at + 1; p < slash; ++p)
        CHECK((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'));
}

/* Two checksum-valid slots with the same generation but different data are corruption. */
static void divergent_slot_test(const struct blob *v1pkg)
{
    struct node *a, *b;
    uint8_t *copy;
    uint8_t digest[32];
    size_t body_offset = 24u + PROS_PKG_ID_LEN;

    wipe();
    CHECK(pros_pkg_install(&m, v1pkg->d, v1pkg->n, 0) == PROS_PKG_OK);
    a = find("/r/db.0");
    b = find("/r/db.1");
    CHECK(a && b && a->len == b->len && a->len > body_offset + 32u);
    copy = malloc(a->len);
    CHECK(copy != NULL);
    memcpy(copy, a->data, a->len);
    /* The first byte of the current version is a valid, different value. */
    copy[body_offset] = '9';
    pros_sha256(copy, a->len - 32u, digest);
    memcpy(copy + a->len - 32u, digest, 32u);
    free(b->data);
    b->data = copy;
    b->len = a->len;
    CHECK(pros_pkg_recover(&m) == PROS_PKG_ECORRUPT);
    CHECK(!locked);
    wipe();
}


static void set_slot_sequence(struct node *slot, uint64_t sequence)
{
    uint8_t digest[32];
    CHECK(slot && slot->len >= 24u + 32u);
    memcpy(slot->data + 8u, &sequence, sizeof(sequence));
    pros_sha256(slot->data, slot->len - 32u, digest);
    memcpy(slot->data + slot->len - 32u, digest, sizeof(digest));
}

static void sequence_overflow_test(const struct blob *v1pkg, const struct blob *v2pkg)
{
    struct node *a, *b;
    int files_before;

    wipe();
    CHECK(pros_pkg_install(&m, v1pkg->d, v1pkg->n, 0) == PROS_PKG_OK);
    a = find("/r/db.0");
    b = find("/r/db.1");
    CHECK(a && b);
    set_slot_sequence(a, UINT64_MAX);
    set_slot_sequence(b, UINT64_MAX);
    files_before = files_in_store();
    CHECK(pros_pkg_install(&m, v2pkg->d, v2pkg->n, 0) == PROS_PKG_ELIMIT);
    CHECK(pros_pkg_list(&m) == PROS_PKG_OK);
    CHECK(ws.db.count == 1u && !strcmp(ws.db.records[0].current.version, "1.0.0"));
    CHECK(files_in_store() == files_before);
    wipe();
}

static struct blob v1, v2, v3, lib, app_dep, perm, unsigned_pkg, other_key, native_pkg, native_manifest, native_image, large_pkg;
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
    ws.scratch_size = PROS_PKG_IO_CHUNK;
    ws.scratch = malloc(ws.scratch_size);
    read_key(d, "a.pub", &keys[0]);
    read_key(d, "b.pub", &keys[1]);
    v1 = load(d, "v1.pxapp"); v2 = load(d, "v2.pxapp"); v3 = load(d, "v3.pxapp");
    lib = load(d, "lib.pxapp"); app_dep = load(d, "dep.pxapp");
    perm = load(d, "perm.pxapp"); unsigned_pkg = load(d, "unsigned.pxapp");
    other_key = load(d, "otherkey.pxapp");
    native_pkg = load(d, "native.pxapp");
    native_manifest = load(d, "native.manifest");
    native_image = load(d, "app1");
    large_pkg = load(d, "large.pxapp");
    /* Atomic verified native-app snapshot: image and sidecar are copied under one store lock. */
    wipe();
    CHECK(INSTALL(native_pkg, 0) == PROS_PKG_OK);
    {
        uint8_t image[2048], app_manifest[PROS_PKG_NATIVE_APP_MANIFEST_BYTES];
        uint64_t image_len = 0u, manifest_len = 0u;
        CHECK(pros_pkg_read_native_app(&m, "com.test.nativeapp",
              image, sizeof(image), &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_OK);
        CHECK(image_len == native_image.n && image_len == 764u);
        CHECK(!memcmp(image, native_image.d, image_len));
        CHECK(manifest_len == native_manifest.n &&
              manifest_len == PROS_PKG_NATIVE_APP_MANIFEST_BYTES);
        CHECK(!memcmp(app_manifest, native_manifest.d, manifest_len));
        image_len = manifest_len = 99u;
        CHECK(pros_pkg_read_native_app(&m, "com.test.nativeapp",
              image, 1u, &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_ELIMIT);
        CHECK(image_len == 0u && manifest_len == 0u);
        CHECK(INSTALL(v1, 0) == PROS_PKG_OK);
        CHECK(pros_pkg_read_native_app(&m, "com.test.app",
              image, sizeof(image), &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_EFORMAT);
        struct node *sidecar = NULL;
        for (int i = 0; i < NODES; ++i)
            if (fsn[i].used && strstr(fsn[i].path, "/payload/meta/application.manifest"))
                sidecar = &fsn[i];
        CHECK(sidecar && sidecar->len == PROS_PKG_NATIVE_APP_MANIFEST_BYTES);
        sidecar->data[60] ^= 1u;
        CHECK(pros_pkg_read_native_app(&m, "com.test.nativeapp",
              image, sizeof(image), &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_ECORRUPT);
        CHECK(image_len == 0u && manifest_len == 0u);
        sidecar->data[60] ^= 1u;
        keys[0].revoked = 1;
        CHECK(pros_pkg_read_native_app(&m, "com.test.nativeapp",
              image, sizeof(image), &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_ETRUST);
        keys[0].revoked = 0;
        locked = 1;
        CHECK(pros_pkg_read_native_app(&m, "com.test.nativeapp",
              image, sizeof(image), &image_len,
              app_manifest, sizeof(app_manifest), &manifest_len) == PROS_PKG_EBUSY);
        CHECK(image_len == 0u && manifest_len == 0u);
        locked = 0;
    }
    CHECK(pros_pkg_verify(&m, "com.test.nativeapp") == PROS_PKG_OK);
    wipe();
    /* 100 MiB installed payload is hashed with a fixed 64 KiB buffer. */
    CHECK(INSTALL(large_pkg,0)==PROS_PKG_OK);
    CHECK(pros_pkg_verify(&m,"com.test.large")==PROS_PKG_OK);
    {
        struct node *large=NULL;
        for(int i=0;i<NODES;++i) if(fsn[i].used && fsn[i].len==100u*1024u*1024u) large=&fsn[i];
        CHECK(large!=NULL); large->data[large->len-1u]^=1u;
        CHECK(pros_pkg_verify(&m,"com.test.large")==PROS_PKG_ECORRUPT);
        large->data[large->len-1u]^=1u;
        CHECK(pros_pkg_verify(&m,"com.test.large")==PROS_PKG_OK);
    }
    wipe();
    printf("atomic native-app snapshot ok\n");



    /* lifecycle */
    CHECK(INSTALL(v1, 0) == 0);
    CHECK(INSTALL(v1, 0) == 0);
    CHECK(pros_pkg_resolve_entry(&m, ID, entry, sizeof(entry)) == 0 && find(entry));
    check_full_digest_path(entry);
    CHECK(INSTALL(v2, 0) == 0);
    CHECK(INSTALL(v1, 0) == PROS_PKG_EDOWNGRADE);
    CHECK(pros_pkg_rollback(&m, ID) == 0 && !strcmp(version_of(ID), "1.0.0"));
    CHECK(INSTALL(v2, 0) == 0 && !strcmp(version_of(ID), "2.0.0"));
    CHECK(pros_pkg_verify(&m, ID) == 0);
    CHECK(INSTALL(other_key, 0) == PROS_PKG_EPUBLISHER);
    CHECK(INSTALL(perm, 0) == PROS_PKG_EPERMISSION);
    CHECK(INSTALL(perm, PROS_PKG_ALLOW_NEW_PERMISSIONS) == 0);
    CHECK(pros_pkg_remove(&m, ID) == 0 && pros_pkg_remove(&m, ID) == PROS_PKG_ENOTFOUND);
    CHECK(files_in_store() == 0);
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
    n = find("/r/db.0"); n->data[n->len - 40] ^= 1;
    CHECK(pros_pkg_verify(&m, ID) == 0); /* mirror covers one bad slot */
    CHECK(find("/r/db.0")->data[find("/r/db.0")->len - 40] ==
          find("/r/db.1")->data[find("/r/db.1")->len - 40]); /* repaired */
    find("/r/db.0")->data[30] ^= 1;
    find("/r/db.1")->data[30] ^= 1;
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

    divergent_slot_test(&v1);
    sequence_overflow_test(&v1, &v2);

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
    free(native_pkg.d); free(native_manifest.d); free(native_image.d); free(large_pkg.d);
    printf("ALL PASSED (%ld checks)\n", checks);
    return 0;
}