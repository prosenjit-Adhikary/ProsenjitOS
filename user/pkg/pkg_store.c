/*
 * Transactional package store.
 *
 *   <root>/db                      installed state; replaced only by rename
 *   <root>/pending                 directories that may need collection
 *   <root>/store/<id>@<digest>/    immutable contents of one version
 *
 * Commit point of every operation is the rename of db.tmp to db. A directory
 * named in "pending" is deleted if and only if db does not reference it, so
 * the same code completes a successful update and discards a failed one.
 */
#include "pkg_internal.h"
#include "security_file.h"
#include "security_signature.h"

#define DB_HEADER 16u
static const char DB_MAGIC[8] = { 'P', 'X', 'D', 'B', '0', '0', '0', '1' };

struct pending_item { char id[PROS_PKG_ID_LEN]; uint8_t sha[32]; };
struct pending {
    char magic[8];
    uint32_t version;
    uint32_t reserved;
    struct pending_item item[2];
    uint8_t checksum[32];
};
static const char PENDING_MAGIC[8] = { 'P', 'X', 'P', 'N', 'D', '0', '0', '1' };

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
    uint64_t root_len = pkg_strlen(m->root);
    path_add(p, m->root);
    if (root_len && m->root[root_len - 1u] != '/') path_add(p, "/");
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

/* Write <name>.tmp, make it durable, then atomically rename over <name>. */
static int atomic_write(const struct pros_pkg_manager *m, const struct path *final,
                        const uint8_t *data, uint64_t len)
{
    struct path tmp = *final;
    path_add(&tmp, ".tmp");
    if (final->bad || fs_write(m, &tmp, data, len, 0) || fs_sync(m) ||
        m->fs->rename(m->fs->ctx, tmp.s, final->s) != PROS_PKG_FS_OK)
        return PROS_PKG_EIO;
    return fs_sync(m);
}

static int slot_valid(const struct pros_pkg_slot *s)
{
    if (s->present == 0) return 1;
    return s->present == 1 && s->version[PROS_PKG_VERSION_LEN - 1u] == 0 &&
           s->key_id[PROS_PKG_KEYID_LEN - 1u] == 0 && pkg_valid_version(s->version);
}

