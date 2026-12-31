#include "process_manifest.h"

#include "security_file.h"
#include "init_trust_store.h"
#include "security_signature.h"

static const uint8_t manifest_magic[8] = {
    'P', 'R', 'O', 'S', 'A', 'P', 'P', '1'
};

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4u) << 32);
}

static int bytes_are_zero(const uint8_t *p, uint32_t length)
{
    uint8_t value = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        value |= p[i];
    return value == 0u;
}

static int bytes_equal(const uint8_t *a, const uint8_t *b, uint32_t length)
{
    uint8_t difference = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        difference |= (uint8_t)(a[i] ^ b[i]);
    return difference == 0u;
}

int pros_process_manifest_parse(const uint8_t *bytes, uint64_t length,
                                struct pros_process_manifest *manifest)
{
    uint64_t image_bytes;
    uint32_t abi_major, abi_minor;
    uint64_t release_sequence;

    if (!bytes || !manifest)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (length < PROS_PROCESS_MANIFEST_BYTES)
        return PROS_PROCESS_MANIFEST_ETRUNCATED;
    if (length > PROS_PROCESS_MANIFEST_BYTES)
        return PROS_PROCESS_MANIFEST_ETRAILING;
    if (!bytes_equal(bytes, manifest_magic, sizeof(manifest_magic)))
        return PROS_PROCESS_MANIFEST_EMAGIC;
    if (read_le16(bytes + 8u) != PROS_INIT_MANIFEST_VERSION)
        return PROS_PROCESS_MANIFEST_EVERSION;
    if (read_le16(bytes + 10u) != PROS_PROCESS_MANIFEST_BYTES ||
        read_le32(bytes + 12u) != PROS_PROCESS_MANIFEST_BYTES)
        return PROS_PROCESS_MANIFEST_ELENGTH;
    if (read_le16(bytes + 16u) != PROS_INIT_MANIFEST_ALGORITHM_ED25519)
        return PROS_PROCESS_MANIFEST_EALGORITHM;
    if (read_le16(bytes + 18u) != 0u ||
        !bytes_are_zero(bytes + 92u, 4u))
        return PROS_PROCESS_MANIFEST_ERESERVED;

