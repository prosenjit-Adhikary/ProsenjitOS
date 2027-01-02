/*
 * Package store crash consistency on the real ProsenjitFS, VFS and block layer.
 * Reuses the volatile-cache disk inside prosenjitfs.c and the adapter inside
 * pkg_selftest.c, and adds: any subset (and any intermediate version) of the
 * unflushed sectors may survive a power loss.
 */
#include "../kernel/prosenjitfs.c"
#include "../kernel/pkg_selftest.c"
#include "security_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSEC 512u
#define MAXPEND 2048

static struct pfs_test_disk media;
struct pend { uint32_t lba; uint8_t bytes[512]; };
static struct pend pend[MAXPEND];
static int npend;
static long events, crash_at = -1, writes_seen, flushes_seen;
static int dead;
static uint32_t crash_lba;
static char crash_kind;
static int flush_mode; /* 0 real, 1 no-op (lies), 2 fails */

static int m_read(struct pros_block_device *d, uint64_t lba, uint32_t n, void *b)
{ return pfs_test_read(d, lba, n, b); }

static int m_write(struct pros_block_device *d, uint64_t lba, uint32_t n, const void *b)
{
    for (uint32_t i = 0; i < n; ++i) {
        int rc;
        if (dead) return PROS_BLOCK_EIO;
        if (events++ == crash_at) { dead = 1; crash_kind = 'w'; crash_lba = (uint32_t)(lba + i); return PROS_BLOCK_EIO; }
        ++writes_seen;
        rc = pfs_test_write(d, lba + i, 1, (const uint8_t *)b + 512u * i);
        if (rc) return rc;
        if (npend == MAXPEND) { fprintf(stderr, "pending overflow\n"); exit(2); }
        pend[npend].lba = (uint32_t)(lba + i);
        memcpy(pend[npend++].bytes, (const uint8_t *)b + 512u * i, 512);
    }
    return PROS_BLOCK_OK;
}

static int m_flush(struct pros_block_device *d)
{
    int rc;
    if (dead) return PROS_BLOCK_EIO;
    if (events++ == crash_at) { dead = 1; crash_kind = 'f'; crash_lba = 0; return PROS_BLOCK_EIO; }
    ++flushes_seen;
    if (flush_mode == 1) return PROS_BLOCK_OK;
    if (flush_mode == 2) return PROS_BLOCK_EIO;
    rc = pfs_test_flush(d);
    if (!rc) npend = 0;
    return rc;
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 11); }

/* Distinct unflushed sectors at the moment of the crash. */
static uint32_t dirty_list[NSEC];
static int ndirty(void)
{
    int n = 0;
    for (uint32_t l = 0; l < NSEC; ++l) if (pfs_test_dirty(&media, l)) dirty_list[n++] = l;
    return n;
}

/*
 * keep[k]: 0 = lost, 1 = newest whole sector, 2 = an older whole-sector
 * version, 3 = first-half tear, 4 = alternating 32-byte tear stripes.
 *
 * Torn variants preserve only selected bytes from the latest in-flight sector
 * write; the other bytes retain the previously durable sector contents.
 */
static void power_loss(const uint8_t *keep, int n)
{
    for (int k = 0; k < n; ++k) {
        int count = 0, pick, latest = -1;
        if (!keep[k]) continue;
        for (int i = 0; i < npend; ++i) {
            if (pend[i].lba != dirty_list[k]) continue;
            ++count;
            latest = i;
        }
        if (!count) continue;
        if (keep[k] == 3 || keep[k] == 4) {
            uint8_t *durable = media.data + 512u * dirty_list[k];
            const uint8_t *newest = pend[latest].bytes;
            for (uint32_t byte = 0; byte < 512u; ++byte) {
                int copy_new = keep[k] == 3
                    ? byte < 256u
                    : ((byte / 32u) & 1u) == 0u;
                if (copy_new) durable[byte] = newest[byte];
            }
            continue;
        }
        pick = keep[k] == 1 ? count - 1 : (int)(rnd() % (uint32_t)count);
        for (int i = 0; i < npend; ++i)
            if (pend[i].lba == dirty_list[k] && !pick--) {
                memcpy(media.data + 512u * dirty_list[k], pend[i].bytes, 512);
                break;
            }
    }
    npend = 0;
    pfs_test_crash_reset(&fs, &media);
}

static struct { uint8_t *d; uint64_t n; } img[3]; /* app v1, app v2, lib */
static const char *OPN[] = { "install", "upgrade", "rollback", "remove" };

