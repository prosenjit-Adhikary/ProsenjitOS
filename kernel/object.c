#include "object.h"

#define HANDLE_SLOT_BITS 8u
#define HANDLE_SLOT_MASK 0xFFULL
#define HANDLE_GENERATION_SHIFT HANDLE_SLOT_BITS

static uint64_t make_handle(uint32_t slot, uint16_t generation) {
    return ((uint64_t)generation << HANDLE_GENERATION_SHIFT) | (uint64_t)slot;
}
static uint32_t handle_slot(uint64_t handle) { return (uint32_t)(handle & HANDLE_SLOT_MASK); }
static uint16_t handle_generation(uint64_t handle) { return (uint16_t)(handle >> HANDLE_GENERATION_SHIFT); }

static int handle_parts(uint64_t handle, uint32_t *slot, uint16_t *generation) {
    if (handle == PROSENJIT_HANDLE_INVALID) return -1;
    *slot = handle_slot(handle);
    *generation = handle_generation(handle);
    return (*slot == 0 || *slot >= PROSENJIT_HANDLE_MAX || *generation == 0) ? -1 : 0;
}

static uint64_t table_lock(struct pros_handle_table *table) {
    return pros_ticket_lock_acquire(&table->lock);
}
static void table_unlock(struct pros_handle_table *table, uint64_t flags) {
    pros_ticket_lock_release(&table->lock, flags);
}

/* Caller holds table->lock. */
static uint64_t handle_alloc_locked(struct pros_handle_table *table,
                                    struct pros_object *object, uint64_t rights) {
    if (!object || __atomic_load_n(&object->refcount, __ATOMIC_ACQUIRE) == 0 ||
        rights == 0 || (rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0)
        return PROSENJIT_HANDLE_INVALID;
    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object && entry->generation != UINT16_MAX) {
            if (object_retain(object) != 0) return PROSENJIT_HANDLE_INVALID;
            entry->object = object;
            entry->rights = rights;
            return make_handle(i, entry->generation);
        }
    }
    return PROSENJIT_HANDLE_INVALID;
}

/* Caller holds table->lock. */
static int handle_close_locked(struct pros_handle_table *table, uint64_t handle,
                               struct pros_object **released) {
    uint32_t slot; uint16_t generation;
    if (handle_parts(handle, &slot, &generation) != 0) return -1;
    struct pros_handle_entry *entry = &table->entries[slot];
    if (!entry->object || entry->generation != generation) return -1;
    *released = entry->object;
    entry->object = 0;
    entry->rights = 0;
    if (entry->generation != UINT16_MAX) ++entry->generation;
    return 0;
}

void object_init_with_destructor(struct pros_object *object, uint16_t type,
                                 pros_object_destroy_fn destroy) {
    if (!object || type == PROS_OBJECT_NONE) return;
    object->type = type;
    object->reserved = 0;
    object->destroy = destroy;
    __atomic_store_n(&object->refcount, 1u, __ATOMIC_RELEASE);
}

