#include "security_admission.h"
#include "security_signature.h"

#include <stdint.h>
#include "security_provider.h"
#include "health.h"

#define PROS_EXECUTABLE_TRUST_MAX_ENTRIES 64u

struct pros_executable_trust_entry {
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    uint32_t transient_refs;
    uint8_t permanent;
    uint8_t occupied;
};

static struct pros_executable_trust_entry
    executable_trust_entries[PROS_EXECUTABLE_TRUST_MAX_ENTRIES];
static uint8_t executable_trust_lock;

static uint64_t executable_trust_acquire(void)
{
    uint64_t irq_flags;
    /*
     * The kernel is currently UP. Disable local interrupts before taking the
     * atomic lock so an interrupt handler cannot spin on a lock held by the
     * interrupted context. The atomic flag remains the cross-CPU primitive
     * for a future SMP implementation.
     */
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) :: "memory");
    while (__atomic_test_and_set(&executable_trust_lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void executable_trust_release(uint64_t irq_flags)
{
    __atomic_clear(&executable_trust_lock, __ATOMIC_RELEASE);
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static int executable_digest_equal(
    const uint8_t a[PROS_FILE_SHA256_BYTES],
    const uint8_t b[PROS_FILE_SHA256_BYTES])
{
    uint8_t difference = 0u;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        difference |= (uint8_t)(a[i] ^ b[i]);
    return difference == 0u;
}

int pros_executable_trust_grant_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    uint32_t free_slot = PROS_EXECUTABLE_TRUST_MAX_ENTRIES;
    if (!digest)
        return -1;

    uint64_t irq_flags = executable_trust_acquire();
    for (uint32_t i = 0u; i < PROS_EXECUTABLE_TRUST_MAX_ENTRIES; ++i) {
        if (executable_trust_entries[i].occupied) {
            if (executable_digest_equal(
                    executable_trust_entries[i].digest, digest)) {
                executable_trust_entries[i].permanent = 1u;
                executable_trust_release(irq_flags);
                return 0; /* Idempotent permanent exact grant. */
            }
        } else if (free_slot == PROS_EXECUTABLE_TRUST_MAX_ENTRIES) {
            free_slot = i;
        }
    }
    if (free_slot == PROS_EXECUTABLE_TRUST_MAX_ENTRIES) {
        executable_trust_release(irq_flags);
        return -2;
    }
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        executable_trust_entries[free_slot].digest[i] = digest[i];
    executable_trust_entries[free_slot].transient_refs = 0u;
    executable_trust_entries[free_slot].permanent = 1u;
    __atomic_store_n(&executable_trust_entries[free_slot].occupied, 1u,
                     __ATOMIC_RELEASE);
    executable_trust_release(irq_flags);
    return 0;
}

int pros_executable_trust_revoke_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    if (!digest)
        return -1;
    uint64_t irq_flags = executable_trust_acquire();
    for (uint32_t i = 0u; i < PROS_EXECUTABLE_TRUST_MAX_ENTRIES; ++i) {
        if (executable_trust_entries[i].occupied &&
            executable_digest_equal(executable_trust_entries[i].digest,
                                    digest)) {
            executable_trust_entries[i].permanent = 0u;
            if (executable_trust_entries[i].transient_refs == 0u) {
                __atomic_store_n(&executable_trust_entries[i].occupied, 0u,
                                 __ATOMIC_RELEASE);
                for (uint32_t j = 0u; j < PROS_FILE_SHA256_BYTES; ++j)
                    executable_trust_entries[i].digest[j] = 0u;
            }
            executable_trust_release(irq_flags);
            return 0;
        }
    }
    executable_trust_release(irq_flags);
    return -2;
}
 
int pros_executable_trust_acquire_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    uint32_t free_slot = PROS_EXECUTABLE_TRUST_MAX_ENTRIES;
    if (!digest)
        return -1;

    uint64_t irq_flags = executable_trust_acquire();
    for (uint32_t i = 0u; i < PROS_EXECUTABLE_TRUST_MAX_ENTRIES; ++i) {
        if (executable_trust_entries[i].occupied) {
            if (executable_digest_equal(
                    executable_trust_entries[i].digest, digest)) {
                if (executable_trust_entries[i].transient_refs == UINT32_MAX) {
                    executable_trust_release(irq_flags);
                    return -2;
                }
                ++executable_trust_entries[i].transient_refs;
                executable_trust_release(irq_flags);
                return 0;
            }
        } else if (free_slot == PROS_EXECUTABLE_TRUST_MAX_ENTRIES) {
            free_slot = i;
        }
    }
    if (free_slot == PROS_EXECUTABLE_TRUST_MAX_ENTRIES) {
        executable_trust_release(irq_flags);
        return -3;
    }
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        executable_trust_entries[free_slot].digest[i] = digest[i];
    executable_trust_entries[free_slot].transient_refs = 1u;
    executable_trust_entries[free_slot].permanent = 0u;
    __atomic_store_n(&executable_trust_entries[free_slot].occupied, 1u,
                     __ATOMIC_RELEASE);
    executable_trust_release(irq_flags);
    return 0;
}

