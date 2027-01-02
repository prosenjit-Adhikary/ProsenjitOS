#include "init_manifest.h"
#include "security_file.h"
#include "init_trust_store.h"
#include "security_signature.h"
#include "process.h"
#include "heap.h"
#include "../../include/abi/capability.h"
#include "../../include/abi/syscall.h"
#include "application_manifest.h"
#include "security_admission.h"
#include "security_exec.h"
#include "security_provider.h"

_Static_assert(PROSENJIT_CAP_ADMIN < 64,
               "manifest capability request field is 64-bit");
_Static_assert(PROSENJIT_SYS_INPUT_READ < 64,
               "manifest syscall request field is 64-bit");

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
    if (read_le16(bytes + 18u) != 0u ||
        !bytes_are_zero(bytes + 92u, 4u))
        return PROS_INIT_MANIFEST_ERESERVED;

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
    manifest->image_bytes = image_bytes;
    manifest->abi_major = abi_major;
    manifest->abi_minor = abi_minor;
    manifest->release_sequence = release_sequence;
    manifest->key_id = bytes + 44u;
    manifest->image_sha256 = bytes + 60u;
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
    static const uint8_t domain[] = "ProsenjitOS:init-manifest:v1";

    if (!manifest || !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature !=
            manifest->canonical_bytes + PROS_INIT_MANIFEST_SIGNATURE_OFFSET ||
        !output || !output_length)
        return PROS_INIT_MANIFEST_EINVAL;

    const uint32_t required =
        (uint32_t)sizeof(domain) + PROS_INIT_MANIFEST_SIGNATURE_OFFSET;
    uint8_t message[PROS_INIT_MANIFEST_SIGNATURE_MESSAGE_MAX];

    if (manifest->version != PROS_INIT_MANIFEST_VERSION ||
        manifest->algorithm != PROS_INIT_MANIFEST_ALGORITHM_ED25519)
        return PROS_INIT_MANIFEST_EINVAL;
    if (output_capacity < required)
        return PROS_INIT_MANIFEST_EOUTPUT;

    for (uint32_t i = 0u; i < (uint32_t)sizeof(domain); ++i)
        message[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_INIT_MANIFEST_SIGNATURE_OFFSET; ++i)
        message[(uint32_t)sizeof(domain) + i] =
            manifest->canonical_bytes[i];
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
    /* A valid signature cannot authorize an ABI this kernel does not implement. */
    if (verified.abi_major != PROS_INIT_ABI_MAJOR ||
        verified.abi_minor > PROS_INIT_ABI_MINOR)
        return PROS_INIT_MANIFEST_EABI_UNSUPPORTED;
    if (!pros_init_manifest_matches_image(&verified, image, image_length))
        return PROS_INIT_MANIFEST_EIMAGE_MISMATCH;
    int trust_rc = pros_init_trust_key_lookup(verified.key_id,
        PROS_INIT_KEY_PURPOSE_INIT_IMAGE, &public_key);
    if (trust_rc == PROS_INIT_TRUST_KEY_UNKNOWN)
        return PROS_INIT_MANIFEST_EKEY_UNKNOWN;
    if (trust_rc != PROS_INIT_TRUST_KEY_OK || !public_key)
        return PROS_INIT_MANIFEST_EKEY_POLICY;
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
    const uint8_t *image;
    uint64_t image_length;
    uint8_t digest[PROS_FILE_SHA256_BYTES];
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
    r->id = 0u; r->target_process = 0; r->image = 0; r->image_length = 0u;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i) r->digest[i] = 0u;
    r->release_sequence = 0u; r->abi_major = 0u; r->abi_minor = 0u;
    r->active = 0u;
}
static void init_auth_handle_clear(struct pros_init_authorization *a)
{
    const struct pros_process *retained_process = 0;
    if (!a) return;
    uint64_t id = a->id;
    a->id = 0u;
    if (!id) return;
    init_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i) {
        if (init_auth_records[i].active && init_auth_records[i].id == id) {
            retained_process = init_auth_records[i].target_process;
            init_auth_record_clear(&init_auth_records[i]);
            break;
        }
    }
    init_auth_lock_release();
    /* Object destruction must never run while the authorization spinlock is held. */
    if (retained_process)
        (void)object_release((struct pros_object *)&retained_process->object);
}
static int init_auth_issue(struct pros_init_authorization *a,
    const struct pros_process *target_process, const uint8_t *image,
    uint64_t length, const uint8_t digest[32], uint64_t sequence,
    uint32_t abi_major, uint32_t abi_minor)
{
    if (!a || !target_process || !image || !length || !digest ||
        !sequence || !abi_major)
        return -1;
    init_auth_handle_clear(a);
    /* Pin the process object until this one-shot authorization is consumed or cleared. */
    if (process_authorization_retain((struct pros_process *)target_process) != 0)
        return -3;
    init_auth_lock_acquire();
    uint32_t slot = PROS_INIT_AUTH_SLOTS;
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i)
        if (!init_auth_records[i].active) { slot = i; break; }
    if (slot == PROS_INIT_AUTH_SLOTS ||
        init_auth_next_id == 0u || init_auth_next_id == UINT64_MAX) {
        init_auth_lock_release();
        (void)object_release((struct pros_object *)&target_process->object);
        return -2;
    }
    uint64_t id = init_auth_next_id++;
    struct init_auth_record *r = &init_auth_records[slot];
    r->id = id; r->target_process = target_process;
    r->image = image; r->image_length = length;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i) r->digest[i] = digest[i];
    r->release_sequence = sequence; r->abi_major = abi_major;
    r->abi_minor = abi_minor; r->active = 1u; a->id = id;
    init_auth_lock_release();
    return 0;
}

