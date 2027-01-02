#ifndef PROSENJIT_APPLICATION_MANIFEST_H
#define PROSENJIT_APPLICATION_MANIFEST_H

#include <stdint.h>

struct pros_process;

/* Kernel-private one-shot authorization; zero-initialize before first use. */
struct pros_app_authorization { uint64_t id; };

#define PROS_APP_MANIFEST_VERSION 2u
#define PROS_APP_ABI_MAJOR 1u
#define PROS_APP_ABI_MINOR 0u
#define PROS_APP_MANIFEST_ALGORITHM_ED25519 1u
#define PROS_APP_MANIFEST_KEY_ID_BYTES 16u
#define PROS_APP_MANIFEST_SIGNATURE_BYTES 64u
#define PROS_APP_MANIFEST_SIGNATURE_OFFSET 128u
#define PROS_APP_MANIFEST_BYTES 192u
#define PROS_APP_MANIFEST_PURPOSE_NATIVE_APP 2u
#define PROS_APP_MANIFEST_ARTIFACT_ID_BYTES 16u
#define PROS_APP_MANIFEST_MAX_IMAGE_BYTES (8u * 1024u * 1024u)

enum pros_app_manifest_result {
    PROS_APP_MANIFEST_OK = 0,
    PROS_APP_MANIFEST_EINVAL = -1,
    PROS_APP_MANIFEST_ETRUNCATED = -2,
    PROS_APP_MANIFEST_ETRAILING = -3,
    PROS_APP_MANIFEST_EMAGIC = -4,
    PROS_APP_MANIFEST_EVERSION = -5,
    PROS_APP_MANIFEST_ELENGTH = -6,
    PROS_APP_MANIFEST_EALGORITHM = -7,
    PROS_APP_MANIFEST_ERESERVED = -8,
    PROS_APP_MANIFEST_EIMAGE_SIZE = -9,
    PROS_APP_MANIFEST_EIDENTITY = -10,
    PROS_APP_MANIFEST_EKEY_ID = -11,
    PROS_APP_MANIFEST_EKEY_UNKNOWN = -12,
    PROS_APP_MANIFEST_EKEY_POLICY = -13,
    PROS_APP_MANIFEST_ESIGNATURE = -14,
    PROS_APP_MANIFEST_EIMAGE_MISMATCH = -15,
    PROS_APP_MANIFEST_ECRYPTO = -16,
    PROS_APP_MANIFEST_EABI_UNSUPPORTED = -17,
    PROS_APP_MANIFEST_EADMISSION = -18,
    PROS_APP_MANIFEST_EQUARANTINED = -19,
    PROS_APP_MANIFEST_EPURPOSE = -20,
    PROS_APP_MANIFEST_EARTIFACT = -21
};

struct pros_app_manifest {
    uint16_t version;
    uint16_t algorithm;
    uint16_t purpose;
    uint64_t image_bytes;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint64_t release_sequence;
    const uint8_t *key_id;
    const uint8_t *image_sha256;
    const uint8_t *artifact_id;
    uint64_t requested_held_capabilities;
    uint64_t requested_syscalls;
    const uint8_t *signature;
    const uint8_t *canonical_bytes;
    uint32_t canonical_length;
};

/* Application publishers use a different trust domain than signed /init. */
int pros_app_manifest_parse(const uint8_t *bytes, uint64_t length,
                            struct pros_app_manifest *manifest);
int pros_app_manifest_verify(const struct pros_app_manifest *manifest,
                             const uint8_t *image, uint64_t image_length);
/*
 * Verify the exact manifest/image pair and issue a one-shot token bound to
 * the staged process. A private immutable copy is retained until consume or
 * clear; the production trust/artifact policy remains fail-closed.
 */
int pros_app_manifest_authorize(
    const struct pros_app_manifest *manifest, struct pros_process *process,
    const uint8_t *image, uint64_t image_length,
    struct pros_app_authorization *authorization);
void pros_app_authorization_clear(
    struct pros_app_authorization *authorization);
int pros_app_authorization_consume(
    struct pros_app_authorization *authorization,
    const struct pros_process *process, const uint8_t *source_image,
    uint64_t image_length, const uint8_t **verified_image_out,
    uint64_t *verified_length_out);
/* Apply signed-file reputation/admission to an unpublished, initialized process. */
int pros_app_manifest_admit(const struct pros_app_manifest *manifest,
                            const uint8_t *image, uint64_t image_length,
                            struct pros_process *process, uint64_t timestamp,
                            uint64_t *quarantine_id);
int pros_app_manifest_selftest(void);

#endif
