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

/*
 * Returns a pointer to immutable kernel-owned Ed25519 verification bytes.
 * The returned key is never copied from a manifest or caller buffer.
 * The production table contains only the owner-provisioned Ed25519 init key;
 * all unknown identifiers and wrong purposes fail closed.
 */
int pros_init_trust_key_lookup(
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    enum pros_init_key_purpose purpose,
    const uint8_t **public_key);

#if defined(PROSENJIT_TEST_BOOT) || defined(PROSENJIT_TRUST_STORE_TEST)
int pros_init_trust_store_selftest(void);
#endif

#endif
