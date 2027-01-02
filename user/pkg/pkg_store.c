/*
 * Transactional package store.
 *
 *   <root>/db.0, db.1              installed state, two mirrored slots
 *   <root>/pending.0, pending.1    directories that may need collection
 *   <root>/store/<id>@<digest>/    immutable contents of one version
 *
 * A slot holds a sequence number and a digest. An update writes the slot that
 * is not the newest valid one and syncs it (the commit point), then mirrors it.
 * A torn write therefore never damages the previous state. A directory named
 * in "pending" is deleted if and only if db does not reference it.
 */
#include "pkg_internal.h"
#include "security_file.h"

#define SLOT_HEADER 24u
static const char SLOT_MAGIC[8] = { 'P', 'X', 'S', 'L', '0', '0', '0', '2' };

struct slot_state {
    uint64_t seq, length;
    int best;      /* newest valid slot, or -1 */
    int target;    /* slot the next update must write first */
    int mirrored;  /* both slots hold the same valid record */
};

struct pending_item { char id[PROS_PKG_ID_LEN]; uint8_t sha[32]; };
struct pending { struct pending_item item[2]; };

struct path { char s[PROS_PKG_FSPATH_LEN]; uint32_t n; int bad; };

static void path_add(struct path *p, const char *s)
{
    while (*s) {
        if (p->n + 1u >= sizeof(p->s)) { p->bad = 1; break; }
        p->s[p->n++] = *s++;
    }
    p->s[p->n] = 0;
}

static void path_root(struct path *p, const struct pros_pkg_manager *m, const char *name)
{
    p->n = 0; p->bad = 0; p->s[0] = 0;
    path_add(p, m->root);
    path_add(p, "/");
    path_add(p, name);
}

static void path_version(struct path *p, const struct pros_pkg_manager *m,
                         const char *id, const uint8_t sha[32], const char *leaf)
{
    char hex[65];
    pkg_hex(sha, 32u, hex);
    path_root(p, m, "store/");
    path_add(p, id);
    path_add(p, "@");
    path_add(p, hex);
    if (leaf) { path_add(p, "/"); path_add(p, leaf); }
}

static int fs_write(const struct pros_pkg_manager *m, const struct path *p,
                    const uint8_t *data, uint64_t len, int exec)
{
    if (p->bad || m->fs->write(m->fs->ctx, p->s, data, len, exec) != PROS_PKG_FS_OK)
        return PROS_PKG_EIO;
    return PROS_PKG_OK;
}

static int fs_sync(const struct pros_pkg_manager *m)
{
    return m->fs->sync(m->fs->ctx) == PROS_PKG_FS_OK ? PROS_PKG_OK : PROS_PKG_EIO;
}

