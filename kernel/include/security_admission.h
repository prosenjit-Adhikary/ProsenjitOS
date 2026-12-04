#ifndef PROSENJIT_SECURITY_ADMISSION_H
#define PROSENJIT_SECURITY_ADMISSION_H

#include <stdint.h>
#include "security_file.h"

/* Stable security-health event codes. */
enum pros_security_health_code {
    PROS_SECURITY_HEALTH_ADMISSION = 1u,
    PROS_SECURITY_HEALTH_SIGNATURE_FAILURE = 2u,
    PROS_SECURITY_HEALTH_PROVIDER = 3u
};
#include "security_signature.h"

struct pros_file_admission_input {
    const uint8_t *data;
    uint64_t length;
    struct pros_file_security_metadata metadata;
};

struct pros_file_admission_record {
    uint8_t sha256[PROS_FILE_SHA256_BYTES];
    struct pros_file_security_result security;
};

/*
 * Kernel-internal, digest-bound local executable policy. These functions
 * are not exposed as syscalls; callers must be trusted kernel policy code.
 * Grants are volatile and must be re-established from an authenticated
 * boot/install source after every boot.
 */
int pros_executable_trust_grant_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES]);
int pros_executable_trust_revoke_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES]);
/* Refcounted temporary admission hold; safe for concurrent identical images. */
int pros_executable_trust_acquire_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES]);
int pros_executable_trust_release_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES]);
int pros_executable_trust_digest_is_granted(
    const uint8_t digest[PROS_FILE_SHA256_BYTES]);

int pros_file_admission_evaluate(
    const struct pros_file_admission_input *input,
    struct pros_file_admission_record *record);

/*
 * Signed admission is the only API that may establish cryptographic
 * signature evidence. The generic metadata API remains fail-closed.
 */
int pros_file_admission_evaluate_signed(
    const uint8_t *data, uint64_t length,
    enum pros_signature_algorithm algorithm,
    const uint8_t *signature, uint64_t signature_length,
    const uint8_t *public_key, uint64_t public_key_length,
    const struct pros_file_security_metadata *metadata,
    struct pros_file_admission_record *record);

int pros_file_admission_selftest(void);

#endif
