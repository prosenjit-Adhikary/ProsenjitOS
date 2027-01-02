#include "security_admission.h"
#include "security_provider.h"
#include "security_signature.h"
#include "health.h"

#include <stdint.h>
#include <stdio.h>

static uint32_t reputation_queries;

enum pros_file_reputation pros_security_provider_reputation(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    if (!digest)
        return PROS_FILE_REPUTATION_MALICIOUS;
    ++reputation_queries;
    return PROS_FILE_REPUTATION_UNAVAILABLE;
}

int pros_security_signature_verify(
    enum pros_signature_algorithm algorithm,
    const uint8_t *data, uint64_t data_length,
    const uint8_t *signature, uint64_t signature_length,
    const uint8_t *public_key, uint64_t public_key_length,
    enum pros_signature_result *result)
{
    if (algorithm != PROS_SIGNATURE_ALGORITHM_ED25519 || !data ||
        data_length == 0u || !signature || signature_length != 64u ||
        !public_key || public_key_length != 32u || !result)
        return -1;
    *result = PROS_SIGNATURE_RESULT_VALID;
    return 0;
}

int pros_health_record_security(uint32_t source, uint32_t code, uint64_t value)
{
    (void)source;
    (void)code;
    (void)value;
    return 0;
}

int main(void)
{
    static const uint8_t message[] = "authoritative-image-digest-domain";
    static const uint8_t signature[64] = {1u};
    static const uint8_t public_key[32] = {2u};
    struct pros_file_security_metadata metadata = {
        .format_valid = 1u,
        .reputation = PROS_FILE_REPUTATION_UNAVAILABLE,
        .reputation_checked = 1u,
        .provenance_known = 1u
    };
    struct pros_file_admission_record record = {0};

    if (pros_file_admission_evaluate_signed(
            message, sizeof(message) - 1u,
            PROS_SIGNATURE_ALGORITHM_ED25519,
            signature, sizeof(signature), public_key, sizeof(public_key),
            &metadata, &record) != 0 ||
        reputation_queries != 0u ||
        record.security.action != PROS_FILE_ALLOW)
        return 1;

    metadata.reputation_checked = 0u;
    if (pros_file_admission_evaluate_signed(
            message, sizeof(message) - 1u,
            PROS_SIGNATURE_ALGORITHM_ED25519,
            signature, sizeof(signature), public_key, sizeof(public_key),
            &metadata, &record) != 0 ||
        reputation_queries != 1u)
        return 2;

    puts("Checked image reputation is not queried again; unavailable reputation remains fail-closed to provider re-query.");
    return 0;
}
