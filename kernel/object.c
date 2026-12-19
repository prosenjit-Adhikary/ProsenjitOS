#include "object.h"

#define HANDLE_SLOT_BITS 8u
#define HANDLE_SLOT_MASK 0xFFULL
#define HANDLE_GENERATION_SHIFT HANDLE_SLOT_BITS

/* IRQ-safe spin gate: local preemption is disabled while CPUs serialize. */
static uint64_t handle_table_lock(struct pros_handle_table *table) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_test_and_set(&table->lock, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    return flags;
}
static void handle_table_unlock(struct pros_handle_table *table, uint64_t flags) {
    __atomic_clear(&table->lock, __ATOMIC_RELEASE);
    if (flags & (1ull << 9)) __asm__ volatile ("sti" ::: "memory");
}

static uint64_t make_handle(uint32_t slot, uint16_t generation) {
    return ((uint64_t)generation << HANDLE_GENERATION_SHIFT) |
           (uint64_t)slot;
}

static uint32_t handle_slot(uint64_t handle) {
    return (uint32_t)(handle & HANDLE_SLOT_MASK);
}

static uint16_t handle_generation(uint64_t handle) {
    return (uint16_t)(handle >> HANDLE_GENERATION_SHIFT);
}

void object_init(struct pros_object *object, uint16_t type) {
    if (!object || type == PROS_OBJECT_NONE) return;
    object->type = type;
    object->reserved = 0;
    object->refcount = 1;
    object->destroy = 0;
}

int object_set_destructor(struct pros_object *object,
                          pros_object_destroy_fn destroy) {
    if (!object || object->type == PROS_OBJECT_NONE ||
        object->refcount != 1 || !destroy || object->destroy)
        return -1;
    object->destroy = destroy;
    return 0;
}

