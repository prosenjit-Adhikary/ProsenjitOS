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
    uint64_t flags=handle_table_lock(table); int rc=0;
    for (uint32_t i=1;i<PROSENJIT_HANDLE_MAX;++i) {
        const struct pros_handle_entry *entry=&table->entries[i];
        if (!entry->object) continue;
        if (entry->generation==0u || __atomic_load_n(&entry->object->refcount,__ATOMIC_ACQUIRE)==0u ||
            entry->object->type==PROS_OBJECT_NONE || (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0u ||
            (entry->rights & ~allowed_rights)!=0u) { rc=-1; break; }
    }
    handle_table_unlock(table,flags); return rc;
}

int handle_check(const struct pros_handle_table *table,uint64_t handle,uint64_t required_rights,uint16_t expected_type) {
    struct pros_object *object=0;
    if (handle_acquire((struct pros_handle_table *)table,handle,required_rights,expected_type,&object,0)!=0) return -1;
    return object_release(object);
}

int handle_table_close_all(struct pros_handle_table *table) {
    if (!table) return -1;
    int rc=0;
    for (uint32_t i=1;i<PROSENJIT_HANDLE_MAX;++i) {
        uint64_t flags=handle_table_lock(table);
        uint64_t handle=table->entries[i].object?make_handle(i,table->entries[i].generation):PROSENJIT_HANDLE_INVALID;
        handle_table_unlock(table,flags);
        if (handle!=PROSENJIT_HANDLE_INVALID && handle_close(table,handle)!=0) rc=-1;
    }
    return rc;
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

uint64_t handle_transfer_move(struct pros_handle_table *source_table,struct pros_handle_table *target_table,uint64_t source_handle,uint64_t requested_rights) {
    struct pros_object *object=0; uint64_t source_rights=0;
    if (!source_table || !target_table || source_table==target_table || requested_rights==0 ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL)!=0 || handle_acquire(source_table,source_handle,PROSENJIT_CAP_TRANSFER,PROS_OBJECT_NONE,&object,&source_rights)!=0) return PROSENJIT_HANDLE_INVALID;
    if ((requested_rights & ~source_rights)!=0) { (void)object_release(object); return PROSENJIT_HANDLE_INVALID; }
    uint64_t target_handle=handle_alloc(target_table,object,requested_rights); (void)object_release(object);
    if (target_handle==PROSENJIT_HANDLE_INVALID) return target_handle;
    if (handle_close(source_table,source_handle)!=0) { (void)handle_close(target_table,target_handle); return PROSENJIT_HANDLE_INVALID; }
    return target_handle;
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
    return 0;
}
