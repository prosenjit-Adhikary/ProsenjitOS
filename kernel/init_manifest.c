#include "init_manifest.h"
#include "security_file.h"
#include "init_trust_store.h"
#include "security_signature.h"
#include "process.h"
#include "heap.h"
#include "memory.h"
#include "../../include/abi/capability.h"
#include "../../include/abi/syscall.h"

_Static_assert(PROSENJIT_CAP_ADMIN < (1ULL << 32),
               "manifest capability request field is 32-bit");
_Static_assert(PROSENJIT_SYS_INPUT_READ < 32,
               "manifest syscall request field is 32-bit");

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

static int init_manifest_purpose_known(uint16_t purpose)
{
    return purpose == PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE ||
           purpose == PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP ||
           purpose == PROS_INIT_MANIFEST_PURPOSE_DRIVER ||
           purpose == PROS_INIT_MANIFEST_PURPOSE_PACKAGE;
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
    uint16_t purpose = read_le16(bytes + 18u);
    if (!init_manifest_purpose_known(purpose))
        return PROS_INIT_MANIFEST_EPURPOSE;
    if (bytes_are_zero(bytes + PROS_INIT_MANIFEST_ARTIFACT_ID_OFFSET,
                        PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES))
        return PROS_INIT_MANIFEST_EIDENTITY;
    if (!bytes_are_zero(bytes + PROS_INIT_MANIFEST_RESERVED_OFFSET, 4u))
        return PROS_INIT_MANIFEST_ERESERVED;

    uint64_t requested_held_capabilities =
        read_le64(bytes + PROS_INIT_MANIFEST_HELD_CAPS_OFFSET);
    uint64_t requested_syscalls =
        read_le64(bytes + PROS_INIT_MANIFEST_SYSCALLS_OFFSET);
    if ((requested_held_capabilities & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (requested_syscalls & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u)
        return PROS_INIT_MANIFEST_EIDENTITY;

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
    manifest->purpose = purpose;
    manifest->image_bytes = image_bytes;
    manifest->abi_major = abi_major;
    manifest->abi_minor = abi_minor;
    manifest->release_sequence = release_sequence;
    manifest->key_id = bytes + 44u;
    manifest->image_sha256 = bytes + 60u;
    manifest->artifact_id = bytes + PROS_INIT_MANIFEST_ARTIFACT_ID_OFFSET;
    manifest->requested_held_capabilities = requested_held_capabilities;
    manifest->requested_syscalls = requested_syscalls;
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
    static const uint8_t init_image_domain[] =
        "ProsenjitOS:execution-manifest:v3:INIT_IMAGE";
    static const uint8_t native_app_domain[] =
        "ProsenjitOS:execution-manifest:v3:NATIVE_APP";
    static const uint8_t driver_domain[] =
        "ProsenjitOS:execution-manifest:v3:DRIVER";
    static const uint8_t package_domain[] =
        "ProsenjitOS:execution-manifest:v3:PACKAGE";
    const uint8_t *domain = 0;
    uint32_t domain_length = 0u;

    if (!manifest || !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature !=
            manifest->canonical_bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        !output || !output_length)
        return PROS_INIT_MANIFEST_EINVAL;

    if (manifest->version != PROS_INIT_MANIFEST_VERSION ||
        manifest->algorithm != PROS_INIT_MANIFEST_ALGORITHM_ED25519 ||
        read_le16(manifest->canonical_bytes + 18u) != manifest->purpose)
        return PROS_INIT_MANIFEST_EINVAL;

    switch (manifest->purpose) {
    case PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE:
        domain = init_image_domain;
        domain_length = (uint32_t)sizeof(init_image_domain);
        break;
    case PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP:
        domain = native_app_domain;
        domain_length = (uint32_t)sizeof(native_app_domain);
        break;
    case PROS_INIT_MANIFEST_PURPOSE_DRIVER:
        domain = driver_domain;
        domain_length = (uint32_t)sizeof(driver_domain);
        break;
    case PROS_INIT_MANIFEST_PURPOSE_PACKAGE:
        domain = package_domain;
        domain_length = (uint32_t)sizeof(package_domain);
        break;
    default:
        return PROS_INIT_MANIFEST_EPURPOSE;
    }

    const uint32_t required =
        domain_length + PROS_INIT_MANIFEST_SIGNATURE_OFFSET;
    uint8_t message[PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX];
    if (required > sizeof(message) || output_capacity < required)
        return PROS_INIT_MANIFEST_EOUTPUT;

    /* sizeof(domain) includes the required terminating NUL byte. */
    for (uint32_t i = 0u; i < domain_length; ++i)
        message[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_SIGNATURE_OFFSET; ++i)
        message[domain_length + i] = manifest->canonical_bytes[i];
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
    /* Artifact and key-purpose policy below is the sole execution authority. */
    if (verified.purpose != PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE &&
        verified.purpose != PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP)
        return PROS_INIT_MANIFEST_EKEY_POLICY;
    struct pros_init_artifact_policy artifact_policy;
    int policy_rc = pros_init_artifact_policy_lookup(
        verified.artifact_id, verified.key_id, verified.purpose,
        verified.release_sequence, verified.requested_held_capabilities,
        verified.requested_syscalls, &artifact_policy);
    if (policy_rc == PROS_INIT_ARTIFACT_POLICY_UNKNOWN)
        return PROS_INIT_MANIFEST_EIDENTITY;
    if (policy_rc == PROS_INIT_ARTIFACT_POLICY_ROLLBACK)
        return PROS_INIT_MANIFEST_EANTIROLLBACK;
    if (policy_rc != PROS_INIT_ARTIFACT_POLICY_OK)
        return PROS_INIT_MANIFEST_EKEY_POLICY;
    public_key = artifact_policy.public_key;

    /* A valid signature cannot authorize an ABI this kernel does not implement. */
    if (verified.abi_major != PROS_INIT_ABI_MAJOR ||
        verified.abi_minor > PROS_INIT_ABI_MINOR)
        return PROS_INIT_MANIFEST_EABI_UNSUPPORTED;
    if (!pros_init_manifest_matches_image(&verified, image, image_length))
        return PROS_INIT_MANIFEST_EIMAGE_MISMATCH;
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

#define PROS_INIT_AUTH_SLOTS 8u
struct init_auth_record {
    uint64_t id;
    const struct pros_process *target_process;
    const uint8_t *source_image;
    uint8_t *verified_snapshot;
    uint64_t image_length;
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES];
    uint8_t artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES];
    uint64_t held_capabilities;
    uint64_t delegable_capabilities;
    uint64_t held_syscalls;
    uint64_t delegable_syscalls;
    uint8_t execution_authority_valid;
    uint16_t purpose;
    uint64_t release_sequence;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t active;
};
static struct init_auth_record init_auth_records[PROS_INIT_AUTH_SLOTS];
static volatile uint32_t init_auth_lock;
static uint64_t init_auth_next_id = 1u;

static void init_auth_lock_acquire(void)
{
    while (__atomic_exchange_n(&init_auth_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&init_auth_lock, __ATOMIC_RELAXED) != 0u) { }
    }
}
static void init_auth_lock_release(void)
{
    __atomic_store_n(&init_auth_lock, 0u, __ATOMIC_RELEASE);
}
static int init_auth_equal(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < n; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}
static void init_auth_record_clear(struct init_auth_record *r)
{
    r->id = 0u;
    r->target_process = 0;
    r->source_image = 0;
    r->verified_snapshot = 0;
    r->image_length = 0u;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        r->digest[i] = 0u;
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_KEY_ID_BYTES; ++i)
        r->key_id[i] = 0u;
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES; ++i)
        r->artifact_id[i] = 0u;
    r->held_capabilities = 0u;
    r->delegable_capabilities = 0u;
    r->held_syscalls = 0u;
    r->delegable_syscalls = 0u;
    r->execution_authority_valid = 0u;
    r->purpose = 0u;
    r->release_sequence = 0u;
    r->abi_major = 0u;
    r->abi_minor = 0u;
    r->active = 0u;
}