int pros_init_authorization_consume(struct pros_init_authorization *a,
                                    const struct pros_process *target_process,
                                    const uint8_t *image, uint64_t length)
{
    struct init_auth_record copy = {0};
    if (!a) return 0;
    uint64_t id = a->id; a->id = 0u;
    if (!id) return 0;
    int found = 0;
    init_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_INIT_AUTH_SLOTS; ++i) {
        if (init_auth_records[i].active && init_auth_records[i].id == id) {
            copy = init_auth_records[i];
            init_auth_record_clear(&init_auth_records[i]);
            found = 1; break;
        }
    }
    init_auth_lock_release();
    if (!found)
        return 0;
    int valid = target_process && copy.target_process == target_process &&
        image && copy.image == image && copy.image_length == length && length;
    if (valid) {
        uint8_t digest[PROS_FILE_SHA256_BYTES];
        pros_sha256(image, length, digest);
        valid = init_auth_equal(digest, copy.digest, PROS_FILE_SHA256_BYTES);
    }
    /*
     * On success, transfer the registry-held process reference to the
     * authorized ELF-loader caller. It must release the reference only after
     * the loader has finished touching the process object.
     */
    if (copy.target_process && !valid)
        (void)object_release((struct pros_object *)&copy.target_process->object);
    return valid;
}

int pros_init_manifest_authorize(const struct pros_init_manifest *manifest,
    struct pros_process *target_process, const uint8_t *image,
    uint64_t image_length, struct pros_init_authorization *authorization)
{
    struct pros_init_manifest verified;
    if (!authorization || !target_process) return PROS_INIT_MANIFEST_EINVAL;
    init_auth_handle_clear(authorization);
    int rc = pros_init_manifest_verify(manifest, image, image_length);
    if (rc != PROS_INIT_MANIFEST_OK) return rc;
    if (!manifest || !manifest->canonical_bytes ||
        pros_init_manifest_parse(manifest->canonical_bytes,
            PROS_INIT_MANIFEST_BYTES, &verified) != PROS_INIT_MANIFEST_OK)
        return PROS_INIT_MANIFEST_EINVAL;
    return init_auth_issue(authorization, target_process, image, image_length,
        verified.image_sha256, verified.release_sequence,
        verified.abi_major, verified.abi_minor) == 0
        ? PROS_INIT_MANIFEST_OK : PROS_INIT_MANIFEST_ECRYPTO;
}


