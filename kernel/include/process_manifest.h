#ifndef PROSENJIT_PROCESS_MANIFEST_H
#define PROSENJIT_PROCESS_MANIFEST_H

#include <stdint.h>
#include "init_manifest.h"

/*
 * Native application manifest uses the same bounded 160-byte canonical
 * envelope as /init but a distinct magic and signature domain. This prevents
 * an INIT_IMAGE signature from being replayed as a child PROCESS_IMAGE.
 */
#define PROS_PROCESS_MANIFEST_MAGIC "PROSAPP1"
#define PROS_PROCESS_MANIFEST_BYTES PROS_INIT_MANIFEST_BYTES
#define PROS_PROCESS_MANIFEST_SIGNATURE_MESSAGE_MAX 128u
#define PROS_PROCESS_MANIFEST_MAX_IMAGE_BYTES (16u * 1024u * 1024u)

enum pros_process_manifest_result {
    PROS_PROCESS_MANIFEST_OK = 0,
    PROS_PROCESS_MANIFEST_EINVAL = -1,
    PROS_PROCESS_MANIFEST_ETRUNCATED = -2,
    PROS_PROCESS_MANIFEST_ETRAILING = -3,
    PROS_PROCESS_MANIFEST_EMAGIC = -4,
    PROS_PROCESS_MANIFEST_EVERSION = -5,
    PROS_PROCESS_MANIFEST_ELENGTH = -6,
    PROS_PROCESS_MANIFEST_EALGORITHM = -7,
    PROS_PROCESS_MANIFEST_ERESERVED = -8,
    PROS_PROCESS_MANIFEST_EIMAGE_SIZE = -9,
    PROS_PROCESS_MANIFEST_EIDENTITY = -10,
    PROS_PROCESS_MANIFEST_EKEY_ID = -11,
    PROS_PROCESS_MANIFEST_EOUTPUT = -12,
    PROS_PROCESS_MANIFEST_EKEY_UNKNOWN = -13,
    PROS_PROCESS_MANIFEST_EKEY_POLICY = -14,
    PROS_PROCESS_MANIFEST_ESIGNATURE = -15,
    PROS_PROCESS_MANIFEST_ECRYPTO = -16,
    PROS_PROCESS_MANIFEST_EIMAGE_MISMATCH = -17,
    PROS_PROCESS_MANIFEST_EABI_UNSUPPORTED = -18
};

struct pros_process_manifest {
    uint16_t version;
    uint16_t algorithm;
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

int pros_process_manifest_parse(const uint8_t *bytes, uint64_t length,
                                struct pros_process_manifest *manifest);
int pros_process_manifest_matches_image(
    const struct pros_process_manifest *manifest,
    const uint8_t *image, uint64_t image_length);
int pros_process_manifest_signature_message(
    const struct pros_process_manifest *manifest,
    uint8_t *output, uint32_t output_capacity,
    uint32_t *output_length);
int pros_process_manifest_verify(
    const struct pros_process_manifest *manifest,
    const uint8_t *image, uint64_t image_length);
int pros_process_manifest_selftest(void);

#endif