static void init_auth_snapshot_free(uint8_t *snapshot, uint64_t length)
{
    if (!snapshot)
        return;
    /*
     * Volatile stores prevent the compiler from eliding the wipe before the
     * allocation is returned to the kernel heap.
     */
    volatile uint8_t *bytes = (volatile uint8_t *)snapshot;
    for (uint64_t i = 0u; i < length; ++i)
        bytes[i] = 0u;
    __asm__ volatile ("" : : "r"(snapshot) : "memory");
    kfree(snapshot);
}

static void init_auth_handle_clear(struct pros_init_authorization *a)
{
    const struct pros_process *retained_process = 0;
    uint8_t *snapshot = 0;
    uint64_t snapshot_length = 0u;
    if (!a)
        return;
    uint64_t id = __atomic_exchange_n(&a->id, 0u, __ATOMIC_ACQ_REL);
    if (!id)
        return;
    init_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i) {
        if (init_auth_records[i].active && init_auth_records[i].id == id) {
            retained_process = init_auth_records[i].target_process;
            snapshot = init_auth_records[i].verified_snapshot;
            snapshot_length = init_auth_records[i].image_length;
            init_auth_record_clear(&init_auth_records[i]);
            break;
        }
    }
    init_auth_lock_release();
    /* Never free memory or release an object while the authorization lock is held. */
    init_auth_snapshot_free(snapshot, snapshot_length);
    if (retained_process)
        (void)object_release((struct pros_object *)&retained_process->object);
}
void pros_init_authorization_clear(
    struct pros_init_authorization *authorization)
{
    init_auth_handle_clear(authorization);
}