/*
 * Native application publisher trust is deliberately independent of the
 * /init trust store. Production builds have no provisioned application key
 * until an owner-reviewed trust-store change. Host manifest tests may opt in
 * to one deterministic public-only fixture; that macro is never used by the
 * kernel/ISO/native production compile commands.
 */
#ifndef PROS_APP_TRUST_KEY_COUNT
#define PROS_APP_TRUST_KEY_COUNT 0u
#endif
#if PROS_APP_TRUST_KEY_COUNT > 0u
static const uint8_t application_trust_keys[][PROS_INIT_MANIFEST_KEY_ID_BYTES + 32u] = {
#if defined(PROSENJIT_APP_MANIFEST_TEST_KEYS)
    {
        0x65u,0xb6u,0x06u,0x73u,0xd6u,0xedu,0x88u,0x4bu,
        0xf0u,0x1cu,0x2cu,0x22u,0x2du,0x82u,0xadu,0xa0u,
        0x79u,0xb5u,0x56u,0x2eu,0x8fu,0xe6u,0x54u,0xf9u,
        0x40u,0x78u,0xb1u,0x12u,0xe8u,0xa9u,0x8bu,0xa7u,
        0x90u,0x1fu,0x85u,0x3au,0xe6u,0x95u,0xbeu,0xd7u,
        0xe0u,0xe3u,0x91u,0x0bu,0xadu,0x04u,0x96u,0x64u
    },
#else
    /* Production publisher keys are provisioned only by reviewed changes. */
#endif
};
#endif

static const uint8_t application_manifest_magic[8] = {
    'P', 'R', 'O', 'S', 'I', 'N', 'I', 'T'
};

static int application_trust_key_lookup(
    const uint8_t key_id[PROS_APP_MANIFEST_KEY_ID_BYTES],
    const uint8_t **public_key)
{
    if (!key_id || !public_key ||
        bytes_are_zero(key_id, PROS_APP_MANIFEST_KEY_ID_BYTES))
        return PROS_APP_MANIFEST_EINVAL;
    *public_key = 0;
#if PROS_APP_TRUST_KEY_COUNT == 0u
    /* NATIVE_APP publishers remain independently unprovisioned and fail closed. */
    return PROS_APP_MANIFEST_EKEY_UNKNOWN;
#else
    for (uint32_t i = 0u; i < PROS_APP_TRUST_KEY_COUNT; ++i) {
        if (bytes_equal(key_id, application_trust_keys[i],
                        PROS_APP_MANIFEST_KEY_ID_BYTES)) {
            *public_key = application_trust_keys[i] +
                          PROS_APP_MANIFEST_KEY_ID_BYTES;
            return PROS_APP_MANIFEST_OK;
        }
    }
    return PROS_APP_MANIFEST_EKEY_UNKNOWN;
#endif
}

/*
 * Publisher-key presence alone must never authorize arbitrary artifacts or
 * rights. No reviewed NATIVE_APP artifact-policy records are provisioned yet.
 * Keep this gate closed until a policy binds artifact ID, release floor, and
 * held-capability/syscall ceilings to a dedicated publisher key.
 */
static int application_artifact_policy_check(
    const struct pros_app_manifest *manifest)
{
    if (!manifest || !manifest->artifact_id ||
        bytes_are_zero(manifest->artifact_id,
                       PROS_APP_MANIFEST_ARTIFACT_ID_BYTES))
        return PROS_APP_MANIFEST_EARTIFACT;
    return PROS_APP_MANIFEST_EKEY_POLICY;
}

