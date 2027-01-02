#include "pkg_stream.h"
#include "security_file.h"

static int zero_bytes(const uint8_t *p, uint32_t n)
{
    uint8_t v = 0;
    for (uint32_t i = 0; i < n; ++i) v |= p[i];
    return v == 0;
}

int pros_pkg_source_read_exact(const struct pros_pkg_source *s,
                               uint64_t off, uint8_t *buf, uint64_t len)
{
    uint64_t done = 0;
    if (!s || !s->read_at || (!buf && len) || off > s->length ||
        len > s->length - off) return -1;
    while (done < len) {
        uint64_t remain = len - done;
        uint32_t ask = remain > 65536u ? 65536u : (uint32_t)remain;
        uint32_t got = 0;
        if (s->read_at(s->ctx, off + done, buf + done, ask, &got) != 0 ||
            !got || got > ask) return -2;
        done += got;
    }
    return 0;
}

static int parse_octal(const uint8_t *p, uint32_t n, uint64_t *out)
{
    uint64_t v = 0;
    uint32_t i = 0, digits = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; ++i) {
        if (v > (UINT64_MAX - 7u) / 8u) return 0;
        v = v * 8u + (uint64_t)(p[i] - '0');
        ++digits;
    }
    for (; i < n; ++i) if (p[i] != 0 && p[i] != ' ') return 0;
    if (!digits) return 0;
    *out = v;
    return 1;
}

int pros_pkg_tar_next_stream(const struct pros_pkg_source *s,
                             uint64_t *off,
                             struct pros_pkg_tar_member *m,
                             uint8_t h[512])
{
    uint64_t size, mode, checksum, sum = 0, padded, remain, padding;
    uint32_t n = 0;
    if (!s || !off || !m || !h || *off > s->length ||
        s->length - *off < 512u) return -1;
    if (pros_pkg_source_read_exact(s, *off, h, 512u) != 0) return -2;
    if (zero_bytes(h, 512u)) {
        uint8_t block[512];
        if (s->length - *off < 1024u ||
            pros_pkg_source_read_exact(s, *off + 512u, block, 512u) != 0 ||
            !zero_bytes(block, 512u)) return -1;
        *off += 1024u;
        while (*off < s->length) {
            uint32_t take = s->length - *off > 512u ? 512u :
                            (uint32_t)(s->length - *off);
            if (pros_pkg_source_read_exact(s, *off, block, take) != 0 ||
                !zero_bytes(block, take)) return -1;
            *off += take;
        }
        return 0;
    }
    for (uint32_t i = 0; i < 512u; ++i)
        sum += (i >= 148u && i < 156u) ? (uint8_t)' ' : h[i];
    if (h[257] != 'u' || h[258] != 's' || h[259] != 't' ||
        h[260] != 'a' || h[261] != 'r' || h[262] != 0 ||
        h[263] != '0' || h[264] != '0' ||
        !parse_octal(h + 148, 8u, &checksum) || checksum != sum ||
        (h[156] != '0' && h[156] != 0) ||
        !parse_octal(h + 100, 8u, &mode) || (mode & 07022u) ||
        !parse_octal(h + 124, 12u, &size) || h[157] != 0)
        return -1;
    for (uint32_t i = 0; i < 155u && h[345u + i]; ++i) {
        if (n + 2u >= sizeof(m->name)) return -1;
        m->name[n++] = (char)h[345u + i];
    }
    if (n) m->name[n++] = '/';
    for (uint32_t i = 0; i < 100u && h[i]; ++i) {
        if (n + 1u >= sizeof(m->name)) return -1;
        m->name[n++] = (char)h[i];
    }
    if (!n) return -1;
    m->name[n] = 0;
    if (size > UINT64_MAX - 511u) return -1;
    padded = (size + 511u) & ~511ull;
    remain = s->length - *off - 512u;
    if (padded > remain || *off > UINT64_MAX - 512u - padded) return -1;
    m->data_offset = *off + 512u;
    m->size = size;
    m->mode = (uint32_t)mode;
    padding = padded - size;
    if (padding) {
        uint8_t pad[512];
        if (pros_pkg_source_read_exact(s, m->data_offset + size, pad, padding) != 0 ||
            !zero_bytes(pad, (uint32_t)padding)) return -1;
    }
    *off += 512u + padded;
    return 1;
}

int pros_pkg_source_hash_member(const struct pros_pkg_source *s,
                                uint64_t off, uint64_t len,
                                uint8_t *scratch, uint32_t cap,
                                uint8_t digest[32])
{
    struct pros_sha256_ctx hash;
    uint64_t done = 0;
    if (!s || !s->read_at || !scratch || !cap || !digest || off > s->length ||
        len > s->length - off) return -1;
    pros_sha256_init(&hash);
    while (done < len) {
        uint64_t remain = len - done;
        uint32_t ask = remain > cap ? cap : (uint32_t)remain, got = 0;
        if (s->read_at(s->ctx, off + done, scratch, ask, &got) != 0 ||
            !got || got > ask ||
            pros_sha256_update(&hash, scratch, got) != 0) return -2;
        done += got;
    }
    pros_sha256_final(&hash, digest);
    return 0;
}