static int init_auth_issue(struct pros_init_authorization *a,
    const struct pros_process *target_process, const uint8_t *source_image,
    uint8_t *verified_snapshot, uint64_t length,
    const uint8_t digest[PROS_FILE_SHA256_BYTES], uint64_t sequence,
    uint16_t purpose,
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    const uint8_t artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES],
    uint32_t abi_major, uint32_t abi_minor)
{
    if (!a || !target_process || !source_image || !verified_snapshot ||
        !length || !digest || !sequence ||
        (purpose != PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE &&
         purpose != PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP) ||
        !key_id || bytes_are_zero(key_id, PROS_INIT_MANIFEST_KEY_ID_BYTES) ||
        !artifact_id || bytes_are_zero(artifact_id, PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES) ||
        !abi_major)
        return -1;
    init_auth_handle_clear(a);
    /*
     * The caller retains snapshot ownership unless this function publishes a
     * token successfully. Once active, the registry owns it until consume or
     * explicit clear; the snapshot is never freed on an unsuccessful issue.
     */
    if (process_authorization_retain((struct pros_process *)target_process) != 0)
        return -3;
    init_auth_lock_acquire();
    uint32_t slot = PROS_INIT_AUTH_SLOTS;
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i) {
        if (!init_auth_records[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_INIT_AUTH_SLOTS ||
        init_auth_next_id == 0u || init_auth_next_id == UINT64_MAX) {
        init_auth_lock_release();
        (void)object_release((struct pros_object *)&target_process->object);
        return -2;
    }
    uint64_t id = init_auth_next_id++;
    struct init_auth_record *r = &init_auth_records[slot];
    r->id = id;
    r->target_process = target_process;
    r->source_image = source_image;
    r->verified_snapshot = verified_snapshot;
    r->image_length = length;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        r->digest[i] = digest[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_KEY_ID_BYTES; ++i)
        r->key_id[i] = key_id[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES; ++i)
        r->artifact_id[i] = artifact_id[i];
    r->held_capabilities = process_allowed_capabilities(target_process);
    r->delegable_capabilities =
        process_allowed_delegable_capabilities(target_process);
    r->held_syscalls = process_allowed_syscalls(target_process);
    r->delegable_syscalls = process_allowed_delegable_syscalls(target_process);
    r->execution_authority_valid =
        __atomic_load_n(&target_process->execution_authority_valid,
                        __ATOMIC_ACQUIRE);
    r->purpose = purpose;
    r->release_sequence = sequence;
    r->abi_major = abi_major;
    r->abi_minor = abi_minor;
    r->active = 1u;
    __atomic_store_n(&a->id, id, __ATOMIC_RELEASE);
    init_auth_lock_release();
    return 0;
}

int pros_init_authorization_consume(struct pros_init_authorization *a,
                                    const struct pros_process *target_process,
                                    const uint8_t *source_image, uint64_t length,
                                    uint16_t expected_purpose,
                                    const uint8_t **verified_image_out,
                                    uint64_t *verified_length_out)
{
    struct init_auth_record copy = {0};
    if (verified_image_out)
        *verified_image_out = 0;
    if (verified_length_out)
        *verified_length_out = 0u;
    if (!a || !verified_image_out || !verified_length_out)
        return 0;
    uint64_t id = __atomic_exchange_n(&a->id, 0u, __ATOMIC_ACQ_REL);
    if (!id)
        return 0;

    int found = 0;
    init_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i) {
        if (init_auth_records[i].active && init_auth_records[i].id == id) {
            copy = init_auth_records[i];
            init_auth_record_clear(&init_auth_records[i]);
            found = 1;
            break;
        }
    }
    init_auth_lock_release();
    if (!found)
        return 0;

    int valid = target_process && copy.target_process == target_process &&
        source_image && copy.source_image == source_image &&
        copy.image_length == length && length != 0u &&
        copy.verified_snapshot != 0 &&
        (expected_purpose == PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE ||
         expected_purpose == PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP) &&
        copy.purpose == expected_purpose &&
        !bytes_are_zero(copy.key_id, PROS_INIT_MANIFEST_KEY_ID_BYTES) &&
        !bytes_are_zero(copy.artifact_id, PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES) &&
        process_allowed_capabilities(target_process) == copy.held_capabilities &&
        process_allowed_delegable_capabilities(target_process) ==
            copy.delegable_capabilities &&
        process_allowed_syscalls(target_process) == copy.held_syscalls &&
        process_allowed_delegable_syscalls(target_process) ==
            copy.delegable_syscalls &&
        __atomic_load_n(&target_process->execution_authority_valid,
                        __ATOMIC_ACQUIRE) == copy.execution_authority_valid;
    if (valid) {
        uint8_t digest[PROS_FILE_SHA256_BYTES];
        /* Re-check the private snapshot, never the caller-owned source buffer. */
        pros_sha256(copy.verified_snapshot, copy.image_length, digest);
        valid = init_auth_equal(digest, copy.digest, PROS_FILE_SHA256_BYTES);
    }

    if (!valid) {
        init_auth_snapshot_free(copy.verified_snapshot, copy.image_length);
        if (copy.target_process)
            (void)object_release((struct pros_object *)&copy.target_process->object);
        return 0;
    }

    /*
     * Transfer both the process lifetime pin and immutable verified snapshot
     * to the authorized ELF loader. It must release them after mapping ends.
     */
    *verified_image_out = copy.verified_snapshot;
    *verified_length_out = copy.image_length;
    return 1;
}

