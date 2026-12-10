#include "event.h"
#include "process.h"

#define PROS_EVENT_OWNED_SLOTS 16u

struct pros_event_slot {
    struct pros_event event;
    uint8_t used;
};

static struct pros_event_slot event_slots[PROS_EVENT_OWNED_SLOTS];

static uint64_t event_lock(struct pros_event *event)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_test_and_set(&event->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return flags;
}

static void event_unlock(struct pros_event *event, uint64_t flags)
{
    __atomic_clear(&event->lock, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static void event_owned_finalizer(struct pros_object *object, void *context)
{
    struct pros_event_slot *slot = context;
    if (!slot || object != &slot->event.object ||
        object->type != PROS_OBJECT_NONE || slot->used != 1u)
        return;

    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    slot->event.signaled = 0u;
    slot->event.manual_reset = 0u;
    slot->event.reserved[0] = 0u;
    slot->event.reserved[1] = 0u;
    slot->event.lock = 0u;
    slot->used = 0u;
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

int event_create_handle(struct pros_process *owner, uint8_t manual_reset,
                        uint8_t initial_state, uint64_t *handle_out)
{
    if (handle_out)
        *handle_out = PROSENJIT_HANDLE_INVALID;
    if (!owner || !handle_out || process_current() != owner ||
        manual_reset > 1u || initial_state > 1u)
        return PROSENJIT_EVENT_EINVAL;

    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    struct pros_event_slot *slot = 0;
    for (uint32_t i = 0u; i < PROS_EVENT_OWNED_SLOTS; ++i) {
        if (event_slots[i].used == 0u) {
            slot = &event_slots[i];
            slot->used = 1u;
            break;
        }
    }
    if (!slot) {
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" ::: "memory");
        return PROSENJIT_EVENT_EBUSY;
    }

    object_init(&slot->event.object, PROS_OBJECT_EVENT);
    slot->event.signaled = initial_state;
    slot->event.manual_reset = manual_reset;
    slot->event.reserved[0] = 0u;
    slot->event.reserved[1] = 0u;
    slot->event.lock = 0u;

    int rc = object_set_finalizer(&slot->event.object,
                                  event_owned_finalizer, slot);
    uint64_t handle = PROSENJIT_HANDLE_INVALID;
    if (rc == 0 &&
        process_grant_handle(owner, &slot->event.object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
            PROSENJIT_CAP_TRANSFER, &handle) != 0)
        handle = PROSENJIT_HANDLE_INVALID;

    if (handle == PROSENJIT_HANDLE_INVALID) {
        if (slot->event.object.type != PROS_OBJECT_NONE)
            (void)object_release(&slot->event.object);
        if (slot->event.object.type == PROS_OBJECT_NONE)
            slot->used = 0u;
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" ::: "memory");
        return PROSENJIT_EVENT_EBUSY;
    }

    if (object_release(&slot->event.object) != 0) {
        (void)process_close_handle(owner, handle);
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" ::: "memory");
        return PROSENJIT_EVENT_EBUSY;
    }
    *handle_out = handle;
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
    return PROSENJIT_EVENT_OK;
}

int event_set(struct pros_event *event)
{
    if (!event || event->object.type != PROS_OBJECT_EVENT ||
        event->object.flags != 0u || event->object.refcount == 0u ||
        event->object.reserved != 0u || event->reserved[0] != 0u ||
        event->reserved[1] != 0u || event->manual_reset > 1u)
        return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (event->signaled > 1u) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    event->signaled = 1u;
    event_unlock(event, flags);
    return PROSENJIT_EVENT_OK;
}

int event_reset(struct pros_event *event)
{
    if (!event || event->object.type != PROS_OBJECT_EVENT ||
        event->object.flags != 0u || event->object.refcount == 0u ||
        event->object.reserved != 0u || event->reserved[0] != 0u ||
        event->reserved[1] != 0u || event->manual_reset > 1u)
        return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (event->signaled > 1u) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    event->signaled = 0u;
    event_unlock(event, flags);
    return PROSENJIT_EVENT_OK;
}

int event_state(struct pros_event *event, uint8_t *signaled_out)
{
    if (signaled_out)
        *signaled_out = 0u;
    if (!event || !signaled_out ||
        event->object.type != PROS_OBJECT_EVENT ||
        event->object.flags != 0u || event->object.refcount == 0u ||
        event->object.reserved != 0u || event->reserved[0] != 0u ||
        event->reserved[1] != 0u || event->manual_reset > 1u)
        return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (event->signaled > 1u) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    *signaled_out = event->signaled;
    event_unlock(event, flags);
    return PROSENJIT_EVENT_OK;
}

int event_selftest(struct pros_process *owner)
{
    uint64_t handle = PROSENJIT_HANDLE_INVALID;
    struct pros_object *object = 0;
    uint8_t state = 0xFFu;
    int rc = -1;
    if (!owner || process_current() != owner)
        return -1;

    if (event_create_handle(owner, 1u, 0u, &handle) != PROSENJIT_EVENT_OK ||
        handle == PROSENJIT_HANDLE_INVALID ||
        process_acquire_handle(owner, handle, PROSENJIT_CAP_READ,
                               PROS_OBJECT_EVENT, &object) != 0)
        goto out;

    struct pros_event *event = (struct pros_event *)object;
    if (event_state(event, &state) != PROSENJIT_EVENT_OK || state != 0u ||
        event_set(event) != PROSENJIT_EVENT_OK ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 1u ||
        event_reset(event) != PROSENJIT_EVENT_OK ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 0u)
        goto out;
    rc = 0;

out:
    if (object)
        (void)object_release(object);
    if (handle != PROSENJIT_HANDLE_INVALID &&
        process_close_handle(owner, handle) != 0)
        return -2;
    return rc;
}
