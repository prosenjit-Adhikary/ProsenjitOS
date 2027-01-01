#ifndef PROSENJIT_INIT_MANIFEST_H
#define PROSENJIT_INIT_MANIFEST_H

#include <stdint.h>

/*
 * Frozen fixed-width v2 INIT_IMAGE execution manifest. All integers are
 * little-endian. Per-artifact identity and requested authority fields are
 * deliberately deferred to a future manifest version.
 */
#define PROS_INIT_MANIFEST_VERSION 2u
#define PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE 1u
#define PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP 2u
#define PROS_INIT_MANIFEST_PURPOSE_DRIVER 3u
#define PROS_INIT_MANIFEST_PURPOSE_PACKAGE 4u
#define PROS_INIT_MANIFEST_MIN_RELEASE_SEQUENCE_INIT_IMAGE 1u
#define PROS_INIT_ABI_MAJOR 1u
#define PROS_INIT_ABI_MINOR 0u
#define PROS_INIT_MANIFEST_ALGORITHM_ED25519 1u
#define PROS_INIT_MANIFEST_KEY_ID_BYTES 16u
#define PROS_INIT_MANIFEST_SIGNATURE_BYTES 64u
#define PROS_INIT_MANIFEST_RESERVED_OFFSET 92u
#define PROS_INIT_MANIFEST_SIGNATURE_OFFSET 96u
#define PROS_INIT_MANIFEST_BYTES 160u
/* Wire/parser ceiling; the current production /init loader is stricter (16 MiB). */
#define PROS_INIT_MANIFEST_MAX_IMAGE_BYTES (64u * 1024u * 1024u)
#define PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX 141u

enum pros_init_manifest_result {
    PROS_INIT_MANIFEST_OK = 0,
    PROS_INIT_MANIFEST_EINVAL = -1,
    PROS_INIT_MANIFEST_ETRUNCATED = -2,
    PROS_INIT_MANIFEST_ETRAILING = -3,
    PROS_INIT_MANIFEST_EMAGIC = -4,
    PROS_INIT_MANIFEST_EVERSION = -5,
    PROS_INIT_MANIFEST_ELENGTH = -6,
    PROS_INIT_MANIFEST_EALGORITHM = -7,
    PROS_INIT_MANIFEST_ERESERVED = -8,
    PROS_INIT_MANIFEST_EIMAGE_SIZE = -9,
    PROS_INIT_MANIFEST_EIDENTITY = -10,
    PROS_INIT_MANIFEST_EKEY_ID = -11,
    PROS_INIT_MANIFEST_EOUTPUT = -12,
    PROS_INIT_MANIFEST_EKEY_UNKNOWN = -13,
    PROS_INIT_MANIFEST_EKEY_POLICY = -14,
    PROS_INIT_MANIFEST_ESIGNATURE = -15,
    PROS_INIT_MANIFEST_ECRYPTO = -16,
    PROS_INIT_MANIFEST_EIMAGE_MISMATCH = -17,
    PROS_INIT_MANIFEST_EABI_UNSUPPORTED = -18,
    PROS_INIT_MANIFEST_ENOMEM = -19,
    PROS_INIT_MANIFEST_EPURPOSE = -20,
    PROS_INIT_MANIFEST_EANTIROLLBACK = -21
};

/* Kernel-private single-use handle; zero-initialize before first authorization. */
struct pros_init_authorization { uint64_t id; };

struct pros_process;

struct pros_init_manifest {
    uint16_t version;
    uint16_t algorithm;
    uint16_t purpose;
    uint64_t image_bytes;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint64_t release_sequence;
    const uint8_t *key_id;
    const uint8_t *image_sha256;
    const uint8_t *signature;
    const uint8_t *canonical_bytes;
    uint32_t canonical_length;
};

int pros_init_manifest_parse(const uint8_t *bytes, uint64_t length,
                             struct pros_init_manifest *manifest);

/* Returns 1 only when the complete image length and SHA-256 both match. */
int pros_init_manifest_matches_image(
    const struct pros_init_manifest *manifest,
    const uint8_t *image, uint64_t image_length);

/*
 * Builds domain-tag || canonical manifest bytes before the signature field.
 * This is a message-construction helper only; it does not verify a signature.
 */
int pros_init_manifest_signature_message(
    const struct pros_init_manifest *manifest,
    uint8_t *output, uint32_t output_capacity,
    uint32_t *output_length);

int pros_init_manifest_verify(const struct pros_init_manifest *manifest,
                              const uint8_t *image, uint64_t image_length);

/*
 * The input must be a kernel-owned heap buffer. On success, exclusive buffer
 * ownership transfers to the authorization token; the caller must not read,
 * write, or free it. On failure, ownership remains with the caller. Consuming
 * the token transfers the image buffer and retained process reference to the
 * authorized loader, which releases both after loading completes.
 */
int pros_init_manifest_authorize(
    const struct pros_init_manifest *manifest, struct pros_process *target_process,
    uint8_t *image, uint64_t image_length,
    struct pros_init_authorization *authorization);
/*
 * Consume the one-shot authorization and transfer both the retained process
 * reference and the private verified-image snapshot to the caller. The caller
 * maps only verified_image_out, then frees that buffer and releases the
 * process object after loading has completely returned.
 */
int pros_init_authorization_consume(
    struct pros_init_authorization *authorization,
    const struct pros_process *target_process,
    const uint8_t *source_image, uint64_t image_length,
    uint16_t expected_purpose,
    const uint8_t **verified_image_out,
    uint64_t *verified_length_out);

#if defined(PROSENJIT_TEST_BOOT)
/* Test-only private token issuer for the authorized ELF runtime fixture. */
int pros_init_manifest_test_issue_snapshot(
    struct pros_init_authorization *authorization,
    struct pros_process *target_process,
    const uint8_t *source_image, uint8_t *verified_snapshot,
    uint64_t image_length);
/* Exercise immutable snapshot transfer and one-shot token rejection. */
int pros_init_manifest_snapshot_selftest(struct pros_process *target_process);
#endif

#endif