int pros_executable_trust_release_digest(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    if (!digest)
        return -1;
    uint64_t irq_flags = executable_trust_acquire();
    for (uint32_t i = 0u; i < PROS_EXECUTABLE_TRUST_MAX_ENTRIES; ++i) {
        if (executable_trust_entries[i].occupied &&
            executable_digest_equal(executable_trust_entries[i].digest,
                                    digest)) {
            if (executable_trust_entries[i].transient_refs == 0u) {
                executable_trust_release(irq_flags);
                return -2;
            }
            --executable_trust_entries[i].transient_refs;
            if (executable_trust_entries[i].transient_refs == 0u &&
                !executable_trust_entries[i].permanent) {
                __atomic_store_n(&executable_trust_entries[i].occupied, 0u,
                                 __ATOMIC_RELEASE);
                for (uint32_t j = 0u; j < PROS_FILE_SHA256_BYTES; ++j)
                    executable_trust_entries[i].digest[j] = 0u;
            }
            executable_trust_release(irq_flags);
            return 0;
        }
    }
    executable_trust_release(irq_flags);
    return -3;
}

int pros_executable_trust_digest_is_granted(
    const uint8_t digest[PROS_FILE_SHA256_BYTES])
{
    int found = 0;
    if (!digest)
        return 0;
    uint64_t irq_flags = executable_trust_acquire();
    for (uint32_t i = 0u; i < PROS_EXECUTABLE_TRUST_MAX_ENTRIES; ++i) {
        if (executable_trust_entries[i].occupied &&
            executable_digest_equal(executable_trust_entries[i].digest,
                                    digest)) {
            found = 1;
            break;
        }
    }
    executable_trust_release(irq_flags);
    return found;
}

static int file_admission_evaluate_internal(
    const uint8_t *data, uint64_t length,
    const struct pros_file_security_metadata *input_metadata,
    uint8_t signature_authorized,
    struct pros_file_admission_record *record)
{
    struct pros_file_security_metadata metadata;

    if (!input_metadata || !record || (length != 0u && !data))
        return -1;

    metadata = *input_metadata;
    if (!signature_authorized) {
        /* Generic callers cannot manufacture cryptographic evidence. */
        metadata.signature_valid = 0u;
        metadata.signature_present = 0u;
    }

    pros_sha256(data, length, record->sha256);

    /*
     * local_trusted is never accepted from caller metadata. The only local
     * allow decision is an exact digest match in the kernel-owned trust table.
     */
    metadata.local_trusted =
        pros_executable_trust_digest_is_granted(record->sha256) ? 1u : 0u;

    if (metadata.reputation == PROS_FILE_REPUTATION_UNAVAILABLE)
        metadata.reputation =
            pros_security_provider_reputation(record->sha256);

    {
        int rc = pros_file_admit(&metadata, &record->security);
        if (rc == 0)
            (void)pros_health_record_security(
                0x53454341u, PROS_SECURITY_HEALTH_ADMISSION,
                ((uint64_t)record->security.action << 32) |
                (uint64_t)record->security.state);
        return rc;
    }
}

int pros_file_admission_evaluate(
    const struct pros_file_admission_input *input,
    struct pros_file_admission_record *record)
{
    if (!input)
        return -1;
    return file_admission_evaluate_internal(
        input->data, input->length, &input->metadata, 0u, record);
}

