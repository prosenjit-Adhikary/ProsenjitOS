#ifndef PROSENJIT_PKG_INTERNAL_H
#define PROSENJIT_PKG_INTERNAL_H

#include "pkg.h"

void pkg_copy(void *dst, const void *src, uint64_t n);
void pkg_zero(void *dst, uint64_t n);
int pkg_mem_equal(const void *a, const void *b, uint64_t n);
uint64_t pkg_strlen(const char *s);
int pkg_str_equal(const char *a, const char *b);
void pkg_hex(const uint8_t *in, uint32_t n, char *out);

int pkg_valid_id(const char *s);
int pkg_valid_version(const char *s);
int pkg_valid_constraint(const char *s);
int pkg_version_compare(const char *a, const char *b);
int pkg_version_satisfies(const char *version, const char *constraint);

int pkg_manifest_parse(const uint8_t *data, uint64_t length,
                       struct pros_pkg_manifest *out);
/* Key is known, not revoked and allowed to sign this id. */
const struct pros_pkg_key *pkg_find_key(const struct pros_pkg_policy *policy,
                                        const char *key_id, const char *id);

struct pkg_member {
    char name[PROS_PKG_PATH_LEN];
    const uint8_t *data;
    uint64_t size;
    uint32_t mode;
};
/* 1 = member returned, 0 = clean end of archive, negative = error. */
int pkg_tar_next(const uint8_t *image, uint64_t length, uint64_t *offset,
                 struct pkg_member *out);
/* Full validation; fills ws->incoming and the manifest digest. */
int pkg_open_image(const struct pros_pkg_manager *m, const uint8_t *image,
                   uint64_t length, uint8_t manifest_sha256[32]);

#endif
