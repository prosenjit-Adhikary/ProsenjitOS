#include "init_manifest.h"
#include "security_file.h"

#include <stdint.h>
#include <stdio.h>

static void put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_le64(uint8_t *p, uint64_t value)
{
    put_le32(p, (uint32_t)value);
    put_le32(p + 4u, (uint32_t)(value >> 32));
}

static void make_manifest(uint8_t bytes[PROS_INIT_MANIFEST_BYTES],
                          const uint8_t *image, uint64_t image_length)
{
    static const uint8_t magic[8] = {
        'P', 'R', 'O', 'S', 'I', 'N', 'I', 'T'
    };
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_BYTES; ++i)
        bytes[i] = 0u;
    for (uint32_t i = 0u; i < sizeof(magic); ++i)
        bytes[i] = magic[i];

    put_le16(bytes + 8u, PROS_INIT_MANIFEST_VERSION);
    put_le16(bytes + 10u, PROS_INIT_MANIFEST_BYTES);
    put_le32(bytes + 12u, PROS_INIT_MANIFEST_BYTES);
    put_le16(bytes + 16u, PROS_INIT_MANIFEST_ALGORITHM_ED25519);
    put_le16(bytes + 18u, PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE);
    put_le64(bytes + 20u, image_length);
    put_le32(bytes + 28u, 1u);
    put_le32(bytes + 32u, 0u);
    put_le64(bytes + 36u, 1u);
    bytes[44] = 0x01u;
    pros_sha256(image, image_length, bytes + 60u);
    static const uint8_t artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES] = {
        0x50u, 0x52u, 0x4fu, 0x53u, 0x45u, 0x4eu, 0x4au, 0x49u,
        0x54u, 0x4fu, 0x53u, 0x49u, 0x4eu, 0x49u, 0x54u, 0x01u
    };
    for (uint32_t i = 0u; i < sizeof(artifact_id); ++i)
        bytes[PROS_INIT_MANIFEST_ARTIFACT_ID_OFFSET + i] = artifact_id[i];
    put_le64(bytes + PROS_INIT_MANIFEST_HELD_CAPS_OFFSET, 0x03u);
    put_le64(bytes + PROS_INIT_MANIFEST_SYSCALLS_OFFSET, 0x09u);
}

static int expect_error(const uint8_t *bytes, uint64_t length, int expected)
{
    struct pros_init_manifest parsed;
    return pros_init_manifest_parse(bytes, length, &parsed) == expected;
}

