#include "init_trust_store.h"

/*
 * This table contains the owner-provisioned immutable Ed25519 project public
 * key. Only public verification material is compiled into the kernel. The
 * key is explicitly scoped for the separately domain-separated init and
 * native-process manifests.
 *
 * Keep the zero sentinel for freestanding C. Never add development, RFC-vector,
 * CI, or private-key material here.
 */
struct pros_init_trust_key {
    uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES];
    uint8_t public_key[32];
    uint32_t purpose_mask;
    uint32_t enabled;
    uint32_t revoked;
};

static const struct pros_init_trust_key kernel_trust_keys[] = {
    {{
        0x94u, 0x9eu, 0xcfu, 0x90u, 0x9fu, 0x6cu, 0x48u, 0x64u,
        0x79u, 0xecu, 0x9fu, 0x3bu, 0xc1u, 0x06u, 0x58u, 0xd2u
    }, {
        0x4du, 0xe6u, 0x6au, 0x78u, 0xf1u, 0x0fu, 0x70u, 0xb3u,
        0x9bu, 0x9cu, 0x82u, 0x4au, 0xddu, 0xc1u, 0x9au, 0xe2u,
        0x12u, 0x67u, 0x16u, 0x03u, 0x43u, 0xe9u, 0x18u, 0xc7u,
        0x6du, 0x85u, 0x66u, 0xb1u, 0x72u, 0x29u, 0xb5u, 0xd5u
    }, PROS_INIT_KEY_PURPOSE_INIT_IMAGE | PROS_INIT_KEY_PURPOSE_PROCESS_IMAGE, 1u, 0u},
    {{0u}, {0u}, 0u, 0u, 0u}
};

#define PROS_INIT_TRUST_KEY_COUNT 1u

static int bytes_equal(const uint8_t *a, const uint8_t *b,
                       uint32_t length)
{
    uint8_t difference = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        difference |= (uint8_t)(a[i] ^ b[i]);
    return difference == 0u;
}

static int bytes_are_zero(const uint8_t *bytes, uint32_t length)
{
    uint8_t value = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        value |= bytes[i];
    return value == 0u;
}

int pros_init_trust_key_lookup(
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    enum pros_init_key_purpose purpose,
    const uint8_t **public_key)
{
    if (!key_id || !public_key ||
        (purpose != PROS_INIT_KEY_PURPOSE_INIT_IMAGE &&
         purpose != PROS_INIT_KEY_PURPOSE_PROCESS_IMAGE) ||
        bytes_are_zero(key_id, PROS_INIT_MANIFEST_KEY_ID_BYTES))
        return PROS_INIT_TRUST_KEY_EINVAL;

    *public_key = 0;

    for (uint32_t i = 0u; i != PROS_INIT_TRUST_KEY_COUNT; ++i) {
        const struct pros_init_trust_key *entry = &kernel_trust_keys[i];
        if (!bytes_equal(key_id, entry->key_id,
                         PROS_INIT_MANIFEST_KEY_ID_BYTES))
            continue;
        if ((entry->purpose_mask & (uint32_t)purpose) == 0u)
            return PROS_INIT_TRUST_KEY_WRONG_PURPOSE;
        if (entry->revoked)
            return PROS_INIT_TRUST_KEY_REVOKED;
        if (!entry->enabled)
            return PROS_INIT_TRUST_KEY_DISABLED;

        *public_key = entry->public_key;
        return PROS_INIT_TRUST_KEY_OK;
    }

    return PROS_INIT_TRUST_KEY_UNKNOWN;
}

int pros_init_trust_store_selftest(void)
{
    static const uint8_t unknown_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0x50u, 0x52u, 0x4fu, 0x53u, 0x2du, 0x49u, 0x4eu, 0x49u,
        0x54u, 0x2du, 0x54u, 0x45u, 0x53u, 0x54u, 0x01u, 0x00u
    };
    const uint8_t *public_key = (const uint8_t *)1;

    if (pros_init_trust_key_lookup(
            unknown_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &public_key) != PROS_INIT_TRUST_KEY_UNKNOWN)
        return -1;
    if (public_key != 0)
        return -2;
    if (pros_init_trust_key_lookup(
            0, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &public_key) != PROS_INIT_TRUST_KEY_EINVAL)
        return -3;
    if (pros_init_trust_key_lookup(
            unknown_key_id, (enum pros_init_key_purpose)0u,
            &public_key) != PROS_INIT_TRUST_KEY_EINVAL)
        return -4;
    if (pros_init_trust_key_lookup(
            unknown_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            0) != PROS_INIT_TRUST_KEY_EINVAL)
        return -5;

    static const uint8_t project_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0x94u, 0x9eu, 0xcfu, 0x90u, 0x9fu, 0x6cu, 0x48u, 0x64u,
        0x79u, 0xecu, 0x9fu, 0x3bu, 0xc1u, 0x06u, 0x58u, 0xd2u
    };
    static const uint8_t project_public_key[32] = {
        0x4du, 0xe6u, 0x6au, 0x78u, 0xf1u, 0x0fu, 0x70u, 0xb3u,
        0x9bu, 0x9cu, 0x82u, 0x4au, 0xddu, 0xc1u, 0x9au, 0xe2u,
        0x12u, 0x67u, 0x16u, 0x03u, 0x43u, 0xe9u, 0x18u, 0xc7u,
        0x6du, 0x85u, 0x66u, 0xb1u, 0x72u, 0x29u, 0xb5u, 0xd5u
    };
    const uint8_t *project_key = 0;
    if (pros_init_trust_key_lookup(
            project_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &project_key) != PROS_INIT_TRUST_KEY_OK)
        return -6;
    if (!project_key ||
        !bytes_equal(project_key, project_public_key, sizeof(project_public_key)))
        return -7;
    {
        const uint8_t *process_key = 0;
        if (pros_init_trust_key_lookup(
                project_key_id, PROS_INIT_KEY_PURPOSE_PROCESS_IMAGE,
                &process_key) != PROS_INIT_TRUST_KEY_OK)
            return -8;
        if (process_key != project_key ||
            !bytes_equal(process_key, project_public_key,
                         sizeof(project_public_key)))
            return -9;
    }
    return 0;
}