int pros_app_manifest_parse(const uint8_t *bytes, uint64_t length,
                            struct pros_app_manifest *manifest)
{
    if (!bytes || !manifest)
        return PROS_APP_MANIFEST_EINVAL;
    if (length < PROS_APP_MANIFEST_BYTES)
        return PROS_APP_MANIFEST_ETRUNCATED;
    if (length > PROS_APP_MANIFEST_BYTES)
        return PROS_APP_MANIFEST_ETRAILING;
    if (!bytes_equal(bytes, application_manifest_magic,
                     sizeof(application_manifest_magic)))
        return PROS_APP_MANIFEST_EMAGIC;
    if (read_le16(bytes + 8u) != PROS_APP_MANIFEST_VERSION)
        return PROS_APP_MANIFEST_EVERSION;
    if (read_le16(bytes + 10u) != PROS_APP_MANIFEST_BYTES ||
        read_le32(bytes + 12u) != PROS_APP_MANIFEST_BYTES)
        return PROS_APP_MANIFEST_ELENGTH;
    if (read_le16(bytes + 16u) != PROS_APP_MANIFEST_ALGORITHM_ED25519)
        return PROS_APP_MANIFEST_EALGORITHM;
    if (read_le16(bytes + 18u) != PROS_APP_MANIFEST_PURPOSE_NATIVE_APP)
        return PROS_APP_MANIFEST_EPURPOSE;
    if (!bytes_are_zero(bytes + 124u, 4u))
        return PROS_APP_MANIFEST_ERESERVED;

