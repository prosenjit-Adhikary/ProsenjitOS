/* Strict, bounded parsing of untrusted .pxapp input. */
#include "pkg_internal.h"
#include "security_file.h"
#include "security_signature.h"

void pkg_copy(void *dst, const void *src, uint64_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) *d++ = *s++;
}

void pkg_zero(void *dst, uint64_t n)
{
    uint8_t *d = dst;
    while (n--) *d++ = 0;
}

int pkg_mem_equal(const void *a, const void *b, uint64_t n)
{
    const uint8_t *x = a, *y = b;
    uint8_t diff = 0;
    while (n--) diff |= (uint8_t)(*x++ ^ *y++);
    return diff == 0;
}

uint64_t pkg_strlen(const char *s)
{
    uint64_t n = 0;
    while (s[n]) ++n;
    return n;
}

int pkg_str_equal(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

void pkg_hex(const uint8_t *in, uint32_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n; ++i) {
        out[i * 2u] = digits[in[i] >> 4];
        out[i * 2u + 1u] = digits[in[i] & 15u];
    }
    out[n * 2u] = 0;
}

static int is_lower(char c) { return c >= 'a' && c <= 'z'; }
static int is_digit(char c) { return c >= '0' && c <= '9'; }

/* ^[a-z][a-z0-9-]*(\.[a-z][a-z0-9-]*)+$ */
int pkg_valid_id(const char *s)
{
    uint32_t i = 0, parts = 0;
    for (;;) {
        if (!is_lower(s[i])) return 0;
        while (is_lower(s[i]) || is_digit(s[i]) || s[i] == '-') {
            if (++i >= PROS_PKG_ID_LEN) return 0;
        }
        ++parts;
        if (!s[i]) return parts >= 2u;
        if (s[i++] != '.' || i >= PROS_PKG_ID_LEN) return 0;
    }
}

static int parse_version(const char *s, uint32_t v[3])
{
    uint32_t i = 0;
    for (uint32_t part = 0; part < 3u; ++part) {
        uint64_t n = 0;
        uint32_t start = i;
        while (is_digit(s[i])) {
            n = n * 10u + (uint64_t)(s[i++] - '0');
            if (n > 0xffffffffu) return 0;
        }
        if (i == start || (s[start] == '0' && i - start > 1u)) return 0;
        v[part] = (uint32_t)n;
        if (part < 2u && s[i++] != '.') return 0;
    }
    return s[i] == 0 && i < PROS_PKG_VERSION_LEN;
}

int pkg_valid_version(const char *s)
{
    uint32_t v[3];
    return parse_version(s, v);
}

static const char *constraint_version(const char *c)
{
    if (c[0] == '>' && c[1] == '=') return c + 2;
    if (c[0] == '^' || c[0] == '=') return c + 1;
    return c;
}

int pkg_valid_constraint(const char *c)
{
    return pkg_str_equal(c, "*") || pkg_valid_version(constraint_version(c));
}