static int sync_nothing(void *c) { (void)c; return PROS_PKG_FS_OK; }

static int do_op(int op)
{
    if (op == 0) return pros_pkg_install(&manager, img[0].d, img[0].n, 0);
    if (op == 1) return pros_pkg_install(&manager, img[1].d, img[1].n, 0);
    if (op == 2) return pros_pkg_rollback(&manager, "com.test.app");
    return pros_pkg_remove(&manager, "com.test.app");
}

static const struct pros_pkg_record *rec(const char *id)
{
    for (uint32_t i = 0; i < manager.ws->db.count; ++i)
        if (!strcmp(manager.ws->db.records[i].id, id)) return &manager.ws->db.records[i];
    return NULL;
}

static int slot_ok(const char *path)
{
    static uint8_t b[65536];
    uint8_t h[32];
    uint64_t n = 0;
    if (v_read(&context, path, b, sizeof(b), &n) != PROS_PKG_FS_OK || n < 56) return 0;
    pros_sha256(b, n - 32, h);
    return !memcmp(h, b + n - 32, 32);
}

/* NULL when a mounted, recovered store is in one of the allowed states. */
static const char *check_mounted_state(int a, int b, char *got, int *rc_out)
{
    int rc, v;
    const struct pros_pkg_record *r;
    context.mount = &fs.mount;
    rc = prosenjitfs_check_integrity(&fs);
    if (rc) { *rc_out = rc; return "filesystem integrity check failed"; }
    if (!slot_ok("/pkg/db.0") && !slot_ok("/pkg/db.1")) return "no valid db slot";
    rc = pros_pkg_recover(&manager);
    if (rc) { *rc_out = rc; return "package recovery failed"; }
    rc = pros_pkg_list(&manager);
    if (rc) { *rc_out = rc; return "list failed"; }
    r = rec("com.test.app");
    v = r ? r->current.version[0] - '0' : 0;
    *got = (char)('0' + v);
    if (v != a && v != b) return "state is neither allowed version";
    if (!rec("com.test.lib")) return "bystander package lost";
    if ((rc = pros_pkg_verify(&manager, "com.test.lib"))) { *rc_out = rc; return "bystander damaged"; }
    if (v && (rc = pros_pkg_verify(&manager, "com.test.app"))) { *rc_out = rc; return "target damaged"; }
    return NULL;
}

static const char *check_state(int a, int b, char *got, int *rc_out)
{
    int rc;
    *got = '?'; *rc_out = 0;
    context.locked = 0;
    rc = prosenjitfs_mount(&fs, &device, 0);
    if (rc) { *rc_out = rc; return "filesystem does not mount"; }
    return check_mounted_state(a, b, got, rc_out);
}

/*
 * A byte-torn device sector is outside the v1 block-atomic durability
 * contract. We still require a strict safety property: either the old/new
 * package state mounts and verifies, or ProsenjitFS rejects the damaged
 * metadata as ECORRUPT without mutating the durable medium. Returning a
 * mountable but inconsistent filesystem is never accepted.
 */
static long torn_sector_fail_closed;
static long torn_sector_recovered;

static const char *check_torn_state(int a, int b, char *got, int *rc_out)
{
    uint32_t durable_before, durable_after;
    int dirty_before, dirty_after, rc;
    *got = '?'; *rc_out = 0;
    context.locked = 0;
    durable_before = prosenjitfs_crc32c(media.data, sizeof(media.data));
    dirty_before = ndirty();
    rc = prosenjitfs_mount(&fs, &device, 0);
    if (rc == PROSENJITFS_ECORRUPT) {
        durable_after = prosenjitfs_crc32c(media.data, sizeof(media.data));
        dirty_after = ndirty();
        *rc_out = rc;
        *got = '!';
        if (durable_after != durable_before)
            return "rejected torn filesystem modified durable medium";
        if (dirty_after != dirty_before || fs.mount.active)
            return "rejected torn filesystem retained volatile writes or active mount";
        ++torn_sector_fail_closed;
        return NULL;
    }
    if (rc) {
        *rc_out = rc;
        return "unexpected torn-sector mount error";
    }
    {
        const char *why = check_mounted_state(a, b, got, rc_out);
        if (!why)
            ++torn_sector_recovered;
        return why;
    }
}

static uint8_t base[sizeof(media.data)], pre[4][sizeof(media.data)];
static FILE *logf;