    image_bytes = read_le64(bytes + 20u);
    abi_major = read_le32(bytes + 28u);
    abi_minor = read_le32(bytes + 32u);
    release_sequence = read_le64(bytes + 36u);
    if (image_bytes == 0u ||
        image_bytes > PROS_PROCESS_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_PROCESS_MANIFEST_EIMAGE_SIZE;
    if (abi_major == 0u || release_sequence == 0u)
        return PROS_PROCESS_MANIFEST_EIDENTITY;
    if (bytes_are_zero(bytes + 44u, PROS_INIT_MANIFEST_KEY_ID_BYTES))
        return PROS_PROCESS_MANIFEST_EKEY_ID;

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
    return PROS_PROCESS_MANIFEST_OK;
}

int pros_process_manifest_matches_image(
    const struct pros_process_manifest *manifest,
    const uint8_t *image, uint64_t image_length)
{
    uint8_t digest[PROS_FILE_SHA256_BYTES];

    if (!manifest || !manifest->image_sha256 || !image ||
        image_length == 0u || image_length != manifest->image_bytes ||
        image_length > PROS_PROCESS_MANIFEST_MAX_IMAGE_BYTES)
        return 0;
    pros_sha256(image, image_length, digest);
    return bytes_equal(digest, manifest->image_sha256, sizeof(digest));
}

int pros_process_manifest_signature_message(
    const struct pros_process_manifest *manifest,
    uint8_t *output, uint32_t output_capacity,
    uint32_t *output_length)
{
    static const uint8_t domain[] = "ProsenjitOS:process-image:v1";
    uint32_t required = (uint32_t)sizeof(domain) +
                        PROS_INIT_MANIFEST_SIGNATURE_OFFSET;

    if (!manifest || !manifest->canonical_bytes || !output ||
        !output_length ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature !=
            manifest->canonical_bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (manifest->version != PROS_INIT_MANIFEST_VERSION ||
        manifest->algorithm != PROS_INIT_MANIFEST_ALGORITHM_ED25519)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (output_capacity < required)
        return PROS_PROCESS_MANIFEST_EOUTPUT;

    for (uint32_t i = 0u; i < (uint32_t)sizeof(domain); ++i)
        output[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_SIGNATURE_OFFSET; ++i)
        output[(uint32_t)sizeof(domain) + i] =
            manifest->canonical_bytes[i];
    *output_length = required;
    return PROS_PROCESS_MANIFEST_OK;
}

int pros_process_manifest_verify(
    const struct pros_process_manifest *manifest,
    const uint8_t *image, uint64_t image_length)
{
    struct pros_process_manifest verified;
    const uint8_t *public_key = 0;
    uint8_t message[PROS_PROCESS_MANIFEST_SIGNATURE_MESSAGE_MAX];
    uint32_t message_length = 0u;
    enum pros_signature_result signature_result =
        PROS_SIGNATURE_RESULT_UNSUPPORTED;

    if (!manifest || !manifest->canonical_bytes || !image || image_length == 0u)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (pros_process_manifest_parse(
            manifest->canonical_bytes, PROS_PROCESS_MANIFEST_BYTES,
            &verified) != PROS_PROCESS_MANIFEST_OK)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (verified.abi_major != PROS_INIT_ABI_MAJOR ||
        verified.abi_minor > PROS_INIT_ABI_MINOR)
        return PROS_PROCESS_MANIFEST_EABI_UNSUPPORTED;
    if (!pros_process_manifest_matches_image(&verified, image, image_length))
        return PROS_PROCESS_MANIFEST_EIMAGE_MISMATCH;

    int trust_rc = pros_init_trust_key_lookup(
        verified.key_id, PROS_INIT_KEY_PURPOSE_PROCESS_IMAGE, &public_key);
    if (trust_rc == PROS_INIT_TRUST_KEY_UNKNOWN)
        return PROS_PROCESS_MANIFEST_EKEY_UNKNOWN;
    if (trust_rc != PROS_INIT_TRUST_KEY_OK || !public_key)
        return PROS_PROCESS_MANIFEST_EKEY_POLICY;
    if (pros_process_manifest_signature_message(
            &verified, message, sizeof(message), &message_length) !=
        PROS_PROCESS_MANIFEST_OK)
        return PROS_PROCESS_MANIFEST_EINVAL;
    if (pros_security_signature_verify(
            PROS_SIGNATURE_ALGORITHM_ED25519, message, message_length,
            verified.signature, PROS_INIT_MANIFEST_SIGNATURE_BYTES,
            public_key, 32u, &signature_result) != 0)
        return PROS_PROCESS_MANIFEST_ECRYPTO;
    return signature_result == PROS_SIGNATURE_RESULT_VALID
        ? PROS_PROCESS_MANIFEST_OK : PROS_PROCESS_MANIFEST_ESIGNATURE;
}

int pros_process_manifest_selftest(void)
{
    uint8_t bytes[PROS_PROCESS_MANIFEST_BYTES] = {0};
    struct pros_process_manifest manifest;
    static const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0x94u, 0x9eu, 0xcfu, 0x90u, 0x9fu, 0x6cu, 0x48u, 0x64u,
        0x79u, 0xecu, 0x9fu, 0x3bu, 0xc1u, 0x06u, 0x58u, 0xd2u
    };
    static const uint8_t image[] = {0x7Fu, 'E', 'L', 'F', 1u, 2u, 3u};
    uint8_t digest[PROS_FILE_SHA256_BYTES];

    for (uint32_t i = 0u; i < sizeof(manifest_magic); ++i)
        bytes[i] = manifest_magic[i];
    bytes[8] = PROS_INIT_MANIFEST_VERSION;
    bytes[10] = (uint8_t)PROS_PROCESS_MANIFEST_BYTES;
    bytes[12] = (uint8_t)PROS_PROCESS_MANIFEST_BYTES;
    bytes[13] = (uint8_t)(PROS_PROCESS_MANIFEST_BYTES >> 8);
    bytes[14] = (uint8_t)(PROS_PROCESS_MANIFEST_BYTES >> 16);
    bytes[15] = (uint8_t)(PROS_PROCESS_MANIFEST_BYTES >> 24);
    bytes[16] = PROS_INIT_MANIFEST_ALGORITHM_ED25519;
    bytes[20] = sizeof(image);
    bytes[28] = PROS_INIT_ABI_MAJOR;
    bytes[36] = 1u;
    for (uint32_t i = 0u; i < sizeof(key_id); ++i)
        bytes[44u + i] = key_id[i];
    pros_sha256(image, sizeof(image), digest);
    for (uint32_t i = 0u; i < sizeof(digest); ++i)
        bytes[60u + i] = digest[i];

    if (pros_process_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_PROCESS_MANIFEST_OK)
        return -1;
    if (!pros_process_manifest_matches_image(&manifest, image, sizeof(image)))
        return -2;
    if (pros_process_manifest_matches_image(&manifest, image, sizeof(image) - 1u))
        return -3;
    {
        uint8_t message[PROS_PROCESS_MANIFEST_SIGNATURE_MESSAGE_MAX];
        uint32_t message_length = 0u;
        if (pros_process_manifest_signature_message(
                &manifest, message, sizeof(message), &message_length) !=
            PROS_PROCESS_MANIFEST_OK)
            return -4;
        static const uint8_t domain[] = "ProsenjitOS:process-image:v1";
        if (message_length != sizeof(domain) +
                              PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
            !bytes_equal(message, domain, sizeof(domain)) ||
            !bytes_equal(message + sizeof(domain), bytes,
                         PROS_INIT_MANIFEST_SIGNATURE_OFFSET))
            return -5;
    }
    if (pros_process_manifest_verify(&manifest, image, sizeof(image)) !=
        PROS_PROCESS_MANIFEST_ESIGNATURE)
        return -6; /* Correct key/purpose and digest, but no valid signature. */
    bytes[0] ^= 1u;
    if (pros_process_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_PROCESS_MANIFEST_EMAGIC)
        return -7;
    if (pros_process_manifest_parse(bytes, sizeof(bytes) - 1u, &manifest) !=
        PROS_PROCESS_MANIFEST_ETRUNCATED)
        return -8;
    return 0;
}