static int fs_mkdir(const struct pros_pkg_manager *m, const struct path *p)
{
    if (p->bad || m->fs->mkdir(m->fs->ctx, p->s) != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    return PROS_PKG_OK;
}

static void fs_remove(const struct pros_pkg_manager *m, const struct path *p, int *rc)
{
    int r = p->bad ? PROS_PKG_FS_ERROR : m->fs->remove(m->fs->ctx, p->s);
    if (rc && r != PROS_PKG_FS_OK && r != PROS_PKG_FS_NOENT) *rc = PROS_PKG_EIO;
}

/* Read one slot into db_bytes. 1 = valid, 0 = absent or torn, <0 = error. */
static int slot_read(const struct pros_pkg_manager *m, const char *name, int i,
                     struct path *p, int *exists, uint64_t *seq, uint64_t *length,
                     uint8_t slot_digest[32])
{
    uint8_t *raw = m->ws->db_bytes, digest[32];
    uint64_t len = 0;
    uint32_t body = 0;
    int r;
    path_root(p, m, name);
    path_add(p, i ? ".1" : ".0");
    if (p->bad) return PROS_PKG_EIO;
    r = m->fs->read(m->fs->ctx, p->s, raw, sizeof(m->ws->db_bytes), &len);
    *exists = r != PROS_PKG_FS_NOENT;
    if (r == PROS_PKG_FS_NOENT) return 0;
    if (r != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    if (len < SLOT_HEADER + 32u || !pkg_mem_equal(raw, SLOT_MAGIC, 8u)) return 0;
    pkg_copy(&body, raw + 16, 4u);
    if (len != (uint64_t)SLOT_HEADER + body + 32u) return 0;
    pros_sha256(raw, SLOT_HEADER + body, digest);
    if (!pkg_mem_equal(digest, raw + SLOT_HEADER + body, 32u)) return 0;
    if (slot_digest) pkg_copy(slot_digest, digest, 32u);
    pkg_copy(seq, raw + 8, 8u);
    *length = body;
    return 1;
}

/* Copies the newest record into out. An empty store gives length 0. */
static int state_read(const struct pros_pkg_manager *m, const char *name,
                      void *out, uint64_t cap, struct slot_state *st)
{
    struct path p;
    uint64_t seq[2] = {0, 0}, length[2] = {0, 0}, n;
    uint8_t digest[2][32];
    int exists[2], valid[2];

    for (int i = 0; i < 2; ++i) {
        valid[i] = slot_read(m, name, i, &p, &exists[i], &seq[i], &length[i],
                             digest[i]);
        if (valid[i] < 0) return valid[i];
    }
    /* Equal generations must be byte-identical, not merely checksum-valid. */
    if (valid[0] && valid[1] && seq[0] == seq[1] &&
        !pkg_mem_equal(digest[0], digest[1], 32u))
        return PROS_PKG_ECORRUPT;
    st->best = -1;
    if (valid[0]) st->best = 0;
    if (valid[1] && (st->best < 0 || seq[1] > seq[0])) st->best = 1;
    st->mirrored = valid[0] && valid[1] && seq[0] == seq[1] &&
                   pkg_mem_equal(digest[0], digest[1], 32u);
    st->seq = st->length = 0;
    if (st->best < 0) {
        /* Only the very first write can leave a single torn slot. */
        if (exists[0] && exists[1]) return PROS_PKG_ECORRUPT;
        st->target = exists[1] ? 1 : 0;
        return PROS_PKG_OK;
    }
    st->target = 1 - st->best;
    st->seq = seq[st->best];
    n = length[st->best];
    if (n > cap) return PROS_PKG_ECORRUPT;
    if (slot_read(m, name, st->best, &p, &exists[0], &seq[0], &length[0], 0) != 1)
        return PROS_PKG_EIO;
    pkg_copy(out, m->ws->db_bytes + SLOT_HEADER, n);
    st->length = n;
    return PROS_PKG_OK;
}

static int state_write(const struct pros_pkg_manager *m, const char *name,
                       const void *data, uint64_t n)
{
    struct slot_state st;
    struct path p;
    uint8_t *raw = m->ws->db_bytes;
    uint64_t seq, unused = 0;
    uint32_t body = (uint32_t)n;
    int rc, exists;

    if (n + SLOT_HEADER + 32u > sizeof(m->ws->db_bytes)) return PROS_PKG_ELIMIT;
    /* Find the newest slot without copying it anywhere. */
    {
        uint64_t s0 = 0, s1 = 0;
        uint8_t d0[32], d1[32];
        int e0 = 0, e1 = 0;
        int v0 = slot_read(m, name, 0, &p, &e0, &s0, &unused, d0);
        int v1 = slot_read(m, name, 1, &p, &e1, &s1, &unused, d1);
        if (v0 < 0 || v1 < 0) return PROS_PKG_EIO;
        if (!v0 && !v1 && e0 && e1) return PROS_PKG_ECORRUPT;
        if (v0 && v1 && s0 == s1 && !pkg_mem_equal(d0, d1, 32u))
            return PROS_PKG_ECORRUPT;
        st.target = v0 && (!v1 || s0 >= s1) ? 1 : v1 ? 0 : e1 ? 1 : 0;
        st.seq = v0 && (!v1 || s0 >= s1) ? s0 : v1 ? s1 : 0;
    }
    if (st.seq == UINT64_MAX) return PROS_PKG_ELIMIT;
    seq = st.seq + 1u;
    pkg_zero(raw, SLOT_HEADER);
    pkg_copy(raw, SLOT_MAGIC, 8u);
    pkg_copy(raw + 8, &seq, 8u);
    pkg_copy(raw + 16, &body, 4u);
    pkg_copy(raw + SLOT_HEADER, data, n);
    pros_sha256(raw, SLOT_HEADER + n, raw + SLOT_HEADER + n);

    path_root(&p, m, name);
    path_add(&p, st.target ? ".1" : ".0");
    rc = fs_write(m, &p, raw, SLOT_HEADER + n + 32u, 0);
    if (!rc) rc = fs_sync(m);
    if (rc) return rc;
    /* Committed. Mirror; recovery repeats this if it does not finish. */
    path_root(&p, m, name);
    path_add(&p, st.target ? ".0" : ".1");
    exists = !fs_write(m, &p, raw, SLOT_HEADER + n + 32u, 0) && !fs_sync(m);
    (void)exists;
    return PROS_PKG_OK;
}

static int slot_valid(const struct pros_pkg_slot *s)
{
    if (s->present == 0) return 1;
    return s->present == 1 && s->version[PROS_PKG_VERSION_LEN - 1u] == 0 &&
           s->key_id[PROS_PKG_KEYID_LEN - 1u] == 0 && pkg_valid_version(s->version);
}

/* Digests detect corruption; protecting <root> is the OS's job. */
static int db_load(const struct pros_pkg_manager *m, struct pros_pkg_db *db,
                   struct slot_state *st)
{
    int rc;
    pkg_zero(db, sizeof(*db));
    rc = state_read(m, "db", db->records, sizeof(db->records), st);
    if (rc) return rc;
    if (st->length % sizeof(db->records[0])) return PROS_PKG_ECORRUPT;
    db->count = (uint32_t)(st->length / sizeof(db->records[0]));
    for (uint32_t i = 0; i < db->count; ++i) {
        const struct pros_pkg_record *rec = &db->records[i];
        if (rec->id[PROS_PKG_ID_LEN - 1u] || !pkg_valid_id(rec->id) ||
            rec->current.present != 1 || !slot_valid(&rec->current) ||
            !slot_valid(&rec->previous))
            return PROS_PKG_ECORRUPT;
    }
    return PROS_PKG_OK;
}

static int db_save(const struct pros_pkg_manager *m, const struct pros_pkg_db *db)
{
    return state_write(m, "db", db->records,
                       (uint64_t)db->count * sizeof(db->records[0]));
}

static int db_find(const struct pros_pkg_db *db, const char *id)
{
    for (uint32_t i = 0; i < db->count; ++i)
        if (pkg_str_equal(db->records[i].id, id)) return (int)i;
    return -1;
}

static int db_references(const struct pros_pkg_db *db, const char *id,
                         const uint8_t sha[32])
{
    int i = db_find(db, id);
    const struct pros_pkg_record *r;
    if (i < 0) return 0;
    r = &db->records[i];
    return (r->current.present && pkg_mem_equal(r->current.manifest_sha256, sha, 32u)) ||
           (r->previous.present && pkg_mem_equal(r->previous.manifest_sha256, sha, 32u));
}

/* Load a stored manifest and check it against the digest recorded in db. */
static int manifest_load(const struct pros_pkg_manager *m, const char *id,
                         const uint8_t sha[32], struct pros_pkg_manifest *out)
{
    struct path p;
    uint8_t digest[32];
    uint64_t len = 0;
    int r;
    path_version(&p, m, id, sha, ".manifest");
    if (p.bad) return PROS_PKG_EIO;
    r = m->fs->read(m->fs->ctx, p.s, m->ws->manifest_bytes, PROS_PKG_MANIFEST_MAX, &len);
    if (r == PROS_PKG_FS_NOENT) return PROS_PKG_ENOTFOUND;
    if (r != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    pros_sha256(m->ws->manifest_bytes, len, digest);
    if (!pkg_mem_equal(digest, sha, 32u) ||
        pkg_manifest_parse(m->ws->manifest_bytes, len, out) ||
        !pkg_str_equal(out->id, id))
        return PROS_PKG_ECORRUPT;
    return PROS_PKG_OK;
}

/* Delete one unreferenced version. Only names listed in its manifest. */
static int destroy_version(const struct pros_pkg_manager *m,
                           const struct pending_item *it)
{
    struct pros_pkg_manifest *mf = &m->ws->gc;
    struct path p;
    int rc = PROS_PKG_OK;
    int r = manifest_load(m, it->id, it->sha, mf);

    if (r == PROS_PKG_EIO) return r;
    if (r == PROS_PKG_OK) {
        for (uint32_t i = 0; i < mf->file_count; ++i) {
            path_version(&p, m, it->id, it->sha, mf->files[i].path);
            fs_remove(m, &p, &rc);
        }
        /* Directories, deepest first; "not empty" is expected and ignored. */
        for (uint32_t depth = PROS_PKG_PATH_LEN; depth > 0; --depth) {
            for (uint32_t i = 0; i < mf->file_count; ++i) {
                char dir[PROS_PKG_PATH_LEN];
                if (depth >= pkg_strlen(mf->files[i].path) ||
                    mf->files[i].path[depth] != '/')
                    continue;
                pkg_copy(dir, mf->files[i].path, depth);
                dir[depth] = 0;
                path_version(&p, m, it->id, it->sha, dir);
                fs_remove(m, &p, 0);
            }
        }
        path_version(&p, m, it->id, it->sha, "payload");
        fs_remove(m, &p, 0);
        if (rc) return rc; /* keep the manifest so a retry can finish */
        if (fs_sync(m)) return PROS_PKG_EIO;
    }
    path_version(&p, m, it->id, it->sha, ".manifest");
    fs_remove(m, &p, &rc);
    path_version(&p, m, it->id, it->sha, 0);
    fs_remove(m, &p, 0);
    return rc;
}

static int pending_save(const struct pros_pkg_manager *m, const struct pending *pd)
{
    return state_write(m, "pending", pd, sizeof(*pd));
}

static void pending_set(struct pending_item *it, const char *id, const uint8_t sha[32])
{
    pkg_copy(it->id, id, pkg_strlen(id) + 1u);
    pkg_copy(it->sha, sha, 32u);
}

static int recover_locked(const struct pros_pkg_manager *m)
{
    struct pending pd;
    struct slot_state st;
    int rc;

    rc = db_load(m, &m->ws->db, &st);
    if (rc) return rc; /* never delete anything without a trustworthy db */
    /* Both slots must agree before any old version is collected. */
    if (st.best >= 0 && !st.mirrored) {
        rc = db_save(m, &m->ws->db);
        if (rc) return rc;
    }
    pkg_zero(&pd, sizeof(pd));
    rc = state_read(m, "pending", &pd, sizeof(pd), &st);
    if (rc) return rc;
    if (!st.length) return PROS_PKG_OK;
    if (st.length != sizeof(pd)) return PROS_PKG_ECORRUPT;
    if (!pd.item[0].id[0] && !pd.item[1].id[0]) return PROS_PKG_OK;
    for (uint32_t i = 0; i < 2u; ++i) {
        const struct pending_item *it = &pd.item[i];
        if (!it->id[0]) continue;
        if (it->id[PROS_PKG_ID_LEN - 1u] || !pkg_valid_id(it->id))
            return PROS_PKG_ECORRUPT;
        if (db_references(&m->ws->db, it->id, it->sha)) continue;
        rc = destroy_version(m, it);
        if (rc) return rc;
    }
    pkg_zero(&pd, sizeof(pd));
    return pending_save(m, &pd);
}

static int begin(const struct pros_pkg_manager *m)
{
    int rc;
    if (!m || !m->fs || !m->ws || !m->root) return PROS_PKG_EINVAL;
    if (m->fs->lock(m->fs->ctx)) return PROS_PKG_EBUSY;
    rc = recover_locked(m);
    if (rc) m->fs->unlock(m->fs->ctx);
    return rc;
}

static int end(const struct pros_pkg_manager *m, int rc)
{
    m->fs->unlock(m->fs->ctx);
    return rc;
}

/*
 * Every current package in "next" must have its dependencies installed,
 * satisfied and acyclic. "incoming" describes a version not yet on disk.
 */
static int check_dependencies(const struct pros_pkg_manager *m,
                              const struct pros_pkg_db *next,
                              const struct pros_pkg_manifest *incoming)
{
    uint8_t done[PROS_PKG_MAX_INSTALLED];
    uint32_t resolved = 0, progress = 1;
    pkg_zero(done, sizeof(done));
    while (progress) {
        progress = 0;
        for (uint32_t i = 0; i < next->count; ++i) {
            const struct pros_pkg_record *r = &next->records[i];
            const struct pros_pkg_manifest *mf = incoming;
            uint32_t ok = 1;
            if (done[i]) continue;
            if (!incoming || !pkg_str_equal(incoming->id, r->id)) {
                int rc = manifest_load(m, r->id, r->current.manifest_sha256,
                                       &m->ws->other);
                if (rc) return rc == PROS_PKG_ENOTFOUND ? PROS_PKG_ECORRUPT : rc;
                mf = &m->ws->other;
            }
            for (uint32_t d = 0; ok && d < mf->dep_count; ++d) {
                int j = db_find(next, mf->deps[d].id);
                ok = j >= 0 && done[j] &&
                     pkg_version_satisfies(next->records[j].current.version,
                                           mf->deps[d].constraint);
            }
            if (ok) { done[i] = 1; ++resolved; progress = 1; }
        }
    }
    return resolved == next->count ? PROS_PKG_OK : PROS_PKG_EDEP;
}

static int write_version(const struct pros_pkg_manager *m, const uint8_t *image,
                         uint64_t length, const uint8_t sha[32])
{
    const struct pros_pkg_manifest *mf = &m->ws->incoming;
    struct pkg_member e, manifest = {{0}, 0, 0, 0};
    struct path p;
    uint64_t offset = 0;
    int rc;

    path_root(&p, m, "store");
    if (fs_mkdir(m, &p)) return PROS_PKG_EIO;
    path_version(&p, m, mf->id, sha, 0);
    if (fs_mkdir(m, &p)) return PROS_PKG_EIO;

    while ((rc = pkg_tar_next(image, length, &offset, &e)) == 1)
        if (pkg_str_equal(e.name, "manifest.json")) manifest = e;
    if (rc < 0 || !manifest.data) return PROS_PKG_EFORMAT;
    /* Manifest first: it is what lets recovery find every later file. */
    path_version(&p, m, mf->id, sha, ".manifest");
    if (fs_write(m, &p, manifest.data, manifest.size, 0) || fs_sync(m))
        return PROS_PKG_EIO;

    offset = 0;
    while ((rc = pkg_tar_next(image, length, &offset, &e)) == 1) {
        if (!pkg_mem_equal(e.name, "payload/", 8u)) continue;
        path_version(&p, m, mf->id, sha, "payload");
        if (fs_mkdir(m, &p)) return PROS_PKG_EIO;
        for (uint32_t i = 8; e.name[i]; ++i) {
            if (e.name[i] != '/') continue;
            e.name[i] = 0;
            path_version(&p, m, mf->id, sha, e.name);
            e.name[i] = '/';
            if (fs_mkdir(m, &p)) return PROS_PKG_EIO;
        }
        path_version(&p, m, mf->id, sha, e.name);
        if (fs_write(m, &p, e.data, e.size, pkg_str_equal(e.name, mf->entry_point)))
            return PROS_PKG_EIO;
    }
    return rc < 0 ? rc : fs_sync(m);
}

static int has_permission(const struct pros_pkg_manifest *mf, const char *perm)
{
    for (uint32_t i = 0; i < mf->perm_count; ++i)
        if (pkg_str_equal(mf->perms[i], perm)) return 1;
    return 0;
}

static int install_locked(const struct pros_pkg_manager *m, const uint8_t *image,
                          uint64_t length, uint32_t flags)
{
    struct pros_pkg_manifest *mf = &m->ws->incoming;
    struct pros_pkg_db *db = &m->ws->db, *next = &m->ws->next;
    struct pros_pkg_record *r;
    struct pending pd;
    uint8_t sha[32];
    int at, rc;

    rc = pkg_open_image(m, image, length, sha);
    if (rc) return rc;
    pkg_zero(&pd, sizeof(pd));
    pkg_copy(next, db, sizeof(*db));
    at = db_find(db, mf->id);
    if (at >= 0) {
        const struct pros_pkg_slot *cur = &db->records[at].current;
        int order = pkg_version_compare(mf->version, cur->version);
        if (order == 0 && pkg_mem_equal(cur->manifest_sha256, sha, 32u))
            return PROS_PKG_OK; /* already installed */
        if (order <= 0) return PROS_PKG_EDOWNGRADE;
        if (cur->key_id[0] && !pkg_str_equal(cur->key_id, mf->key_id))
            return PROS_PKG_EPUBLISHER;
        if (!(flags & PROS_PKG_ALLOW_NEW_PERMISSIONS)) {
            rc = manifest_load(m, mf->id, cur->manifest_sha256, &m->ws->other);
            if (rc) return PROS_PKG_ECORRUPT;
            for (uint32_t i = 0; i < mf->perm_count; ++i)
                if (!has_permission(&m->ws->other, mf->perms[i]))
                    return PROS_PKG_EPERMISSION;
        }
        r = &next->records[at];
        /* The oldest version falls off, unless it is the one being installed. */
        if (r->previous.present &&
            !pkg_mem_equal(r->previous.manifest_sha256, sha, 32u))
            pending_set(&pd.item[1], r->id, r->previous.manifest_sha256);
        r->previous = r->current;
    } else {
        if (next->count == PROS_PKG_MAX_INSTALLED) return PROS_PKG_ELIMIT;
        r = &next->records[next->count++];
        pkg_zero(r, sizeof(*r));
        pkg_copy(r->id, mf->id, pkg_strlen(mf->id) + 1u);
    }
    pkg_zero(&r->current, sizeof(r->current));
    pkg_copy(r->current.version, mf->version, pkg_strlen(mf->version) + 1u);
    pkg_copy(r->current.key_id, mf->key_id, pkg_strlen(mf->key_id) + 1u);
    pkg_copy(r->current.manifest_sha256, sha, 32u);
    r->current.present = 1;

    rc = check_dependencies(m, next, mf);
    if (rc) return rc;

    /* A version already referenced (kept for rollback) must not be rewritten. */
    if (db_references(db, mf->id, sha)) return db_save(m, next);

    pending_set(&pd.item[0], mf->id, sha);
    rc = pending_save(m, &pd);
    if (rc) return rc;
    rc = write_version(m, image, length, sha);
    if (!rc) rc = db_save(m, next);
    if (rc) {
        (void)recover_locked(m); /* best effort; repeated at the next call */
        return rc;
    }
    /* Committed. Failed cleanup is retried later and is not an install failure. */
    (void)recover_locked(m);
    return PROS_PKG_OK;
}

int pros_pkg_install(const struct pros_pkg_manager *m, const uint8_t *image,
                     uint64_t length, uint32_t flags)
{
    int rc;
    if (!image) return PROS_PKG_EINVAL;
    rc = begin(m);
    return rc ? rc : end(m, install_locked(m, image, length, flags));
}

int pros_pkg_inspect(const struct pros_pkg_manager *m, const uint8_t *image,
                     uint64_t length)
{
    uint8_t sha[32];
    if (!m || !m->ws || !image) return PROS_PKG_EINVAL;
    return pkg_open_image(m, image, length, sha);
}

static int remove_locked(const struct pros_pkg_manager *m, const char *id)
{
    struct pros_pkg_db *db = &m->ws->db, *next = &m->ws->next;
    struct pending pd;
    int at = db_find(db, id), rc;

    if (at < 0) return PROS_PKG_ENOTFOUND;
    pkg_copy(next, db, sizeof(*db));
    for (uint32_t i = (uint32_t)at; i + 1u < next->count; ++i)
        next->records[i] = next->records[i + 1u];
    --next->count;
    rc = check_dependencies(m, next, 0); /* fails if something needs it */
    if (rc) return rc;
    pkg_zero(&pd, sizeof(pd));
    pending_set(&pd.item[0], id, db->records[at].current.manifest_sha256);
    if (db->records[at].previous.present)
        pending_set(&pd.item[1], id, db->records[at].previous.manifest_sha256);
    rc = pending_save(m, &pd);
    if (!rc) rc = db_save(m, next);
    if (rc) return rc;
    (void)recover_locked(m);
    return PROS_PKG_OK;
}

int pros_pkg_remove(const struct pros_pkg_manager *m, const char *id)
{
    int rc;
    if (!id) return PROS_PKG_EINVAL;
    rc = begin(m);
    return rc ? rc : end(m, remove_locked(m, id));
}

static int slot_trusted(const struct pros_pkg_manager *m, const char *id,
                        const struct pros_pkg_slot *s)
{
    if (!m->policy) return 0;
    if (!s->key_id[0]) return m->policy->allow_unsigned_development != 0;
    return pkg_find_key(m->policy, s->key_id, id) != 0;
}

static int verify_slot(const struct pros_pkg_manager *m, const char *id,
                       const struct pros_pkg_slot *s)
{
    struct pros_pkg_manifest *mf = &m->ws->other;
    struct path p;
    int rc;
    if (!slot_trusted(m, id, s)) return PROS_PKG_ETRUST;
    rc = manifest_load(m, id, s->manifest_sha256, mf);
    if (rc) return rc == PROS_PKG_EIO ? rc : PROS_PKG_ECORRUPT;
    for (uint32_t i=0;i<mf->file_count;++i) {
        uint8_t digest[32]; uint64_t total=0u;
        path_version(&p,m,id,s->manifest_sha256,mf->files[i].path);
        if(p.bad) return PROS_PKG_ECORRUPT;
        if(m->fs->read_open && m->fs->read_next && m->fs->read_close) {
            struct pros_pkg_stream st; struct pros_sha256_ctx hash; int r;
            pkg_zero(&st,sizeof(st)); r=m->fs->read_open(m->fs->ctx,p.s,&st);
            if(r!=PROS_PKG_FS_OK) return PROS_PKG_ECORRUPT;
            if(st.size!=mf->files[i].size) { (void)m->fs->read_close(m->fs->ctx,&st); return PROS_PKG_ECORRUPT; }
            pros_sha256_init(&hash);
            while(total<st.size) {
                uint32_t got=0u; uint64_t remain=st.size-total;
                uint32_t cap=remain>m->ws->scratch_size?(uint32_t)m->ws->scratch_size:(uint32_t)remain;
                if(!cap || m->fs->read_next(m->fs->ctx,&st,m->ws->scratch,cap,&got)!=PROS_PKG_FS_OK ||
                   !got || got>cap || got>remain || pros_sha256_update(&hash,m->ws->scratch,got)!=0) {
                    (void)m->fs->read_close(m->fs->ctx,&st); return PROS_PKG_EIO;
                }
                total+=got; st.position=total;
            }
            { uint32_t extra=0u; r=m->fs->read_next(m->fs->ctx,&st,m->ws->scratch,1u,&extra);
              if(r!=PROS_PKG_FS_OK || extra) { (void)m->fs->read_close(m->fs->ctx,&st); return PROS_PKG_ECORRUPT; } }
            r=m->fs->read_close(m->fs->ctx,&st); if(r!=PROS_PKG_FS_OK) return PROS_PKG_EIO;
            pros_sha256_final(&hash,digest);
        } else {
            uint64_t len=0u;
            if(mf->files[i].size>m->ws->scratch_size ||
               m->fs->read(m->fs->ctx,p.s,m->ws->scratch,m->ws->scratch_size,&len)!=PROS_PKG_FS_OK ||
               len!=mf->files[i].size) return PROS_PKG_ELIMIT;
            pros_sha256(m->ws->scratch,len,digest);
        }
        if(!pkg_mem_equal(digest,mf->files[i].sha256,32u)) return PROS_PKG_ECORRUPT;
    }
    return PROS_PKG_OK;
}

static int rollback_locked(const struct pros_pkg_manager *m, const char *id)
{
    struct pros_pkg_db *db = &m->ws->db, *next = &m->ws->next;
    struct pros_pkg_slot tmp;
    int at = db_find(db, id), rc;

    if (at < 0 || !db->records[at].previous.present) return PROS_PKG_ENOTFOUND;
    rc = verify_slot(m, id, &db->records[at].previous);
    if (rc) return rc;
    pkg_copy(next, db, sizeof(*db));
    tmp = next->records[at].current;
    next->records[at].current = next->records[at].previous;
    next->records[at].previous = tmp;
    rc = check_dependencies(m, next, 0);
    return rc ? rc : db_save(m, next);
}

int pros_pkg_rollback(const struct pros_pkg_manager *m, const char *id)
{
    int rc;
    if (!id) return PROS_PKG_EINVAL;
    rc = begin(m);
    return rc ? rc : end(m, rollback_locked(m, id));
}

int pros_pkg_recover(const struct pros_pkg_manager *m)
{
    int rc = begin(m);
    return rc ? rc : end(m, PROS_PKG_OK);
}

int pros_pkg_verify(const struct pros_pkg_manager *m, const char *id)
{
    int rc, at;
    if (!id) return PROS_PKG_EINVAL;
    rc = begin(m);
    if (rc) return rc;
    at = db_find(&m->ws->db, id);
    if (at < 0) return end(m, PROS_PKG_ENOTFOUND);
    return end(m, verify_slot(m, id, &m->ws->db.records[at].current));
}

int pros_pkg_read_native_app(const struct pros_pkg_manager *m, const char *id,
                             uint8_t *image_out, uint64_t image_capacity,
                             uint64_t *image_length_out,
                             uint8_t *manifest_out, uint64_t manifest_capacity,
                             uint64_t *manifest_length_out)
{
    struct pros_pkg_manifest *mf;
    const struct pros_pkg_file *entry_file = 0, *app_manifest_file = 0;
    struct pros_pkg_slot *slot;
    struct path entry_path, manifest_path;
    uint8_t digest[32];
    uint64_t length = 0u;
    int rc, at;

    if (image_length_out) *image_length_out = 0u;
    if (manifest_length_out) *manifest_length_out = 0u;
    if (!id || !image_out || !image_length_out || !manifest_out ||
        !manifest_length_out || !image_capacity ||
        manifest_capacity < PROS_PKG_NATIVE_APP_MANIFEST_BYTES)
        return PROS_PKG_EINVAL;

    rc = begin(m);
    if (rc) return rc;
    at = db_find(&m->ws->db, id);
    if (at < 0) return end(m, PROS_PKG_ENOTFOUND);
    slot = &m->ws->db.records[at].current;
    rc = verify_slot(m, id, slot);
    if (rc) return end(m, rc);

    /* verify_slot populated ws->other and authenticated every inventoried byte. */
    mf = &m->ws->other;
    for (uint32_t i = 0; i < mf->file_count; ++i) {
        if (pkg_str_equal(mf->files[i].path, mf->entry_point))
            entry_file = &mf->files[i];
        if (pkg_str_equal(mf->files[i].path,
                          PROS_PKG_NATIVE_APP_MANIFEST_PATH))
            app_manifest_file = &mf->files[i];
    }
    if (!entry_file || !app_manifest_file ||
        app_manifest_file->size != PROS_PKG_NATIVE_APP_MANIFEST_BYTES) {
        return end(m, PROS_PKG_EFORMAT);
    }
    if (entry_file->size == 0u || entry_file->size > image_capacity)
        return end(m, PROS_PKG_ELIMIT);

    path_version(&entry_path, m, id, slot->manifest_sha256, mf->entry_point);
    path_version(&manifest_path, m, id, slot->manifest_sha256,
                 PROS_PKG_NATIVE_APP_MANIFEST_PATH);
    if (entry_path.bad || manifest_path.bad)
        return end(m, PROS_PKG_ECORRUPT);

    /*
     * Keep the filesystem transaction lock across both reads. Re-hash the
     * copied bytes as a second check; callers receive a pair from one verified
     * package generation, never two separately resolved mutable paths.
     */
    rc = m->fs->read(m->fs->ctx, entry_path.s, image_out,
                     image_capacity, &length);
    if (rc != PROS_PKG_FS_OK || length != entry_file->size) {
        pkg_zero(image_out, entry_file->size);
        return end(m, PROS_PKG_ECORRUPT);
    }
    pros_sha256(image_out, length, digest);
    if (!pkg_mem_equal(digest, entry_file->sha256, sizeof(digest))) {
        pkg_zero(image_out, length);
        return end(m, PROS_PKG_ECORRUPT);
    }

    rc = m->fs->read(m->fs->ctx, manifest_path.s, manifest_out,
                     manifest_capacity, &length);
    if (rc != PROS_PKG_FS_OK ||
        length != PROS_PKG_NATIVE_APP_MANIFEST_BYTES) {
        pkg_zero(image_out, entry_file->size);
        pkg_zero(manifest_out, PROS_PKG_NATIVE_APP_MANIFEST_BYTES);
        return end(m, PROS_PKG_ECORRUPT);
    }
    pros_sha256(manifest_out, length, digest);
    if (!pkg_mem_equal(digest, app_manifest_file->sha256, sizeof(digest))) {
        pkg_zero(image_out, entry_file->size);
        pkg_zero(manifest_out, length);
        return end(m, PROS_PKG_ECORRUPT);
    }

    *image_length_out = entry_file->size;
    *manifest_length_out = length;
    return end(m, PROS_PKG_OK);
}

int pros_pkg_resolve_entry(const struct pros_pkg_manager *m, const char *id,
                           char *out, uint64_t capacity)
{
    struct path p;
    int rc, at;
    if (!id || !out || !capacity) return PROS_PKG_EINVAL;
    out[0] = 0;
    rc = begin(m);
    if (rc) return rc;
    at = db_find(&m->ws->db, id);
    if (at < 0) return end(m, PROS_PKG_ENOTFOUND);
    rc = verify_slot(m, id, &m->ws->db.records[at].current);
    if (rc) return end(m, rc);
    path_version(&p, m, id, m->ws->db.records[at].current.manifest_sha256,
                 m->ws->other.entry_point);
    if (p.bad || (uint64_t)p.n + 1u > capacity) return end(m, PROS_PKG_ELIMIT);
    pkg_copy(out, p.s, (uint64_t)p.n + 1u);
    return end(m, PROS_PKG_OK);
}

int pros_pkg_list(const struct pros_pkg_manager *m)
{
    int rc = begin(m);
    return rc ? rc : end(m, PROS_PKG_OK);
}

const char *pros_pkg_strerror(int status)
{
    static const char *const text[] = {
        "ok", "invalid argument", "malformed package", "digest mismatch",
        "not trusted (signature, key or policy)", "dependency problem",
        "not newer than installed version", "publisher key changed",
        "new permissions need approval", "not found", "limit exceeded",
        "i/o error", "installed state is damaged", "package store is busy"
    };
    return (status <= 0 && status >= PROS_PKG_EBUSY) ? text[-status] : "unknown error";
}