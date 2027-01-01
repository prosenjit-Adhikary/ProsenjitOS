#include "init_trust_store.h"

#include <stdint.h>
#include <stdio.h>

int main(void)
{
    int result = pros_init_trust_store_selftest();
    if (result != 0) {
        fprintf(stderr, "init trust-store selftest failed: %d\n", result);
        return 1;
    }
    static const uint8_t test_disabled_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xa1u, 0xa2u, 0xa3u, 0xa4u, 0xa5u, 0xa6u, 0xa7u, 0xa8u,
        0xa9u, 0xaau, 0xabu, 0xacu, 0xadu, 0xaeu, 0xafu, 0xb0u
    };
    static const uint8_t test_revoked_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
        0xb1u, 0xb2u, 0xb3u, 0xb4u, 0xb5u, 0xb6u, 0xb7u, 0xb8u,
        0xb9u, 0xbau, 0xbbu, 0xbcu, 0xbdu, 0xbeu, 0xbfu, 0xc0u
    };
    const uint8_t *public_key = 0;
    if (pros_init_trust_key_lookup(test_disabled_id,
            PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &public_key) !=
            PROS_INIT_TRUST_KEY_UNKNOWN ||
        pros_init_trust_key_lookup(test_revoked_id,
            PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &public_key) !=
            PROS_INIT_TRUST_KEY_UNKNOWN) {
        fputs("production trust store exposed test-only disabled/revoked keys\\n",
              stderr);
        return 2;
    }
    puts("Init trust-store tests passed (one immutable owner key; test-only keys absent from production).");
    return 0;
}
