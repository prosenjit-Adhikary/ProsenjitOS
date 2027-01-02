#ifndef PROSENJIT_PKG_STREAM_H
#define PROSENJIT_PKG_STREAM_H

#include <stdint.h>

/* Random-access source for an untrusted archive. read_at may return short
 * positive reads; zero before EOF is an I/O error. close is called once by
 * the owner after all parser passes have completed. */
struct pros_pkg_source {
    void *ctx;
    uint64_t length;
    int (*read_at)(void *ctx, uint64_t offset, uint8_t *buffer,
                   uint32_t capacity, uint32_t *bytes_read);
};

struct pros_pkg_tar_member {
    char name[241];
    uint64_t data_offset;
    uint64_t size;
    uint32_t mode;
};

/* 1=member, 0=end marker, negative=malformed or source I/O error. */
int pros_pkg_tar_next_stream(const struct pros_pkg_source *source,
                             uint64_t *offset,
                             struct pros_pkg_tar_member *member,
                             uint8_t header[512]);
/* Reads a member range incrementally. Caller owns the bounded buffer. */
int pros_pkg_source_read_exact(const struct pros_pkg_source *source,
                               uint64_t offset, uint8_t *buffer,
                               uint64_t length);
int pros_pkg_source_hash_member(const struct pros_pkg_source *source,
                                uint64_t offset, uint64_t length,
                                uint8_t *scratch, uint32_t scratch_size,
                                uint8_t digest[32]);

#endif
