#include "event.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "../../include/abi/syscall.h"

#define PROS_EVENT_OWNED_SLOTS 16u

struct pros_event_slot {
    struct pros_event event;
    uint8_t used;
};

static struct pros_event_slot event_slots[PROS_EVENT_OWNED_SLOTS];
static struct pros_thread event_failed_wake_probe;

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
    for (uint32_t i = 0u; i < PROSENJIT_EVENT_WAITERS_MAX; ++i)
        slot->event.waiters[i] = 0;
    slot->event.waiter_count = 0u;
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
    for (uint32_t i = 0u; i < PROSENJIT_EVENT_WAITERS_MAX; ++i)
        slot->event.waiters[i] = 0;
    slot->event.waiter_count = 0u;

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


static int event_valid_locked(struct pros_event *event)
{
    if (!event || event->object.type != PROS_OBJECT_EVENT ||
        event->object.flags != 0u || event->object.refcount == 0u ||
        event->object.reserved != 0u || event->reserved[0] != 0u ||
        event->reserved[1] != 0u || event->manual_reset > 1u ||
        event->signaled > 1u ||
        event->waiter_count > PROSENJIT_EVENT_WAITERS_MAX)
        return 0;
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        struct pros_thread *waiter = event->waiters[i];
        if (!waiter || waiter->state != PROS_THREAD_BLOCKED ||
            !thread_wait_registration_matches(
                waiter, event, PROS_THREAD_WAIT_EVENT))
            return 0;
        for (uint32_t j = i + 1u; j < event->waiter_count; ++j)
            if (event->waiters[j] == waiter) return 0;
    }
    return 1;
}

static int event_remove_waiter_locked(
    struct pros_event *event, uint32_t index,
    struct pros_object_finalize_event *finalize_events,
    uint32_t *finalize_count)
{
    if (!event || !finalize_events || !finalize_count ||
        index >= event->waiter_count ||
        *finalize_count >= PROSENJIT_EVENT_WAITERS_MAX)
        return -1;
    struct pros_object_finalize_event finalize = {0, 0, 0};
    if (object_release_deferred(&event->object, &finalize) != 0)
        return -1;
    for (uint32_t i = index + 1u; i < event->waiter_count; ++i)
        event->waiters[i - 1u] = event->waiters[i];
    --event->waiter_count;
    event->waiters[event->waiter_count] = 0;
    if (finalize.object)
        finalize_events[(*finalize_count)++] = finalize;
    return 0;
}

int event_waiter_valid(struct pros_event *event, struct pros_thread *thread)
{
    if (!event || !thread) return 0;
    uint64_t flags = event_lock(event);
    int valid = event_valid_locked(event);
    uint32_t matches = 0u;
    if (valid) {
        for (uint32_t i = 0u; i < event->waiter_count; ++i)
            if (event->waiters[i] == thread) ++matches;
    }
    valid = valid && matches == 1u && thread->wait_channel == event &&
            thread->wait_kind == PROS_THREAD_WAIT_EVENT &&
            thread->state == PROS_THREAD_BLOCKED;
    event_unlock(event, flags);
    return valid;
}

int event_cancel_waiter(struct pros_event *event, struct pros_thread *thread)
{
    if (!event || !thread) return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (!event_valid_locked(event)) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    struct pros_object_finalize_event finalize_events[1] = {{0, 0, 0}};
    uint32_t finalize_count = 0u;
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        if (event->waiters[i] != thread) continue;
        int release_rc = event_remove_waiter_locked(
            event, i, finalize_events, &finalize_count);
        event_unlock(event, flags);
        for (uint32_t j = 0u; j < finalize_count; ++j)
            object_finalize_dispatch(&finalize_events[j]);
        return release_rc == 0 ? PROSENJIT_EVENT_OK : PROSENJIT_EVENT_EBUSY;
    }
    event_unlock(event, flags);
    return PROSENJIT_EVENT_EBUSY;
}

