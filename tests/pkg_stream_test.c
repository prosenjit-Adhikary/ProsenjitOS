#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../user/pkg/pkg_stream.h"

static uint8_t archive[2048];
struct memsrc { uint8_t *p; uint64_t n; uint32_t quantum; int zero_at; };
static int read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct memsrc *m = ctx;
    uint64_t left;
    uint32_t n;
    *got = 0;
    if (m->zero_at >= 0 && off >= (uint64_t)m->zero_at) return 0;
    if (off >= m->n) return 0;
    left = m->n - off;
    n = left < cap ? (uint32_t)left : cap;
    if (n > m->quantum) n = m->quantum;
    if (m->zero_at >= 0 && off + n > (uint64_t)m->zero_at)
        n = (uint32_t)((uint64_t)m->zero_at - off);
    if (!n) return 0;
    memcpy(dst, m->p + off, n);
    *got = n;
    return 0;
}
static void octal(uint8_t *p, unsigned n, uint64_t v)
{
    for (unsigned i = 0; i < n; ++i) {
        p[n - 1u - i] = (uint8_t)('0' + (v & 7u));
        v >>= 3;
    }
}
static void make_archive(void)
{
    uint8_t *h = archive;
    uint64_t sum = 0;
    memcpy(h, "payload/bin/app", 15);
    octal(h + 100, 8, 0755);
    octal(h + 124, 12, 3);
    h[156] = '0';
    memcpy(h + 257, "ustar", 5);
    h[262] = 0; h[263] = '0'; h[264] = '0';
    memset(h + 148, ' ', 8);
    memcpy(h + 512, "ELF", 3);
    for (unsigned i = 0; i < 512; ++i) sum += h[i];
    octal(h + 148, 6, sum);
    h[154] = 0; h[155] = ' ';
}
int main(void)
{
    struct memsrc mem = { archive, sizeof(archive), 7u, -1 };
    struct pros_pkg_source src = { &mem, sizeof(archive), read_at };
    struct pros_pkg_tar_member m;
    uint8_t header[512];
    uint64_t off = 0;
    make_archive();
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) != 1 ||
        strcmp(m.name, "payload/bin/app") || m.size != 3 ||
        m.data_offset != 512 || off != 1024) return 1;
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) != 0) return 2;
    off = 0; mem.zero_at = 100;
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) != -2) return 3;
    mem.zero_at = -1; src.length = 511; off = 0;
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) >= 0) return 4;
    src.length = sizeof(archive); archive[515] = 0x5a; off = 0;
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) >= 0) return 5;
    archive[515] = 0; archive[0] ^= 1; off = 0;
    if (pros_pkg_tar_next_stream(&src, &off, &m, header) >= 0) return 6;
    puts("package archive stream parser tests passed");
    return 0;
}
