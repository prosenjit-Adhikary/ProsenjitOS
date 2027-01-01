#include "init_trust_store.h"
#include "../../include/abi/capability.h"
#include "../../include/abi/syscall.h"

/*
 * This table contains the single owner-provisioned immutable Ed25519 init
 * public key. Only public verification material is compiled into the kernel.
 *
 * The key ID is the first 16 bytes of SHA-256 over the raw 32-byte public key.
 * Keep the zero sentinel for freestanding C. Never add development, RFC-vector,
 * CI, or private-key material to the production table. PROSENJIT_TEST_BOOT
 * appends synthetic disabled/revoked state fixtures only for negative tests.
 */
struct pros_init_trust_key {
    uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES];
    uint8_t public_key[32];
    uint32_t purpose;
    uint32_t enabled;
    uint32_t revoked;
};

static const struct pros_init_trust_key kernel_trust_keys[] = {
    {{
        0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
        0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
    }, {
        0x4du, 0xe6u, 0x6au, 0x78u, 0xf1u, 0x0fu, 0x70u, 0xb3u,
        0x9bu, 0x9eu, 0x52u, 0x4au, 0xddu, 0xc1u, 0x9au, 0xe2u,
        0x12u, 0x67u, 0x16u, 0x03u, 0x43u, 0xe9u, 0x18u, 0xc7u,
        0x6du, 0x85u, 0x66u, 0xb1u, 0x72u, 0x29u, 0xb5u, 0xd5u
    }, PROS_INIT_KEY_PURPOSE_INIT_IMAGE, 1u, 0u},
#if defined(PROSENJIT_TEST_BOOT)
    /* Synthetic state fixtures exist only in the test boot; never in release. */
    {{
        0xa1u, 0xa2u, 0xa3u, 0xa4u, 0xa5u, 0xa6u, 0xa7u, 0xa8u,
        0xa9u, 0xaau, 0xabu, 0xacu, 0xadu, 0xaeu, 0xafu, 0xb0u
    }, {0u}, PROS_INIT_KEY_PURPOSE_INIT_IMAGE, 0u, 0u},
    {{
        0xb1u, 0xb2u, 0xb3u, 0xb4u, 0xb5u, 0xb6u, 0xb7u, 0xb8u,
        0xb9u, 0xbau, 0xbbu, 0xbcu, 0xbdu, 0xbeu, 0xbfu, 0xc0u
    }, {0u}, PROS_INIT_KEY_PURPOSE_INIT_IMAGE, 1u, 1u},
#define PROS_INIT_TRUST_KEY_COUNT 3u
#else
#define PROS_INIT_TRUST_KEY_COUNT 1u
#endif
    {{0u}, {0u}, 0u, 0u, 0u}
};

/* Artifact ceilings and system policy are independent intersections. */
#define INIT_ARTIFACT_HELD_CAPS \
    (PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE | \
     PROSENJIT_CAP_EXECUTE | PROSENJIT_CAP_DUPLICATE)
#define INIT_SYSTEM_HELD_CAPS \
    (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN & ~PROSENJIT_CAP_TRANSFER)
#define INIT_ARTIFACT_DELEGABLE_CAPS \
    (PROSENJIT_CAP_READ | PROSENJIT_CAP_EXECUTE)
#define INIT_SYSTEM_DELEGATION_CAPS \
    (PROSENJIT_CAP_READ | PROSENJIT_CAP_EXECUTE)
#define INIT_ARTIFACT_HELD_SYSCALLS \
    (PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_GET_VERSION) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_HANDLE_CLOSE) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_HANDLE_DUP) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_IPC_SEND) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_IPC_RECEIVE))
#define INIT_SYSTEM_HELD_SYSCALLS INIT_ARTIFACT_HELD_SYSCALLS
#define INIT_ARTIFACT_DELEGABLE_SYSCALLS \
    (PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_GET_VERSION) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_HANDLE_CLOSE) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_HANDLE_DUP) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_IPC_SEND) | \
     PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_IPC_RECEIVE))
#define INIT_SYSTEM_DELEGATION_SYSCALLS INIT_ARTIFACT_DELEGABLE_SYSCALLS

#define INIT_POLICY_HELD_CAPS (INIT_ARTIFACT_HELD_CAPS & INIT_SYSTEM_HELD_CAPS)
#define INIT_POLICY_DELEGABLE_CAPS \
    (INIT_ARTIFACT_DELEGABLE_CAPS & INIT_SYSTEM_DELEGATION_CAPS)
#define INIT_POLICY_HELD_SYSCALLS \
    (INIT_ARTIFACT_HELD_SYSCALLS & INIT_SYSTEM_HELD_SYSCALLS)