static int event_wake_waiters_locked(
    struct pros_event *event,
    struct pros_object_finalize_event *finalize_events,
    uint32_t *finalize_count)
{
    if (!event->signaled || event->waiter_count == 0u)
        return PROSENJIT_EVENT_EBUSY;
    int woke = 0;
    uint32_t index = 0u;
    while (index < event->waiter_count) {
        struct pros_thread *thread = event->waiters[index];
        int wake_rc = thread->blocked_syscall != 0u
            ? thread_wake_complete(thread, 0u)
            : thread_wake(thread);
        if (wake_rc == 0) {
            if (event_remove_waiter_locked(
                    event, index, finalize_events, finalize_count) != 0)
                return PROSENJIT_EVENT_EBUSY;
            ++woke;
            if (!event->manual_reset) {
                event->signaled = 0u;
                break;
            }
        } else {
            /* Failed enqueue/frame validation is retryable; keep the pin. */
            ++index;
            if (!event->manual_reset) break;
        }
    }
    return woke ? PROSENJIT_EVENT_OK : PROSENJIT_EVENT_EBUSY;
}

int event_wake_waiters(struct pros_event *event)
{
    if (!event) return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (!event_valid_locked(event)) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    struct pros_object_finalize_event finalize_events[
        PROSENJIT_EVENT_WAITERS_MAX] = {{0, 0, 0}};
    uint32_t finalize_count = 0u;
    int rc = event_wake_waiters_locked(event, finalize_events, &finalize_count);
    event_unlock(event, flags);
    for (uint32_t i = 0u; i < finalize_count; ++i)
        object_finalize_dispatch(&finalize_events[i]);
    return rc;
}

int event_wait_timeout(struct pros_event *event, struct pros_thread *thread,
                       uint64_t timeout_ms)
{
    if (!event || !thread || thread_current() != thread)
        return PROSENJIT_EVENT_EINVAL;
    struct pros_object_finalize_event finalize_events[
        PROSENJIT_EVENT_WAITERS_MAX] = {{0, 0, 0}};
    uint32_t finalize_count = 0u;
retry_event_wait: ;
    uint64_t flags = event_lock(event);
    if (!event_valid_locked(event)) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    /*
     * Never let a new caller steal an auto-reset signal from an older waiter
     * whose wake is pending frame publication or run-queue admission.
     * Any finalizer callback is dispatched only after dropping event->lock.
     */
    if (event->signaled && event->waiter_count != 0u) {
        (void)event_wake_waiters_locked(event, finalize_events, &finalize_count);
        if (finalize_count != 0u) {
            int event_finalized = 0;
            for (uint32_t i = 0u; i < finalize_count; ++i)
                if (finalize_events[i].object == &event->object)
                    event_finalized = 1;
            event_unlock(event, flags);
            for (uint32_t i = 0u; i < finalize_count; ++i)
                object_finalize_dispatch(&finalize_events[i]);
            finalize_count = 0u;
            if (event_finalized)
                return PROSENJIT_EVENT_EINVAL;
            goto retry_event_wait;
        }
    }
    if (event->signaled &&
        (event->manual_reset || event->waiter_count == 0u)) {
        if (!event->manual_reset) event->signaled = 0u;
        event_unlock(event, flags);
        return PROSENJIT_EVENT_OK;
    }
    if (timeout_ms == 0u) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_ETIMEDOUT;
    }
    if (!thread_has_runnable()) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EAGAIN;
    }
    if (event->waiter_count >= PROSENJIT_EVENT_WAITERS_MAX) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EBUSY;
    }
    for (uint32_t i = 0u; i < event->waiter_count; ++i) {
        if (event->waiters[i] == thread) {
            event_unlock(event, flags);
            return PROSENJIT_EVENT_EINVAL;
        }
    }
    uint64_t deadline_tick = 0u;
    if (timer_deadline_after_ms(timeout_ms, &deadline_tick) != 0) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    if (object_retain(&event->object) != 0) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    if (thread_block_kind(event, PROS_THREAD_WAIT_EVENT) != 0) {
        struct pros_object_finalize_event finalize = {0, 0, 0};
        (void)object_release_deferred(&event->object, &finalize);
        event_unlock(event, flags);
        object_finalize_dispatch(&finalize);
        return PROSENJIT_EVENT_EINVAL;
    }
    thread->wait_deadline_tick = deadline_tick;
    event->waiters[event->waiter_count++] = thread;
    event_unlock(event, flags);
    return PROSENJIT_EVENT_EBUSY; /* registered and blocked */
}