void object_init(struct pros_object *object, uint16_t type) {
    object_init_with_destructor(object, type, 0);
}
int object_retain(struct pros_object *object) {
    if (!object || __atomic_load_n(&object->type, __ATOMIC_ACQUIRE) == PROS_OBJECT_NONE) return -1;
    uint32_t refs = __atomic_load_n(&object->refcount, __ATOMIC_ACQUIRE);
    for (;;) {
        if (refs == 0u || refs == UINT32_MAX) return -1;
        if (__atomic_compare_exchange_n(&object->refcount, &refs, refs + 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
}
int object_release(struct pros_object *object) {
    if (!object) return -1;
    uint32_t refs = __atomic_load_n(&object->refcount, __ATOMIC_ACQUIRE);
    for (;;) {
        if (refs == 0u) return -1;
        if (__atomic_compare_exchange_n(&object->refcount, &refs, refs - 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (refs == 1u) {
                /* The 1->0 transition has one winner; detach before callback. */
                pros_object_destroy_fn destroy =
                    __atomic_exchange_n(&object->destroy, 0, __ATOMIC_ACQ_REL);
                __atomic_store_n(&object->type, PROS_OBJECT_NONE, __ATOMIC_RELEASE);
                if (destroy)
                    destroy(object);
            }
            return 0;
        }
    }
}
void handle_table_init(struct pros_handle_table *table) {
    if (!table) return;
    __atomic_store_n(&table->lock.next, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&table->lock.owner, 0u, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        table->entries[i].object = 0; table->entries[i].generation = 1;
        table->entries[i].reserved = 0; table->entries[i].rights = 0;
    }
}
uint64_t handle_alloc(struct pros_handle_table *table, struct pros_object *object, uint64_t rights) {
    if (!table) return PROSENJIT_HANDLE_INVALID;
    uint64_t flags = table_lock(table);
    uint64_t result = handle_alloc_locked(table, object, rights);
    table_unlock(table, flags);
    return result;
}
struct pros_object *handle_acquire(struct pros_handle_table *table, uint64_t handle,
                                   uint64_t required_rights, uint16_t expected_type) {
    if (!table) return 0;
    uint32_t slot; uint16_t generation;
    if (handle_parts(handle, &slot, &generation) != 0) return 0;
    uint64_t flags = table_lock(table);
    struct pros_handle_entry *entry = &table->entries[slot];
    struct pros_object *object = entry->object;
    if (!object || entry->generation != generation ||
        (entry->rights & required_rights) != required_rights ||
        (expected_type != PROS_OBJECT_NONE &&
         __atomic_load_n(&object->type, __ATOMIC_ACQUIRE) != expected_type) ||
        object_retain(object) != 0) object = 0;
    table_unlock(table, flags);
    return object;
}
/* Caller holds table->lock. */
static int handle_table_validate_locked(
    const struct pros_handle_table *table, uint64_t allowed_rights)
{
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &table->entries[i];
        uint32_t table_references = 0u;
        uint32_t object_references;

        if (!entry->object) {
            if (entry->rights != 0u)
                return -1;
            continue;
        }

        for (uint32_t j = 1u; j < PROSENJIT_HANDLE_MAX; ++j) {
            if (table->entries[j].object == entry->object)
                ++table_references;
        }
        object_references =
            __atomic_load_n(&entry->object->refcount, __ATOMIC_ACQUIRE);
        if (entry->generation == 0u || table_references == 0u ||
            object_references < table_references ||
            __atomic_load_n(&entry->object->type, __ATOMIC_ACQUIRE) ==
                PROS_OBJECT_NONE ||
            entry->rights == 0u ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u ||
            (entry->rights & ~allowed_rights) != 0u)
            return -1;
    }
    return 0;
}

int handle_table_validate(struct pros_handle_table *table,
                          uint64_t allowed_rights)
{
    int rc;
    uint64_t flags;

    if (!table || (allowed_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u)
        return -1;
    flags = table_lock(table);
    rc = handle_table_validate_locked(table, allowed_rights);
    table_unlock(table, flags);
    return rc;
}

int handle_check(const struct pros_handle_table *table, uint64_t handle,
                 uint64_t required_rights, uint16_t expected_type) {
    struct pros_object *object = handle_acquire((struct pros_handle_table *)table,
                                                handle, required_rights, expected_type);
    if (!object) return -1;
    return object_release(object);
}
int handle_close(struct pros_handle_table *table, uint64_t handle) {
    if (!table) return -1;
    uint64_t flags = table_lock(table);
    struct pros_object *object = 0;
    int rc = handle_close_locked(table, handle, &object);
    table_unlock(table, flags);
    if (rc == 0) rc = object_release(object);
    return rc;
}

static uint32_t object_destroy_selftest_calls;

static void object_destroy_selftest_callback(struct pros_object *object) {
    (void)object;
    __atomic_add_fetch(&object_destroy_selftest_calls, 1u, __ATOMIC_ACQ_REL);
}

int object_handle_table_selftest(void) {
    struct pros_object object;
    struct pros_handle_table table;
    const uint64_t rights = PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE;
    object_init(&object, PROS_OBJECT_FILE);
    handle_table_init(&table);

    uint64_t first = handle_alloc(&table, &object, rights);
    if (first == PROSENJIT_HANDLE_INVALID)
        return -1;
    uint64_t second = handle_duplicate(&table, first, PROSENJIT_CAP_READ);
    if (second == PROSENJIT_HANDLE_INVALID) {
        (void)handle_table_close_all(&table);
        (void)object_release(&object);
        return -2;
    }
    if (__atomic_load_n(&object.refcount, __ATOMIC_ACQUIRE) != 3u ||
        handle_table_validate(&table, PROSENJIT_CAP_RIGHTS_ALL) != 0) {
        (void)handle_table_close_all(&table);
        (void)object_release(&object);
        return -3;
    }

    /*
     * Simulate a corrupted table whose two slots claim references but the
     * object only has one. Validation must reject it before close_all can
     * partially release the first slot and underflow on the second.
     */
    __atomic_store_n(&object.refcount, 1u, __ATOMIC_RELEASE);
    int corrupt_rc = handle_table_validate(&table, PROSENJIT_CAP_RIGHTS_ALL);
    int corrupt_close_rc = handle_table_close_all(&table);
    int entries_preserved = table.entries[1].object == &object &&
                            table.entries[2].object == &object;
    __atomic_store_n(&object.refcount, 3u, __ATOMIC_RELEASE);
    if (corrupt_rc == 0 || corrupt_close_rc == 0 || !entries_preserved) {
        (void)handle_table_close_all(&table);
        (void)object_release(&object);
        return -4;
    }

    if (handle_table_close_all(&table) != 0 ||
        __atomic_load_n(&object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        handle_table_validate(&table, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        handle_table_close_all(&table) != 0 ||
        object_release(&object) != 0 ||
        __atomic_load_n(&object.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&object.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE)
        return -5;

    struct pros_object destroy_probe;
    struct pros_object direct_probe;
    struct pros_handle_table destroy_table;
    const uint64_t destroy_rights =
        PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE;
    __atomic_store_n(&object_destroy_selftest_calls, 0u, __ATOMIC_RELEASE);

    /* A non-final release must not run the destructor. */
    object_init_with_destructor(&direct_probe, PROS_OBJECT_FILE,
                                object_destroy_selftest_callback);
    if (object_retain(&direct_probe) != 0 ||
        object_release(&direct_probe) != 0 ||
        __atomic_load_n(&object_destroy_selftest_calls, __ATOMIC_ACQUIRE) != 0u ||
        object_release(&direct_probe) != 0 ||
        __atomic_load_n(&object_destroy_selftest_calls, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&direct_probe.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&direct_probe.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE ||
        object_release(&direct_probe) == 0 ||
        __atomic_load_n(&object_destroy_selftest_calls, __ATOMIC_ACQUIRE) != 1u)
        return -6;

    /* Duplicate handles each own a reference; close_all drops them outside the lock. */
    __atomic_store_n(&object_destroy_selftest_calls, 0u, __ATOMIC_RELEASE);
    object_init_with_destructor(&destroy_probe, PROS_OBJECT_FILE,
                                object_destroy_selftest_callback);
    handle_table_init(&destroy_table);
    uint64_t destroy_first =
        handle_alloc(&destroy_table, &destroy_probe, destroy_rights);
    uint64_t destroy_second =
        handle_duplicate(&destroy_table, destroy_first, PROSENJIT_CAP_READ);
    if (destroy_first == PROSENJIT_HANDLE_INVALID ||
        destroy_second == PROSENJIT_HANDLE_INVALID) {
        (void)handle_table_close_all(&destroy_table);
        (void)object_release(&destroy_probe);
        return -7;
    }
    if (object_release(&destroy_probe) != 0 ||
        __atomic_load_n(&destroy_probe.refcount, __ATOMIC_ACQUIRE) != 2u ||
        handle_table_close_all(&destroy_table) != 0 ||
        __atomic_load_n(&destroy_probe.refcount, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&destroy_probe.type, __ATOMIC_ACQUIRE) != PROS_OBJECT_NONE ||
        __atomic_load_n(&object_destroy_selftest_calls, __ATOMIC_ACQUIRE) != 1u ||
        handle_table_close_all(&destroy_table) != 0 ||
        handle_close(&destroy_table, destroy_first) == 0 ||
        __atomic_load_n(&object_destroy_selftest_calls, __ATOMIC_ACQUIRE) != 1u)
        return -8;

    return 0;
}

int handle_table_close_all(struct pros_handle_table *table) {
    struct pros_object *released[PROSENJIT_HANDLE_MAX - 1u];
    uint32_t count = 0u;
    uint64_t flags;

    if (!table) return -1;
    flags = table_lock(table);
    /*
     * Refuse destructive cleanup when slot accounting is corrupt. Otherwise
     * an under-counted object could be finalized while another slot still
     * points at it.
     */
    if (handle_table_validate_locked(table, PROSENJIT_CAP_RIGHTS_ALL) != 0) {
        table_unlock(table, flags);
        return -1;
    }
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object) continue;
        released[count++] = entry->object;
        entry->object = 0; entry->rights = 0;
        if (entry->generation != UINT16_MAX) ++entry->generation;
    }
    table_unlock(table, flags);
    int rc = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (object_release(released[i]) != 0) rc = -1;
    return rc;
}
uint64_t handle_duplicate(struct pros_handle_table *table, uint64_t source_handle,
                          uint64_t requested_rights) {
    if (!table || requested_rights == 0 ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0) return PROSENJIT_HANDLE_INVALID;
    uint32_t slot; uint16_t generation;
    if (handle_parts(source_handle, &slot, &generation) != 0) return PROSENJIT_HANDLE_INVALID;
    uint64_t flags = table_lock(table);
    struct pros_handle_entry *source = &table->entries[slot];
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (source->object && source->generation == generation &&
        (source->rights & PROSENJIT_CAP_DUPLICATE) != 0 &&
        (requested_rights & ~source->rights) == 0)
        result = handle_alloc_locked(table, source->object, requested_rights);
    table_unlock(table, flags);
    return result;
}

/* Lock two tables in address order; no nested public table operation is used. */
static void lock_pair(struct pros_handle_table *a, struct pros_handle_table *b,
                      uint64_t *fa, uint64_t *fb) {
    if ((uintptr_t)a < (uintptr_t)b) {
        *fa = table_lock(a); *fb = table_lock(b);
    } else {
        *fb = table_lock(b); *fa = table_lock(a);
    }
}
static void unlock_pair(struct pros_handle_table *a, struct pros_handle_table *b,
                        uint64_t fa, uint64_t fb) {
    if ((uintptr_t)a < (uintptr_t)b) {
        table_unlock(b, fb); table_unlock(a, fa);
    } else {
        table_unlock(a, fa); table_unlock(b, fb);
    }
}
uint64_t handle_transfer_copy(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle, uint64_t requested_rights) {
    if (!source_table || !target_table || source_table == target_table ||
        requested_rights == 0 || (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0)
        return PROSENJIT_HANDLE_INVALID;
    uint32_t slot; uint16_t generation;
    if (handle_parts(source_handle, &slot, &generation) != 0) return PROSENJIT_HANDLE_INVALID;
    uint64_t fs, ft; lock_pair(source_table, target_table, &fs, &ft);
    struct pros_handle_entry *source = &source_table->entries[slot];
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (source->object && source->generation == generation &&
        (source->rights & PROSENJIT_CAP_TRANSFER) != 0 &&
        (requested_rights & ~source->rights) == 0)
        result = handle_alloc_locked(target_table, source->object, requested_rights);
    unlock_pair(source_table, target_table, fs, ft);
    return result;
}
uint64_t handle_transfer_move(struct pros_handle_table *source_table,
                              struct pros_handle_table *target_table,
                              uint64_t source_handle, uint64_t requested_rights) {
    if (!source_table || !target_table || source_table == target_table ||
        requested_rights == 0 || (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0)
        return PROSENJIT_HANDLE_INVALID;
    uint32_t slot; uint16_t generation;
    if (handle_parts(source_handle, &slot, &generation) != 0) return PROSENJIT_HANDLE_INVALID;
    uint64_t fs, ft; lock_pair(source_table, target_table, &fs, &ft);
    struct pros_handle_entry *source = &source_table->entries[slot];
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (source->object && source->generation == generation &&
        (source->rights & PROSENJIT_CAP_TRANSFER) != 0 &&
        (requested_rights & ~source->rights) == 0) {
        struct pros_object *object = source->object;
        result = handle_alloc_locked(target_table, object, requested_rights);
        if (result != PROSENJIT_HANDLE_INVALID) {
            struct pros_object *released = 0;
            if (handle_close_locked(source_table, source_handle, &released) != 0) {
                struct pros_object *target_released = 0;
                if (handle_close_locked(target_table, result,
                                        &target_released) == 0)
                    released = target_released;
                result = PROSENJIT_HANDLE_INVALID;
            }
            /*
             * A final release may invoke an object destructor. Never run an
             * arbitrary callback while either handle-table lock is held.
             */
            unlock_pair(source_table, target_table, fs, ft);
            if (released && object_release(released) != 0)
                return PROSENJIT_HANDLE_INVALID;
            return result;
        }
    }
    unlock_pair(source_table, target_table, fs, ft);
    return result;
}