int object_retain(struct pros_object *object) {
    if (!object) return -1;
    uint32_t count=__atomic_load_n(&object->refcount,__ATOMIC_ACQUIRE);
    for (;;) {
        if (count==0u || count==UINT32_MAX) return -1;
        if (__atomic_compare_exchange_n(&object->refcount,&count,count+1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    }
}

int object_release(struct pros_object *object) {
    if (!object) return -1;
    uint32_t count=__atomic_load_n(&object->refcount,__ATOMIC_ACQUIRE);
    for (;;) {
        if (count==0u) return -1;
        if (__atomic_compare_exchange_n(&object->refcount,&count,count-1u,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) break;
    }
    if (count==1u) {
        pros_object_destroy_fn destroy=object->destroy;
        object->type=PROS_OBJECT_NONE; object->destroy=0;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (destroy) destroy(object);
    }
    return 0;
}

void handle_table_init(struct pros_handle_table *table) {
    if (!table) return;

    __atomic_store_n(&table->lock,0u,__ATOMIC_RELAXED);
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        table->entries[i].object = 0;
        table->entries[i].generation = 1;
        table->entries[i].reserved = 0;
        table->entries[i].rights = 0;
    }
}

uint64_t handle_alloc(struct pros_handle_table *table,struct pros_object *object,uint64_t rights) {
    if (!table || !object || rights==0 || (rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0) return PROSENJIT_HANDLE_INVALID;
    uint64_t flags=handle_table_lock(table),result=PROSENJIT_HANDLE_INVALID;
    for (uint32_t i=1;i<PROSENJIT_HANDLE_MAX;++i) {
        struct pros_handle_entry *entry=&table->entries[i];
        if (!entry->object && entry->generation!=UINT16_MAX) {
            if (object_retain(object)==0) { entry->object=object; entry->rights=rights; result=make_handle(i,entry->generation); }
            break;
        }
    }
    handle_table_unlock(table,flags); return result;
}

int handle_acquire(struct pros_handle_table *table,uint64_t handle,uint64_t required_rights,uint16_t expected_type,struct pros_object **object_out,uint64_t *rights_out) {
    if (object_out) *object_out=0;
    if (rights_out) *rights_out=0;
    if (!table || !object_out || handle==PROSENJIT_HANDLE_INVALID) return -1;
    uint32_t slot=handle_slot(handle); uint16_t generation=handle_generation(handle);
    if (slot==0 || slot>=PROSENJIT_HANDLE_MAX || generation==0) return -1;
    uint64_t flags=handle_table_lock(table); struct pros_handle_entry *entry=&table->entries[slot]; int rc=-1;
    if (entry->object && entry->generation==generation && (entry->rights & required_rights)==required_rights &&
        (expected_type==PROS_OBJECT_NONE || entry->object->type==expected_type) && object_retain(entry->object)==0) {
        *object_out=entry->object; if (rights_out) *rights_out=entry->rights; rc=0;
    }
    handle_table_unlock(table,flags); return rc;
}
int handle_table_validate(struct pros_handle_table *table,uint64_t allowed_rights) {
    if (!table || (allowed_rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0) return -1;
    uint64_t flags=handle_table_lock(table);
    int rc=0;
    for (uint32_t i=1;i<PROSENJIT_HANDLE_MAX;++i) {
        const struct pros_handle_entry *entry=&table->entries[i];
        if (!entry->object) continue;

        /*
         * Each occupied slot owns one reference. Validate the aggregate
         * ownership for duplicate handles as well as the individual entry;
         * process teardown relies on this check before it reaps threads.
         */
        uint32_t table_owned_refs=0u;
        for (uint32_t j=1;j<PROSENJIT_HANDLE_MAX;++j)
            if (table->entries[j].object==entry->object)
                ++table_owned_refs;

        if (entry->generation==0u ||
            __atomic_load_n(&entry->object->refcount,__ATOMIC_ACQUIRE)<table_owned_refs ||
            entry->object->type==PROS_OBJECT_NONE ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0u ||
            (entry->rights & ~allowed_rights)!=0u) {
            rc=-1;
            break;
        }
    }
    handle_table_unlock(table,flags);
    return rc;
}

int handle_check(const struct pros_handle_table *table,uint64_t handle,uint64_t required_rights,uint16_t expected_type) {
    struct pros_object *object=0;
    if (handle_acquire((struct pros_handle_table *)table,handle,required_rights,expected_type,&object,0)!=0) return -1;
    return object_release(object);
}

int handle_table_close_all(struct pros_handle_table *table) {
    struct pros_object *detached[PROSENJIT_HANDLE_MAX];
    uint32_t count = 0u;
    if (!table) return -1;

    /*
     * Validate and detach under one table lock. This prevents a concurrent
     * close/reuse from turning close-all into a partially applied sequence.
     * Every occupied entry owns a reference, so the detached references
     * remain valid until released below.
     */
    uint64_t flags = handle_table_lock(table);
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object) continue;
        uint32_t table_owned_refs = 0u;
        for (uint32_t j = 1u; j < PROSENJIT_HANDLE_MAX; ++j)
            if (table->entries[j].object == entry->object)
                ++table_owned_refs;
        if (entry->generation == 0u ||
            __atomic_load_n(&entry->object->refcount, __ATOMIC_ACQUIRE) <
                table_owned_refs ||
            entry->object->type == PROS_OBJECT_NONE ||
            (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
            handle_table_unlock(table, flags);
            return -1;
        }
    }

    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i) {
        struct pros_handle_entry *entry = &table->entries[i];
        if (!entry->object) continue;
        detached[count++] = entry->object;
        entry->object = 0;
        entry->rights = 0u;
        if (entry->generation != UINT16_MAX)
            ++entry->generation;
    }
    handle_table_unlock(table, flags);

    for (uint32_t i = 0u; i < count; ++i) {
        if (object_release(detached[i]) != 0)
            return -1; /* Indicates corrupt reference accounting. */
    }
    return 0;
}

int handle_close(struct pros_handle_table *table,uint64_t handle) {
    if (!table || handle==PROSENJIT_HANDLE_INVALID) return -1;
    uint32_t slot=handle_slot(handle); uint16_t generation=handle_generation(handle);
    if (slot==0 || slot>=PROSENJIT_HANDLE_MAX || generation==0) return -1;
    uint64_t flags=handle_table_lock(table); struct pros_handle_entry *entry=&table->entries[slot];
    if (!entry->object || entry->generation!=generation) { handle_table_unlock(table,flags); return -1; }
    struct pros_object *object=entry->object; entry->object=0; entry->rights=0;
    if (entry->generation!=UINT16_MAX) ++entry->generation;
    handle_table_unlock(table,flags); return object_release(object);
}

uint64_t handle_duplicate(struct pros_handle_table *table,uint64_t source_handle,uint64_t requested_rights) {
    struct pros_object *object=0; uint64_t source_rights=0;
    if (!table || requested_rights==0 || (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0 ||
        handle_acquire(table,source_handle,PROSENJIT_CAP_DUPLICATE,PROS_OBJECT_NONE,&object,&source_rights)!=0) return PROSENJIT_HANDLE_INVALID;
    uint64_t result=(requested_rights & ~source_rights)==0?handle_alloc(table,object,requested_rights):PROSENJIT_HANDLE_INVALID;
    (void)object_release(object); return result;
}

uint64_t handle_transfer_copy(struct pros_handle_table *source_table,struct pros_handle_table *target_table,uint64_t source_handle,uint64_t requested_rights) {
    struct pros_object *object=0; uint64_t source_rights=0;
    if (!source_table || !target_table || requested_rights==0 || (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0 ||
        handle_acquire(source_table,source_handle,PROSENJIT_CAP_TRANSFER,PROS_OBJECT_NONE,&object,&source_rights)!=0) return PROSENJIT_HANDLE_INVALID;
    uint64_t result=(requested_rights & ~source_rights)==0?handle_alloc(target_table,object,requested_rights):PROSENJIT_HANDLE_INVALID;
    (void)object_release(object); return result;
}

uint64_t handle_transfer_move(struct pros_handle_table *source_table,
                                 struct pros_handle_table *target_table,
                                 uint64_t source_handle,
                                 uint64_t requested_rights) {
    if (!source_table || !target_table || source_table == target_table ||
        requested_rights == 0 ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        source_handle == PROSENJIT_HANDLE_INVALID)
        return PROSENJIT_HANDLE_INVALID;

    uint32_t source_slot = handle_slot(source_handle);
    uint16_t source_generation = handle_generation(source_handle);
    if (source_slot == 0 || source_slot >= PROSENJIT_HANDLE_MAX ||
        source_generation == 0)
        return PROSENJIT_HANDLE_INVALID;

    /*
     * Lock both tables in address order. With both gates held, the source
     * capability disappears and the target capability appears as one
     * indivisible operation to all ordinary handle-table users.
     */
    struct pros_handle_table *first =
        (uintptr_t)source_table < (uintptr_t)target_table
            ? source_table : target_table;
    struct pros_handle_table *second =
        first == source_table ? target_table : source_table;
    uint64_t first_flags = handle_table_lock(first);
    uint64_t second_flags = handle_table_lock(second);

    struct pros_handle_entry *source = &source_table->entries[source_slot];
    uint32_t target_slot = 0;
    uint64_t result = PROSENJIT_HANDLE_INVALID;

    if (source->object && source->generation == source_generation &&
        (source->rights & PROSENJIT_CAP_TRANSFER) != 0 &&
        (requested_rights & ~source->rights) == 0 &&
        source->object->type != PROS_OBJECT_NONE) {
        for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i) {
            struct pros_handle_entry *candidate = &target_table->entries[i];
            if (!candidate->object && candidate->generation != UINT16_MAX) {
                target_slot = i;
                break;
            }
        }
    }

    if (target_slot != 0) {
        struct pros_handle_entry *target = &target_table->entries[target_slot];
        target->object = source->object;
        target->rights = requested_rights;
        source->object = 0;
        source->rights = 0;
        if (source->generation != UINT16_MAX)
            ++source->generation;
        result = make_handle(target_slot, target->generation);
    }

    handle_table_unlock(second, second_flags);
    handle_table_unlock(first, first_flags);
    return result;
}


/* Destructor callback runs exactly once when the final owned reference drops. */
static uint32_t object_selftest_destroy_count;

static void object_selftest_destroy(struct pros_object *object)
{
    if (object && object->type == PROS_OBJECT_NONE)
        ++object_selftest_destroy_count;
}

int object_lifetime_selftest(void)
{
    struct pros_object object;
    struct pros_handle_table handles;
    uint64_t handle;

    object_selftest_destroy_count = 0u;
    object_init(&object, PROS_OBJECT_FILE);
    handle_table_init(&handles);
    if (object_set_destructor(&object, object_selftest_destroy) != 0)
        return -1;
    handle = handle_alloc(&handles, &object, PROSENJIT_CAP_READ);
    if (handle == PROSENJIT_HANDLE_INVALID || object.refcount != 2u)
        return -2;

    /* Drop the creator's reference; the published handle owns the last one. */
    if (object_release(&object) != 0 || object.refcount != 1u ||
        object_selftest_destroy_count != 0u)
        return -3;
    if (handle_close(&handles, handle) != 0 ||
        object_selftest_destroy_count != 1u ||
        object.type != PROS_OBJECT_NONE || object.destroy != 0)
        return -4;
    if (handle_close(&handles, handle) == 0 || object_selftest_destroy_count != 1u)
        return -5;

    /* A retained lookup must keep the object alive after concurrent close. */
    object_init(&object, PROS_OBJECT_FILE);
    handle_table_init(&handles);
    if (object_set_destructor(&object, object_selftest_destroy) != 0) return -6;
    handle=handle_alloc(&handles,&object,PROSENJIT_CAP_READ);
    if (handle==PROSENJIT_HANDLE_INVALID || object_release(&object)!=0) return -7;
    struct pros_object *pinned=0;
    if (handle_acquire(&handles,handle,PROSENJIT_CAP_READ,PROS_OBJECT_FILE,&pinned,0)!=0 || !pinned) return -8;
    if (handle_close(&handles,handle)!=0 || object.type!=PROS_OBJECT_FILE || object.refcount!=1u || object_selftest_destroy_count!=1u) return -9;
    if (object_release(pinned)!=0 || object.type!=PROS_OBJECT_NONE || object_selftest_destroy_count!=2u) return -10;
    if (handle_acquire(&handles,handle,0,PROS_OBJECT_NONE,&pinned,0)==0) { (void)object_release(pinned); return -11; }

    /*
     * A move must publish the destination and revoke the source under both
     * table locks, without changing the object's owned-reference count.
     */
    struct pros_handle_table source_table, target_table;
    object_init(&object, PROS_OBJECT_FILE);
    handle_table_init(&source_table);
    handle_table_init(&target_table);
    if (object_set_destructor(&object, object_selftest_destroy) != 0)
        return -12;
    uint64_t source_handle = handle_alloc(&source_table, &object,
        PROSENJIT_CAP_TRANSFER | PROSENJIT_CAP_READ);
    if (source_handle == PROSENJIT_HANDLE_INVALID ||
        object.refcount != 2u || object_release(&object) != 0)
        return -13;
    uint32_t owned_before_move = __atomic_load_n(&object.refcount,
                                                  __ATOMIC_ACQUIRE);
    uint64_t moved_handle = handle_transfer_move(&source_table, &target_table,
        source_handle, PROSENJIT_CAP_READ);
    if (moved_handle == PROSENJIT_HANDLE_INVALID ||
        __atomic_load_n(&object.refcount, __ATOMIC_ACQUIRE) != owned_before_move ||
        handle_acquire(&source_table, source_handle, 0, PROS_OBJECT_NONE,
                       &pinned, 0) == 0)
        return -14;
    if (handle_acquire(&target_table, moved_handle, PROSENJIT_CAP_READ,
                       PROS_OBJECT_FILE, &pinned, 0) != 0)
        return -15;
    if (object_release(pinned) != 0 ||
        handle_close(&target_table, moved_handle) != 0 ||
        object.type != PROS_OBJECT_NONE || object_selftest_destroy_count != 3u)
        return -16;

    /*
     * close-all is transactional with respect to table validation: a corrupt
     * later slot must not detach an earlier valid handle.
     */
    struct pros_object first, second;
    struct pros_handle_table close_all_table;
    object_init(&first, PROS_OBJECT_FILE);
    object_init(&second, PROS_OBJECT_FILE);
    handle_table_init(&close_all_table);
    if (object_set_destructor(&first, object_selftest_destroy) != 0 ||
        object_set_destructor(&second, object_selftest_destroy) != 0)
        return -17;
    uint64_t first_handle = handle_alloc(&close_all_table, &first,
                                         PROSENJIT_CAP_READ);
    uint64_t second_handle = handle_alloc(&close_all_table, &second,
                                          PROSENJIT_CAP_READ);
    if (first_handle == PROSENJIT_HANDLE_INVALID ||
        second_handle == PROSENJIT_HANDLE_INVALID ||
        object_release(&first) != 0 || object_release(&second) != 0)
        return -18;
    uint32_t second_slot = handle_slot(second_handle);
    uint64_t saved_rights = close_all_table.entries[second_slot].rights;
    close_all_table.entries[second_slot].rights = UINT64_MAX;
    if (handle_table_close_all(&close_all_table) == 0 ||
        close_all_table.entries[handle_slot(first_handle)].object != &first ||
        close_all_table.entries[second_slot].object != &second ||
        object_selftest_destroy_count != 3u)
        return -19;
    close_all_table.entries[second_slot].rights = saved_rights;
    if (handle_table_close_all(&close_all_table) != 0 ||
        close_all_table.entries[handle_slot(first_handle)].object ||
        close_all_table.entries[second_slot].object ||
        first.type != PROS_OBJECT_NONE || second.type != PROS_OBJECT_NONE ||
        object_selftest_destroy_count != 5u)
        return -20;

    /* Two slots may legitimately own the same object; detect an impossible
     * aggregate refcount before detaching either slot. */
    struct pros_object shared;
    struct pros_handle_table shared_table;
    object_init(&shared, PROS_OBJECT_FILE);
    handle_table_init(&shared_table);
    if (object_set_destructor(&shared, object_selftest_destroy) != 0)
        return -21;
    uint64_t shared_a = handle_alloc(&shared_table, &shared,
                                     PROSENJIT_CAP_READ);
    uint64_t shared_b = handle_alloc(&shared_table, &shared,
                                     PROSENJIT_CAP_READ);
    if (shared_a == PROSENJIT_HANDLE_INVALID ||
        shared_b == PROSENJIT_HANDLE_INVALID ||
        object_release(&shared) != 0 ||
        __atomic_load_n(&shared.refcount, __ATOMIC_ACQUIRE) != 2u)
        return -22;
    __atomic_store_n(&shared.refcount, 1u, __ATOMIC_RELEASE);
    if (handle_table_validate(&shared_table, PROSENJIT_CAP_RIGHTS_ALL) == 0 ||
        handle_table_close_all(&shared_table) == 0 ||
        shared_table.entries[handle_slot(shared_a)].object != &shared ||
        shared_table.entries[handle_slot(shared_b)].object != &shared ||
        shared.type != PROS_OBJECT_FILE ||
        object_selftest_destroy_count != 5u)
        return -23;
    __atomic_store_n(&shared.refcount, 2u, __ATOMIC_RELEASE);
    if (handle_table_validate(&shared_table, PROSENJIT_CAP_RIGHTS_ALL) != 0 ||
        handle_table_close_all(&shared_table) != 0 ||
        shared.type != PROS_OBJECT_NONE ||
        object_selftest_destroy_count != 6u)
        return -24;

    /*
     * DUP must require the source DUPLICATE right, attenuate the new handle,
     * and reject stale generations after a slot is reused.
     */
    object_init(&object, PROS_OBJECT_FILE);
    handle_table_init(&handles);
    if (object_set_destructor(&object, object_selftest_destroy) != 0)
        return -25;
    uint64_t duplicate_source = handle_alloc(&handles, &object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE);
    if (duplicate_source == PROSENJIT_HANDLE_INVALID ||
        object_release(&object) != 0)
        return -26;

    uint64_t attenuated = handle_duplicate(&handles, duplicate_source,
                                           PROSENJIT_CAP_READ);
    if (attenuated == PROSENJIT_HANDLE_INVALID ||
        attenuated == duplicate_source ||
        handle_duplicate(&handles, duplicate_source,
                         PROSENJIT_CAP_WRITE) != PROSENJIT_HANDLE_INVALID ||
        handle_duplicate(&handles, attenuated,
                         PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID)
        return -27;

    struct pros_object *duplicate_pin = 0;
    uint64_t duplicate_rights = 0;
    if (handle_acquire(&handles, attenuated, PROSENJIT_CAP_READ,
                       PROS_OBJECT_FILE, &duplicate_pin,
                       &duplicate_rights) != 0 ||
        duplicate_rights != PROSENJIT_CAP_READ ||
        duplicate_pin != &object)
        return -28;
    if (object_release(duplicate_pin) != 0 ||
        handle_close(&handles, duplicate_source) != 0 ||
        handle_close(&handles, duplicate_source) == 0)
        return -29;

    /* Reusing the released slot must advance its generation. */
    uint64_t reused = handle_alloc(&handles, &object, PROSENJIT_CAP_READ);
    if (reused == PROSENJIT_HANDLE_INVALID ||
        reused == duplicate_source ||
        handle_acquire(&handles, duplicate_source, 0, PROS_OBJECT_NONE,
                       &duplicate_pin, 0) == 0 ||
        handle_close(&handles, duplicate_source) == 0)
        return -30;

    if (handle_close(&handles, attenuated) != 0 ||
        handle_close(&handles, reused) != 0 ||
        object.type != PROS_OBJECT_NONE ||
        object_selftest_destroy_count != 7u)
        return -31;
    return 0;
}