int main(void)
{
    static const uint8_t image[] = {
        0x7f, 'E', 'L', 'F', 2u, 1u, 1u, 0u, 0u, 0u, 0u, 0u
    };
    uint8_t bytes[PROS_INIT_MANIFEST_BYTES];
    uint8_t message[PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX];
    uint32_t message_length = 0u;
    struct pros_init_manifest parsed;

    make_manifest(bytes, image, sizeof(image));
    if (pros_init_manifest_parse(bytes, sizeof(bytes), &parsed) !=
        PROS_INIT_MANIFEST_OK)
        return 1;
    if (parsed.purpose != PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE ||
        parsed.image_bytes != sizeof(image) || parsed.abi_major != 1u ||
        parsed.abi_minor != 0u || parsed.release_sequence != 1u ||
        parsed.canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        parsed.artifact_id[0] != 0x50u ||
        parsed.requested_held_capabilities != 0x03u ||
        parsed.requested_syscalls != 0x09u)
        return 2;
    if (!pros_init_manifest_matches_image(&parsed, image, sizeof(image)))
        return 3;
    if (pros_init_manifest_matches_image(&parsed, image, sizeof(image) - 1u))
        return 4;

    if (pros_init_manifest_verify(&parsed, image, sizeof(image)) != PROS_INIT_MANIFEST_EKEY_POLICY) return 25;
    {
        static const uint8_t project_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
            0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
            0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
        };
        uint8_t trusted_bytes[PROS_INIT_MANIFEST_BYTES];
        for (uint32_t i = 0u; i < sizeof(bytes); ++i)
            trusted_bytes[i] = bytes[i];
        for (uint32_t i = 0u; i < sizeof(project_key_id); ++i)
            trusted_bytes[44u + i] = project_key_id[i];
        if (pros_init_manifest_parse(trusted_bytes, sizeof(trusted_bytes),
                                     &parsed) != PROS_INIT_MANIFEST_OK)
            return 28;
        if (pros_init_manifest_verify(&parsed, image, sizeof(image)) !=
            PROS_INIT_MANIFEST_ESIGNATURE)
            return 29;

        /* Even a trusted signer cannot select an ABI the kernel does not implement. */
        put_le32(trusted_bytes + 28u, PROS_INIT_ABI_MAJOR + 1u);
        if (pros_init_manifest_parse(trusted_bytes, sizeof(trusted_bytes),
                                     &parsed) != PROS_INIT_MANIFEST_OK ||
            pros_init_manifest_verify(&parsed, image, sizeof(image)) !=
                PROS_INIT_MANIFEST_EABI_UNSUPPORTED)
            return 31;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i)
            trusted_bytes[i] = bytes[i];
        for (uint32_t i = 0u; i < sizeof(project_key_id); ++i)
            trusted_bytes[44u + i] = project_key_id[i];
        put_le32(trusted_bytes + 32u, PROS_INIT_ABI_MINOR + 1u);
        if (pros_init_manifest_parse(trusted_bytes, sizeof(trusted_bytes),
                                     &parsed) != PROS_INIT_MANIFEST_OK ||
            pros_init_manifest_verify(&parsed, image, sizeof(image)) !=
                PROS_INIT_MANIFEST_EABI_UNSUPPORTED)
            return 32;
    }
    /* Only INIT_IMAGE is enabled here; all known other purposes deny. */
    {
        uint8_t other_purpose[PROS_INIT_MANIFEST_BYTES];
        for (uint32_t i = 0u; i < sizeof(bytes); ++i)
            other_purpose[i] = bytes[i];
        put_le16(other_purpose + 18u, PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP);
        if (pros_init_manifest_parse(other_purpose, sizeof(other_purpose),
                                     &parsed) != PROS_INIT_MANIFEST_OK ||
            pros_init_manifest_verify(&parsed, image, sizeof(image)) !=
                PROS_INIT_MANIFEST_EKEY_POLICY)
            return 33;
        put_le16(other_purpose + 18u, 0xFFFFu);
        if (!expect_error(other_purpose, sizeof(other_purpose),
                          PROS_INIT_MANIFEST_EPURPOSE))
            return 34;
    }

    /*
     * Rebind to a policy-authorized signer before checking image-digest
     * mismatch; otherwise signer denial correctly takes precedence.
     */
    {
        static const uint8_t project_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
            0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
            0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
        };
        for (uint32_t i = 0u; i < sizeof(project_key_id); ++i)
            bytes[44u + i] = project_key_id[i];
    }
    if (pros_init_manifest_parse(bytes, sizeof(bytes), &parsed) !=
        PROS_INIT_MANIFEST_OK)
        return 30;
    { uint8_t changed[sizeof(image)]; for (uint32_t i=0;i<sizeof(image);++i) changed[i]=image[i]; changed[0]^=1u;
      if (pros_init_manifest_verify(&parsed, changed, sizeof(changed)) != PROS_INIT_MANIFEST_EIMAGE_MISMATCH) return 26; }
    { struct pros_init_manifest bad=parsed; bad.canonical_length--;
      if (pros_init_manifest_verify(&bad, image, sizeof(image)) != PROS_INIT_MANIFEST_EINVAL) return 27; }

    if (pros_init_manifest_signature_message(
            &parsed, message, sizeof(message), &message_length) !=
        PROS_INIT_MANIFEST_OK)
        return 5;
    {
        static const uint8_t expected_domain[] =
            "ProsenjitOS:execution-manifest:v3:INIT_IMAGE";
        const uint32_t domain_length = (uint32_t)sizeof(expected_domain);
        if (message_length != PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX ||
            message_length != domain_length +
                PROS_INIT_MANIFEST_SIGNATURE_OFFSET)
            return 6;
        for (uint32_t i = 0u; i < domain_length; ++i) {
            if (message[i] != expected_domain[i])
                return 6;
        }
        for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_SIGNATURE_OFFSET; ++i) {
            if (message[domain_length + i] != bytes[i])
                return 6;
        }
    }
    if (pros_init_manifest_signature_message(
            &parsed, message, message_length - 1u, &message_length) !=
        PROS_INIT_MANIFEST_EOUTPUT)
        return 7;

    for (uint32_t n = 0u; n < PROS_INIT_MANIFEST_BYTES; ++n) {
        if (!expect_error(bytes, n, PROS_INIT_MANIFEST_ETRUNCATED))
            return 8;
    }
    if (!expect_error(bytes, PROS_INIT_MANIFEST_BYTES + 1u,
                      PROS_INIT_MANIFEST_ETRAILING))
        return 9;
    if (!expect_error(0, sizeof(bytes), PROS_INIT_MANIFEST_EINVAL))
        return 10;

    {
        uint8_t bad[PROS_INIT_MANIFEST_BYTES];
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        bad[0] ^= 1u;
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EMAGIC)) return 11;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le16(bad + 8u, 1u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EVERSION)) return 12;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le16(bad + 10u, 191u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_ELENGTH)) return 13;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le32(bad + 12u, 193u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_ELENGTH)) return 14;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le16(bad + 16u, 2u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EALGORITHM)) return 15;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le16(bad + 18u, 0u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EPURPOSE)) return 16;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        bad[PROS_INIT_MANIFEST_RESERVED_OFFSET] = 1u;
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_ERESERVED)) return 17;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + 20u, 0u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIMAGE_SIZE)) return 18;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + 20u, (uint64_t)PROS_INIT_MANIFEST_MAX_IMAGE_BYTES + 1u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIMAGE_SIZE)) return 19;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + 20u, UINT64_MAX);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIMAGE_SIZE)) return 24;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le32(bad + 28u, 0u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIDENTITY)) return 20;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + 36u, 0u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIDENTITY)) return 21;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        for (uint32_t i = 44u; i < 60u; ++i) bad[i] = 0u;
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EKEY_ID)) return 22;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        for (uint32_t i = PROS_INIT_MANIFEST_ARTIFACT_ID_OFFSET;
             i < PROS_INIT_MANIFEST_ARTIFACT_ID_OFFSET +
                 PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES; ++i)
            bad[i] = 0u;
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIDENTITY))
            return 35;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + PROS_INIT_MANIFEST_HELD_CAPS_OFFSET, 0x40u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIDENTITY))
            return 36;
        for (uint32_t i = 0u; i < sizeof(bytes); ++i) bad[i] = bytes[i];
        put_le64(bad + PROS_INIT_MANIFEST_SYSCALLS_OFFSET, 0x100u);
        if (!expect_error(bad, sizeof(bad), PROS_INIT_MANIFEST_EIDENTITY))
            return 38;
    }

    {
        uint8_t changed_image[sizeof(image)];
        for (uint32_t i = 0u; i < sizeof(image); ++i)
            changed_image[i] = image[i];
        changed_image[0] ^= 1u;
        if (pros_init_manifest_matches_image(
                &parsed, changed_image, sizeof(changed_image)))
            return 23;
    }

    puts("Init manifest tests passed (parser, digest binding, fail-closed verification).");
    return 0;
}