int event_wait(struct pros_event *event, struct pros_thread *thread)
{
    return event_wait_timeout(event, thread, UINT64_MAX);
}

int event_timeout_waiter(struct pros_thread *waiter, uint64_t now)
{
    if (!waiter || waiter->wait_kind != PROS_THREAD_WAIT_EVENT ||
        !waiter->wait_channel || waiter->wait_deadline_tick == 0u ||
        waiter->wait_deadline_tick > now)
        return 0;
    struct pros_event *event = (struct pros_event *)waiter->wait_channel;
    uint64_t flags = event_lock(event);
    if (!event_valid_locked(event) || waiter->wait_channel != event ||
        waiter->wait_kind != PROS_THREAD_WAIT_EVENT ||
        waiter->wait_deadline_tick == 0u ||
        waiter->wait_deadline_tick > now) {
        event_unlock(event, flags);
        return 0;
    }
    for (uint32_t index = 0u; index < event->waiter_count; ++index) {
        if (event->waiters[index] != waiter) continue;
        if (thread_wake_complete(waiter, PROSENJIT_SYSCALL_ETIMEDOUT) != 0) {
            event_unlock(event, flags);
            return -1; /* retry after frame publication or enqueue recovery */
        }
        struct pros_object_finalize_event finalize_events[1] = {{0, 0, 0}};
        uint32_t finalize_count = 0u;
        int release_rc = event_remove_waiter_locked(
            event, index, finalize_events, &finalize_count);
        event_unlock(event, flags);
        for (uint32_t i = 0u; i < finalize_count; ++i)
            object_finalize_dispatch(&finalize_events[i]);
        return release_rc == 0 ? 1 : -1;
    }
    event_unlock(event, flags);
    return 0;
}