int pros_init_manifest_authorize(const struct pros_init_manifest *manifest,
    struct pros_process *target_process, uint8_t *image,
    uint64_t image_length, struct pros_init_authorization *authorization)
{
    struct pros_init_manifest verified;
    uint8_t manifest_snapshot[PROS_INIT_MANIFEST_BYTES];

    if (authorization)
        init_auth_handle_clear(authorization);
    if (!authorization || !target_process || !manifest ||
        !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        image == 0 || image_length == 0u ||
        image_length > PROS_INIT_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_INIT_MANIFEST_EINVAL;

    /*
     * The image arrived in a kernel-owned staging allocation. Verify it in
     * place, then transfer its exclusive ownership into the one-shot token.
     * The caller must not read, write, or free it after success. This avoids a
     * second image-sized heap allocation while preserving the exact-byte
     * evidence boundary: only this verifier can issue the token, and the
     * caller relinquishes its sole image pointer before the loader maps it.
     */
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_BYTES; ++i)
        manifest_snapshot[i] = manifest->canonical_bytes[i];
    int rc = pros_init_manifest_parse(manifest_snapshot,
        sizeof(manifest_snapshot), &verified);
    if (rc != PROS_INIT_MANIFEST_OK)
        return rc;

    rc = pros_init_manifest_verify(&verified, image, image_length);
    if (rc != PROS_INIT_MANIFEST_OK)
        return rc;

    /*
     * Apply the kernel-selected root artifact ceilings exactly once before
     * minting the token. Manifest bits can only narrow held rights; delegable
     * rights remain a separate kernel-controlled authority domain.
     */
    struct pros_init_artifact_policy artifact_policy;
    if (pros_init_artifact_policy_lookup(
            verified.artifact_id, verified.key_id, verified.purpose,
            verified.release_sequence, verified.requested_held_capabilities,
            verified.requested_syscalls, &artifact_policy) !=
            PROS_INIT_ARTIFACT_POLICY_OK)
        return PROS_INIT_MANIFEST_EKEY_POLICY;
    uint64_t held_capabilities =
        (uint64_t)verified.requested_held_capabilities &
        artifact_policy.held_capability_ceiling;
    uint64_t held_syscalls =
        (uint64_t)verified.requested_syscalls &
        artifact_policy.held_syscall_ceiling;
    if (verified.purpose == PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE) {
        if (process_set_execution_authority(
                target_process, held_capabilities,
                artifact_policy.delegable_capability_ceiling,
                held_syscalls,
                artifact_policy.delegable_syscall_ceiling) != 0)
            return PROS_INIT_MANIFEST_EKEY_POLICY;
    } else if (verified.purpose == PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP) {
        struct pros_process *parent = target_process->parent;
        struct pros_init_child_authority child_authority;
        if (!parent ||
            pros_init_artifact_derive_child_authority(
                &artifact_policy,
                process_allowed_delegable_capabilities(parent),
                process_allowed_delegable_syscalls(parent),
                held_capabilities, held_syscalls,
                &child_authority) != PROS_INIT_ARTIFACT_POLICY_OK ||
            process_set_child_execution_authority(
                parent, target_process, child_authority.held_capabilities,
                child_authority.held_syscalls) != 0)
            return PROS_INIT_MANIFEST_EKEY_POLICY;
    } else {
        return PROS_INIT_MANIFEST_EKEY_POLICY;
    }

    if (init_auth_issue(authorization, target_process, image, image,
            image_length, verified.image_sha256, verified.release_sequence,
            verified.purpose, verified.key_id, verified.artifact_id,
            verified.abi_major, verified.abi_minor) != 0)
        return PROS_INIT_MANIFEST_ECRYPTO;
    return PROS_INIT_MANIFEST_OK;
}