int pkg_version_compare(const char *a, const char *b)
{
    uint32_t x[3] = {0, 0, 0}, y[3] = {0, 0, 0};
    (void)parse_version(a, x);
    (void)parse_version(b, y);
    for (uint32_t i = 0; i < 3u; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

int pkg_version_satisfies(const char *version, const char *c)
{
    uint32_t have[3], want[3];
    const char *base = constraint_version(c);
    int order;
    if (pkg_str_equal(c, "*")) return 1;
    if (!parse_version(version, have) || !parse_version(base, want)) return 0;
    order = pkg_version_compare(version, base);
    if (c[0] == '>') return order >= 0;
    if (c[0] != '^') return order == 0;
    if (order < 0 || have[0] != want[0]) return 0;
    if (want[0]) return 1;
    if (have[1] != want[1]) return 0;
    return want[1] != 0 || have[2] == want[2];
}

/*
 * Canonical JSON only: sorted keys, no whitespace, one trailing newline.
 * Anything else (including duplicate or unknown keys) fails to match.
 */
struct cursor { const uint8_t *p, *end; };

static int take(struct cursor *c, const char *literal)
{
    const uint8_t *p = c->p;
    while (*literal) {
        if (p == c->end || *p != (uint8_t)*literal) return 0;
        ++p; ++literal;
    }
    c->p = p;
    return 1;
}

static int utf8_valid(const uint8_t *s)
{
    while (*s) {
        uint32_t cp, extra, min;
        uint8_t b = *s++;
        if (b < 0x80u) continue;
        if ((b & 0xe0u) == 0xc0u) { cp = b & 31u; extra = 1; min = 0x80u; }
        else if ((b & 0xf0u) == 0xe0u) { cp = b & 15u; extra = 2; min = 0x800u; }
        else if ((b & 0xf8u) == 0xf0u) { cp = b & 7u; extra = 3; min = 0x10000u; }
        else return 0;
        while (extra--) {
            if ((*s & 0xc0u) != 0x80u) return 0;
            cp = (cp << 6) | (*s++ & 63u);
        }
        if (cp < min || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu)) return 0;
    }
    return 1;
}

/* Reads a string of 1..cap-1 bytes. Only \" and \\ escapes are accepted. */
static int string(struct cursor *c, char *out, uint32_t cap)
{
    uint32_t n = 0;
    if (!take(c, "\"")) return 0;
    while (c->p < c->end && *c->p != '"') {
        uint8_t b = *c->p++;
        if (b < 0x20u) return 0;
        if (b == '\\') {
            if (c->p == c->end || (*c->p != '"' && *c->p != '\\')) return 0;
            b = *c->p++;
        }
        if (n + 1u >= cap) return 0;
        out[n++] = (char)b;
    }
    out[n] = 0;
    return n != 0 && take(c, "\"") && utf8_valid((const uint8_t *)out);
}

/* Relative path under payload/, no hidden or dot components. */
static int valid_payload_path(const char *s)
{
    static const char prefix[] = "payload/";
    uint32_t i = 0, start;
    for (; prefix[i]; ++i)
        if (s[i] != prefix[i]) return 0;
    start = i;
    for (;; ++i) {
        char ch = s[i];
        if (ch == '/' || ch == 0) {
            if (i == start || i - start > 128u) return 0;
            if (!ch) return 1;
            start = i + 1u;
        } else if (!(is_lower(ch) || is_digit(ch) || (ch >= 'A' && ch <= 'Z') ||
                     ch == '_' || ch == '-' || (ch == '.' && i != start))) {
            return 0;
        }
    }
}

static int valid_permission(const char *s)
{
    if (!is_lower(*s)) return 0;
    for (; *s; ++s)
        if (!is_lower(*s) && !is_digit(*s) && *s != '.' && *s != '-') return 0;
    return 1;
}

static int hex_digest(const char *s, uint8_t out[32])
{
    for (uint32_t i = 0; i < 64u; ++i) {
        uint8_t v;
        if (is_digit(s[i])) v = (uint8_t)(s[i] - '0');
        else if (s[i] >= 'a' && s[i] <= 'f') v = (uint8_t)(s[i] - 'a' + 10);
        else return 0;
        out[i / 2u] = (i & 1u) ? (uint8_t)(out[i / 2u] | v) : (uint8_t)(v << 4);
    }
    return s[64] == 0;
}

/* a/b conflicts with a: one name cannot be both a file and a directory. */
static int paths_conflict(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return (!*a && (!*b || *b == '/')) || (!*b && *a == '/');
}

static int parse_dependencies(struct cursor *c, struct pros_pkg_manifest *m)
{
    if (!take(c, "[")) return 0;
    if (take(c, "]")) return 1;
    do {
        struct pros_pkg_dep *d;
        if (m->dep_count == PROS_PKG_MAX_DEPS) return 0;
        d = &m->deps[m->dep_count];
        if (!take(c, "{\"id\":") || !string(c, d->id, sizeof(d->id)) ||
            !take(c, ",\"version\":") ||
            !string(c, d->constraint, sizeof(d->constraint)) || !take(c, "}") ||
            !pkg_valid_id(d->id) || !pkg_valid_constraint(d->constraint))
            return 0;
        for (uint32_t i = 0; i < m->dep_count; ++i)
            if (pkg_str_equal(m->deps[i].id, d->id)) return 0;
        ++m->dep_count;
    } while (take(c, ","));
    return take(c, "]");
}

static int parse_files(struct cursor *c, struct pros_pkg_manifest *m)
{
    if (!take(c, "[")) return 0;
    do {
        struct pros_pkg_file *f;
        char hex[65];
        uint64_t size = 0;
        uint32_t digits = 0;
        uint8_t first;
        if (m->file_count == PROS_PKG_MAX_FILES) return 0;
        f = &m->files[m->file_count];
        if (!take(c, "{\"path\":") || !string(c, f->path, sizeof(f->path)) ||
            !take(c, ",\"sha256\":") || !string(c, hex, sizeof(hex)) ||
            !take(c, ",\"size\":") || c->p == c->end)
            return 0;
        first = *c->p;
        while (c->p < c->end && is_digit((char)*c->p)) {
            if (++digits > 10u) return 0;
            size = size * 10u + (uint64_t)(*c->p++ - '0');
        }
        if (!digits || (first == '0' && digits > 1u) || !take(c, "}") ||
            !valid_payload_path(f->path) || !hex_digest(hex, f->sha256))
            return 0;
        f->size = size;
        for (uint32_t i = 0; i < m->file_count; ++i)
            if (paths_conflict(m->files[i].path, f->path)) return 0;
        ++m->file_count;
    } while (take(c, ","));
    return take(c, "]");
}

static int parse_permissions(struct cursor *c, struct pros_pkg_manifest *m)
{
    if (!take(c, "[")) return 0;
    if (take(c, "]")) return 1;
    do {
        char *p;
        if (m->perm_count == PROS_PKG_MAX_PERMS) return 0;
        p = m->perms[m->perm_count];
        if (!string(c, p, sizeof(m->perms[0])) || !valid_permission(p)) return 0;
        for (uint32_t i = 0; i < m->perm_count; ++i)
            if (pkg_str_equal(m->perms[i], p)) return 0;
        ++m->perm_count;
    } while (take(c, ","));
    return take(c, "]");
}

int pkg_manifest_parse(const uint8_t *data, uint64_t length,
                       struct pros_pkg_manifest *m)
{
    struct cursor c = { data, data + length };
    uint32_t entry_found = 0;
    pkg_zero(m, sizeof(*m));
    if (!take(&c, "{\"abi\":\"prosenjitos-native-1\",\"architecture\":\"x86_64\","
                  "\"dependencies\":") ||
        !parse_dependencies(&c, m) ||
        !take(&c, ",\"entry_point\":") ||
        !string(&c, m->entry_point, sizeof(m->entry_point)) ||
        !take(&c, ",\"files\":") || !parse_files(&c, m) ||
        !take(&c, ",\"format\":\"prosenjitos-pxapp\",\"format_version\":1,\"id\":") ||
        !string(&c, m->id, sizeof(m->id)) ||
        !take(&c, ",\"name\":") || !string(&c, m->name, sizeof(m->name)) ||
        !take(&c, ",\"permissions\":") || !parse_permissions(&c, m) ||
        !take(&c, ",\"publisher\":") ||
        !string(&c, m->publisher, sizeof(m->publisher)) ||
        !take(&c, ",\"signature_algorithm\":\"ed25519\",\"signing_key_id\":"))
        return PROS_PKG_EFORMAT;
    if (!take(&c, "null")) {
        uint32_t i = 0;
        if (!string(&c, m->key_id, sizeof(m->key_id))) return PROS_PKG_EFORMAT;
        while (is_digit(m->key_id[i]) || (m->key_id[i] >= 'a' && m->key_id[i] <= 'f')) ++i;
        if (i != 32u || m->key_id[i]) return PROS_PKG_EFORMAT;
    }
    if (!take(&c, ",\"version\":") ||
        !string(&c, m->version, sizeof(m->version)) || !take(&c, "}\n") ||
        c.p != c.end || !pkg_valid_id(m->id) || !pkg_valid_version(m->version))
        return PROS_PKG_EFORMAT;
    for (uint32_t i = 0; i < m->dep_count; ++i)
        if (pkg_str_equal(m->deps[i].id, m->id)) return PROS_PKG_EFORMAT;
    for (uint32_t i = 0; i < m->file_count; ++i)
        if (pkg_str_equal(m->files[i].path, m->entry_point)) entry_found = 1;
    if (!entry_found || !pkg_mem_equal(m->entry_point, "payload/bin/", 12u))
        return PROS_PKG_EFORMAT;
    return PROS_PKG_OK;
}

static int octal(const uint8_t *p, uint32_t width, uint64_t *out)
{
    uint64_t v = 0;
    uint32_t i = 0, digits = 0;
    for (; i < width && p[i] >= '0' && p[i] <= '7'; ++i, ++digits)
        v = v * 8u + (uint64_t)(p[i] - '0');
    for (; i < width; ++i)
        if (p[i] != 0 && p[i] != ' ') return 0;
    *out = v;
    return digits != 0;
}

static int all_zero(const uint8_t *p, uint64_t n)
{
    while (n--)
        if (*p++) return 0;
    return 1;
}

int pkg_tar_next(const uint8_t *image, uint64_t length, uint64_t *offset,
                 struct pkg_member *out)
{
    const uint8_t *h;
    uint64_t size, mode, checksum, sum = 0, padded;
    uint32_t n = 0;

    if (*offset > length || length - *offset < 512u) return PROS_PKG_EFORMAT;
    h = image + *offset;
    if (all_zero(h, 512u)) {
        /* End marker: two zero blocks, then only zero padding. */
        if (length - *offset < 1024u || !all_zero(h, length - *offset))
            return PROS_PKG_EFORMAT;
        return 0;
    }
    for (uint32_t i = 0; i < 512u; ++i)
        sum += (i >= 148u && i < 156u) ? (uint8_t)' ' : h[i];
    if (!pkg_mem_equal(h + 257, "ustar\000" "00", 8u) ||
        !octal(h + 148, 8u, &checksum) || checksum != sum ||
        (h[156] != '0' && h[156] != 0) || /* regular files only */
        !octal(h + 100, 8u, &mode) || (mode & 07022u) ||
        !octal(h + 124, 12u, &size) || h[157] != 0)
        return PROS_PKG_EFORMAT;

    for (uint32_t i = 0; i < 155u && h[345 + i]; ++i) {
        if (n + 2u >= sizeof(out->name)) return PROS_PKG_EFORMAT;
        out->name[n++] = (char)h[345 + i];
    }
    if (n) out->name[n++] = '/';
    for (uint32_t i = 0; i < 100u && h[i]; ++i) {
        if (n + 1u >= sizeof(out->name)) return PROS_PKG_EFORMAT;
        out->name[n++] = (char)h[i];
    }
    out->name[n] = 0;

    if (size > length - *offset - 512u) return PROS_PKG_EFORMAT;
    padded = (size + 511u) & ~511ull;
    if (padded > length - *offset - 512u) return PROS_PKG_EFORMAT;
    out->data = h + 512;
    out->size = size;
    out->mode = (uint32_t)mode;
    *offset += 512u + padded;
    return 1;
}

void pros_pkg_key_id(const uint8_t public_key[32], char out[PROS_PKG_KEYID_LEN])
{
    uint8_t digest[32];
    pros_sha256(public_key, 32u, digest);
    pkg_hex(digest, 16u, out);
}

const struct pros_pkg_key *pkg_find_key(const struct pros_pkg_policy *policy,
                                        const char *key_id, const char *id)
{
    const struct pros_pkg_key *found = 0;
    for (uint32_t i = 0; policy && i < policy->key_count; ++i) {
        const struct pros_pkg_key *k = &policy->keys[i];
        char have[PROS_PKG_KEYID_LEN];
        uint64_t n;
        pros_pkg_key_id(k->public_key, have);
        if (!pkg_str_equal(have, key_id)) continue;
        if (k->revoked) return 0; /* revocation wins over any other entry */
        if (!k->id_prefix) continue;
        n = pkg_strlen(k->id_prefix);
        if (!n || n > pkg_strlen(id) || !pkg_mem_equal(id, k->id_prefix, n)) continue;
        if (k->id_prefix[n - 1u] != '.' && id[n] != 0) continue;
        found = k;
    }
    return found;
}

static int elf_ok(const uint8_t *d, uint64_t n)
{
    static const uint8_t magic[7] = { 0x7f, 'E', 'L', 'F', 2, 1, 1 };
    return n >= 64u && pkg_mem_equal(d, magic, 7u) && d[16] == 2 && d[17] == 0 &&
           d[18] == 62 && d[19] == 0;
}

int pkg_open_image(const struct pros_pkg_manager *m, const uint8_t *image,
                   uint64_t length, uint8_t manifest_sha256[32])
{
    struct pros_pkg_manifest *mf;
    struct pkg_member e, manifest = {{0}, 0, 0, 0}, sum = manifest, sig = manifest;
    uint8_t seen[PROS_PKG_MAX_FILES];
    uint64_t offset = 0;
    char hex[65];
    uint32_t matched = 0;
    int rc;

    if (!m || !m->ws || !image || !manifest_sha256) return PROS_PKG_EINVAL;
    if (!length || length > PROS_PKG_MAX_IMAGE_SIZE) return PROS_PKG_ELIMIT;
    mf = &m->ws->incoming;
    if (m->policy &&
        (m->policy->key_count > PROS_PKG_MAX_TRUST_KEYS ||
         (m->policy->key_count && !m->policy->keys))) return PROS_PKG_EINVAL;

    while ((rc = pkg_tar_next(image, length, &offset, &e)) == 1) {
        struct pkg_member *slot = 0;
        if (pkg_str_equal(e.name, "manifest.json")) slot = &manifest;
        else if (pkg_str_equal(e.name, "META/manifest.sha256")) slot = &sum;
        else if (pkg_str_equal(e.name, "META/manifest.ed25519")) slot = &sig;
        if (slot) {
            if (slot->data) return PROS_PKG_EFORMAT;
            *slot = e;
        }
    }
    if (rc < 0) return rc;
    if (!manifest.data || !sum.data || manifest.size > PROS_PKG_MANIFEST_MAX)
        return PROS_PKG_EFORMAT;

    pros_sha256(manifest.data, manifest.size, manifest_sha256);
    pkg_hex(manifest_sha256, 32u, hex);
    if (sum.size != 65u || !pkg_mem_equal(sum.data, hex, 64u) || sum.data[64] != '\n')
        return PROS_PKG_EDIGEST;

    /* Parsed first only to learn the key id; nothing is used before the check. */
    rc = pkg_manifest_parse(manifest.data, manifest.size, mf);
    if (rc) return rc;
    if (sig.data) {
        const struct pros_pkg_key *key = pkg_find_key(m->policy, mf->key_id, mf->id);
        enum pros_signature_result result = PROS_SIGNATURE_RESULT_INVALID;
        if (!key || sig.size != 64u) return PROS_PKG_ETRUST;
        if (pros_security_signature_verify(PROS_SIGNATURE_ALGORITHM_ED25519,
                manifest.data, manifest.size, sig.data, sig.size,
                key->public_key, 32u, &result) != 0 ||
            result != PROS_SIGNATURE_RESULT_VALID)
            return PROS_PKG_ETRUST;
    } else if (mf->key_id[0] || !m->policy || !m->policy->allow_unsigned_development) {
        return PROS_PKG_ETRUST;
    }
    pkg_zero(seen, sizeof(seen));
    offset = 0;
    while ((rc = pkg_tar_next(image, length, &offset, &e)) == 1) {
        uint32_t i = 0;
        uint8_t digest[32];
        if (pkg_str_equal(e.name, "manifest.json") ||
            pkg_str_equal(e.name, "META/manifest.sha256") ||
            pkg_str_equal(e.name, "META/manifest.ed25519"))
            continue;
        while (i < mf->file_count && !pkg_str_equal(mf->files[i].path, e.name)) ++i;
        if (i == mf->file_count || seen[i]) return PROS_PKG_EFORMAT;
        if (e.size != mf->files[i].size) return PROS_PKG_EDIGEST;
        pros_sha256(e.data, e.size, digest);
        if (!pkg_mem_equal(digest, mf->files[i].sha256, 32u)) return PROS_PKG_EDIGEST;
        if (pkg_str_equal(e.name, mf->entry_point) &&
            (!(e.mode & 0111u) || !elf_ok(e.data, e.size)))
            return PROS_PKG_EFORMAT;
        seen[i] = 1;
        ++matched;
    }
    if (rc < 0) return rc;
    return matched == mf->file_count ? PROS_PKG_OK : PROS_PKG_EFORMAT;
}