int event_set(struct pros_event *event)
{
    if (!event || event->object.type != PROS_OBJECT_EVENT ||
        event->object.flags != 0u || event->object.refcount == 0u ||
        event->object.reserved != 0u || event->reserved[0] != 0u ||
        event->reserved[1] != 0u || event->manual_reset > 1u)
        return PROSENJIT_EVENT_EINVAL;
    uint64_t flags = event_lock(event);
    if (!event_valid_locked(event)) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    event->signaled = 1u;
    struct pros_object_finalize_event finalize_events[
        PROSENJIT_EVENT_WAITERS_MAX] = {{0, 0, 0}};
    uint32_t finalize_count = 0u;
    if (event->waiter_count != 0u)
        (void)event_wake_waiters_locked(event, finalize_events, &finalize_count);
    event_unlock(event, flags);
    for (uint32_t i = 0u; i < finalize_count; ++i)
        object_finalize_dispatch(&finalize_events[i]);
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
    if (!event_valid_locked(event)) {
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
    if (!event_valid_locked(event)) {
        event_unlock(event, flags);
        return PROSENJIT_EVENT_EINVAL;
    }
    *signaled_out = event->signaled;
    event_unlock(event, flags);
    return PROSENJIT_EVENT_OK;
}


/*
 * Exercise the real PIT timeout dispatcher with a registered scheduler thread.
 * The caller must have selected waiter as current; this is a boot regression,
 * not a second production timeout path.
 */
int event_timeout_worker_selftest(struct pros_process *owner,
                                  struct pros_thread *waiter)
{
    /* The caller selects the process-associated scheduler worker before entry. */
    if (!owner || !waiter)
        return -111;
    if (thread_current() != waiter)
        return -112;
    if (waiter->state != PROS_THREAD_RUNNING)
        return -113;
    if (waiter->wait_channel || waiter->wait_kind != PROS_THREAD_WAIT_NONE)
        return -114;
    if (waiter->blocked_syscall || waiter->wait_deadline_tick)
        return -115;
    if (waiter->wait_registration.entry_count != 0u)
        return -116;
    if (waiter->wait_registration.mode != PROS_WAIT_MODE_ANY)
        return -117;
    if (waiter->wait_registration.winner_index != UINT32_MAX)
        return -118;
    if (waiter->wait_registration.completed ||
        waiter->wait_registration.result)
        return -119;
    for (uint32_t i = 0u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        const struct pros_wait_registration_entry *entry =
            &waiter->wait_registration.entries[i];
        if (entry->object || entry->kind != PROS_THREAD_WAIT_NONE ||
            entry->owns_reference || entry->reserved[0] ||
            entry->reserved[1] || entry->reserved[2])
            return -1;
    }

    /* Keep the one-tick regression deterministic against the PIT IRQ. */
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    uint64_t handle = PROSENJIT_HANDLE_INVALID;
    struct pros_object *object = 0;
    struct pros_interrupt_frame saved_frame =
        waiter->user_interrupt_frame_storage;
    struct pros_interrupt_frame *saved_frame_ptr = waiter->interrupt_frame;
    uint32_t saved_frame_kind = waiter->interrupt_frame_kind;
    uint64_t completed_before = thread_wait_timeout_completed_count();
    int registered = 0;
    int result = -12;

    if (event_create_handle(owner, 1u, 0u, &handle) != PROSENJIT_EVENT_OK ||
        process_acquire_handle(owner, handle, PROSENJIT_CAP_READ,
                               PROS_OBJECT_EVENT, &object) != 0)
        goto out;

    result = -13;
    struct pros_event *event = (struct pros_event *)object;
    struct pros_interrupt_frame *frame =
        &waiter->user_interrupt_frame_storage;
    *frame = (struct pros_interrupt_frame){0};
    frame->rip = 0x4002u;
    frame->cs = 0x1Bu;
    frame->rflags = 0x202u;
    frame->user_rsp = 0x70000000u;
    frame->user_ss = 0x23u;
    waiter->interrupt_frame = frame;
    waiter->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    waiter->blocked_syscall = 0x7Fu; /* synthetic blocked EVENT syscall */

    int wait_rc = event_wait_timeout(event, waiter, 1u);
    if (waiter->wait_channel == event)
        registered = 1;
    if (wait_rc != PROSENJIT_EVENT_EBUSY ||
        waiter->state != PROS_THREAD_BLOCKED ||
        event->waiter_count != 1u ||
        !event_waiter_valid(event, waiter)) {
        result = -14;
        goto out;
    }

    /*
     * Drive one deterministic synthetic PIT dispatch. A zero-valued timer
     * tick is also the sentinel for an infinite wait, so assigning the current
     * tick directly would silently clear the finite deadline during early boot.
     */
    waiter->wait_deadline_tick = timer_ticks() + 1u;
    timer_dispatch(0);

    if (waiter->state != PROS_THREAD_READY) {
        result = -151;
        goto out;
    }
    if (waiter->wait_channel ||
        waiter->wait_kind != PROS_THREAD_WAIT_NONE) {
        result = -152;
        goto out;
    }
    if (waiter->wait_deadline_tick != 0u) {
        result = -153;
        goto out;
    }
    if (waiter->blocked_syscall != 0u) {
        result = -154;
        goto out;
    }
    if (frame->rax != PROSENJIT_SYSCALL_ETIMEDOUT) {
        result = -155;
        goto out;
    }
    if (frame->rip != 0x4002u) {
        result = -156;
        goto out;
    }
    if (event->waiter_count != 0u) {
        result = -157;
        goto out;
    }
    if (thread_wait_timeout_completed_count() != completed_before + 1u) {
        result = -158;
        goto out;
    }
    if (!thread_is_queued(waiter)) {
        result = -159;
        goto out;
    }
    registered = 0;
    result = 0;

out:
    if (registered && object)
        (void)event_cancel_waiter((struct pros_event *)object, waiter);
    if (thread_is_queued(waiter))
        (void)thread_remove_queued(waiter);
    waiter->state = PROS_THREAD_RUNNING;
    waiter->wait_channel = 0;
    waiter->wait_kind = PROS_THREAD_WAIT_NONE;
    waiter->wait_deadline_tick = 0u;
    waiter->blocked_syscall = 0u;
    waiter->blocked_syscall_result = 0u;
    waiter->blocked_syscall_resume = 0u;
    for (uint32_t i = 0u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        waiter->wait_registration.entries[i].object = 0;
        waiter->wait_registration.entries[i].kind = PROS_THREAD_WAIT_NONE;
        waiter->wait_registration.entries[i].owns_reference = 0u;
        waiter->wait_registration.entries[i].reserved[0] = 0u;
        waiter->wait_registration.entries[i].reserved[1] = 0u;
        waiter->wait_registration.entries[i].reserved[2] = 0u;
    }
    waiter->wait_registration.entry_count = 0u;
    waiter->wait_registration.mode = PROS_WAIT_MODE_ANY;
    waiter->wait_registration.winner_index = UINT32_MAX;
    waiter->wait_registration.completed = 0u;
    waiter->wait_registration.result = 0u;
    waiter->interrupt_frame = saved_frame_ptr;
    waiter->interrupt_frame_kind = saved_frame_kind;
    waiter->user_interrupt_frame_storage = saved_frame;
    if (object)
        (void)object_release(object);
    if (handle != PROSENJIT_HANDLE_INVALID)
        (void)process_close_handle(owner, handle);
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
    return result;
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
    uint64_t deadline = 0u;
    uint64_t now = timer_ticks();
    if (timer_frequency_hz() == 0u ||
        timer_deadline_after_ms(0u, &deadline) != 0 ||
        deadline <= now ||
        timer_deadline_after_ms(1u, &deadline) != 0 ||
        deadline <= now ||
        timer_deadline_after_ms(UINT64_MAX, &deadline) != 0 ||
        deadline != 0u ||
        timer_deadline_after_ms(UINT64_MAX - 1u, &deadline) != 0 ||
        deadline <= now)
        goto out;
    if (event_state(event, &state) != PROSENJIT_EVENT_OK || state != 0u ||
        event_set(event) != PROSENJIT_EVENT_OK ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 1u ||
        event_reset(event) != PROSENJIT_EVENT_OK ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 0u)
        goto out;

    /*
     * This self-test runs before thread_manager_init(). Use a kernel-owned
     * waiter fixture so the scheduler's enqueue-failure path is independent
     * of process/thread registry publication.
     */
    if (event_failed_wake_probe.wait_channel ||
        event_failed_wake_probe.next || event_failed_wake_probe.prev)
        goto out;
    event_failed_wake_probe.process = 0;
    event_failed_wake_probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
    event_failed_wake_probe.state = PROS_THREAD_BLOCKED;
    event_failed_wake_probe.wait_channel = event;
    event_failed_wake_probe.wait_kind = PROS_THREAD_WAIT_EVENT;
    event_failed_wake_probe.wait_registration.entries[0].object = event;
    event_failed_wake_probe.wait_registration.entries[0].kind =
        PROS_THREAD_WAIT_EVENT;
    event_failed_wake_probe.wait_registration.entries[0].owns_reference = 1u;
    event_failed_wake_probe.wait_registration.entry_count = 1u;
    event_failed_wake_probe.wait_registration.mode = PROS_WAIT_MODE_ANY;
    event_failed_wake_probe.wait_registration.winner_index = UINT32_MAX;
    event_failed_wake_probe.wait_registration.completed = 0u;
    event_failed_wake_probe.wait_registration.result = 0u;
    event_failed_wake_probe.blocked_syscall = 0u;
    if (object_retain(&event->object) != 0)
        goto out;
    event->waiters[0] = &event_failed_wake_probe;
    event->waiter_count = 1u;
    if (!event_waiter_valid(event, &event_failed_wake_probe))
        goto out;
    event_failed_wake_probe.wait_registration.entries[0].reserved[0] = 1u;
    int malformed_event_waiter_accepted =
        event_waiter_valid(event, &event_failed_wake_probe);
    event_failed_wake_probe.wait_registration.entries[0].reserved[0] = 0u;
    if (malformed_event_waiter_accepted)
        goto out;
    if (!event_waiter_valid(event, &event_failed_wake_probe))
        goto out;
    /* Duplicate queue links must not consume one retained wait pin twice. */
    event->waiters[1] = &event_failed_wake_probe;
    event->waiter_count = 2u;
    int duplicate_event_waiter_accepted =
        event_waiter_valid(event, &event_failed_wake_probe);
    event->waiters[1] = 0;
    event->waiter_count = 1u;
    if (duplicate_event_waiter_accepted ||
        !event_waiter_valid(event, &event_failed_wake_probe))
        goto out;
    thread_test_fail_enqueue_once();
    if (event_set(event) != PROSENJIT_EVENT_OK ||
        !event_waiter_valid(event, &event_failed_wake_probe) ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 1u ||
        event_failed_wake_probe.state != PROS_THREAD_BLOCKED ||
        event->waiter_count != 1u)
        goto out;
    if (event_cancel_waiter(event, &event_failed_wake_probe) !=
        PROSENJIT_EVENT_OK)
        goto out;
    event_failed_wake_probe.wait_channel = 0;
    event_failed_wake_probe.wait_kind = PROS_THREAD_WAIT_NONE;
    event_failed_wake_probe.wait_registration.entries[0].object = 0;
    event_failed_wake_probe.wait_registration.entries[0].kind =
        PROS_THREAD_WAIT_NONE;
    event_failed_wake_probe.wait_registration.entries[0].owns_reference = 0u;
    event_failed_wake_probe.wait_registration.entries[0].reserved[0] = 0u;
    event_failed_wake_probe.wait_registration.entry_count = 0u;
    event_failed_wake_probe.wait_registration.mode = PROS_WAIT_MODE_ANY;
    event_failed_wake_probe.wait_registration.winner_index = UINT32_MAX;
    event_failed_wake_probe.wait_registration.completed = 0u;
    event_failed_wake_probe.wait_registration.result = 0u;
    event_failed_wake_probe.state = PROS_THREAD_NEW;
    if (event_reset(event) != PROSENJIT_EVENT_OK ||
        event_state(event, &state) != PROSENJIT_EVENT_OK || state != 0u)
        goto out;

    rc = 0;

out:
    if (event_failed_wake_probe.wait_channel && object) {
        struct pros_event *pending =
            (struct pros_event *)event_failed_wake_probe.wait_channel;
        (void)event_cancel_waiter(pending, &event_failed_wake_probe);
        event_failed_wake_probe.wait_channel = 0;
        event_failed_wake_probe.wait_kind = PROS_THREAD_WAIT_NONE;
        event_failed_wake_probe.wait_registration.entries[0].object = 0;
        event_failed_wake_probe.wait_registration.entries[0].kind =
            PROS_THREAD_WAIT_NONE;
        event_failed_wake_probe.wait_registration.entries[0].owns_reference = 0u;
        event_failed_wake_probe.wait_registration.entries[0].reserved[0] = 0u;
        event_failed_wake_probe.wait_registration.entry_count = 0u;
        event_failed_wake_probe.wait_registration.mode = PROS_WAIT_MODE_ANY;
        event_failed_wake_probe.wait_registration.winner_index = UINT32_MAX;
        event_failed_wake_probe.wait_registration.completed = 0u;
        event_failed_wake_probe.wait_registration.result = 0u;
        event_failed_wake_probe.process = 0;
        event_failed_wake_probe.owner_kind = PROS_THREAD_OWNER_KERNEL;
        event_failed_wake_probe.state = PROS_THREAD_NEW;
    }
    if (object)
        (void)object_release(object);
    if (handle != PROSENJIT_HANDLE_INVALID &&
        process_close_handle(owner, handle) != 0)
        return -2;
    return rc;
}
