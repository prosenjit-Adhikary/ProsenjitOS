#ifndef PROSENJIT_INIT_TRUST_STORE_H
#define PROSENJIT_INIT_TRUST_STORE_H

#include <stdint.h>
#include "init_manifest.h"

enum pros_init_key_purpose {
    PROS_INIT_KEY_PURPOSE_INIT_IMAGE = 1u
};

enum pros_init_trust_result {
    PROS_INIT_TRUST_KEY_OK = 0,
    PROS_INIT_TRUST_KEY_EINVAL = -1,
    PROS_INIT_TRUST_KEY_UNKNOWN = -2,
    PROS_INIT_TRUST_KEY_WRONG_PURPOSE = -3,
    PROS_INIT_TRUST_KEY_DISABLED = -4,
    PROS_INIT_TRUST_KEY_REVOKED = -5
};

enum pros_init_execution_policy_result {
    PROS_INIT_EXECUTION_POLICY_OK = 0,
    PROS_INIT_EXECUTION_POLICY_EINVAL = -20,
    PROS_INIT_EXECUTION_POLICY_KEY = -22,
    PROS_INIT_EXECUTION_POLICY_PURPOSE = -23,
    PROS_INIT_EXECUTION_POLICY_DISABLED = -24,
    PROS_INIT_EXECUTION_POLICY_REVOKED = -25,
    PROS_INIT_EXECUTION_POLICY_ROLLBACK = -26,
    PROS_INIT_EXECUTION_POLICY_CAPS = -27,
    PROS_INIT_EXECUTION_POLICY_SYSCALLS = -28
};

struct pros_init_execution_policy {
    uint64_t minimum_release_sequence;
    uint64_t held_capability_ceiling;
    uint64_t delegable_capability_ceiling;
    uint64_t held_syscall_ceiling;
    uint64_t delegable_syscall_ceiling;
    const uint8_t *public_key;
};

struct pros_init_child_authority {
    uint64_t held_capabilities;
    uint64_t delegable_capabilities;
    uint64_t held_syscalls;
    uint64_t delegable_syscalls;
};

int pros_init_trust_key_lookup(
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    enum pros_init_key_purpose purpose,
    const uint8_t **public_key);

#if defined(PROSENJIT_TEST_BOOT) || defined(PROSENJIT_ENABLE_TRUST_STORE_SELFTEST)
int pros_init_trust_store_selftest(void);
#endif

/*
 * Select immutable kernel policy by purpose and signer. The v2 manifest
 * intentionally carries no artifact ID or caller-controlled authority masks.
 */
int pros_init_execution_policy_lookup(
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    uint16_t purpose, uint64_t release_sequence,
    struct pros_init_execution_policy *policy_out);

int pros_init_artifact_derive_child_authority(
    const struct pros_init_execution_policy *child_policy,
    uint64_t parent_delegable_capabilities,
    uint64_t parent_delegable_syscalls,
    uint64_t requested_held_capabilities,
    uint64_t requested_syscalls,
    struct pros_init_child_authority *authority_out);

int pros_init_execution_release_sequence_check(
    uint64_t minimum_release_sequence, uint64_t release_sequence);

#endif