int pros_file_admission_evaluate_signed(
    const uint8_t *data, uint64_t length,
    enum pros_signature_algorithm algorithm,
    const uint8_t *signature, uint64_t signature_length,
    const uint8_t *public_key, uint64_t public_key_length,
    const struct pros_file_security_metadata *metadata,
    struct pros_file_admission_record *record)
{
    struct pros_file_admission_input input;
    enum pros_signature_result signature_result;

    if (!record || (length != 0u && !data) ||
        (signature_length != 0u && !signature) ||
        (public_key_length != 0u && !public_key) || !metadata)
        return -1;

    if (pros_security_signature_verify(
            algorithm, data, length, signature, signature_length,
            public_key, public_key_length, &signature_result) != 0) {
        (void)pros_health_record_security(
            0x53454341u, PROS_SECURITY_HEALTH_SIGNATURE_FAILURE, 0u);
        return -2;
    }

    if (signature_result != PROS_SIGNATURE_RESULT_VALID)
        (void)pros_health_record_security(
            0x53454341u, PROS_SECURITY_HEALTH_SIGNATURE_FAILURE, 0u);

    /*
     * Do not forward signature flags, local trust, local deny, or reputation
     * claims from this caller into the admission policy. A trusted-key
     * provenance service is not implemented yet. A mathematically valid
     * signature under an arbitrary caller-supplied key therefore remains
     * UNKNOWN; invalid signatures are also quarantined, not called malware.
     */
    input.data = data;
    input.length = length;
    input.metadata = *metadata;
    input.metadata.signature_present = 0u;
    input.metadata.signature_valid = 0u;
    input.metadata.local_trusted = 0u;
    input.metadata.local_denied = 0u;
    input.metadata.reputation = PROS_FILE_REPUTATION_UNAVAILABLE;
    input.metadata.provenance_known = 0u;

    return pros_file_admission_evaluate(&input, record);
}

