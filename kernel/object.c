#include "object.h"
#include "heap.h"

#define HANDLE_SLOT_BITS 8u
#define HANDLE_SLOT_MASK 0xFFULL
#define HANDLE_GENERATION_SHIFT HANDLE_SLOT_BITS
#define HANDLE_GENERATION_MASK 0xFFFFULL
#define HANDLE_VALUE_MASK PROSENJIT_HANDLE_VALUE_MASK

static int object_type_valid(uint16_t type) {
    switch (type) {
    case PROS_OBJECT_PROCESS:
    case PROS_OBJECT_THREAD:
    case PROS_OBJECT_ADDRESS_SPACE:
    case PROS_OBJECT_FILE:
    case PROS_OBJECT_DEVICE:
    case PROS_OBJECT_SOCKET:
    case PROS_OBJECT_IPC:
        return 1;
    case PROS_OBJECT_NONE:
    default:
        return 0;
    }
}

static uint64_t object_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void object_irq_restore(uint64_t flags) {
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static uint64_t make_handle(uint32_t slot, uint16_t generation) {
    return ((uint64_t)generation << HANDLE_GENERATION_SHIFT) |
           (uint64_t)slot;
}

/*
 * Handle values are canonical 24-bit tokens. Bits above the encoded slot and
 * generation are reserved and must be zero; accepting them would create
 * multiple integer representations for one authority-bearing handle.
 */
static int handle_decode(uint64_t handle, uint32_t *slot_out,
                         uint16_t *generation_out) {
    uint32_t slot;
    uint16_t generation;
    if (!slot_out || !generation_out || handle == PROSENJIT_HANDLE_INVALID ||
        (handle & ~HANDLE_VALUE_MASK) != 0u)
        return -1;
    slot = (uint32_t)(handle & HANDLE_SLOT_MASK);
    generation = (uint16_t)((handle >> HANDLE_GENERATION_SHIFT) &
                            HANDLE_GENERATION_MASK);
    if (slot == 0u || slot >= PROSENJIT_HANDLE_MAX || generation == 0u)
        return -1;
    *slot_out = slot;
    *generation_out = generation;
    return 0;
}

void object_init_with_finalizer(struct pros_object *object, uint16_t type,
                                pros_object_finalizer_fn finalizer,
                                void *context) {
    if (!object || !object_type_valid(type)) return;
    object->type = type;
    object->reserved = 0u;
    object->refcount = 1u;
    object->revoked_rights = 0u;
    object->finalizer = finalizer;
    object->finalizer_context = context;
}

void object_init(struct pros_object *object, uint16_t type) {
    object_init_with_finalizer(object, type, 0, 0);
}

int object_retain(struct pros_object *object) {
    uint64_t irq_flags = object_irq_save();
    if (!object || !object_type_valid(object->type) ||
        object->reserved != 0u || object->refcount == 0u ||
        (object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        object->refcount == UINT32_MAX) {
        object_irq_restore(irq_flags);
        return -1;
    }
    ++object->refcount;
    object_irq_restore(irq_flags);
    return 0;
}

int object_release(struct pros_object *object) {
    pros_object_finalizer_fn finalizer = 0;
    void *context = 0;
    uint64_t irq_flags = object_irq_save();
    if (!object || !object_type_valid(object->type) ||
        object->reserved != 0u || object->refcount == 0u ||
        (object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    --object->refcount;
    if (object->refcount == 0u) {
        /*
         * Publish the dead state and detach the callback before leaving the
         * critical section. The finalizer may free the containing allocation,
         * so this function must not dereference object after invoking it.
         */
        object->type = PROS_OBJECT_NONE;
        finalizer = object->finalizer;
        context = object->finalizer_context;
        object->finalizer = 0;
        object->finalizer_context = 0;
    }
    object_irq_restore(irq_flags);
    if (finalizer)
        finalizer(object, context);
    return 0;
}

int object_revoke_rights(struct pros_object *object, uint64_t rights) {
    uint64_t irq_flags = object_irq_save();
    if (!object || !object_type_valid(object->type) ||
        object->reserved != 0u || object->refcount == 0u ||
        (object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        rights == 0u || (rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }
    /* Revocation is monotonic: once removed, authority cannot be restored. */
    object->revoked_rights |= rights;
    object_irq_restore(irq_flags);
    return 0;
}

void handle_table_init(struct pros_handle_table *table) {
    if (!table) return;

    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        table->entries[i].object = 0;
        table->entries[i].generation = 1;
        table->entries[i].reserved = 0;
        table->entries[i].rights = 0;
    }
}

uint64_t handle_alloc(struct pros_handle_table *table,
                      struct pros_object *object,
                      uint64_t rights) {
    uint64_t irq_flags = object_irq_save();
    if (!table || !object || !object_type_valid(object->type) ||
        object->reserved != 0u || object->refcount == 0u ||
        (object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        rights == 0u || (rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        (rights & object->revoked_rights) != 0u) {
        object_irq_restore(irq_flags);
        return PROSENJIT_HANDLE_INVALID;
    }

    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object && entry->reserved == 0u &&
            entry->rights == 0u && entry->generation != 0u &&
            entry->generation != UINT16_MAX) {
            if (object_retain(object) != 0) {
                object_irq_restore(irq_flags);
                return PROSENJIT_HANDLE_INVALID;
            }
            entry->object = object;
            entry->rights = rights;
            uint64_t handle = make_handle(i, entry->generation);
            object_irq_restore(irq_flags);
            return handle;
        }
    }

    object_irq_restore(irq_flags);
    return PROSENJIT_HANDLE_INVALID;
}

int handle_check(const struct pros_handle_table *table,
                 uint64_t handle,
                 uint64_t required_rights,
                 uint16_t expected_type) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    int rc = -1;
    if (!table || (required_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(handle, &slot, &generation) != 0)
        goto out;

    const struct pros_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved != 0u || entry->rights == 0u ||
        (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !object_type_valid(entry->object->type) ||
        entry->object->reserved != 0u || entry->object->refcount == 0u ||
        (entry->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        goto out;

    if (expected_type != PROS_OBJECT_NONE &&
        entry->object->type != expected_type)
        goto out;
    if ((required_rights & entry->object->revoked_rights) != 0u ||
        (entry->rights & required_rights) != required_rights)
        goto out;
    rc = 0;
out:
    object_irq_restore(irq_flags);
    return rc;
}

int handle_table_can_close_all(const struct pros_handle_table *table) {
    uint64_t irq_flags = object_irq_save();
    int rc = -1;
    if (!table)
        goto out;

    /* Validate the complete table before dropping any object reference. */
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &table->entries[i];
        if (entry->reserved != 0u || entry->generation == 0u)
            goto out;
        if (i == 0u) {
            if (entry->object || entry->rights != 0u)
                goto out;
            continue;
        }
        if (!entry->object) {
            if (entry->rights != 0u)
                goto out;
            continue;
        }
        if (!object_type_valid(entry->object->type) ||
            entry->object->reserved != 0u ||
            entry->object->refcount == 0u ||
            (entry->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
            entry->rights == 0u ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
            goto out;

        uint32_t table_refs = 0u;
        for (uint32_t j = 1; j < PROSENJIT_HANDLE_MAX; ++j)
            if (table->entries[j].object == entry->object)
                ++table_refs;
        if (entry->object->refcount < table_refs)
            goto out;
    }
    rc = 0;
out:
    object_irq_restore(irq_flags);
    return rc;
}

int handle_table_close_all(struct pros_handle_table *table) {
    uint64_t irq_flags = object_irq_save();
    if (handle_table_can_close_all(table) != 0) {
        object_irq_restore(irq_flags);
        return -1;
    }

    /* Keep preflight and commit atomic against UP timer-driven scheduling. */
    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        if (table->entries[i].object) {
            uint64_t handle = make_handle(i, table->entries[i].generation);
            if (handle_close(table, handle) != 0) {
                object_irq_restore(irq_flags);
                return -1;
            }
        }
    }
    object_irq_restore(irq_flags);
    return 0;
}

int handle_close(struct pros_handle_table *table, uint64_t handle) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    if (!table || handle_decode(handle, &slot, &generation) != 0) {
        object_irq_restore(irq_flags);
        return -1;
    }

    struct pros_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved != 0u || entry->rights == 0u ||
        (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !object_type_valid(entry->object->type) ||
        entry->object->reserved != 0u || entry->object->refcount == 0u ||
        (entry->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        object_irq_restore(irq_flags);
        return -1;
    }

    struct pros_object *object = entry->object;
    entry->object = 0;
    entry->rights = 0;
    /*
     * Never wrap a handle generation. A wrapped generation would allow a
     * very old stale handle value to become valid again after enough reuse.
     * Retire that slot permanently instead; other slots remain available.
     */
    if (entry->generation != UINT16_MAX)
        ++entry->generation;

    int rc = object_release(object);
    object_irq_restore(irq_flags);
    return rc;
}

uint64_t handle_duplicate(struct pros_handle_table *table,
                          uint64_t source_handle,
                          uint64_t requested_rights) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!table || requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !object_type_valid(source->object->type) ||
        source->object->reserved != 0u || source->object->refcount == 0u ||
        (source->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        goto out;

    /* Duplication can only attenuate authority; it can never add rights. */
    if ((source->rights & PROSENJIT_CAP_DUPLICATE) == 0u ||
        (source->object->revoked_rights & PROSENJIT_CAP_DUPLICATE) != 0u ||
        (requested_rights & ~source->rights) != 0u ||
        (requested_rights & source->object->revoked_rights) != 0u)
        goto out;

    result = handle_alloc(table, source->object, requested_rights);
out:
    object_irq_restore(irq_flags);
    return result;
}

uint64_t handle_transfer_copy(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!source_table || !target_table || requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &source_table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !object_type_valid(source->object->type) ||
        source->object->reserved != 0u || source->object->refcount == 0u ||
        (source->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        goto out;

    /* Copy-transfer attenuates authority; the source remains valid. */
    if ((source->rights & PROSENJIT_CAP_TRANSFER) == 0u ||
        (source->object->revoked_rights & PROSENJIT_CAP_TRANSFER) != 0u ||
        (requested_rights & ~source->rights) != 0u ||
        (requested_rights & source->object->revoked_rights) != 0u)
        goto out;

    result = handle_alloc(target_table, source->object, requested_rights);
out:
    object_irq_restore(irq_flags);
    return result;
}

uint64_t handle_transfer_move(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle,
                              uint64_t requested_rights) {
    uint64_t irq_flags = object_irq_save();
    uint32_t slot;
    uint16_t generation;
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (!source_table || !target_table || source_table == target_table ||
        requested_rights == 0u ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        handle_decode(source_handle, &slot, &generation) != 0)
        goto out;

    struct pros_handle_entry *source = &source_table->entries[slot];
    if (!source->object || source->generation != generation ||
        source->reserved != 0u || source->rights == 0u ||
        (source->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
        !object_type_valid(source->object->type) ||
        source->object->reserved != 0u || source->object->refcount == 0u ||
        (source->object->revoked_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        goto out;

    /*
     * Move-transfer requires TRANSFER authority and can only attenuate the
     * rights carried by the source capability. Allocate the destination
     * handle first so a full target table never destroys the source handle.
     */
    if ((source->rights & PROSENJIT_CAP_TRANSFER) == 0u ||
        (source->object->revoked_rights & PROSENJIT_CAP_TRANSFER) != 0u ||
        (requested_rights & ~source->rights) != 0u ||
        (requested_rights & source->object->revoked_rights) != 0u)
        goto out;

    result = handle_alloc(target_table, source->object, requested_rights);
    if (result == PROSENJIT_HANDLE_INVALID)
        goto out;
    if (handle_close(source_table, source_handle) != 0) {
        (void)handle_close(target_table, result);
        result = PROSENJIT_HANDLE_INVALID;
    }
out:
    object_irq_restore(irq_flags);
    return result;
}


struct object_selftest_finalizer_state {
    uint32_t calls;
    uint32_t observed_dead_state;
};

static void object_selftest_finalizer(struct pros_object *object,
                                      void *context) {
    struct object_selftest_finalizer_state *state =
        (struct object_selftest_finalizer_state *)context;
    if (!state) return;
    ++state->calls;
    if (object && object->type == PROS_OBJECT_NONE &&
        object->refcount == 0u)
        ++state->observed_dead_state;
    kfree(object);
}

/*
 * Boot-time native object/handle regression. This is deliberately a kernel
 * self-test, not a guest HANDLE/FD ABI. The current manager is UP-only; these
 * tests validate deterministic ownership and stale-token semantics.
 */
int object_selftest(void)
{
    static struct pros_object capacity_objects[PROSENJIT_HANDLE_MAX];
    static struct pros_handle_table capacity_table;
    static struct pros_object generation_object;
    static struct pros_handle_table generation_table;
    static struct pros_handle_table finalizer_table;
    static struct object_selftest_finalizer_state finalizer_state;
    static struct pros_object revoke_object;
    static struct pros_handle_table revoke_source, revoke_target;
    struct pros_object *finalizable_object;
    struct pros_object object, final_object, move_test_object;
    static struct pros_handle_table source, target;
    uint64_t handle, duplicate, copied, moved, stale, move_test_handle;
    uint64_t heap_before;
    uint64_t revoke_handle, revoke_duplicate, revoke_copy;
    uint32_t slot;
    uint16_t generation;
    uint32_t refcount_before;

    object_init(&object, PROS_OBJECT_IPC);
    object_init(&final_object, PROS_OBJECT_FILE);
    if (object.type != PROS_OBJECT_IPC || object.refcount != 1u)
        return -27;
    object_init(&object, UINT16_MAX);
    if (object.type != PROS_OBJECT_IPC || object.refcount != 1u ||
        object.reserved != 0u)
        return -28;
    handle_table_init(&source);
    handle_table_init(&target);

    /*
     * Object-wide revocation is monotonic and applies to every outstanding
     * duplicate/transfer, not merely the handle used to request revocation.
     */
    object_init(&revoke_object, PROS_OBJECT_FILE);
    handle_table_init(&revoke_source);
    handle_table_init(&revoke_target);
    revoke_handle = handle_alloc(&revoke_source, &revoke_object,
                                 PROSENJIT_CAP_READ |
                                 PROSENJIT_CAP_WRITE |
                                 PROSENJIT_CAP_DUPLICATE |
                                 PROSENJIT_CAP_TRANSFER);
    revoke_duplicate = handle_duplicate(&revoke_source, revoke_handle,
                                        PROSENJIT_CAP_READ |
                                        PROSENJIT_CAP_WRITE);
    revoke_copy = handle_transfer_copy(&revoke_source, &revoke_target,
                                       revoke_handle,
                                       PROSENJIT_CAP_READ |
                                       PROSENJIT_CAP_WRITE);
    if (revoke_handle == PROSENJIT_HANDLE_INVALID ||
        revoke_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_copy == PROSENJIT_HANDLE_INVALID ||
        revoke_object.refcount != 4u ||
        object_revoke_rights(&revoke_object,
                             PROSENJIT_CAP_WRITE |
                             PROSENJIT_CAP_DUPLICATE |
                             PROSENJIT_CAP_TRANSFER) != 0 ||
        object_revoke_rights(&revoke_object, 1ULL << 63) == 0 ||
        handle_check(&revoke_source, revoke_handle,
                     PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        handle_check(&revoke_source, revoke_handle,
                     PROSENJIT_CAP_WRITE, PROS_OBJECT_FILE) == 0 ||
        handle_check(&revoke_source, revoke_duplicate,
                     PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        handle_check(&revoke_source, revoke_duplicate,
                     PROSENJIT_CAP_WRITE, PROS_OBJECT_FILE) == 0 ||
        handle_check(&revoke_target, revoke_copy,
                     PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        handle_check(&revoke_target, revoke_copy,
                     PROSENJIT_CAP_WRITE, PROS_OBJECT_FILE) == 0 ||
        handle_duplicate(&revoke_source, revoke_handle,
                         PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_copy(&revoke_source, &revoke_target, revoke_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_move(&revoke_source, &revoke_target, revoke_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_alloc(&revoke_source, &revoke_object,
                     PROSENJIT_CAP_WRITE) != PROSENJIT_HANDLE_INVALID ||
        object_revoke_rights(&revoke_object, PROSENJIT_CAP_READ) != 0 ||
        handle_check(&revoke_source, revoke_handle,
                     PROSENJIT_CAP_READ, PROS_OBJECT_FILE) == 0 ||
        handle_table_close_all(&revoke_source) != 0 ||
        handle_table_close_all(&revoke_target) != 0 ||
        revoke_object.refcount != 1u)
        return -33;
    if (object_release(&revoke_object) != 0 ||
        revoke_object.refcount != 0u)
        return -34;

    /*
     * The owner reference and a handle reference share the object lifetime.
     * Releasing the owner alone must not finalize; closing the final handle
     * must mark dead and invoke the detached finalizer exactly once.
     */
    finalizer_state.calls = 0u;
    finalizer_state.observed_dead_state = 0u;
    handle_table_init(&finalizer_table);
    heap_before = heap_used_bytes();
    finalizable_object = (struct pros_object *)kmalloc(
        sizeof(*finalizable_object));
    if (!finalizable_object)
        return -32;
    object_init_with_finalizer(finalizable_object, PROS_OBJECT_FILE,
                               object_selftest_finalizer, &finalizer_state);
    handle = handle_alloc(&finalizer_table, finalizable_object,
                          PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        finalizable_object->refcount != 2u ||
        object_release(finalizable_object) != 0 ||
        finalizable_object->refcount != 1u ||
        finalizer_state.calls != 0u ||
        handle_close(&finalizer_table, handle) != 0 ||
        finalizer_state.calls != 1u ||
        finalizer_state.observed_dead_state != 1u ||
        heap_used_bytes() != heap_before)
        return -32;

    handle = handle_alloc(&source, &object,
                          PROSENJIT_CAP_READ |
                          PROSENJIT_CAP_DUPLICATE |
                          PROSENJIT_CAP_TRANSFER);
    if (handle == PROSENJIT_HANDLE_INVALID || object.refcount != 2u ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_WRITE,
                     PROS_OBJECT_IPC) == 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_FILE) == 0)
        return -1;

    /* No unused upper bits may alias a valid capability token. */
    if (handle_check(&source, handle | (1ULL << 32),
                     PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        handle_close(&source, handle | (1ULL << 32)) == 0 ||
        handle_duplicate(&source, handle | (1ULL << 32),
                         PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_copy(&source, &target, handle | (1ULL << 32),
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_move(&source, &target, handle | (1ULL << 32),
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        object.refcount != 2u)
        return -2;

    duplicate = handle_duplicate(&source, handle, PROSENJIT_CAP_READ);
    if (duplicate == PROSENJIT_HANDLE_INVALID || object.refcount != 3u ||
        handle_check(&source, duplicate, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0 ||
        handle_check(&source, duplicate, PROSENJIT_CAP_DUPLICATE,
                     PROS_OBJECT_IPC) == 0 ||
        handle_duplicate(&source, duplicate, PROSENJIT_CAP_WRITE) !=
            PROSENJIT_HANDLE_INVALID)
        return -3;

    copied = handle_transfer_copy(&source, &target, handle,
                                  PROSENJIT_CAP_READ);
    if (copied == PROSENJIT_HANDLE_INVALID || object.refcount != 4u ||
        handle_check(&source, handle, PROSENJIT_CAP_TRANSFER,
                     PROS_OBJECT_IPC) != 0 ||
        handle_check(&target, copied, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0)
        return -4;

    moved = handle_transfer_move(&source, &target, handle,
                                 PROSENJIT_CAP_READ);
    if (moved == PROSENJIT_HANDLE_INVALID || object.refcount != 4u ||
        handle_check(&source, handle, 0u, PROS_OBJECT_NONE) == 0 ||
        handle_check(&target, moved, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0)
        return -5;

    refcount_before = object.refcount;
    if (handle_close(&source, handle) == 0 ||
        handle_close(&source, handle | (1ULL << 40)) == 0 ||
        object.refcount != refcount_before ||
        handle_close(&source, duplicate) != 0 ||
        object.refcount != refcount_before - 1u ||
        handle_close(&source, duplicate) == 0 ||
        handle_close(&target, copied) != 0 ||
        handle_close(&target, moved) != 0 ||
        object.refcount != 1u)
        return -6;

    /* Reuse increments generation; the old token never names the new entry. */
    stale = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (stale == PROSENJIT_HANDLE_INVALID ||
        handle_close(&source, stale) != 0)
        return -7;
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID || handle == stale ||
        handle_check(&source, stale, 0u, PROS_OBJECT_NONE) == 0 ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0)
        return -8;

    if (handle_decode(handle, &slot, &generation) != 0)
        return -9;
    refcount_before = object.refcount;
    source.entries[slot].reserved = 1u;
    if (handle_close(&source, handle) == 0 ||
        source.entries[slot].object != &object ||
        object.refcount != refcount_before)
        return -10;
    source.entries[slot].reserved = 0u;

    /* A corrupt zero refcount must not cause close to discard the handle. */
    object.refcount = 0u;
    if (handle_close(&source, handle) == 0 ||
        source.entries[slot].object != &object)
        return -11;
    object.refcount = refcount_before;
    if (handle_close(&source, handle) != 0 || object.refcount != 1u)
        return -12;

    /* Close-all validates the entire table before releasing any reference. */
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    duplicate = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        duplicate == PROSENJIT_HANDLE_INVALID || object.refcount != 3u ||
        handle_decode(duplicate, &slot, &generation) != 0)
        return -13;
    source.entries[slot].reserved = 1u;
    if (handle_table_close_all(&source) == 0 ||
        object.refcount != 3u ||
        handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_IPC) != 0)
        return -14;
    source.entries[slot].reserved = 0u;
    if (handle_table_close_all(&source) != 0 || object.refcount != 1u)
        return -15;

    /* Corrupt empty slots are skipped, never used to mint a handle. */
    handle_table_init(&source);
    source.entries[1].reserved = 1u;
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        (handle & HANDLE_SLOT_MASK) != 2u ||
        source.entries[1].reserved != 1u ||
        handle_close(&source, handle) != 0)
        return -23;
    source.entries[1].reserved = 0u;

    /* Generation exhaustion retires a slot instead of wrapping into ABA. */
    handle_table_init(&generation_table);
    object_init(&generation_object, PROS_OBJECT_FILE);
    generation_table.entries[1].generation = UINT16_MAX;
    handle = handle_alloc(&generation_table, &generation_object,
                          PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        (handle & HANDLE_SLOT_MASK) != 2u ||
        handle_close(&generation_table, handle) != 0 ||
        generation_object.refcount != 1u)
        return -16;

    /* Full-table exhaustion is fail-closed and close-all releases every ref. */
    handle_table_init(&capacity_table);
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        object_init(&capacity_objects[i], PROS_OBJECT_FILE);
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        if (handle_alloc(&capacity_table, &capacity_objects[i],
                         PROSENJIT_CAP_READ) == PROSENJIT_HANDLE_INVALID)
            return -17;
    }
    if (handle_alloc(&capacity_table, &capacity_objects[0],
                     PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_table_close_all(&capacity_table) != 0)
        return -18;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        if (capacity_objects[i].refcount != 1u ||
            capacity_objects[i].type != PROS_OBJECT_FILE)
            return -19;

    /*
     * A full destination must not consume a source capability. Exercise both
     * copy and move failure while the source remains independently usable.
     */
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i)
        if (handle_alloc(&capacity_table, &capacity_objects[i],
                         PROSENJIT_CAP_READ) == PROSENJIT_HANDLE_INVALID)
            return -25;
    handle_table_init(&source);
    object_init(&move_test_object, PROS_OBJECT_IPC);
    move_test_handle = handle_alloc(&source, &move_test_object,
                                    PROSENJIT_CAP_READ |
                                    PROSENJIT_CAP_TRANSFER);
    if (move_test_handle == PROSENJIT_HANDLE_INVALID ||
        handle_transfer_copy(&source, &capacity_table, move_test_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_transfer_move(&source, &capacity_table, move_test_handle,
                             PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        handle_check(&source, move_test_handle, PROSENJIT_CAP_TRANSFER,
                     PROS_OBJECT_IPC) != 0 ||
        move_test_object.refcount != 2u ||
        handle_close(&source, move_test_handle) != 0 ||
        move_test_object.refcount != 1u ||
        handle_table_close_all(&capacity_table) != 0)
        return -26;

    /* A released object cannot be retained or released a second time. */
    if (object_release(&final_object) != 0 ||
        final_object.refcount != 0u ||
        final_object.type != PROS_OBJECT_NONE ||
        object_retain(&final_object) == 0 ||
        object_release(&final_object) == 0 ||
        handle_alloc(&source, &final_object, PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID)
        return -20;

    /* Refcount overflow and corrupted reserved state are fail-closed. */
    object.refcount = UINT32_MAX;
    if (object_retain(&object) == 0 || object.refcount != UINT32_MAX)
        return -21;
    object.refcount = 1u;
    object.reserved = 1u;
    if (object_retain(&object) == 0 ||
        handle_alloc(&source, &object, PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID)
        return -22;
    object.reserved = 0u;

    /* Unknown type corruption must not authorize or consume a live handle. */
    handle = handle_alloc(&source, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID)
        return -29;
    object.type = UINT16_MAX;
    if (handle_check(&source, handle, PROSENJIT_CAP_READ,
                     PROS_OBJECT_NONE) == 0 ||
        handle_close(&source, handle) == 0 ||
        object.refcount != 2u)
        return -30;
    object.type = PROS_OBJECT_IPC;
    if (handle_close(&source, handle) != 0 || object.refcount != 1u)
        return -31;

    if (object_release(&object) != 0 ||
        object.refcount != 0u || object.type != PROS_OBJECT_NONE)
        return -24;

    return 0;
}