/*
 * TEST_BOOT regression for the verified-snapshot ownership boundary.
 * The signature path is not bypassed in production; this test exercises the
 * private token primitive with a known digest so that source-buffer mutation
 * and token substitution are deterministic.
 */
#if defined(PROSENJIT_TEST_BOOT)
static const uint8_t init_auth_test_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {
    0xe2u, 0xdbu, 0xb2u, 0x71u, 0x4fu, 0x05u, 0x2eu, 0x67u,
    0x42u, 0xb8u, 0xf0u, 0x0fu, 0x02u, 0x60u, 0x56u, 0xe5u
};
static const uint8_t init_auth_test_artifact_id[PROS_INIT_MANIFEST_ARTIFACT_ID_BYTES] = {
    0x50u, 0x52u, 0x4fu, 0x53u, 0x45u, 0x4eu, 0x4au, 0x49u,
    0x54u, 0x4fu, 0x53u, 0x49u, 0x4eu, 0x49u, 0x54u, 0x01u
};

int pros_init_manifest_test_issue_snapshot(
    struct pros_init_authorization *authorization,
    struct pros_process *target_process,
    const uint8_t *source_image, uint8_t *verified_snapshot,
    uint64_t image_length)
{
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    if (!authorization || !target_process || !source_image ||
        !verified_snapshot || image_length == 0u)
        return -1;
    pros_sha256(verified_snapshot, image_length, digest);
    return init_auth_issue(authorization, target_process, source_image,
        verified_snapshot, image_length, digest, 1u,
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
        init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR, PROS_INIT_ABI_MINOR);
}