int pros_file_admission_selftest(void) {
    static const uint8_t data[] = { 'a','b','c' };
    struct pros_file_admission_input input = {
        .data = data,
        .length = 3,
        .metadata = {
            .format_valid = 1,
            .signature_valid = 0,
            .signature_present = 0,
            .local_trusted = 0,
            .local_denied = 0,
            .reputation = PROS_FILE_REPUTATION_CLEAN,
            .provenance_known = 1
        }
    };
    struct pros_file_admission_record record;
    uint8_t trusted_digest[PROS_FILE_SHA256_BYTES];

    /*
     * The provider layer has its own isolated selftest and restores its
     * registry state. Keep this admission selftest independent of provider
     * registration order while still exercising the admission evaluator.
     */
    if (pros_file_admission_evaluate(&input, &record) != 0)
        return -301;
    if (record.security.state != PROS_FILE_UNKNOWN ||
        record.security.action != PROS_FILE_QUARANTINE)
        return -302;

    /*
     * A caller-controlled local_trusted bit cannot authorize this digest.
     * Only an explicit kernel trust-table grant for the exact digest can.
     */
    input.metadata.local_trusted = 1u;
    if (pros_file_admission_evaluate(&input, &record) != 0 ||
        record.security.state != PROS_FILE_UNKNOWN ||
        record.security.action != PROS_FILE_QUARANTINE)
        return -311;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        trusted_digest[i] = record.sha256[i];
    if (pros_executable_trust_grant_digest(trusted_digest) != 0 ||
        pros_executable_trust_grant_digest(trusted_digest) != 0 ||
        pros_file_admission_evaluate(&input, &record) != 0 ||
        record.security.state != PROS_FILE_TRUSTED ||
        record.security.action != PROS_FILE_ALLOW)
        return -312;
    {
        static const uint8_t changed_data[] = { 'a', 'b', 'd' };
        struct pros_file_admission_input changed = input;
        struct pros_file_admission_record changed_record;
        changed.data = changed_data;
        if (pros_file_admission_evaluate(&changed, &changed_record) != 0 ||
            changed_record.security.state != PROS_FILE_UNKNOWN ||
            changed_record.security.action != PROS_FILE_QUARANTINE)
            return -313;
    }
    if (pros_executable_trust_revoke_digest(trusted_digest) != 0 ||
        pros_executable_trust_digest_is_granted(trusted_digest))
        return -314;

    /*
     * Temporary trust holds are refcounted: overlapping admissions of the
     * same content cannot revoke one another's authority prematurely.
     */
    if (pros_executable_trust_acquire_digest(trusted_digest) != 0 ||
        pros_executable_trust_acquire_digest(trusted_digest) != 0 ||
        !pros_executable_trust_digest_is_granted(trusted_digest) ||
        pros_executable_trust_release_digest(trusted_digest) != 0 ||
        !pros_executable_trust_digest_is_granted(trusted_digest) ||
        pros_executable_trust_release_digest(trusted_digest) != 0 ||
        pros_executable_trust_digest_is_granted(trusted_digest))
        return -315;

    /* A temporary hold must not revoke a separate permanent grant. */
    if (pros_executable_trust_grant_digest(trusted_digest) != 0 ||
        pros_executable_trust_acquire_digest(trusted_digest) != 0 ||
        pros_executable_trust_revoke_digest(trusted_digest) != 0 ||
        !pros_executable_trust_digest_is_granted(trusted_digest) ||
        pros_executable_trust_release_digest(trusted_digest) != 0 ||
        pros_executable_trust_digest_is_granted(trusted_digest))
        return -316;

    /* Caller-supplied signature metadata must not create VERIFIED trust. */
    input.metadata.local_trusted = 0u;
    input.metadata.local_denied = 0u;
    input.metadata.signature_valid = 1;
    input.metadata.signature_present = 1;
    if (pros_file_admission_evaluate(&input, &record) != 0)
        return -303;
    if (record.security.state != PROS_FILE_UNKNOWN ||
        record.security.action != PROS_FILE_QUARANTINE)
        return -306;

    input.metadata.local_denied = 1;
    if (pros_file_admission_evaluate(&input, &record) != 0)
        return -305;
    if (record.security.state != PROS_FILE_MALICIOUS ||
        record.security.action != PROS_FILE_BLOCK)
        return -304;

    {
        static const uint8_t ed_key[32] = {
            0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,
            0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,
            0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,
            0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a
        };
        static const uint8_t ed_sig[64] = {
            0xe5,0x56,0x43,0x00,0xc3,0x60,0xac,0x72,
            0x90,0x86,0xe2,0xcc,0x80,0x6e,0x82,0x8a,
            0x84,0x87,0x7f,0x1e,0xb8,0xe5,0xd9,0x74,
            0xd8,0x73,0xe0,0x65,0x22,0x49,0x01,0x55,
            0x5f,0xb8,0x82,0x15,0x90,0xa3,0x3b,0xac,
            0xc6,0x1e,0x39,0x70,0x1c,0xf9,0xb4,0x6b,
            0xd2,0x5b,0xf5,0xf0,0x59,0x5b,0xbe,0x24,
            0x65,0x51,0x41,0x43,0x8e,0x7a,0x10,0x0b
        };
        struct pros_file_security_metadata signed_metadata = {
            .format_valid = 1u,
            .signature_valid = 0u,
            .signature_present = 0u,
            .local_trusted = 1u,
            .local_denied = 0u,
            .reputation = PROS_FILE_REPUTATION_CLEAN,
            .provenance_known = 1u
        };

        /* RFC 8032 test key is NOT a trust anchor. */
        if (pros_file_admission_evaluate_signed(
                0, 0u, PROS_SIGNATURE_ALGORITHM_ED25519,
                ed_sig, sizeof(ed_sig), ed_key, sizeof(ed_key),
                &signed_metadata, &record) != 0)
            return -307;
        if (record.security.state != PROS_FILE_UNKNOWN ||
            record.security.action != PROS_FILE_QUARANTINE ||
            (record.security.evidence & PROS_FILE_EVIDENCE_LOCAL_TRUST) != 0u)
            return -308;

        {
            uint8_t bad_sig[64];
            for (uint32_t i = 0u; i < 64u; ++i)
                bad_sig[i] = ed_sig[i];
            bad_sig[0] ^= 1u;
            if (pros_file_admission_evaluate_signed(
                    0, 0u, PROS_SIGNATURE_ALGORITHM_ED25519,
                    bad_sig, sizeof(bad_sig), ed_key, sizeof(ed_key),
                    &signed_metadata, &record) != 0)
                return -309;
            if (record.security.state != PROS_FILE_UNKNOWN ||
                record.security.action != PROS_FILE_QUARANTINE ||
                (record.security.evidence & PROS_FILE_EVIDENCE_LOCAL_TRUST) != 0u)
                return -310;
        }
    }
    return 0;
}