static void restore_and_mount(void)
{
    memcpy(media.data, base, sizeof(base));
    pfs_test_power_loss(&media);
    npend = 0; dead = 0; crash_at = -1; context.locked = 0;
    pfs_zero(&fs, sizeof(fs));
    if (prosenjitfs_mount(&fs, &device, 0)) { fprintf(stderr, "base mount failed\n"); exit(2); }
    context.mount = &fs.mount;
    events = writes_seen = flushes_seen = 0;
}

static void load(const char *path, int i)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    img[i].d = malloc(1 << 16);
    img[i].n = fread(img[i].d, 1, 1 << 16, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    static struct pros_pkg_key key;
    static struct pros_pkg_policy policy = { &key, 1, 0 };
    static const struct pros_pkg_fs ops = { .ctx=&context, .read=v_read,
        .write=v_write, .mkdir=v_mkdir, .remove=v_remove, .sync=v_sync,
        .lock=v_lock, .unlock=v_unlock };
    static const int before[4] = { 0, 1, 2, 1 }, after[4] = { 1, 2, 1, 0 };
    char path[512];
    long total = 0, failures = 0, success_fail = 0;
    FILE *f;

    if (argc < 2) return 2;
    if (argc > 2) flush_mode = !strcmp(argv[2], "noop") ? 1 : 2;
    snprintf(path, sizeof(path), "%s/v1", argv[1]); load(path, 0);
    snprintf(path, sizeof(path), "%s/v2", argv[1]); load(path, 1);
    snprintf(path, sizeof(path), "%s/lib", argv[1]); load(path, 2);
    snprintf(path, sizeof(path), "%s/pub", argv[1]);
    f = fopen(path, "rb");
    if (!f || fread(key.public_key, 1, 32, f) != 32) return 2;
    fclose(f);
    key.id_prefix = "com.test.";
    snprintf(path, sizeof(path), "%s/failures%d.log", argv[1], flush_mode);
    logf = fopen(path, "w+");
    static struct pros_pkg_fs nosync; nosync = ops; if (getenv("PKG_NOSYNC")) nosync.sync = sync_nothing;
    manager.fs = &nosync; manager.policy = &policy; manager.root = "/pkg";
    manager.ws = calloc(1, sizeof(*manager.ws));
    manager.ws->scratch = malloc(16384); manager.ws->scratch_size = 16384;
    if (block_device_init(&device, 512, NSEC, m_read, m_write, &media) ||
        block_device_set_flush(&device, m_flush)) return 2;

    /* Base image: formatted, with one unrelated package. Real flush. */
    {
        int mode = flush_mode;
        flush_mode = 0;
        if (prosenjitfs_format(&device) || prosenjitfs_mount(&fs, &device, 0)) return 2;
        context.mount = &fs.mount;
        if (vfs_kernel_mkdir(&fs.mount, "/pkg") ||
            pros_pkg_install(&manager, img[2].d, img[2].n, 0)) { fprintf(stderr, "base failed\n"); return 2; }
        if (prosenjitfs_unmount(&fs)) return 2;
        memcpy(base, media.data, sizeof(base));
        flush_mode = mode;
    }

    /* Pre-operation image of every operation, built with a working flush. */
    {
        int mode = flush_mode;
        flush_mode = 0;
        for (int op = 0; op < 4; ++op) {
            memcpy(pre[op], base, sizeof(base));
            restore_and_mount();
            int a = do_op(op), b = a ? 0 : prosenjitfs_unmount(&fs); if (a || b) { fprintf(stderr, "setup %s failed: %s unmount=%d writes=%ld\n", OPN[op], pros_pkg_strerror(a), b, writes_seen); return 2; }
            memcpy(base, media.data, sizeof(base));
        }
        flush_mode = mode;
    }

    int only = getenv("PKG_OP") ? atoi(getenv("PKG_OP")) : -1;
    for (int op = 0; op < 4; ++op) {
        static uint8_t keep[NSEC];
        long n_events, n_writes, n_flushes, runs = 0, fails = 0;
        char got;
        int rc, orc;
        const char *why;

        if (only >= 0 && op != only) continue;
        memcpy(base, pre[op], sizeof(base));
        restore_and_mount();
        orc = do_op(op);
        n_events = events; n_writes = writes_seen; n_flushes = flushes_seen;
        if (flush_mode == 2) {
            printf("%-8s failing flush: operation returned \"%s\"\n", OPN[op], pros_pkg_strerror(orc));
            success_fail += orc == 0;
            dead = 1; power_loss(keep, 0);
            continue;
        }
        if (orc) { printf("%s failed without faults: %s\n", OPN[op], pros_pkg_strerror(orc)); return 1; }
        dead = 1; /* success, then power loss: nothing unflushed survives */
        memset(keep, 0, sizeof(keep));
        power_loss(keep, ndirty());
        dead = 0;
        why = check_state(after[op], after[op], &got, &rc);
        if (why) {
            ++success_fail;
            fprintf(logf, "op=%s point=after-success writes=%ld flushes=%ld result=\"%s\" rc=%d got=%c\n",
                    OPN[op], n_writes, n_flushes, why, rc, got);
        }
        printf("%-8s writes=%-4ld flushes=%-3ld durable-after-success: %s\n", OPN[op],
               n_writes, n_flushes, why ? why : "yes");
        pfs_test_crash_reset(&fs, &media);
        if (flush_mode == 1) continue;

        for (long k = 0; k < n_events; ++k) {
            int n, variants, exhaustive, extra;
            /* First pass at this point only learns how much is unflushed. */
            restore_and_mount();
            crash_at = k;
            (void)do_op(op);
            n = ndirty();
            exhaustive = n <= 5;
            variants = exhaustive ? 1 << n : 2 + 2 * n + 8;
            extra = n ? n + 3 : 0; /* tear every dirty sector once, then mixed tears */
            dead = 1; power_loss(keep, 0);
            for (int v = 0; v < variants + extra; ++v) {
                uint32_t sector;
                char kind;
                long w, fl;
                restore_and_mount();
                crash_at = k;
                (void)do_op(op);
                sector = crash_lba; kind = crash_kind; w = writes_seen; fl = flushes_seen;
                n = ndirty();
                for (int i = 0; i < n; ++i) {
                    if (v < variants) {
                        if (exhaustive) keep[i] = (uint8_t)((v >> i) & 1);
                        else if (v < 2) keep[i] = (uint8_t)v;               /* none, all */
                        else if (v < 2 + n) keep[i] = i == v - 2;           /* only one */
                        else if (v < 2 + 2 * n) keep[i] = i != v - 2 - n;   /* all but one */
                        else keep[i] = (uint8_t)(rnd() & 1);
                    } else if (v < variants + n) {
                        keep[i] = i == (v - variants) ? 3u : 0u;            /* one torn sector */
                    } else if (v == variants + n) {
                        keep[i] = 3u;                                       /* all half-torn */
                    } else if (v == variants + n + 1) {
                        keep[i] = (uint8_t)((i & 1) ? 4u : 3u);              /* mixed tear patterns */
                    } else {
                        keep[i] = (uint8_t)(rnd() % 5u);                    /* lost/new/old/torn */
                    }
                }
                power_loss(keep, n);
                dead = 0;
                why = v < variants
                    ? check_state(before[op], after[op], &got, &rc)
                    : check_torn_state(before[op], after[op], &got, &rc);
                ++runs;
                if (why) {
                    if (fails++ < 300) {
                        fprintf(logf, "op=%s event=%ld crash-at=%c write_seq=%ld flush_no=%ld sector=%u variant=%d persisted=",
                                OPN[op], k, kind, w, fl, sector, v);
                        for (int i = 0; i < n; ++i) if (keep[i]) fprintf(logf, "%u%s,", dirty_list[i], keep[i] == 2 ? "(old)" : "");
                        fprintf(logf, " result=\"%s\" rc=%d got=%c\n", why, rc, got);
                    }
                }
                pfs_test_crash_reset(&fs, &media);
            }
        }
        printf("%-8s crash points=%ld runs=%ld failures=%ld\n", OPN[op], n_events, runs, fails);
        failures += fails;
        total += runs;
    }
    printf("TORN-SECTOR outcomes: fail-closed=%ld recovered-and-verified=%ld\n",
           torn_sector_fail_closed, torn_sector_recovered);
    printf("RESULT runs=%ld failures=%ld success-durability-failures=%ld\n", total, failures, success_fail);
    if (failures || success_fail) {
        char line[768];
        fflush(logf);
        rewind(logf);
        puts("---- package durability failure detail ----");
        while (fgets(line, sizeof(line), logf)) fputs(line, stdout);
        puts("---- end package durability failure detail ----");
    }
    fclose(logf);
    return failures || success_fail;
}