#define INIT_POLICY_DELEGABLE_SYSCALLS \
    (INIT_ARTIFACT_DELEGABLE_SYSCALLS & INIT_SYSTEM_DELEGATION_SYSCALLS)

/*
 * Stable v1 identity for the root supervisor artifact: "PROSENJITOSINIT" + 1.
 * New artifacts require a kernel policy entry; unknown IDs are denied.
 */
static const uint8_t init_artifact_id_v1[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES] = {
    0x50u, 0x52u, 0x4fu, 0x53u, 0x45u, 0x4eu, 0x4au, 0x49u,
    0x54u, 0x4fu, 0x53u, 0x49u, 0x4eu, 0x49u, 0x54u, 0x01u
};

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
        bytes_are_zero(key_id, PROS_INIT_MANIFEST_KEY_ID_BYTES))
        return PROS_INIT_TRUST_KEY_EINVAL;

    /* Always clear the output before any purpose or lookup rejection. */
    *public_key = 0;
    if (purpose != PROS_INIT_KEY_PURPOSE_INIT_IMAGE &&
        purpose != PROS_INIT_KEY_PURPOSE_NATIVE_APP &&
        purpose != PROS_INIT_KEY_PURPOSE_DRIVER &&
        purpose != PROS_INIT_KEY_PURPOSE_PACKAGE)
        return PROS_INIT_TRUST_KEY_EINVAL;

    for (uint32_t i = 0u; i != PROS_INIT_TRUST_KEY_COUNT; ++i) {
        const struct pros_init_trust_key *entry = &kernel_trust_keys[i];
        if (!bytes_equal(key_id, entry->key_id,
                         PROS_INIT_MANIFEST_KEY_ID_BYTES))
            continue;
        if (entry->purpose != (uint32_t)purpose)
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

int pros_init_artifact_release_sequence_check(uint64_t minimum_release_sequence,
                                              uint64_t release_sequence)
{
    if (minimum_release_sequence == 0u || release_sequence == 0u)
        return PROS_INIT_ARTIFACT_POLICY_EINVAL;
    return release_sequence < minimum_release_sequence
        ? PROS_INIT_ARTIFACT_POLICY_ROLLBACK
        : PROS_INIT_ARTIFACT_POLICY_OK;
}

int pros_init_artifact_policy_lookup(
    const uint8_t artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES],
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    uint16_t purpose, uint64_t release_sequence,
    uint64_t requested_held_capabilities,
    uint64_t requested_syscalls,
    struct pros_init_artifact_policy *policy_out)
{
    static const uint8_t init_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
        0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
    };
    if (!artifact_id || !key_id || !policy_out || release_sequence == 0u)
        return PROS_INIT_ARTIFACT_POLICY_EINVAL;
    *policy_out = (struct pros_init_artifact_policy){0};
    if (!bytes_equal(artifact_id, init_artifact_id_v1,
                     PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES))
        return PROS_INIT_ARTIFACT_POLICY_UNKNOWN;
    if (!bytes_equal(key_id, init_key_id, PROS_INIT_MANIFEST_KEY_ID_BYTES))
        return PROS_INIT_ARTIFACT_POLICY_KEY;
    if (purpose != PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE)
        return PROS_INIT_ARTIFACT_POLICY_PURPOSE;

    const uint8_t *public_key = 0;
    int key_rc = pros_init_trust_key_lookup(
        key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &public_key);
    if (key_rc == PROS_INIT_TRUST_KEY_DISABLED)
        return PROS_INIT_ARTIFACT_POLICY_DISABLED;
    if (key_rc == PROS_INIT_TRUST_KEY_REVOKED)
        return PROS_INIT_ARTIFACT_POLICY_REVOKED;
    if (key_rc != PROS_INIT_TRUST_KEY_OK || !public_key)
        return PROS_INIT_ARTIFACT_POLICY_KEY;

    const uint64_t minimum_release_sequence =
        PROS_INIT_MANIFEST_MIN_RELEASE_SEQUENCE_INIT_IMAGE;
    int release_rc = pros_init_artifact_release_sequence_check(
        minimum_release_sequence, release_sequence);
    if (release_rc != PROS_INIT_ARTIFACT_POLICY_OK)
        return release_rc;
    if ((requested_held_capabilities & ~INIT_POLICY_HELD_CAPS) != 0u)
        return PROS_INIT_ARTIFACT_POLICY_CAPS;
    if ((requested_syscalls & ~INIT_POLICY_HELD_SYSCALLS) != 0u)
        return PROS_INIT_ARTIFACT_POLICY_SYSCALLS;

    policy_out->minimum_release_sequence = minimum_release_sequence;
    policy_out->held_capability_ceiling = INIT_POLICY_HELD_CAPS;
    policy_out->delegable_capability_ceiling = INIT_POLICY_DELEGABLE_CAPS;
    policy_out->held_syscall_ceiling = INIT_POLICY_HELD_SYSCALLS;
    policy_out->delegable_syscall_ceiling = INIT_POLICY_DELEGABLE_SYSCALLS;
    policy_out->public_key = public_key;
    return PROS_INIT_ARTIFACT_POLICY_OK;
}

