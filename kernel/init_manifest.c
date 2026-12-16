#include "init_manifest.h"
#include "security_file.h"
#include "init_trust_store.h"
#include "security_signature.h"

static const uint8_t manifest_magic[8] = {
    'P', 'R', 'O', 'S', 'I', 'N', 'I', 'T'
};

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) |
           ((uint64_t)read_le32(p + 4) << 32);
}

static int bytes_are_zero(const uint8_t *p, uint32_t length)
{
    uint8_t value = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        value |= p[i];
    return value == 0u;
}

static int bytes_equal(const uint8_t *a, const uint8_t *b,
                       uint32_t length)
{
    uint8_t difference = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        difference |= (uint8_t)(a[i] ^ b[i]);
    return difference == 0u;
}

int pros_init_manifest_parse(const uint8_t *bytes, uint64_t length,
                             struct pros_init_manifest *manifest)
{
    if (!bytes || !manifest)
        return PROS_INIT_MANIFEST_EINVAL;

    if (length < PROS_INIT_MANIFEST_BYTES)
        return PROS_INIT_MANIFEST_ETRUNCATED;
    if (length > PROS_INIT_MANIFEST_BYTES)
        return PROS_INIT_MANIFEST_ETRAILING;

    if (!bytes_equal(bytes, manifest_magic, sizeof(manifest_magic)))
        return PROS_INIT_MANIFEST_EMAGIC;
    if (read_le16(bytes + 8u) != PROS_INIT_MANIFEST_VERSION)
        return PROS_INIT_MANIFEST_EVERSION;
    if (read_le16(bytes + 10u) != PROS_INIT_MANIFEST_BYTES ||
        read_le32(bytes + 12u) != PROS_INIT_MANIFEST_BYTES)
        return PROS_INIT_MANIFEST_ELENGTH;
    if (read_le16(bytes + 16u) != PROS_INIT_MANIFEST_ALGORITHM_ED25519)
        return PROS_INIT_MANIFEST_EALGORITHM;
    if (read_le16(bytes + 18u) != 0u ||
        !bytes_are_zero(bytes + 92u, 4u))
        return PROS_INIT_MANIFEST_ERESERVED;

    uint64_t image_bytes = read_le64(bytes + 20u);
    uint32_t abi_major = read_le32(bytes + 28u);
    uint32_t abi_minor = read_le32(bytes + 32u);
    uint64_t release_sequence = read_le64(bytes + 36u);

    if (image_bytes == 0u ||
        image_bytes > PROS_INIT_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_INIT_MANIFEST_EIMAGE_SIZE;
    if (abi_major == 0u || release_sequence == 0u)
        return PROS_INIT_MANIFEST_EIDENTITY;
    if (bytes_are_zero(bytes + 44u, PROS_INIT_MANIFEST_KEY_ID_BYTES))
        return PROS_INIT_MANIFEST_EKEY_ID;

    manifest->version = PROS_INIT_MANIFEST_VERSION;
    manifest->algorithm = PROS_INIT_MANIFEST_ALGORITHM_ED25519;
    manifest->image_bytes = image_bytes;
    manifest->abi_major = abi_major;
    manifest->abi_minor = abi_minor;
    manifest->release_sequence = release_sequence;
    manifest->key_id = bytes + 44u;
    manifest->image_sha256 = bytes + 60u;
    manifest->signature = bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET;
    manifest->canonical_bytes = bytes;
    manifest->canonical_length = PROS_INIT_MANIFEST_SIGNATURE_OFFSET;
    return PROS_INIT_MANIFEST_OK;
}

int pros_init_manifest_matches_image(
    const struct pros_init_manifest *manifest,
    const uint8_t *image, uint64_t image_length)
{
    uint8_t digest[PROS_FILE_SHA256_BYTES];

    if (!manifest || !manifest->image_sha256 || !image ||
        image_length == 0u || image_length != manifest->image_bytes ||
        image_length > PROS_INIT_MANIFEST_MAX_IMAGE_BYTES)
        return 0;

    pros_sha256(image, image_length, digest);
    return bytes_equal(digest, manifest->image_sha256,
                       PROS_FILE_SHA256_BYTES);
}

int pros_init_manifest_signature_message(
    const struct pros_init_manifest *manifest,
    uint8_t *output, uint32_t output_capacity,
    uint32_t *output_length)
{
    static const uint8_t domain[] = "ProsenjitOS:init-manifest:v1";

    if (!manifest || !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature !=
            manifest->canonical_bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        !output || !output_length)
        return PROS_INIT_MANIFEST_EINVAL;

    const uint32_t required =
        (uint32_t)sizeof(domain) + PROS_INIT_MANIFEST_SIGNATURE_OFFSET;
    uint8_t message[PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX];

    if (manifest->version != PROS_INIT_MANIFEST_VERSION ||
        manifest->algorithm != PROS_INIT_MANIFEST_ALGORITHM_ED25519)
        return PROS_INIT_MANIFEST_EINVAL;
    if (output_capacity < required)
        return PROS_INIT_MANIFEST_EOUTPUT;

    for (uint32_t i = 0u; i < (uint32_t)sizeof(domain); ++i)
        message[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_SIGNATURE_OFFSET; ++i)
        message[(uint32_t)sizeof(domain) + i] =
            manifest->canonical_bytes[i];
    for (uint32_t i = 0u; i < required; ++i)
        output[i] = message[i];

    *output_length = required;
    return PROS_INIT_MANIFEST_OK;
}

int pros_init_manifest_verify(const struct pros_init_manifest *manifest,
                              const uint8_t *image, uint64_t image_length)
{
    struct pros_init_manifest verified;
    const uint8_t *public_key = 0;
    uint8_t message[PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX];
    uint32_t message_length = 0u;
    enum pros_signature_result signature_result = PROS_SIGNATURE_RESULT_UNSUPPORTED;
    if (!manifest || !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature != manifest->canonical_bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        !image || image_length == 0u)
        return PROS_INIT_MANIFEST_EINVAL;
    if (pros_init_manifest_parse(manifest->canonical_bytes, PROS_INIT_MANIFEST_BYTES,
                                 &verified) != PROS_INIT_MANIFEST_OK)
        return PROS_INIT_MANIFEST_EINVAL;
    if (!pros_init_manifest_matches_image(&verified, image, image_length))
        return PROS_INIT_MANIFEST_EIMAGE_MISMATCH;
    int trust_rc = pros_init_trust_key_lookup(verified.key_id,
        PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &public_key);
    if (trust_rc == PROS_INIT_TRUST_KEY_UNKNOWN)
        return PROS_INIT_MANIFEST_EKEY_UNKNOWN;
    if (trust_rc != PROS_INIT_TRUST_KEY_OK || !public_key)
        return PROS_INIT_MANIFEST_EKEY_POLICY;
    if (pros_init_manifest_signature_message(&verified, message, sizeof(message),
                                             &message_length) != PROS_INIT_MANIFEST_OK)
        return PROS_INIT_MANIFEST_EINVAL;
    if (pros_security_signature_verify(PROS_SIGNATURE_ALGORITHM_ED25519,
            message, message_length, verified.signature,
            PROS_INIT_MANIFEST_SIGNATURE_BYTES, public_key, 32u,
            &signature_result) != 0)
        return PROS_INIT_MANIFEST_ECRYPTO;
    if (signature_result != PROS_SIGNATURE_RESULT_VALID)
        return PROS_INIT_MANIFEST_ESIGNATURE;
    return PROS_INIT_MANIFEST_OK;
}