    uint64_t requested_held_capabilities = read_le64(bytes + 108u);
    uint64_t requested_syscalls = read_le64(bytes + 116u);
    if ((requested_held_capabilities & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (requested_syscalls & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0u)
        return PROS_APP_MANIFEST_EIDENTITY;

    uint64_t image_bytes = read_le64(bytes + 20u);
    uint32_t abi_major = read_le32(bytes + 28u);
    uint32_t abi_minor = read_le32(bytes + 32u);
    uint64_t release_sequence = read_le64(bytes + 36u);
    if (image_bytes == 0u || image_bytes > PROS_APP_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_APP_MANIFEST_EIMAGE_SIZE;
    if (abi_major == 0u || release_sequence == 0u)
        return PROS_APP_MANIFEST_EIDENTITY;
    if (bytes_are_zero(bytes + 44u, PROS_APP_MANIFEST_KEY_ID_BYTES))
        return PROS_APP_MANIFEST_EKEY_ID;
    if (bytes_are_zero(bytes + 92u, PROS_APP_MANIFEST_ARTIFACT_ID_BYTES))
        return PROS_APP_MANIFEST_EARTIFACT;

    manifest->version = PROS_APP_MANIFEST_VERSION;
    manifest->algorithm = PROS_APP_MANIFEST_ALGORITHM_ED25519;
    manifest->purpose = PROS_APP_MANIFEST_PURPOSE_NATIVE_APP;
    manifest->image_bytes = image_bytes;
    manifest->abi_major = abi_major;
    manifest->abi_minor = abi_minor;
    manifest->release_sequence = release_sequence;
    manifest->key_id = bytes + 44u;
    manifest->image_sha256 = bytes + 60u;
    manifest->artifact_id = bytes + 92u;
    manifest->requested_held_capabilities = requested_held_capabilities;
    manifest->requested_syscalls = requested_syscalls;
    manifest->signature = bytes + PROS_APP_MANIFEST_SIGNATURE_OFFSET;
    manifest->canonical_bytes = bytes;
    manifest->canonical_length = PROS_APP_MANIFEST_SIGNATURE_OFFSET;
    return PROS_APP_MANIFEST_OK;
}

int pros_app_manifest_verify(const struct pros_app_manifest *manifest,
                             const uint8_t *image, uint64_t image_length)
{
    struct pros_app_manifest parsed;
    const uint8_t *public_key = 0;
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    static const uint8_t domain[] =
        "ProsenjitOS:execution-manifest:v2:NATIVE_APP";
    uint8_t message[sizeof(domain) + PROS_APP_MANIFEST_SIGNATURE_OFFSET];
    enum pros_signature_result signature_result = PROS_SIGNATURE_RESULT_UNSUPPORTED;

    if (!manifest || !manifest->canonical_bytes ||
        manifest->canonical_length != PROS_APP_MANIFEST_SIGNATURE_OFFSET ||
        manifest->signature !=
            manifest->canonical_bytes + PROS_APP_MANIFEST_SIGNATURE_OFFSET ||
        !image || image_length == 0u)
        return PROS_APP_MANIFEST_EINVAL;
    if (pros_app_manifest_parse(manifest->canonical_bytes,
            PROS_APP_MANIFEST_BYTES, &parsed) != PROS_APP_MANIFEST_OK)
        return PROS_APP_MANIFEST_EINVAL;
    if (parsed.abi_major != PROS_APP_ABI_MAJOR ||
        parsed.abi_minor > PROS_APP_ABI_MINOR)
        return PROS_APP_MANIFEST_EABI_UNSUPPORTED;
    if (parsed.image_bytes != image_length ||
        image_length > PROS_APP_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_APP_MANIFEST_EIMAGE_MISMATCH;
    pros_sha256(image, image_length, digest);
    if (!bytes_equal(digest, parsed.image_sha256, sizeof(digest)))
        return PROS_APP_MANIFEST_EIMAGE_MISMATCH;

    int trust_rc = application_trust_key_lookup(parsed.key_id, &public_key);
    if (trust_rc == PROS_APP_MANIFEST_EKEY_UNKNOWN)
        return PROS_APP_MANIFEST_EKEY_UNKNOWN;
    if (trust_rc != PROS_APP_MANIFEST_OK || !public_key)
        return PROS_APP_MANIFEST_EKEY_POLICY;
    int policy_rc = application_artifact_policy_check(&parsed);
    if (policy_rc != PROS_APP_MANIFEST_OK)
        return policy_rc;

    uint32_t message_length = (uint32_t)sizeof(domain) +
                              PROS_APP_MANIFEST_SIGNATURE_OFFSET;
    for (uint32_t i = 0u; i < sizeof(domain); ++i)
        message[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_APP_MANIFEST_SIGNATURE_OFFSET; ++i)
        message[sizeof(domain) + i] = parsed.canonical_bytes[i];

    if (pros_security_signature_verify(
            PROS_SIGNATURE_ALGORITHM_ED25519, message, message_length,
            parsed.signature, PROS_APP_MANIFEST_SIGNATURE_BYTES,
            public_key, 32u, &signature_result) != 0)
        return PROS_APP_MANIFEST_ECRYPTO;
    return signature_result == PROS_SIGNATURE_RESULT_VALID
        ? PROS_APP_MANIFEST_OK : PROS_APP_MANIFEST_ESIGNATURE;
}

#define PROS_APP_AUTH_SLOTS 8u
struct pros_app_auth_record {
    uint64_t id;
    const struct pros_process *process;
    const uint8_t *source_image;
    uint8_t *verified_snapshot;
    uint64_t image_length;
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    uint32_t active;
};
static struct pros_app_auth_record pros_app_auth_records[PROS_APP_AUTH_SLOTS];
static volatile uint32_t pros_app_auth_lock;
static uint64_t pros_app_auth_next_id = 1u;

static void pros_app_auth_lock_acquire(void)
{
    while (__atomic_exchange_n(&pros_app_auth_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&pros_app_auth_lock, __ATOMIC_RELAXED) != 0u) { }
    }
}
static void pros_app_auth_lock_release(void)
{
    __atomic_store_n(&pros_app_auth_lock, 0u, __ATOMIC_RELEASE);
}
static void pros_app_auth_record_clear(struct pros_app_auth_record *record)
{
    record->id = 0u;
    record->process = 0;
    record->source_image = 0;
    record->verified_snapshot = 0;
    record->image_length = 0u;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        record->digest[i] = 0u;
    record->active = 0u;
}
static void pros_app_auth_snapshot_free(uint8_t *snapshot, uint64_t length)
{
    if (!snapshot)
        return;
    volatile uint8_t *bytes = (volatile uint8_t *)snapshot;
    for (uint64_t i = 0u; i < length; ++i)
        bytes[i] = 0u;
    __asm__ volatile ("" : : "r"(snapshot) : "memory");
    kfree(snapshot);
}

void pros_app_authorization_clear(
    struct pros_app_authorization *authorization)
{
    const struct pros_process *retained_process = 0;
    uint8_t *snapshot = 0;
    uint64_t snapshot_length = 0u;
    if (!authorization)
        return;
    uint64_t id = __atomic_exchange_n(&authorization->id, 0u, __ATOMIC_ACQ_REL);
    if (!id)
        return;
    pros_app_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_APP_AUTH_SLOTS; ++i) {
        struct pros_app_auth_record *record = &pros_app_auth_records[i];
        if (record->active && record->id == id) {
            retained_process = record->process;
            snapshot = record->verified_snapshot;
            snapshot_length = record->image_length;
            pros_app_auth_record_clear(record);
            break;
        }
    }
    pros_app_auth_lock_release();
    /* Never free or release an object while the authorization lock is held. */
    pros_app_auth_snapshot_free(snapshot, snapshot_length);
    if (retained_process)
        (void)object_release((struct pros_object *)&retained_process->object);
}

int pros_app_manifest_authorize(
    const struct pros_app_manifest *manifest, struct pros_process *process,
    const uint8_t *image, uint64_t image_length,
    struct pros_app_authorization *authorization)
{
    struct pros_app_manifest verified;
    uint8_t *snapshot;
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    if (!authorization || !process || !image || image_length == 0u ||
        image_length > PROS_APP_MANIFEST_MAX_IMAGE_BYTES)
        return PROS_APP_MANIFEST_EINVAL;
    pros_app_authorization_clear(authorization);

    int rc = pros_app_manifest_verify(manifest, image, image_length);
    if (rc != PROS_APP_MANIFEST_OK)
        return rc;
    if (!manifest->canonical_bytes ||
        pros_app_manifest_parse(manifest->canonical_bytes,
            PROS_APP_MANIFEST_BYTES, &verified) != PROS_APP_MANIFEST_OK)
        return PROS_APP_MANIFEST_EINVAL;

    snapshot = (uint8_t *)kmalloc(image_length);
    if (!snapshot)
        return PROS_APP_MANIFEST_EADMISSION;
    for (uint64_t i = 0u; i < image_length; ++i)
        snapshot[i] = image[i];
    pros_sha256(snapshot, image_length, digest);

    if (process_authorization_retain(process) != 0) {
        pros_app_auth_snapshot_free(snapshot, image_length);
        return PROS_APP_MANIFEST_EADMISSION;
    }

    pros_app_auth_lock_acquire();
    uint32_t slot = PROS_APP_AUTH_SLOTS;
    for (uint32_t i = 0u; i < PROS_APP_AUTH_SLOTS; ++i) {
        if (!pros_app_auth_records[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_APP_AUTH_SLOTS || pros_app_auth_next_id == 0u ||
        pros_app_auth_next_id == UINT64_MAX) {
        pros_app_auth_lock_release();
        (void)object_release(&process->object);
        pros_app_auth_snapshot_free(snapshot, image_length);
        return PROS_APP_MANIFEST_EADMISSION;
    }

    uint64_t id = pros_app_auth_next_id++;
    struct pros_app_auth_record *record = &pros_app_auth_records[slot];
    record->id = id;
    record->process = process;
    record->source_image = image;
    record->verified_snapshot = snapshot;
    record->image_length = image_length;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        record->digest[i] = digest[i];
    record->active = 1u;
    __atomic_store_n(&authorization->id, id, __ATOMIC_RELEASE);
    pros_app_auth_lock_release();
    return PROS_APP_MANIFEST_OK;
}

int pros_app_authorization_consume(
    struct pros_app_authorization *authorization,
    const struct pros_process *process, const uint8_t *source_image,
    uint64_t image_length, const uint8_t **verified_image_out,
    uint64_t *verified_length_out)
{
    struct pros_app_auth_record copy = {0};
    if (verified_image_out)
        *verified_image_out = 0;
    if (verified_length_out)
        *verified_length_out = 0u;
    if (!authorization || !verified_image_out || !verified_length_out)
        return 0;

    uint64_t id = __atomic_exchange_n(&authorization->id, 0u, __ATOMIC_ACQ_REL);
    if (!id)
        return 0;
    int found = 0;
    pros_app_auth_lock_acquire();
    for (uint32_t i = 0u; i < PROS_APP_AUTH_SLOTS; ++i) {
        if (pros_app_auth_records[i].active &&
            pros_app_auth_records[i].id == id) {
            copy = pros_app_auth_records[i];
            pros_app_auth_record_clear(&pros_app_auth_records[i]);
            found = 1;
            break;
        }
    }
    pros_app_auth_lock_release();
    if (!found)
        return 0;

    int valid = process && copy.process == process &&
        source_image && copy.source_image == source_image &&
        image_length != 0u && copy.image_length == image_length &&
        copy.verified_snapshot != 0;
    if (valid) {
        uint8_t source_digest[PROS_FILE_SHA256_BYTES];
        uint8_t snapshot_digest[PROS_FILE_SHA256_BYTES];
        pros_sha256(source_image, image_length, source_digest);
        pros_sha256(copy.verified_snapshot, image_length, snapshot_digest);
        valid = bytes_equal(source_digest, copy.digest, sizeof(source_digest)) &&
                bytes_equal(snapshot_digest, copy.digest, sizeof(snapshot_digest));
    }

    if (!valid) {
        pros_app_auth_snapshot_free(copy.verified_snapshot, copy.image_length);
        if (copy.process)
            (void)object_release((struct pros_object *)&copy.process->object);
        return 0;
    }

    /* The caller owns both the verified snapshot and retained process ref. */
    *verified_image_out = copy.verified_snapshot;
    *verified_length_out = copy.image_length;
    return 1;
}

int pros_app_manifest_admit(const struct pros_app_manifest *manifest,
                            const uint8_t *image, uint64_t image_length,
                            struct pros_process *process, uint64_t timestamp,
                            uint64_t *quarantine_id)
{
    struct pros_app_manifest parsed;
    struct pros_file_security_metadata metadata = {0};
    struct pros_file_admission_record record;
    const uint8_t *public_key = 0;
    uint8_t message[sizeof("ProsenjitOS:execution-manifest:v2:NATIVE_APP") +
                    PROS_APP_MANIFEST_SIGNATURE_OFFSET];
    static const uint8_t domain[] = "ProsenjitOS:execution-manifest:v2:NATIVE_APP";

    if (!manifest || !image || !process)
        return PROS_APP_MANIFEST_EINVAL;
    if (pros_app_manifest_verify(manifest, image, image_length) !=
        PROS_APP_MANIFEST_OK)
        return PROS_APP_MANIFEST_ESIGNATURE;
    if (pros_app_manifest_parse(manifest->canonical_bytes,
            PROS_APP_MANIFEST_BYTES, &parsed) != PROS_APP_MANIFEST_OK)
        return PROS_APP_MANIFEST_EINVAL;
    if (application_trust_key_lookup(parsed.key_id, &public_key) !=
            PROS_APP_MANIFEST_OK || !public_key)
        return PROS_APP_MANIFEST_EKEY_UNKNOWN;

    uint32_t message_length = (uint32_t)sizeof(domain) +
                              PROS_APP_MANIFEST_SIGNATURE_OFFSET;
    for (uint32_t i = 0u; i < sizeof(domain); ++i)
        message[i] = domain[i];
    for (uint32_t i = 0u; i < PROS_APP_MANIFEST_SIGNATURE_OFFSET; ++i)
        message[sizeof(domain) + i] = parsed.canonical_bytes[i];

    /*
     * Reputation is queried against the exact executable image digest, not
     * the detached signature message. Mark it checked even when unavailable
     * so the generic signed-admission layer does not query a different digest.
     */
    metadata.format_valid = 1u;
    metadata.reputation = pros_security_provider_reputation(parsed.image_sha256);
    metadata.provenance_known = 1u;
    metadata.reputation_checked = 1u;

    int rc = pros_file_admission_evaluate_signed(
        message, message_length, PROS_SIGNATURE_ALGORITHM_ED25519,
        parsed.signature, PROS_APP_MANIFEST_SIGNATURE_BYTES,
        public_key, 32u, &metadata, &record);
    if (rc != 0)
        return PROS_APP_MANIFEST_ECRYPTO;

    /* Quarantine/audit records identify the executable, not its manifest. */
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        record.sha256[i] = parsed.image_sha256[i];

    rc = pros_security_exec_admit(process, &record, timestamp, quarantine_id);
    if (rc == PROS_SECURITY_EXEC_ALLOW)
        return PROS_APP_MANIFEST_OK;
    if (rc == PROS_SECURITY_EXEC_QUARANTINE)
        return PROS_APP_MANIFEST_EQUARANTINED;
    if (rc == PROS_SECURITY_EXEC_BLOCK)
        return PROS_APP_MANIFEST_EADMISSION;
    return PROS_APP_MANIFEST_EADMISSION;
}

int pros_app_manifest_selftest(void)
{
    uint8_t bytes[PROS_APP_MANIFEST_BYTES] = {0};
    uint8_t legacy_v1[160] = {'P','R','O','S','A','P','P',0u};
    uint8_t image[12] = {0x7fu, 'E', 'L', 'F', 2u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
    struct pros_app_manifest manifest;
    static const uint8_t magic[8] = {'P','R','O','S','I','N','I','T'};

    for (uint32_t i = 0u; i < sizeof(magic); ++i)
        bytes[i] = magic[i];
    bytes[8] = PROS_APP_MANIFEST_VERSION;
    bytes[10] = (uint8_t)PROS_APP_MANIFEST_BYTES;
    bytes[12] = (uint8_t)PROS_APP_MANIFEST_BYTES;
    bytes[16] = PROS_APP_MANIFEST_ALGORITHM_ED25519;
    bytes[18] = PROS_APP_MANIFEST_PURPOSE_NATIVE_APP;
    bytes[20] = sizeof(image);
    bytes[28] = PROS_APP_ABI_MAJOR;
    bytes[36] = 9u;
    bytes[44] = 1u; /* Nonzero but intentionally untrusted publisher ID. */
    pros_sha256(image, sizeof(image), bytes + 60u);
    bytes[92] = 1u; /* Nonzero artifact identity. */

    if (pros_app_manifest_parse(legacy_v1, sizeof(legacy_v1), &manifest) !=
            PROS_APP_MANIFEST_ETRUNCATED)
        return -1;
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
            PROS_APP_MANIFEST_OK ||
        manifest.purpose != PROS_APP_MANIFEST_PURPOSE_NATIVE_APP ||
        manifest.image_bytes != sizeof(image))
        return -2;
#if PROS_APP_TRUST_KEY_COUNT == 0u
    if (pros_app_manifest_verify(&manifest, image, sizeof(image)) !=
        PROS_APP_MANIFEST_EKEY_UNKNOWN)
        return -3;
#else
    /* An unknown publisher remains unknown even in the test-key build. */
    if (pros_app_manifest_verify(&manifest, image, sizeof(image)) !=
        PROS_APP_MANIFEST_EKEY_UNKNOWN)
        return -3;
    static const uint8_t test_key_id[PROS_APP_MANIFEST_KEY_ID_BYTES] = {
        0x65u,0xb6u,0x06u,0x73u,0xd6u,0xedu,0x88u,0x4bu,
        0xf0u,0x1cu,0x2cu,0x22u,0x2du,0x82u,0xadu,0xa0u
    };
    for (uint32_t i = 0u; i < sizeof(test_key_id); ++i)
        bytes[44u + i] = test_key_id[i];
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
            PROS_APP_MANIFEST_OK ||
        pros_app_manifest_verify(&manifest, image, sizeof(image)) !=
            PROS_APP_MANIFEST_EKEY_POLICY)
        return -6;
#endif
    bytes[18] = 1u; /* INIT_IMAGE purpose must not pass the NATIVE_APP parser. */
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_APP_MANIFEST_EPURPOSE)
        return -4;
    bytes[18] = PROS_APP_MANIFEST_PURPOSE_NATIVE_APP;
    bytes[92] = 0u;
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_APP_MANIFEST_EARTIFACT)
        return -5;
    bytes[92] = 1u;
    bytes[108] = 0u;
    bytes[115] = 0x80u; /* Unknown capability bit. */
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_APP_MANIFEST_EIDENTITY)
        return -7;
    bytes[115] = 0u;
    bytes[123] = 0x80u; /* Unknown syscall bit. */
    if (pros_app_manifest_parse(bytes, sizeof(bytes), &manifest) !=
        PROS_APP_MANIFEST_EIDENTITY)
        return -8;

    return 0;
}