int pros_init_artifact_derive_child_authority(
    const struct pros_init_artifact_policy *child_policy,
    uint64_t parent_delegable_capabilities,
    uint64_t parent_delegable_syscalls,
    uint64_t requested_held_capabilities,
    uint64_t requested_syscalls,
    struct pros_init_child_authority *authority_out)
{
    if (!child_policy || !authority_out ||
        child_policy->minimum_release_sequence == 0u ||
        !child_policy->public_key)
        return PROS_INIT_ARTIFACT_POLICY_EINVAL;
    *authority_out = (struct pros_init_child_authority){0};
    if ((requested_held_capabilities &
         ~child_policy->held_capability_ceiling) != 0u)
        return PROS_INIT_ARTIFACT_POLICY_CAPS;
    if ((requested_syscalls & ~child_policy->held_syscall_ceiling) != 0u)
        return PROS_INIT_ARTIFACT_POLICY_SYSCALLS;

    /*
     * N-24: the child receives only requested rights that are both allowed by
     * its own artifact policy and delegated by its parent. N-26: v1 children
     * never receive onward-delegation authority.
     */
    authority_out->held_capabilities =
        requested_held_capabilities &
        child_policy->held_capability_ceiling &
        parent_delegable_capabilities;
    authority_out->held_syscalls =
        requested_syscalls & child_policy->held_syscall_ceiling &
        parent_delegable_syscalls;
    authority_out->delegable_capabilities = 0u;
    authority_out->delegable_syscalls = 0u;
    return PROS_INIT_ARTIFACT_POLICY_OK;
}