int pros_init_manifest_snapshot_selftest(struct pros_process *target_process)
{
    static const uint8_t expected_image[] = {
        0x7Fu, 'E', 'L', 'F', 0x02u, 0x01u, 0x03u, 0x04u
    };
    uint8_t source_image[sizeof(expected_image)];
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    struct pros_init_authorization authorization = {0};
    const uint8_t *verified_image = 0;
    uint64_t verified_length = 0u;

    if (!target_process)
        return -1;
    for (uint32_t i = 0u; i < sizeof(expected_image); ++i)
        source_image[i] = expected_image[i];

    uint8_t *snapshot = (uint8_t *)kmalloc(sizeof(source_image));
    if (!snapshot)
        return -2;
    for (uint32_t i = 0u; i < sizeof(source_image); ++i)
        snapshot[i] = source_image[i];
    pros_sha256(snapshot, sizeof(source_image), digest);

    if (init_auth_issue(&authorization, target_process, source_image,
            snapshot, sizeof(source_image), digest, 1u,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
            init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
            PROS_INIT_ABI_MINOR) != 0) {
        init_auth_snapshot_free(snapshot, sizeof(source_image));
        return -3;
    }

    /* Alter the original after verification/token issue. Mapping must not see it. */
    source_image[0] ^= 0xFFu;
    if (!pros_init_authorization_consume(&authorization, target_process,
            source_image, sizeof(source_image),
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
            &verified_image, &verified_length)) {
        return -4;
    }

    int snapshot_matches = verified_image != 0 &&
        verified_length == sizeof(expected_image);
    if (snapshot_matches) {
        for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
            if (verified_image[i] != expected_image[i]) {
                snapshot_matches = 0;
                break;
            }
        }
    }

    /* Consume transfers the process pin and snapshot to this test caller. */
    init_auth_snapshot_free((uint8_t *)(uintptr_t)verified_image,
                            verified_length);
    if (object_release(&target_process->object) != 0)
        return -5;
    if (!snapshot_matches)
        return -6;

    /*
     * NATIVE_APP uses the same one-shot snapshot lifetime primitive, but its
     * purpose is distinct and must never be accepted as INIT_IMAGE (or vice
     * versa). This fixture exercises the token boundary without provisioning
     * an application publisher key in the production trust store.
     */
    {
        uint8_t app_source[sizeof(expected_image)];
        uint8_t *app_snapshot = (uint8_t *)kmalloc(sizeof(app_source));
        if (!app_snapshot)
            return -18;
        for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
            app_source[i] = expected_image[i];
            app_snapshot[i] = expected_image[i];
        }
        pros_sha256(app_snapshot, sizeof(app_source), digest);
        if (init_auth_issue(&authorization, target_process, app_source,
                app_snapshot, sizeof(app_source), digest, 4u,
                PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP, init_auth_test_key_id,
                init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
                PROS_INIT_ABI_MINOR) != 0) {
            init_auth_snapshot_free(app_snapshot, sizeof(app_source));
            return -19;
        }
        verified_image = (const uint8_t *)(uintptr_t)1u;
        verified_length = UINT64_MAX;
        if (pros_init_authorization_consume(&authorization, target_process,
                app_source, sizeof(app_source),
                PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
                &verified_image, &verified_length) != 0 ||
            verified_image != 0 || verified_length != 0u)
            return -20;

        /* Wrong-purpose consume retired the token; issue a fresh app token. */
        app_snapshot = (uint8_t *)kmalloc(sizeof(app_source));
        if (!app_snapshot)
            return -21;
        for (uint32_t i = 0u; i < sizeof(expected_image); ++i)
            app_snapshot[i] = expected_image[i];
        pros_sha256(app_snapshot, sizeof(app_source), digest);
        if (init_auth_issue(&authorization, target_process, app_source,
                app_snapshot, sizeof(app_source), digest, 5u,
                PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP, init_auth_test_key_id,
                init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
                PROS_INIT_ABI_MINOR) != 0) {
            init_auth_snapshot_free(app_snapshot, sizeof(app_source));
            return -22;
        }
        verified_image = 0;
        verified_length = 0u;
        if (!pros_init_authorization_consume(&authorization, target_process,
                app_source, sizeof(app_source),
                PROS_INIT_MANIFEST_PURPOSE_NATIVE_APP,
                &verified_image, &verified_length))
            return -23;
        int app_snapshot_matches = verified_image != 0 &&
            verified_length == sizeof(expected_image);
        if (app_snapshot_matches) {
            for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
                if (verified_image[i] != expected_image[i]) {
                    app_snapshot_matches = 0;
                    break;
                }
            }
        }
        init_auth_snapshot_free((uint8_t *)(uintptr_t)verified_image,
                                verified_length);
        if (object_release(&target_process->object) != 0 ||
            !app_snapshot_matches)
            return -24;
    }

    /* A second consume of the same token is denied and returns no ownership. */
    verified_image = (const uint8_t *)(uintptr_t)1u;
    verified_length = UINT64_MAX;
    if (pros_init_authorization_consume(&authorization, target_process,
            source_image, sizeof(source_image),
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
            &verified_image, &verified_length) != 0 ||
        verified_image != 0 || verified_length != 0u)
        return -7;

    /*
     * N-11: a token issued for one process cannot be consumed by another.
     * The failed attempt retires the original token and releases its pin.
     */
    {
        struct pros_process other_process = {0};
        uint8_t wrong_process_source[sizeof(expected_image)];
        uint8_t *wrong_process_snapshot =
            (uint8_t *)kmalloc(sizeof(wrong_process_source));
        if (!wrong_process_snapshot)
            return -8;
        for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
            wrong_process_source[i] = expected_image[i];
            wrong_process_snapshot[i] = expected_image[i];
        }
        pros_sha256(wrong_process_snapshot, sizeof(wrong_process_source), digest);
        if (init_auth_issue(&authorization, target_process,
                wrong_process_source, wrong_process_snapshot,
                sizeof(wrong_process_source), digest, 2u,
                PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
                init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
                PROS_INIT_ABI_MINOR) != 0) {
            init_auth_snapshot_free(wrong_process_snapshot,
                                    sizeof(wrong_process_source));
            return -9;
        }
        verified_image = (const uint8_t *)(uintptr_t)1u;
        verified_length = UINT64_MAX;
        if (pros_init_authorization_consume(&authorization, &other_process,
                wrong_process_source, sizeof(wrong_process_source),
                PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
                &verified_image, &verified_length) != 0 ||
            verified_image != 0 || verified_length != 0u)
            return -10;
    }

    /*
     * A different caller buffer cannot consume a token, even when its bytes
     * are identical. Failure retires the snapshot and process reference.
     */
    uint8_t second_source[sizeof(expected_image)];
    uint8_t second_other[sizeof(expected_image)];
    uint8_t *second_snapshot = (uint8_t *)kmalloc(sizeof(second_source));
    if (!second_snapshot)
        return -14;
    for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
        second_source[i] = expected_image[i];
        second_other[i] = expected_image[i];
        second_snapshot[i] = expected_image[i];
    }
    pros_sha256(second_snapshot, sizeof(second_source), digest);
    if (init_auth_issue(&authorization, target_process, second_source,
            second_snapshot, sizeof(second_source), digest, 2u,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
            init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
            PROS_INIT_ABI_MINOR) != 0) {
        init_auth_snapshot_free(second_snapshot, sizeof(second_source));
        return -15;
    }
    verified_image = 0;
    verified_length = 0u;
    if (pros_init_authorization_consume(&authorization, target_process,
            second_other, sizeof(second_other),
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
            &verified_image, &verified_length) != 0 ||
        verified_image != 0 || verified_length != 0u)
        return -16;

    /* Effective held/delegable authority is part of the one-shot token. */
    uint8_t third_source[sizeof(expected_image)];
    uint8_t *third_snapshot = (uint8_t *)kmalloc(sizeof(third_source));
    if (!third_snapshot)
        return -11;
    for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
        third_source[i] = expected_image[i];
        third_snapshot[i] = expected_image[i];
    }
    pros_sha256(third_snapshot, sizeof(third_source), digest);
    if (init_auth_issue(&authorization, target_process, third_source,
            third_snapshot, sizeof(third_source), digest, 3u,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
            init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
            PROS_INIT_ABI_MINOR) != 0) {
        init_auth_snapshot_free(third_snapshot, sizeof(third_source));
        return -12;
    }
    uint64_t saved_held = target_process->capability_policy;
    uint64_t saved_delegable = target_process->delegable_capability_policy;
    target_process->capability_policy ^= PROSENJIT_CAP_READ;
    target_process->delegable_capability_policy ^= PROSENJIT_CAP_EXECUTE;
    verified_image = (const uint8_t *)(uintptr_t)1u;
    verified_length = UINT64_MAX;
    int authority_rejected = !pros_init_authorization_consume(
        &authorization, target_process, third_source, sizeof(third_source),
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
        &verified_image, &verified_length) &&
        verified_image == 0 && verified_length == 0u;
    target_process->capability_policy = saved_held;
    target_process->delegable_capability_policy = saved_delegable;
    if (!authority_rejected)
        return -13;

    /*
     * Retiring an unconsumed token must release the snapshot and process pin,
     * clear the caller handle exactly once, and make the fixed slot reusable.
     */
    uint8_t clear_source[sizeof(expected_image)];
    uint8_t *clear_snapshot = (uint8_t *)kmalloc(sizeof(clear_source));
    if (!clear_snapshot)
        return -17;
    for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
        clear_source[i] = expected_image[i];
        clear_snapshot[i] = expected_image[i];
    }
    pros_sha256(clear_snapshot, sizeof(clear_source), digest);
    if (init_auth_issue(&authorization, target_process, clear_source,
            clear_snapshot, sizeof(clear_source), digest, 4u,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
            init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
            PROS_INIT_ABI_MINOR) != 0) {
        init_auth_snapshot_free(clear_snapshot, sizeof(clear_source));
        return -18;
    }
    if (__atomic_load_n(&authorization.id, __ATOMIC_ACQUIRE) == 0u)
        return -19;
    pros_init_authorization_clear(&authorization);
    pros_init_authorization_clear(&authorization);
    if (__atomic_load_n(&authorization.id, __ATOMIC_ACQUIRE) != 0u)
        return -20;

    /* The slot released by clear is reusable for a fresh one-shot token. */
    uint8_t reuse_source[sizeof(expected_image)];
    uint8_t *reuse_snapshot = (uint8_t *)kmalloc(sizeof(reuse_source));
    if (!reuse_snapshot)
        return -21;
    for (uint32_t i = 0u; i < sizeof(expected_image); ++i) {
        reuse_source[i] = expected_image[i];
        reuse_snapshot[i] = expected_image[i];
    }
    pros_sha256(reuse_snapshot, sizeof(reuse_source), digest);
    if (init_auth_issue(&authorization, target_process, reuse_source,
            reuse_snapshot, sizeof(reuse_source), digest, 5u,
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, init_auth_test_key_id,
            init_auth_test_artifact_id, PROS_INIT_ABI_MAJOR,
            PROS_INIT_ABI_MINOR) != 0) {
        init_auth_snapshot_free(reuse_snapshot, sizeof(reuse_source));
        return -22;
    }
    verified_image = 0;
    verified_length = 0u;
    if (!pros_init_authorization_consume(&authorization, target_process,
            reuse_source, sizeof(reuse_source),
            PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
            &verified_image, &verified_length) ||
        !verified_image || verified_length != sizeof(reuse_source)) {
        pros_init_authorization_clear(&authorization);
        return -23;
    }
    init_auth_snapshot_free((uint8_t *)(uintptr_t)verified_image,
                            verified_length);
    if (object_release(&target_process->object) != 0)
        return -24;

    return 0;
}
#endif