/* The digest detects corruption; protecting <root> is the OS's job. */
static int db_load(const struct pros_pkg_manager *m, struct pros_pkg_db *db)
{
    struct path p;
    uint8_t *raw = m->ws->db_bytes, digest[32];
    uint64_t len = 0, body;
    uint32_t count = 0;
    int r;

    pkg_zero(db, sizeof(*db));
    path_root(&p, m, "db");
    r = m->fs->read(m->fs->ctx, p.s, raw, sizeof(m->ws->db_bytes), &len);
    if (r == PROS_PKG_FS_NOENT) return PROS_PKG_OK;
    if (r != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    if (len > sizeof(m->ws->db_bytes) ||
        len < DB_HEADER + 32u || !pkg_mem_equal(raw, DB_MAGIC, 8u))
        return PROS_PKG_ECORRUPT;
    pkg_copy(&count, raw + 8, 4u);
    body = (uint64_t)count * sizeof(struct pros_pkg_record);
    if (count > PROS_PKG_MAX_INSTALLED || len != DB_HEADER + body + 32u)
        return PROS_PKG_ECORRUPT;
    pros_sha256(raw, DB_HEADER + body, digest);
    if (!pkg_mem_equal(digest, raw + DB_HEADER + body, 32u)) return PROS_PKG_ECORRUPT;
    db->count = count;
    pkg_copy(db->records, raw + DB_HEADER, body);
    for (uint32_t i = 0; i < count; ++i) {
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
    struct path p;
    uint8_t *raw = m->ws->db_bytes;
    uint64_t body = (uint64_t)db->count * sizeof(struct pros_pkg_record);
    pkg_zero(raw, DB_HEADER);
    pkg_copy(raw, DB_MAGIC, 8u);
    pkg_copy(raw + 8, &db->count, 4u);
    pkg_copy(raw + DB_HEADER, db->records, body);
    pros_sha256(raw, DB_HEADER + body, raw + DB_HEADER + body);
    path_root(&p, m, "db");
    return atomic_write(m, &p, raw, DB_HEADER + body + 32u);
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
    m->ws->manifest_length = 0;
    path_version(&p, m, id, sha, ".manifest");
    if (p.bad) return PROS_PKG_EIO;
    r = m->fs->read(m->fs->ctx, p.s, m->ws->manifest_bytes, PROS_PKG_MANIFEST_MAX, &len);
    if (r == PROS_PKG_FS_NOENT) return PROS_PKG_ENOTFOUND;
    if (r != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    if (len > PROS_PKG_MANIFEST_MAX) return PROS_PKG_ECORRUPT;
    pros_sha256(m->ws->manifest_bytes, len, digest);
    if (!pkg_mem_equal(digest, sha, 32u) ||
        pkg_manifest_parse(m->ws->manifest_bytes, len, out) ||
        !pkg_str_equal(out->id, id))
        return PROS_PKG_ECORRUPT;
    m->ws->manifest_length = len;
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

    /*
     * Without a valid manifest, the store cannot know which payload paths are
     * owned by this version. Never erase the manifest and pretend cleanup
     * succeeded: retain the journal and require a repair/retry.
     */
    if (r != PROS_PKG_OK && r != PROS_PKG_ENOTFOUND) return r;
    if (r == PROS_PKG_OK) {
        for (uint32_t i = 0; i < mf->file_count; ++i) {
            path_version(&p, m, it->id, it->sha, mf->files[i].path);
            fs_remove(m, &p, &rc);
        }
        /* The archive only creates directories that are parents of files. */
        for (uint32_t depth = PROS_PKG_PATH_LEN; depth > 0; --depth) {
            for (uint32_t i = 0; i < mf->file_count; ++i) {
                char dir[PROS_PKG_PATH_LEN];
                if (depth >= pkg_strlen(mf->files[i].path) ||
                    mf->files[i].path[depth] != '/')
                    continue;
                pkg_copy(dir, mf->files[i].path, depth);
                dir[depth] = 0;
                path_version(&p, m, it->id, it->sha, dir);
                fs_remove(m, &p, &rc);
            }
        }
        path_version(&p, m, it->id, it->sha, "payload");
        fs_remove(m, &p, &rc);
        if (rc) return rc;
        if (fs_sync(m)) return PROS_PKG_EIO;

        path_version(&p, m, it->id, it->sha, ".signature.tmp");
        fs_remove(m, &p, &rc);
        path_version(&p, m, it->id, it->sha, ".signature");
        fs_remove(m, &p, &rc);
        path_version(&p, m, it->id, it->sha, ".manifest.tmp");
        fs_remove(m, &p, &rc);
        path_version(&p, m, it->id, it->sha, ".manifest");
        fs_remove(m, &p, &rc);
    } else {
        /* Manifest is published before signature or payload writes. */
        path_version(&p, m, it->id, it->sha, ".manifest.tmp");
        fs_remove(m, &p, &rc);
    }
    if (rc) return rc;
    path_version(&p, m, it->id, it->sha, 0);
    fs_remove(m, &p, &rc); /* non-empty means unknown files remain: fail closed */
    if (rc) return rc;
    return fs_sync(m);
}

static int pending_save(const struct pros_pkg_manager *m, const struct pending *pd)
{
    struct pending sealed;
    struct path p;
    pkg_copy(&sealed, pd, sizeof(sealed));
    pkg_copy(sealed.magic, PENDING_MAGIC, sizeof(sealed.magic));
    sealed.version = 1u;
    sealed.reserved = 0;
    pkg_zero(sealed.checksum, sizeof(sealed.checksum));
    pros_sha256((const uint8_t *)&sealed,
                sizeof(sealed) - sizeof(sealed.checksum), sealed.checksum);
    path_root(&p, m, "pending");
    return atomic_write(m, &p, (const uint8_t *)&sealed, sizeof(sealed));
}

static void pending_set(struct pending_item *it, const char *id, const uint8_t sha[32])
{
    pkg_copy(it->id, id, pkg_strlen(id) + 1u);
    pkg_copy(it->sha, sha, 32u);
}

static int recover_locked(const struct pros_pkg_manager *m)
{
    struct pending pd;
    struct path p;
    uint64_t len = 0;
    int r, rc;

    rc = db_load(m, &m->ws->db);
    if (rc) return rc; /* never delete anything without a trustworthy db */
    path_root(&p, m, "pending");
    r = m->fs->read(m->fs->ctx, p.s, (uint8_t *)&pd, sizeof(pd), &len);
    if (r == PROS_PKG_FS_NOENT) return PROS_PKG_OK;
    if (r != PROS_PKG_FS_OK) return PROS_PKG_EIO;
    if (len != sizeof(pd) ||
        !pkg_mem_equal(pd.magic, PENDING_MAGIC, sizeof(pd.magic)) ||
        pd.version != 1u || pd.reserved != 0u) return PROS_PKG_ECORRUPT;
    {
        uint8_t digest[32];
        pros_sha256((const uint8_t *)&pd,
                    sizeof(pd) - sizeof(pd.checksum), digest);
        if (!pkg_mem_equal(digest, pd.checksum, sizeof(digest)))
            return PROS_PKG_ECORRUPT;
    }
    for (uint32_t i = 0; i < 2u; ++i) {
        const struct pending_item *it = &pd.item[i];
        if (!it->id[0]) continue;
        if (it->id[PROS_PKG_ID_LEN - 1u] || !pkg_valid_id(it->id))
            return PROS_PKG_ECORRUPT;
        if (db_references(&m->ws->db, it->id, it->sha)) continue;
        rc = destroy_version(m, it);
        if (rc) return rc;
    }
    fs_remove(m, &p, &rc);
    return rc ? rc : fs_sync(m);
}

static int manager_valid(const struct pros_pkg_manager *m)
{
    uint64_t root_len;
    if (!m || !m->fs || !m->ws || !m->root || !m->root[0]) return 0;
    if (!m->fs->read || !m->fs->write || !m->fs->rename || !m->fs->mkdir ||
        !m->fs->remove || !m->fs->sync || !m->fs->lock || !m->fs->unlock)
        return 0;
    root_len = pkg_strlen(m->root);
    if (root_len > PROS_PKG_FSPATH_LEN - 409u) return 0;
    if (m->policy &&
        (m->policy->key_count > PROS_PKG_MAX_TRUST_KEYS ||
         (m->policy->key_count && !m->policy->keys))) return 0;
    return 1;
}

static int begin(const struct pros_pkg_manager *m)
{
    int rc;
    if (!manager_valid(m)) return PROS_PKG_EINVAL;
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
    struct pkg_member e, manifest = {{0}, 0, 0, 0}, signature = {{0}, 0, 0, 0};
    struct path p;
    uint64_t offset = 0;
    int rc;

    path_root(&p, m, "store");
    if (fs_mkdir(m, &p)) return PROS_PKG_EIO;
    path_version(&p, m, mf->id, sha, 0);
    if (fs_mkdir(m, &p)) return PROS_PKG_EIO;

    while ((rc = pkg_tar_next(image, length, &offset, &e)) == 1) {
        if (pkg_str_equal(e.name, "manifest.json")) manifest = e;
        else if (pkg_str_equal(e.name, "META/manifest.ed25519")) signature = e;
    }
    if (rc < 0 || !manifest.data || (!!mf->key_id[0] != !!signature.data))
        return PROS_PKG_EFORMAT;
    /* Manifest first: it is what lets recovery find every later file. */
    path_version(&p, m, mf->id, sha, ".manifest");
    if (atomic_write(m, &p, manifest.data, manifest.size)) return PROS_PKG_EIO;
    if (signature.data) {
        path_version(&p, m, mf->id, sha, ".signature");
        if (atomic_write(m, &p, signature.data, signature.size)) return PROS_PKG_EIO;
    }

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
    if (!m->ws->scratch) return PROS_PKG_ELIMIT;
    for (uint32_t i = 0; i < mf->file_count; ++i)
        if (mf->files[i].size > m->ws->scratch_size) return PROS_PKG_ELIMIT;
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
    if (!image || (flags & ~PROS_PKG_ALLOW_NEW_PERMISSIONS))
        return PROS_PKG_EINVAL;
    rc = begin(m);
    return rc ? rc : end(m, install_locked(m, image, length, flags));
}

int pros_pkg_inspect(const struct pros_pkg_manager *m, const uint8_t *image,
                     uint64_t length)
{
    uint8_t sha[32];
    int rc;
    if (!image || !manager_valid(m)) return PROS_PKG_EINVAL;
    if (m->fs->lock(m->fs->ctx)) return PROS_PKG_EBUSY;
    rc = pkg_open_image(m, image, length, sha);
    m->fs->unlock(m->fs->ctx);
    return rc;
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
    if (!id || !pkg_valid_id(id)) return PROS_PKG_EINVAL;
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
    if (!pkg_str_equal(mf->version, s->version) ||
        !pkg_str_equal(mf->key_id, s->key_id))
        return PROS_PKG_ECORRUPT;

    /* Re-check publisher authenticity on every verify/launch resolution. */
    path_version(&p, m, id, s->manifest_sha256, ".signature");
    if (s->key_id[0]) {
        uint8_t signature[64];
        uint64_t sig_len = 0;
        const struct pros_pkg_key *key = pkg_find_key(m->policy, s->key_id, id);
        enum pros_signature_result result = PROS_SIGNATURE_RESULT_INVALID;
        if (!key) return PROS_PKG_ETRUST;
        if (p.bad) return PROS_PKG_ELIMIT;
        rc = m->fs->read(m->fs->ctx, p.s, signature, sizeof(signature), &sig_len);
        if (rc == PROS_PKG_FS_NOENT) return PROS_PKG_ECORRUPT;
        if (rc != PROS_PKG_FS_OK) return PROS_PKG_EIO;
        if (sig_len != sizeof(signature)) return PROS_PKG_ECORRUPT;
        if (pros_security_signature_verify(PROS_SIGNATURE_ALGORITHM_ED25519,
                m->ws->manifest_bytes, m->ws->manifest_length,
                signature, sig_len, key->public_key, sizeof(key->public_key),
                &result) != 0 || result != PROS_SIGNATURE_RESULT_VALID)
            return PROS_PKG_ETRUST;
    } else {
        uint8_t unexpected[64];
        uint64_t sig_len = 0;
        if (p.bad) return PROS_PKG_ELIMIT;
        rc = m->fs->read(m->fs->ctx, p.s, unexpected, sizeof(unexpected), &sig_len);
        if (rc != PROS_PKG_FS_NOENT) return rc == PROS_PKG_FS_OK ?
            PROS_PKG_ECORRUPT : PROS_PKG_EIO;
    }

    if (!m->ws->scratch) return PROS_PKG_ELIMIT;
    for (uint32_t i = 0; i < mf->file_count; ++i) {
        uint8_t digest[32];
        uint64_t len = 0;
        if (mf->files[i].size > m->ws->scratch_size) return PROS_PKG_ELIMIT;
        path_version(&p, m, id, s->manifest_sha256, mf->files[i].path);
        if (p.bad) return PROS_PKG_ELIMIT;
        rc = m->fs->read(m->fs->ctx, p.s, m->ws->scratch,
                         m->ws->scratch_size, &len);
        if (rc == PROS_PKG_FS_NOENT) return PROS_PKG_ECORRUPT;
        if (rc != PROS_PKG_FS_OK) return PROS_PKG_EIO;
        if (len != mf->files[i].size) return PROS_PKG_ECORRUPT;
        pros_sha256(m->ws->scratch, len, digest);
        if (!pkg_mem_equal(digest, mf->files[i].sha256, 32u)) return PROS_PKG_ECORRUPT;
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
    if (!id || !pkg_valid_id(id)) return PROS_PKG_EINVAL;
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
    if (!id || !pkg_valid_id(id)) return PROS_PKG_EINVAL;
    rc = begin(m);
    if (rc) return rc;
    at = db_find(&m->ws->db, id);
    if (at < 0) return end(m, PROS_PKG_ENOTFOUND);
    return end(m, verify_slot(m, id, &m->ws->db.records[at].current));
}

int pros_pkg_resolve_entry(const struct pros_pkg_manager *m, const char *id,
                           char *out, uint64_t capacity)
{
    struct path p;
    int rc, at;
    if (!id || !pkg_valid_id(id) || !out || !capacity) return PROS_PKG_EINVAL;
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