#if defined(PROSENJIT_TEST_BOOT) || defined(PROSENJIT_TRUST_STORE_TEST)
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
    static const uint8_t retired_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0x94u, 0x9eu, 0xcfu, 0x90u, 0x9fu, 0x6cu, 0x48u, 0x64u,
        0x79u, 0xecu, 0x9fu, 0x3bu, 0xc1u, 0x06u, 0x58u, 0xd2u
    };
    static const uint8_t malformed_candidate_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xa9u, 0x65u, 0xe0u, 0x3fu, 0x7du, 0x0au, 0xeeu, 0xe4u,
        0x12u, 0x4du, 0xbfu, 0xbfu, 0x3fu, 0xf1u, 0xc3u, 0xe9u
    };
    if (pros_init_trust_key_lookup(
            retired_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &public_key) != PROS_INIT_TRUST_KEY_UNKNOWN || public_key != 0)
        return -3;
    if (pros_init_trust_key_lookup(
            malformed_candidate_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &public_key) != PROS_INIT_TRUST_KEY_UNKNOWN || public_key != 0)
        return -4;
    if (pros_init_trust_key_lookup(
            0, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &public_key) != PROS_INIT_TRUST_KEY_EINVAL)
        return -5;
    if (pros_init_trust_key_lookup(
            unknown_key_id, (enum pros_init_key_purpose)0u,
            &public_key) != PROS_INIT_TRUST_KEY_EINVAL)
        return -6;
    if (pros_init_trust_key_lookup(
            unknown_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            0) != PROS_INIT_TRUST_KEY_EINVAL)
        return -7;

    static const uint8_t project_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
        0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
    };
    static const uint8_t project_public_key[32] = {
        0x4du, 0xe6u, 0x6au, 0x78u, 0xf1u, 0x0fu, 0x70u, 0xb3u,
        0x9bu, 0x9eu, 0x52u, 0x4au, 0xddu, 0xc1u, 0x9au, 0xe2u,
        0x12u, 0x67u, 0x16u, 0x03u, 0x43u, 0xe9u, 0x18u, 0xc7u,
        0x6du, 0x85u, 0x66u, 0xb1u, 0x72u, 0x29u, 0xb5u, 0xd5u
    };
    const uint8_t *project_key = 0;
    if (pros_init_trust_key_lookup(
            project_key_id, PROS_INIT_KEY_PURPOSE_INIT_IMAGE,
            &project_key) != PROS_INIT_TRUST_KEY_OK)
        return -8;
    if (!project_key ||
        !bytes_equal(project_key, project_public_key, sizeof(project_public_key)))
        return -9;

    static const uint8_t init_artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES] = {
        0x50u, 0x52u, 0x4fu, 0x53u, 0x45u, 0x4eu, 0x4au, 0x49u,
        0x54u, 0x4fu, 0x53u, 0x49u, 0x4eu, 0x49u, 0x54u, 0x01u
    };
    struct pros_init_artifact_policy policy;
    if (pros_init_artifact_policy_lookup(
            init_artifact_id, project_key_id,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 1u,
            0x03u, 0x09u, &policy) !=
            PROS_INIT_ARTIFACT_POLICY_OK ||
        policy.held_capability_ceiling != INIT_POLICY_HELD_CAPS ||
        policy.delegable_capability_ceiling != INIT_POLICY_DELEGABLE_CAPS ||
        policy.held_syscall_ceiling != INIT_POLICY_HELD_SYSCALLS ||
        policy.delegable_syscall_ceiling != INIT_POLICY_DELEGABLE_SYSCALLS ||
        policy.public_key != project_key)
        return -10;

    /* The immutable init signer must never authenticate native applications. */
    const uint8_t *app_purpose_key = (const uint8_t *)1;
    if (pros_init_trust_key_lookup(
            project_key_id, PROS_INIT_KEY_PURPOSE_NATIVE_APP,
            &app_purpose_key) != PROS_INIT_TRUST_KEY_WRONG_PURPOSE ||
        app_purpose_key != 0)
        return -19;
    if (pros_init_artifact_policy_lookup(
            init_artifact_id, project_key_id,
            PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP, 1u,
            0u, 0u, &policy) != PROS_INIT_ARTIFACT_POLICY_PURPOSE)
        return -20;
    if (pros_init_artifact_policy_lookup(
            unknown_key_id, project_key_id,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 1u,
            0u, 0u, &policy) != PROS_INIT_ARTIFACT_POLICY_UNKNOWN)
        return -11;
    if (pros_init_artifact_policy_lookup(
            init_artifact_id, project_key_id,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 1u,
            0x20u, 0u, &policy) != PROS_INIT_ARTIFACT_POLICY_CAPS)
        return -12;
    if (pros_init_artifact_policy_lookup(
            init_artifact_id, project_key_id,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 1u,
            0u, 0x40u, &policy) != PROS_INIT_ARTIFACT_POLICY_SYSCALLS)
        return -13;

    if (pros_init_artifact_release_sequence_check(7u, 6u) !=
            PROS_INIT_ARTIFACT_POLICY_ROLLBACK ||
        pros_init_artifact_release_sequence_check(7u, 7u) !=
            PROS_INIT_ARTIFACT_POLICY_OK ||
        pros_init_artifact_release_sequence_check(7u, 0u) !=
            PROS_INIT_ARTIFACT_POLICY_EINVAL)
        return -18;

    struct pros_init_artifact_policy child_policy = {
        .minimum_release_sequence = 1u,
        .held_capability_ceiling = 0x07u,
        .delegable_capability_ceiling = 0x07u,
        .held_syscall_ceiling = 0x0fu,
        .delegable_syscall_ceiling = 0x0fu,
        .public_key = project_key
    };
    struct pros_init_child_authority child_authority;
    if (pros_init_artifact_derive_child_authority(
            &child_policy, 0x03u, 0x05u, 0x07u, 0x0fu,
            &child_authority) != PROS_INIT_ARTIFACT_POLICY_OK ||
        child_authority.held_capabilities != 0x03u ||
        child_authority.held_syscalls != 0x05u ||
        child_authority.delegable_capabilities != 0u ||
        child_authority.delegable_syscalls != 0u)
        return -17;
    if (pros_init_artifact_policy_lookup(
            init_artifact_id, unknown_key_id,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, 1u,
            0u, 0u, &policy) != PROS_INIT_ARTIFACT_POLICY_KEY)
        return -15;
#if defined(PROSENJIT_TEST_BOOT)
    static const uint8_t disabled_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xa1u, 0xa2u, 0xa3u, 0xa4u, 0xa5u, 0xa6u, 0xa7u, 0xa8u,
        0xa9u, 0xaau, 0xabu, 0xacu, 0xadu, 0xaeu, 0xafu, 0xb0u
    };
    static const uint8_t revoked_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xb1u, 0xb2u, 0xb3u, 0xb4u, 0xb5u, 0xb6u, 0xb7u, 0xb8u,
        0xb9u, 0xbau, 0xbbu, 0xbcu, 0xbdu, 0xbeu, 0xbfu, 0xc0u
    };
    const uint8_t *fixture_key = 0;
    if (pros_init_trust_key_lookup(disabled_key_id,
            PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &fixture_key) !=
            PROS_INIT_TRUST_KEY_DISABLED ||
        pros_init_trust_key_lookup(revoked_key_id,
            PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &fixture_key) !=
            PROS_INIT_TRUST_KEY_REVOKED)
        return -16;
#endif
    return 0;
}
#endif
