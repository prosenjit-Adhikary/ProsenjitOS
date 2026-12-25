#include "ipc.h"
#include "thread.h"
#include "process.h"
#include "timer.h"
#include "../../include/abi/syscall.h"

#define PROS_IPC_OWNED_CHANNEL_SLOTS 16u

struct pros_ipc_owned_channel_slot {
    struct pros_ipc_channel channel;
    uint8_t used;
};

static struct pros_ipc_owned_channel_slot
    ipc_owned_channel_slots[PROS_IPC_OWNED_CHANNEL_SLOTS];

static volatile uint8_t ipc_owned_channel_slot_lock;

static uint64_t ipc_owned_slot_lock(void)
{
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    while (__atomic_test_and_set(&ipc_owned_channel_slot_lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void ipc_owned_slot_unlock(uint64_t irq_flags)
{
    __atomic_clear(&ipc_owned_channel_slot_lock, __ATOMIC_RELEASE);
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

uint32_t ipc_owned_channel_slots_in_use(void)
{
    uint64_t irq_flags = ipc_owned_slot_lock();
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < PROS_IPC_OWNED_CHANNEL_SLOTS; ++i)
        if (ipc_owned_channel_slots[i].used == 1u)
            ++count;
    ipc_owned_slot_unlock(irq_flags);
    return count;
}

static void ipc_owned_slot_release(struct pros_ipc_owned_channel_slot *slot)
{
    if (!slot)
        return;
    uint64_t irq_flags = ipc_owned_slot_lock();
    slot->used = 0u;
    ipc_owned_slot_unlock(irq_flags);
}

static void ipc_owned_channel_finalizer(struct pros_object *object,
                                        void *context)
{
    struct pros_ipc_owned_channel_slot *slot = context;
    if (!slot || object != &slot->channel.object ||
        object->type != PROS_OBJECT_NONE)
        return;
    uint64_t slot_irq_flags = ipc_owned_slot_lock();
    int slot_owned = slot->used == 1u;
    ipc_owned_slot_unlock(slot_irq_flags);
    if (!slot_owned)
        return;

    /*
     * The final object reference includes all active syscall pins and waiter
     * references. The finalizer runs after the object and channel locks have
     * been released, so the static slot can now be reused safely.
     */
    slot->channel.head = 0u;
    slot->channel.tail = 0u;
    slot->channel.count = 0u;
    slot->channel.waiter_count = 0u;
    slot->channel.receive_reservation_generation = 0u;
    slot->channel.receive_reservation_token = 0u;
    slot->channel.receive_reserved = 0u;
    slot->channel.receive_reservation_owner = 0;
    slot->channel.lock = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        slot->channel.messages[i].length = 0u;
        slot->channel.waiters[i] = 0;
    }
    ipc_owned_slot_release(slot);
}

int ipc_channel_create_handle(struct pros_process *owner,
                              uint64_t *handle_out)
{
    if (handle_out)
        *handle_out = PROSENJIT_HANDLE_INVALID;
    if (!owner || !handle_out || process_current() != owner)
        return PROSENJIT_IPC_EINVAL;

    /* Reserve only the slot metadata under the SMP-safe slot lock. All object,
     * handle-table and process operations run after releasing this lock. */
    uint64_t irq_flags = ipc_owned_slot_lock();
    struct pros_ipc_owned_channel_slot *slot = 0;
    for (uint32_t i = 0u; i < PROS_IPC_OWNED_CHANNEL_SLOTS; ++i) {
        if (ipc_owned_channel_slots[i].used == 0u) {
            slot = &ipc_owned_channel_slots[i];
            slot->used = 1u;
            break;
        }
    }
    ipc_owned_slot_unlock(irq_flags);
    if (!slot)
        return PROSENJIT_IPC_EBUSY;

    int rc = ipc_channel_init(&slot->channel);
    int finalizer_installed = 0;
    if (rc == PROSENJIT_IPC_OK) {
        rc = object_set_finalizer(&slot->channel.object,
                                  ipc_owned_channel_finalizer, slot);
        finalizer_installed = rc == 0;
    }
    uint64_t handle = PROSENJIT_HANDLE_INVALID;
    if (rc == PROSENJIT_IPC_OK &&
        process_grant_handle(owner, &slot->channel.object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
            PROSENJIT_CAP_TRANSFER, &handle) != 0)
        handle = PROSENJIT_HANDLE_INVALID;
    if (handle == PROSENJIT_HANDLE_INVALID) {
        if (slot->channel.object.type != PROS_OBJECT_NONE &&
            object_release(&slot->channel.object) != 0)
            return PROSENJIT_IPC_EBUSY;
        /* Without a registered callback, the factory owns slot release. */
        if (!finalizer_installed)
            ipc_owned_slot_release(slot);
        return PROSENJIT_IPC_EBUSY;
    }

    /* Transfer the factory reference to the successfully published handle. */
    if (object_release(&slot->channel.object) != 0) {
        (void)process_close_handle(owner, handle);
        return PROSENJIT_IPC_EBUSY;
    }
    *handle_out = handle;
    return PROSENJIT_IPC_OK;
}

static int ipc_channel_finalizer_probe_result;

static void ipc_channel_finalizer_probe(struct pros_object *object,
                                        void *context) {
    struct pros_ipc_channel *channel = context;
    if (!channel || object != &channel->object ||
        object->type != PROS_OBJECT_NONE) {
        ipc_channel_finalizer_probe_result = -1;
        return;
    }
    /* Re-enter the channel lock; this deadlocks if dispatch occurs too early. */
    ipc_channel_finalizer_probe_result =
        (ipc_channel_count(channel) == 0u &&
         channel->waiter_count == 0u) ? 1 : -1;
}

/*
 * Prevent the local timer interrupt from scheduling another thread while
 * this CPU owns the channel lock.  The atomic flag still serializes access
 * between CPUs; restoring only IF preserves callers that entered with IRQs
 * already disabled.
 */
static uint64_t ipc_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void ipc_irq_restore(uint64_t flags)
{
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

static uint64_t ipc_lock(struct pros_ipc_channel *channel) {
    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(irq_flags) :: "memory");
    while (__atomic_test_and_set(&channel->lock, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return irq_flags;
}

static void ipc_unlock(struct pros_ipc_channel *channel, uint64_t irq_flags) {
    __atomic_clear(&channel->lock, __ATOMIC_RELEASE);
    if (irq_flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

static int ipc_channel_state_valid(const struct pros_ipc_channel *channel,
                                    int allow_revoked) {
    if (!channel || channel->object.type != PROS_OBJECT_IPC ||
        (allow_revoked
             ? (channel->object.flags & ~PROS_OBJECT_FLAG_REVOKED) != 0u
             : channel->object.flags != 0u) ||
        channel->object.refcount == 0u ||
        channel->head >= PROSENJIT_IPC_CAPACITY ||
        channel->tail >= PROSENJIT_IPC_CAPACITY ||
        channel->count > PROSENJIT_IPC_CAPACITY ||
        channel->waiter_count > PROSENJIT_IPC_CAPACITY ||
        channel->receive_reserved > 1u ||
        (channel->receive_reserved == 0u &&
         (channel->receive_reservation_token != 0u ||
          channel->receive_reservation_owner != 0)) ||
        (channel->receive_reserved != 0u &&
         (channel->receive_reservation_token == 0u ||
          channel->count == 0u)) ||
        (channel->receive_reservation_owner != 0 &&
         (channel->receive_reserved == 0u ||
          channel->receive_reservation_owner->ipc_receive_channel != channel ||
          channel->receive_reservation_owner->ipc_receive_token !=
              channel->receive_reservation_token)))
        return 0;

    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        if (channel->messages[i].length > PROSENJIT_IPC_MESSAGE_MAX)
            return 0;
        if (i < channel->waiter_count) {
            struct pros_thread *waiter = channel->waiters[i];
            if (!waiter || waiter->state != PROS_THREAD_BLOCKED ||
                !thread_wait_registration_matches(
                    waiter, channel, PROS_THREAD_WAIT_IPC))
                return 0;
            /* A thread may own at most one queue link per object. */
            for (uint32_t j = 0u; j < i; ++j)
                if (channel->waiters[j] == waiter)
                    return 0;
        } else if (channel->waiters[i]) {
            return 0;
        }
    }
    return 1;
}

static int ipc_channel_valid(const struct pros_ipc_channel *channel) {
    return ipc_channel_state_valid(channel, 0);
}

int ipc_channel_init(struct pros_ipc_channel *channel) {
    if (!channel) return PROSENJIT_IPC_EINVAL;
    object_init(&channel->object, PROS_OBJECT_IPC);
    channel->head = 0;
    channel->tail = 0;
    channel->count = 0;
    for (uint32_t i = 0; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0;
        channel->waiters[i] = 0;
    }
    channel->waiter_count = 0;
    channel->receive_reservation_generation = 0u;
    channel->receive_reservation_token = 0u;
    channel->receive_reserved = 0u;
    channel->receive_reservation_owner = 0;
    channel->lock = 0;
    return PROSENJIT_IPC_OK;
}

/*
 * Caller holds the channel lock and has already validated the channel.
 * Waking a waiter resumes it with a revoked channel; the caller must quiesce
 * those raw-pointer users before reclaiming the channel storage.
 */
static int ipc_channel_drain_revoked_locked(
    struct pros_ipc_channel *channel,
    struct pros_object_finalize_event *events, uint32_t *event_count) {
    while (channel->waiter_count != 0u) {
        struct pros_thread *thread = channel->waiters[0];
        if (thread_wake(thread) != 0)
            return PROSENJIT_IPC_EBUSY;
        for (uint32_t i = 1u; i < channel->waiter_count; ++i)
            channel->waiters[i - 1u] = channel->waiters[i];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        /* The waiter held one object reference from registration. */
        if (!events || !event_count || *event_count >= PROSENJIT_IPC_CAPACITY ||
            object_release_deferred(&channel->object,
                                    &events[(*event_count)++]) != 0)
            return PROSENJIT_IPC_EBUSY;
    }

    channel->head = 0u;
    channel->tail = 0u;
    channel->count = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        for (uint32_t j = 0u; j < PROSENJIT_IPC_MESSAGE_MAX; ++j)
            channel->messages[i].data[j] = 0u;
    }
    return PROSENJIT_IPC_OK;
}

int ipc_channel_revoke(struct pros_ipc_channel *channel) {
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    struct pros_object_finalize_event events[PROSENJIT_IPC_CAPACITY] = {{0}};
    uint32_t event_count = 0u;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid(channel, 1)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reserved != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    if (channel->object.flags == 0u &&
        object_revoke_all(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    int rc = ipc_channel_drain_revoked_locked(channel, events, &event_count);
    ipc_unlock(channel, irq_flags);
    for (uint32_t i = 0u; i < event_count; ++i)
        object_finalize_dispatch(&events[i]);
    return rc;
}

/*
 * Destroy is an owner operation: the channel must be empty, have no waiters,
 * and have no outstanding handle references. The caller retains the storage
 * until this function returns successfully.
 */
int ipc_channel_destroy(struct pros_ipc_channel *channel) {
    struct pros_object_finalize_event finalize = {0, 0, 0};
    struct pros_object_finalize_event waiter_events[PROSENJIT_IPC_CAPACITY] = {{0}};
    uint32_t waiter_event_count = 0u;
    if (!channel)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_state_valid(channel, 1)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    int revoked =
        (channel->object.flags & PROS_OBJECT_FLAG_REVOKED) != 0u;
    if (channel->receive_reserved != 0u ||
        (!revoked && (channel->count != 0u ||
                     channel->waiter_count != 0u ||
                     channel->head != channel->tail))) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    if (revoked) {
        if (ipc_channel_drain_revoked_locked(channel, waiter_events,
                                             &waiter_event_count) != PROSENJIT_IPC_OK) {
            ipc_unlock(channel, irq_flags);
            for (uint32_t i = 0u; i < waiter_event_count; ++i)
                object_finalize_dispatch(&waiter_events[i]);
            return PROSENJIT_IPC_EBUSY;
        }
    } else {
        for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
            if (channel->waiters[i] || channel->messages[i].length != 0u) {
                ipc_unlock(channel, irq_flags);
                return PROSENJIT_IPC_EBUSY;
            }
        }
    }
    /*
     * Detach the finalizer while channel state is locked, but do not dispatch
     * it until after ipc_unlock(): a channel finalizer may reclaim this storage.
     */
    if (object_release_owner_deferred(&channel->object, &finalize) != 0) {
        ipc_unlock(channel, irq_flags);
        for (uint32_t i = 0u; i < waiter_event_count; ++i)
            object_finalize_dispatch(&waiter_events[i]);
        return PROSENJIT_IPC_EBUSY;
    }

    channel->head = 0u;
    channel->tail = 0u;
    channel->count = 0u;
    channel->waiter_count = 0u;
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    for (uint32_t i = 0u; i < PROSENJIT_IPC_CAPACITY; ++i) {
        channel->messages[i].length = 0u;
        channel->waiters[i] = 0;
    }
    ipc_unlock(channel, irq_flags);
    for (uint32_t i = 0u; i < waiter_event_count; ++i)
        object_finalize_dispatch(&waiter_events[i]);
    object_finalize_dispatch(&finalize);
    return PROSENJIT_IPC_OK;
}


/* Caller holds channel->lock and has already validated the channel. */
static int ipc_channel_wake_one_locked(
    struct pros_ipc_channel *channel,
    struct pros_object_finalize_event *finalize)
{
    if (channel->waiter_count == 0u || channel->count == 0u)
        return 0;
    struct pros_thread *thread = channel->waiters[0];
    if (thread_wake(thread) != 0)
        return -1;
    for (uint32_t i = 1u; i < channel->waiter_count; ++i)
        channel->waiters[i - 1u] = channel->waiters[i];
    --channel->waiter_count;
    channel->waiters[channel->waiter_count] = 0;
    if (!finalize || object_release_deferred(&channel->object, finalize) != 0)
        return -1;
    return 1;
}

int ipc_channel_send(struct pros_ipc_channel *channel,
                     const void *data, uint32_t length) {
    if (!channel) return PROSENJIT_IPC_EINVAL;
    if (length > PROSENJIT_IPC_MESSAGE_MAX) return PROSENJIT_IPC_EMSGSIZE;
    if (length != 0u && !data) return PROSENJIT_IPC_EINVAL;

    struct pros_object_finalize_event finalize = {0, 0, 0};
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count == PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EFULL;
    }

    struct pros_ipc_message *message = &channel->messages[channel->tail];
    message->length = length;
    for (uint32_t i = 0; i < length; ++i)
        message->data[i] = ((const uint8_t *)data)[i];

    channel->tail = (channel->tail + 1u) % PROSENJIT_IPC_CAPACITY;
    ++channel->count;

    /*
     * Wake while holding the channel lock so publishing the message and
     * removing a receiver waiter are one atomic state transition.  The
     * wake path does not touch IPC state, so it is safe to run here.
     */
    /* A reserved head cannot be consumed by a woken waiter. Leave waiters
     * queued; commit/cancel will re-drive one after releasing the reservation. */
    if (channel->receive_reserved == 0u)
        (void)ipc_channel_wake_one_locked(channel, &finalize);
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&finalize);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive_reserve(struct pros_ipc_channel *channel,
                                void *data, uint32_t capacity,
                                uint32_t *length_out, uint64_t *token_out)
{
    if (token_out)
        *token_out = 0u;
    if (!channel || !length_out || !token_out)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reserved != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    if (channel->count == 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > capacity) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EMSGSIZE;
    }
    if (message->length != 0u && !data) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reservation_generation == UINT64_MAX) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    for (uint32_t i = 0u; i < message->length; ++i)
        ((uint8_t *)data)[i] = message->data[i];
    *length_out = message->length;
    channel->receive_reservation_token =
        ++channel->receive_reservation_generation;
    channel->receive_reserved = 1u;
    channel->receive_reservation_owner = 0;
    *token_out = channel->receive_reservation_token;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive_commit(struct pros_ipc_channel *channel,
                               uint64_t token)
{
    if (!channel || token == 0u)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || channel->receive_reserved == 0u ||
        channel->receive_reservation_owner != 0 ||
        channel->receive_reservation_token != token || channel->count == 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->messages[channel->head].length = 0u;
    channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
    --channel->count;
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    channel->receive_reservation_owner = 0;
    /* A send may have woken a receiver while another receiver held the
     * reservation. Re-drive one waiter now that the queue head is available. */
    struct pros_object_finalize_event finalize = {0, 0, 0};
    (void)ipc_channel_wake_one_locked(channel, &finalize);
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&finalize);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive_cancel(struct pros_ipc_channel *channel,
                               uint64_t token)
{
    if (!channel || token == 0u)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || channel->receive_reserved == 0u ||
        channel->receive_reservation_owner != 0 ||
        channel->receive_reservation_token != token) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    channel->receive_reservation_owner = 0;
    /* Copy-out failure leaves the message queued; wake a waiter that may
     * have already consumed an earlier wake while the reservation was held. */
    struct pros_object_finalize_event finalize = {0, 0, 0};
    (void)ipc_channel_wake_one_locked(channel, &finalize);
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&finalize);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive_reserve_for_thread(
    struct pros_ipc_channel *channel, struct pros_thread *thread,
    void *data, uint32_t capacity, uint32_t *length_out,
    uint64_t *token_out)
{
    if (token_out)
        *token_out = 0u;
    if (!channel || !thread || !length_out || !token_out ||
        thread->ipc_receive_channel || thread->ipc_receive_token != 0u ||
        thread->ipc_receive_buffer_pin.owner != 0 ||
        thread->ipc_receive_buffer_pin.next != 0 ||
        thread->ipc_receive_buffer_pin.active != 0u ||
        thread->ipc_receive_buffer_pin.reserved != 0u ||
        thread->ipc_receive_buffer_pin.virtual_address != 0u ||
        thread->ipc_receive_buffer_pin.size != 0u ||
        thread->ipc_receive_length_pin.owner != 0 ||
        thread->ipc_receive_length_pin.next != 0 ||
        thread->ipc_receive_length_pin.active != 0u ||
        thread->ipc_receive_length_pin.reserved != 0u ||
        thread->ipc_receive_length_pin.virtual_address != 0u ||
        thread->ipc_receive_length_pin.size != 0u)
        return PROSENJIT_IPC_EINVAL;

    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reserved != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    if (channel->count == 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EEMPTY;
    }

    struct pros_ipc_message *message = &channel->messages[channel->head];
    if (message->length > capacity) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EMSGSIZE;
    }
    if (message->length != 0u && !data) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->receive_reservation_generation == UINT64_MAX) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    for (uint32_t i = 0u; i < message->length; ++i)
        ((uint8_t *)data)[i] = message->data[i];
    *length_out = message->length;
    channel->receive_reservation_token =
        ++channel->receive_reservation_generation;
    channel->receive_reserved = 1u;
    channel->receive_reservation_owner = thread;
    thread->ipc_receive_channel = channel;
    thread->ipc_receive_token = channel->receive_reservation_token;
    *token_out = channel->receive_reservation_token;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_receive_reservation_valid_for_thread(
    struct pros_thread *thread)
{
    if (!thread || !thread->ipc_receive_channel ||
        thread->ipc_receive_token == 0u)
        return 0;
    struct pros_ipc_channel *channel = thread->ipc_receive_channel;
    uint64_t irq_flags = ipc_lock(channel);
    int valid = ipc_channel_valid(channel) &&
        channel->receive_reserved == 1u &&
        channel->receive_reservation_owner == thread &&
        channel->receive_reservation_token == thread->ipc_receive_token &&
        thread->ipc_receive_buffer_pin.active <= 1u &&
        thread->ipc_receive_buffer_pin.reserved == 0u &&
        thread->ipc_receive_length_pin.active <= 1u &&
        thread->ipc_receive_length_pin.reserved == 0u &&
        (thread->ipc_receive_buffer_pin.active
            ? (thread->process &&
               thread->ipc_receive_buffer_pin.owner ==
                   &thread->process->address_space &&
               address_space_usercopy_pin_valid(
                   &thread->process->address_space,
                   &thread->ipc_receive_buffer_pin) == 0)
            : (thread->ipc_receive_buffer_pin.owner == 0 &&
               thread->ipc_receive_buffer_pin.next == 0 &&
               thread->ipc_receive_buffer_pin.virtual_address == 0u &&
               thread->ipc_receive_buffer_pin.size == 0u)) &&
        (thread->ipc_receive_length_pin.active
            ? (thread->process &&
               thread->ipc_receive_length_pin.owner ==
                   &thread->process->address_space &&
               address_space_usercopy_pin_valid(
                   &thread->process->address_space,
                   &thread->ipc_receive_length_pin) == 0)
            : (thread->ipc_receive_length_pin.owner == 0 &&
               thread->ipc_receive_length_pin.next == 0 &&
               thread->ipc_receive_length_pin.virtual_address == 0u &&
               thread->ipc_receive_length_pin.size == 0u));
    ipc_unlock(channel, irq_flags);
    return valid;
}

static int ipc_channel_receive_finish_for_thread(
    struct pros_thread *thread, int commit)
{
    if (!thread || (commit != 0 && commit != 1) ||
        !thread->ipc_receive_channel || thread->ipc_receive_token == 0u)
        return PROSENJIT_IPC_EINVAL;

    /* Keep the CPU out of timer preemption through deferred finalizer dispatch. */
    uint64_t caller_flags = ipc_irq_save();
    struct pros_ipc_channel *channel = thread->ipc_receive_channel;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || channel->receive_reserved != 1u ||
        channel->receive_reservation_owner != thread ||
        channel->receive_reservation_token != thread->ipc_receive_token ||
        channel->count == 0u ||
        ((thread->ipc_receive_buffer_pin.active != 0u ||
          thread->ipc_receive_length_pin.active != 0u) &&
         !thread->process)) {
        ipc_unlock(channel, irq_flags);
        ipc_irq_restore(caller_flags);
        return PROSENJIT_IPC_EINVAL;
    }

    /* Unpin while the reservation still excludes competing receivers. */
    if (thread->ipc_receive_buffer_pin.active == 1u &&
        address_space_usercopy_unpin(&thread->process->address_space,
            &thread->ipc_receive_buffer_pin) != 0) {
        ipc_unlock(channel, irq_flags);
        ipc_irq_restore(caller_flags);
        return PROSENJIT_IPC_EBUSY;
    }
    if (thread->ipc_receive_length_pin.active == 1u &&
        address_space_usercopy_unpin(&thread->process->address_space,
            &thread->ipc_receive_length_pin) != 0) {
        ipc_unlock(channel, irq_flags);
        ipc_irq_restore(caller_flags);
        return PROSENJIT_IPC_EBUSY;
    }

    if (commit) {
        channel->messages[channel->head].length = 0u;
        channel->head = (channel->head + 1u) % PROSENJIT_IPC_CAPACITY;
        --channel->count;
    }
    channel->receive_reserved = 0u;
    channel->receive_reservation_token = 0u;
    channel->receive_reservation_owner = 0;
    thread->ipc_receive_channel = 0;
    thread->ipc_receive_token = 0u;
    thread->ipc_receive_buffer_pin = (struct pros_usercopy_pin){0};
    thread->ipc_receive_length_pin = (struct pros_usercopy_pin){0};

    struct pros_object_finalize_event events[2] = {{0}};
    (void)ipc_channel_wake_one_locked(channel, &events[0]);
    int release_rc = object_release_deferred(&channel->object, &events[1]);
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&events[0]);
    object_finalize_dispatch(&events[1]);
    ipc_irq_restore(caller_flags);
    return release_rc == 0 ? PROSENJIT_IPC_OK : PROSENJIT_IPC_EBUSY;
}

int ipc_channel_receive_commit_for_thread(struct pros_thread *thread)
{
    return ipc_channel_receive_finish_for_thread(thread, 1);
}

int ipc_channel_receive_cancel_for_thread(struct pros_thread *thread)
{
    return ipc_channel_receive_finish_for_thread(thread, 0);
}

int ipc_channel_receive(struct pros_ipc_channel *channel,
                        void *data, uint32_t capacity,
                        uint32_t *length_out)
{
    uint64_t token = 0u;
    int rc = ipc_channel_receive_reserve(channel, data, capacity,
                                         length_out, &token);
    if (rc != PROSENJIT_IPC_OK)
        return rc;
    rc = ipc_channel_receive_commit(channel, token);
    if (rc != PROSENJIT_IPC_OK)
        (void)ipc_channel_receive_cancel(channel, token);
    return rc;
}

uint32_t ipc_channel_count(struct pros_ipc_channel *channel) {
    if (!channel) return 0u;
    uint64_t irq_flags = ipc_lock(channel);
    uint32_t count = ipc_channel_valid(channel) ? channel->count : 0u;
    ipc_unlock(channel, irq_flags);
    return count;
}

uint32_t ipc_channel_capacity(const struct pros_ipc_channel *channel) {
    return channel ? PROSENJIT_IPC_CAPACITY : 0;
}

int ipc_channel_wait_until(struct pros_ipc_channel *channel,
                           struct pros_thread *thread, uint64_t deadline_tick)
{
    if (!channel || !thread)
        return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || thread_current() != thread) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (channel->count != 0u) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EALREADY;
    }
    if (deadline_tick != 0u && deadline_tick <= timer_ticks()) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_ETIMEOUT;
    }
    if (channel->waiter_count >= PROSENJIT_IPC_CAPACITY) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] == thread) {
            ipc_unlock(channel, irq_flags);
            return PROSENJIT_IPC_EINVAL;
        }
    }
    if (object_retain(&channel->object) != 0) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    if (thread_block_kind(channel, PROS_THREAD_WAIT_IPC) != 0) {
        struct pros_object_finalize_event finalize = {0, 0, 0};
        (void)object_release_deferred(&channel->object, &finalize);
        ipc_unlock(channel, irq_flags);
        object_finalize_dispatch(&finalize);
        return PROSENJIT_IPC_EINVAL;
    }
    thread->wait_deadline_tick = deadline_tick;
    channel->waiters[channel->waiter_count++] = thread;
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_OK;
}

int ipc_channel_wait_timeout(struct pros_ipc_channel *channel,
                             struct pros_thread *thread, uint64_t timeout_ms)
{
    if (!channel || !thread || thread_current() != thread)
        return PROSENJIT_IPC_EINVAL;
    if (timeout_ms == UINT64_MAX)
        return ipc_channel_wait_until(channel, thread, 0u);
    if (timeout_ms == 0u) {
        /*
         * A zero-timeout receive is a poll, not a deadline at the current
         * tick. In particular, tick zero is also the sentinel for an
         * unbounded wait in ipc_channel_wait_until(). Recheck under the
         * channel lock so a sender that won the empty-check race is retried
         * rather than incorrectly reported as timed out.
         */
        uint64_t irq_flags = ipc_lock(channel);
        int rc;
        if (!ipc_channel_valid(channel))
            rc = PROSENJIT_IPC_EINVAL;
        else if (channel->receive_reserved != 0u)
            rc = PROSENJIT_IPC_EBUSY;
        else if (channel->count != 0u)
            rc = PROSENJIT_IPC_EALREADY;
        else
            rc = PROSENJIT_IPC_ETIMEOUT;
        ipc_unlock(channel, irq_flags);
        return rc;
    }
    uint64_t deadline_tick = 0u;
    if (timer_deadline_after_ms(timeout_ms, &deadline_tick) != 0)
        return PROSENJIT_IPC_EINVAL;
    return ipc_channel_wait_until(channel, thread, deadline_tick);
}

int ipc_channel_wait(struct pros_ipc_channel *channel, struct pros_thread *thread)
{
    return ipc_channel_wait_timeout(channel, thread, UINT64_MAX);
}

/*
 * Read-only gate used by process termination before mutating any thread or
 * run-queue state. On this UP scheduler a valid blocked waiter must occur
 * exactly once in the channel's bounded waiter array.
 */
int ipc_channel_waiter_valid(struct pros_ipc_channel *channel,
                              struct pros_thread *thread) {
    if (!channel || !thread) return 0;
    uint64_t irq_flags = ipc_lock(channel);
    uint32_t matches = 0u;
    int valid = ipc_channel_valid(channel);
    if (valid) {
        for (uint32_t i = 0u; i < channel->waiter_count; ++i) {
            struct pros_thread *waiter = channel->waiters[i];
            if (!waiter || waiter->state != PROS_THREAD_BLOCKED ||
                !thread_wait_registration_matches(
                    waiter, channel, PROS_THREAD_WAIT_IPC)) {
                valid = 0;
                break;
            }
            for (uint32_t j = i + 1u; j < channel->waiter_count; ++j) {
                if (channel->waiters[j] == waiter) {
                    valid = 0;
                    break;
                }
            }
            if (!valid) break;
            if (waiter == thread) ++matches;
        }
    }
    valid = valid && matches == 1u && thread->wait_channel == channel &&
            thread->wait_kind == PROS_THREAD_WAIT_IPC &&
            thread->state == PROS_THREAD_BLOCKED;
    ipc_unlock(channel, irq_flags);
    return valid;
}

int ipc_channel_cancel_waiter(struct pros_ipc_channel *channel,
                                struct pros_thread *thread) {
    if (!channel || !thread) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    for (uint32_t i = 0; i < channel->waiter_count; ++i) {
        if (channel->waiters[i] != thread) continue;
        for (uint32_t j = i + 1; j < channel->waiter_count; ++j)
            channel->waiters[j - 1] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        struct pros_object_finalize_event finalize = {0, 0, 0};
        (void)object_release_deferred(&channel->object, &finalize);
        ipc_unlock(channel, irq_flags);
        object_finalize_dispatch(&finalize);
        return PROSENJIT_IPC_OK;
    }
    ipc_unlock(channel, irq_flags);
    return PROSENJIT_IPC_EEMPTY;
}


/*
 * Exercise the shared PIT worker against a real registered IPC channel waiter.
 * The caller selects waiter as current before invoking this boot regression.
 */
int ipc_timeout_worker_selftest(struct pros_thread *waiter)
{
    if (!waiter) return -211;
    if (thread_current() != waiter) return -212;
    if (waiter->state != PROS_THREAD_RUNNING) return -213;
    if (waiter->wait_channel ||
        waiter->wait_kind != PROS_THREAD_WAIT_NONE) return -214;
    if (waiter->blocked_syscall || waiter->wait_deadline_tick) return -215;
    if (waiter->wait_registration.entry_count != 0u) return -216;
    if (waiter->wait_registration.mode != PROS_WAIT_MODE_ANY) return -217;
    if (waiter->wait_registration.winner_index != UINT32_MAX) return -218;
    if (waiter->wait_registration.completed ||
        waiter->wait_registration.result) return -219;
    for (uint32_t i = 0u; i < PROS_THREAD_WAIT_OBJECTS_MAX; ++i) {
        const struct pros_wait_registration_entry *entry =
            &waiter->wait_registration.entries[i];
        if (entry->object || entry->kind != PROS_THREAD_WAIT_NONE ||
            entry->owns_reference || entry->reserved[0] ||
            entry->reserved[1] || entry->reserved[2])
            return -1;
    }

    uint64_t irq_flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) :: "memory");
    struct pros_ipc_channel channel = {0};
    struct pros_interrupt_frame saved_frame =
        waiter->user_interrupt_frame_storage;
    struct pros_interrupt_frame *saved_frame_ptr = waiter->interrupt_frame;
    uint32_t saved_frame_kind = waiter->interrupt_frame_kind;
    uint64_t completed_before = thread_wait_timeout_completed_count();
    int registered = 0;
    int result = -22;

    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        goto out;

    /*
     * Zero milliseconds is an immediate empty-channel poll. It must not
     * publish a waiter or confuse timer tick zero with the infinite sentinel.
     */
    int poll_rc = ipc_channel_wait_timeout(&channel, waiter, 0u);
    if (poll_rc != PROSENJIT_IPC_ETIMEOUT ||
        channel.waiter_count != 0u ||
        channel.object.refcount != 1u ||
        waiter->state != PROS_THREAD_RUNNING ||
        waiter->wait_channel || waiter->wait_deadline_tick != 0u) {
        result = -261;
        goto out;
    }

    result = -23;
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
    waiter->blocked_syscall = 0x7Eu; /* synthetic blocked IPC receive */

    int wait_rc = ipc_channel_wait_until(
        &channel, waiter, timer_ticks() + 1u);
    if (waiter->wait_channel == &channel)
        registered = 1;
    if (wait_rc != PROSENJIT_IPC_OK ||
        waiter->state != PROS_THREAD_BLOCKED ||
        channel.waiter_count != 1u ||
        !ipc_channel_waiter_valid(&channel, waiter)) {
        result = -24;
        goto out;
    }

    /* Force the finite deadline due while keeping the PIT IRQ masked. */
    waiter->wait_deadline_tick = timer_ticks();
    thread_wait_timeout_tick();

    if (waiter->state != PROS_THREAD_READY) { result = -251; goto out; }
    if (waiter->wait_channel ||
        waiter->wait_kind != PROS_THREAD_WAIT_NONE) { result = -252; goto out; }
    if (waiter->wait_deadline_tick != 0u) { result = -253; goto out; }
    if (waiter->blocked_syscall != 0u) { result = -254; goto out; }
    if (frame->rax != PROSENJIT_SYSCALL_ETIMEDOUT) { result = -255; goto out; }
    if (frame->rip != 0x4002u) { result = -256; goto out; }
    if (channel.waiter_count != 0u) { result = -257; goto out; }
    if (channel.object.refcount != 1u) { result = -258; goto out; }
    if (thread_wait_timeout_completed_count() != completed_before + 1u) {
        result = -259;
        goto out;
    }
    if (!thread_is_queued(waiter)) { result = -260; goto out; }
    registered = 0;
    result = 0;

out:
    if (registered)
        (void)ipc_channel_cancel_waiter(&channel, waiter);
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
    if (channel.object.type != PROS_OBJECT_NONE)
        (void)object_release(&channel.object);
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
    return result;
}

int ipc_timeout_waiter(struct pros_thread *waiter, uint64_t now)
{
    if (!waiter || waiter->wait_kind != PROS_THREAD_WAIT_IPC ||
        !waiter->wait_channel || waiter->wait_deadline_tick == 0u ||
        waiter->wait_deadline_tick > now)
        return 0;
    struct pros_ipc_channel *channel =
        (struct pros_ipc_channel *)waiter->wait_channel;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel) || waiter->wait_channel != channel ||
        waiter->wait_kind != PROS_THREAD_WAIT_IPC ||
        waiter->wait_deadline_tick == 0u ||
        waiter->wait_deadline_tick > now) {
        ipc_unlock(channel, irq_flags);
        return 0;
    }
    for (uint32_t index = 0u; index < channel->waiter_count; ++index) {
        if (channel->waiters[index] != waiter) continue;
        if (thread_wake_complete(waiter,
                PROSENJIT_SYSCALL_ETIMEDOUT) != 0) {
            ipc_unlock(channel, irq_flags);
            return -1; /* retry after frame publication or enqueue recovery */
        }
        for (uint32_t j = index + 1u; j < channel->waiter_count; ++j)
            channel->waiters[j - 1u] = channel->waiters[j];
        --channel->waiter_count;
        channel->waiters[channel->waiter_count] = 0;
        struct pros_object_finalize_event finalize = {0, 0, 0};
        (void)object_release_deferred(&channel->object, &finalize);
        ipc_unlock(channel, irq_flags);
        object_finalize_dispatch(&finalize);
        return 1;
    }
    ipc_unlock(channel, irq_flags);
    return 0;
}

int ipc_channel_wake_one(struct pros_ipc_channel *channel) {
    if (!channel) return PROSENJIT_IPC_EINVAL;
    uint64_t irq_flags = ipc_lock(channel);
    if (!ipc_channel_valid(channel)) {
        ipc_unlock(channel, irq_flags);
        return PROSENJIT_IPC_EINVAL;
    }
    struct pros_object_finalize_event finalize = {0, 0, 0};
    int rc = ipc_channel_wake_one_locked(channel, &finalize);
    ipc_unlock(channel, irq_flags);
    object_finalize_dispatch(&finalize);
    return rc > 0 ? PROSENJIT_IPC_OK :
           rc == 0 ? PROSENJIT_IPC_EEMPTY : PROSENJIT_IPC_EINVAL;
}


/*
 * Regression for owner lifetime and post-destroy rejection. The storage is
 * static because the channel is a refcounted object with an explicit owner.
 */
int ipc_channel_selftest(void) {
    /* A waiter-like final reference must dispatch its callback only after the
     * channel lock is released; the callback deliberately re-enters it. */
    struct pros_ipc_channel deferred_probe_channel = {0};
    struct pros_object_finalize_event deferred_probe_event = {0, 0, 0};
    if (ipc_channel_init(&deferred_probe_channel) != PROSENJIT_IPC_OK ||
        object_set_finalizer(&deferred_probe_channel.object,
                             ipc_channel_finalizer_probe,
                             &deferred_probe_channel) != 0 ||
        object_retain(&deferred_probe_channel.object) != 0 ||
        object_release(&deferred_probe_channel.object) != 0)
        return -30;
    ipc_channel_finalizer_probe_result = 0;
    uint64_t deferred_probe_irq = ipc_lock(&deferred_probe_channel);
    if (object_release_deferred(&deferred_probe_channel.object,
                                &deferred_probe_event) != 0 ||
        deferred_probe_channel.object.type != PROS_OBJECT_NONE ||
        ipc_channel_finalizer_probe_result != 0) {
        ipc_unlock(&deferred_probe_channel, deferred_probe_irq);
        return -31;
    }
    ipc_unlock(&deferred_probe_channel, deferred_probe_irq);
    object_finalize_dispatch(&deferred_probe_event);
    if (ipc_channel_finalizer_probe_result != 1)
        return -32;

    static struct pros_ipc_channel channel;
    static struct pros_handle_table handles;
    static struct pros_thread fake_waiter;
    static const uint8_t message[] = { 0x51u, 0x52u, 0x53u };
    struct pros_object *operation_pin = 0;
    uint8_t received[sizeof(message)] = {0};
    uint32_t received_length = 0u;
    uint64_t handle;

    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
        object_set_finalizer(&channel.object,
                             ipc_channel_finalizer_probe, &channel) != 0)
        return -1;
    ipc_channel_finalizer_probe_result = 0;
    handle_table_init(&handles);
    handle = handle_alloc(&handles, &channel.object,
                          PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE);
    if (handle == PROSENJIT_HANDLE_INVALID ||
        channel.object.refcount != 2u ||
        handle_acquire(&handles, handle,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE, PROS_OBJECT_IPC,
            &operation_pin) != 0 ||
        operation_pin != &channel.object ||
        channel.object.refcount != 3u ||
        handle_close(&handles, handle) != 0 ||
        channel.object.refcount != 2u ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        channel.object.refcount != 2u ||
        ipc_channel_finalizer_probe_result != 0 ||
        object_release(operation_pin) != 0 ||
        channel.object.refcount != 1u)
        return -2;

    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_count(&channel) != 1u ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY)
        return -4;
    if (ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) ||
        received[0] != message[0] || received[1] != message[1] ||
        received[2] != message[2] || ipc_channel_count(&channel) != 0u)
        return -5;

    /* A syscall-style reservation survives copyout failure/cancellation. */
    uint64_t receive_token = 0u, stale_receive_token = 0u;
    if (ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_receive_reserve(&channel, received, sizeof(received),
                                    &received_length, &receive_token) !=
            PROSENJIT_IPC_OK || receive_token == 0u ||
        received_length != sizeof(message) || ipc_channel_count(&channel) != 1u)
        return -13;

    /*
     * A second send while a receiver owns the head reservation must leave
     * valid blocked waiters queued until commit/cancel makes the head available.
     */
    fake_waiter = (struct pros_thread){0};
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.wait_channel = &channel;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].object = &channel;
    fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].owns_reference = 1u;
    fake_waiter.wait_registration.entry_count = 1u;
    fake_waiter.wait_registration.mode = PROS_WAIT_MODE_ANY;
    fake_waiter.wait_registration.winner_index = UINT32_MAX;
    if (object_retain(&channel.object) != 0)
        return -14;
    channel.waiters[0] = &fake_waiter;
    channel.waiter_count = 1u;
    int reserved_send_rc =
        ipc_channel_send(&channel, message, sizeof(message));
    uint32_t reserved_waiter_count = channel.waiter_count;
    struct pros_thread *reserved_waiter = channel.waiters[0];
    uint32_t reserved_message_count = ipc_channel_count(&channel);
    int reserved_send_failure =
        reserved_send_rc != PROSENJIT_IPC_OK ? -20 :
        reserved_waiter_count != 1u ? -21 :
        reserved_waiter != &fake_waiter ? -22 :
        reserved_message_count != 2u ? -23 : 0;
    if (reserved_send_failure != 0) {
        channel.waiters[0] = 0;
        channel.waiter_count = 0u;
        fake_waiter.state = PROS_THREAD_DEAD;
        fake_waiter.wait_channel = 0;
        fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
        fake_waiter.wait_registration.entries[0].object = 0;
        fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_NONE;
        fake_waiter.wait_registration.entries[0].owns_reference = 0u;
        fake_waiter.wait_registration.entry_count = 0u;
        (void)object_release(&channel.object);
        return reserved_send_failure;
    }
    channel.waiters[0] = 0;
    channel.waiter_count = 0u;
    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_registration.entries[0].object = 0;
    fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_registration.entries[0].owns_reference = 0u;
    fake_waiter.wait_registration.entry_count = 0u;
    if (object_release(&channel.object) != 0 ||
        channel.object.refcount != 1u)
        return -19;

    if (ipc_channel_receive_reserve(&channel, received, sizeof(received),
                                    &received_length, &stale_receive_token) !=
            PROSENJIT_IPC_EBUSY || stale_receive_token != 0u ||
        ipc_channel_revoke(&channel) != PROSENJIT_IPC_EBUSY ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        ipc_channel_receive_commit(&channel, receive_token + 1u) !=
            PROSENJIT_IPC_EINVAL || ipc_channel_count(&channel) != 2u ||
        ipc_channel_receive_cancel(&channel, receive_token) !=
            PROSENJIT_IPC_OK || ipc_channel_count(&channel) != 2u)
        return -16;

    if (ipc_channel_receive_reserve(&channel, received, sizeof(received),
                                    &received_length, &stale_receive_token) !=
            PROSENJIT_IPC_OK || stale_receive_token == 0u ||
        stale_receive_token == receive_token ||
        ipc_channel_receive_commit(&channel, receive_token) !=
            PROSENJIT_IPC_EINVAL || ipc_channel_count(&channel) != 2u ||
        ipc_channel_receive_commit(&channel, stale_receive_token) !=
            PROSENJIT_IPC_OK || ipc_channel_count(&channel) != 1u)
        return -17;
    if (ipc_channel_receive(&channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(message) || ipc_channel_count(&channel) != 0u)
        return -18;

    /* Thread-owned reservations retain the operation pin until finish. */
    struct pros_thread receive_owner = {0};
    receive_owner.owner_kind = PROS_THREAD_OWNER_PROCESS;
    receive_owner.state = PROS_THREAD_RUNNING;
    if (object_retain(&channel.object) != 0 ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_receive_reserve_for_thread(
            &channel, &receive_owner, received, sizeof(received),
            &received_length, &stale_receive_token) != PROSENJIT_IPC_OK ||
        stale_receive_token == 0u ||
        !ipc_channel_receive_reservation_valid_for_thread(&receive_owner) ||
        channel.object.refcount != 2u ||
        ipc_channel_receive_commit(&channel, stale_receive_token) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive_cancel(&channel, stale_receive_token) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive_cancel_for_thread(&receive_owner) !=
            PROSENJIT_IPC_OK ||
        receive_owner.ipc_receive_channel ||
        receive_owner.ipc_receive_token != 0u ||
        channel.object.refcount != 1u ||
        ipc_channel_count(&channel) != 1u)
        return -24;

    if (object_retain(&channel.object) != 0 ||
        ipc_channel_receive_reserve_for_thread(
            &channel, &receive_owner, received, sizeof(received),
            &received_length, &stale_receive_token) != PROSENJIT_IPC_OK ||
        !ipc_channel_receive_reservation_valid_for_thread(&receive_owner) ||
        ipc_channel_receive_commit_for_thread(&receive_owner) !=
            PROSENJIT_IPC_OK ||
        receive_owner.ipc_receive_channel ||
        receive_owner.ipc_receive_token != 0u ||
        channel.object.refcount != 1u ||
        ipc_channel_count(&channel) != 0u)
        return -25;

    channel.messages[0].length = PROSENJIT_IPC_MESSAGE_MAX + 1u;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL ||
        channel.object.refcount != 1u)
        return -6;
    channel.messages[0].length = 0u;
    channel.waiters[0] = &fake_waiter;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL ||
        channel.object.refcount != 1u)
        return -7;
    channel.waiters[0] = 0;
    channel.waiter_count = 1u;
    fake_waiter.process = 0;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.wait_channel = &channel;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].object = &channel;
    fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].owns_reference = 1u;
    fake_waiter.wait_registration.entry_count = 1u;
    fake_waiter.wait_registration.mode = PROS_WAIT_MODE_ANY;
    fake_waiter.wait_registration.winner_index = UINT32_MAX;
    fake_waiter.wait_registration.completed = 0u;
    fake_waiter.wait_registration.result = 0u;
    channel.waiters[0] = &fake_waiter;
    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        channel.object.refcount != 1u)
        return -8;
    channel.waiter_count = 0u;
    channel.waiters[0] = 0;
    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_registration.entries[0].object = 0;
    fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_NONE;
    fake_waiter.wait_registration.entries[0].owns_reference = 0u;
    fake_waiter.wait_registration.entry_count = 0u;
    fake_waiter.wait_registration.mode = PROS_WAIT_MODE_ANY;
    fake_waiter.wait_registration.winner_index = UINT32_MAX;

    if (ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK ||
        channel.object.type != PROS_OBJECT_NONE ||
        channel.object.refcount != 0u ||
        ipc_channel_finalizer_probe_result != 1 ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EINVAL)
        return -9;

    /* A revoked channel rejects use, wakes waiters, and remains destroyable. */
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -10;
    handle_table_init(&handles);
    uint64_t revoked_handle = handle_alloc(
        &handles, &channel.object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE);
    if (revoked_handle == PROSENJIT_HANDLE_INVALID ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_OK)
        return -11;

    /*
     * Use a blocked kernel waiter so the wake path is exercised without
     * depending on a user process or a synthetic user interrupt frame.
     * The test owns the otherwise-empty run queue and drains its one entry.
     */
    fake_waiter.process = 0;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_KERNEL;
    fake_waiter.state = PROS_THREAD_BLOCKED;
    fake_waiter.blocked_syscall = 0u;
    fake_waiter.interrupt_frame = 0;
    fake_waiter.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    fake_waiter.wait_channel = &channel;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].object = &channel;
    fake_waiter.wait_registration.entries[0].kind = PROS_THREAD_WAIT_IPC;
    fake_waiter.wait_registration.entries[0].owns_reference = 1u;
    fake_waiter.wait_registration.entry_count = 1u;
    fake_waiter.wait_registration.mode = PROS_WAIT_MODE_ANY;
    fake_waiter.wait_registration.winner_index = UINT32_MAX;
    fake_waiter.wait_registration.completed = 0u;
    fake_waiter.wait_registration.result = 0u;
    fake_waiter.next = 0;
    fake_waiter.prev = 0;
    if (object_retain(&channel.object) != 0)
        return -11;
    channel.waiters[0] = &fake_waiter;
    channel.waiter_count = 1u;
    if (!ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -11;
    fake_waiter.wait_registration.entries[0].reserved[0] = 1u;
    int malformed_ipc_waiter_accepted =
        ipc_channel_waiter_valid(&channel, &fake_waiter);
    fake_waiter.wait_registration.entries[0].reserved[0] = 0u;
    if (malformed_ipc_waiter_accepted)
        return -11;
    if (!ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -11;
    /* Duplicate queue links would otherwise release the same wait pin twice. */
    channel.waiters[1] = &fake_waiter;
    channel.waiter_count = 2u;
    int duplicate_ipc_waiter_accepted =
        ipc_channel_waiter_valid(&channel, &fake_waiter);
    channel.waiters[1] = 0;
    channel.waiter_count = 1u;
    if (duplicate_ipc_waiter_accepted ||
        !ipc_channel_waiter_valid(&channel, &fake_waiter))
        return -11;

    if (ipc_channel_revoke(&channel) != PROSENJIT_IPC_OK ||
        ipc_channel_send(&channel, message, sizeof(message)) !=
            PROSENJIT_IPC_EINVAL ||
        channel.count != 0u || channel.head != channel.tail ||
        channel.waiter_count != 0u || channel.waiters[0] != 0 ||
        channel.object.refcount != 2u ||
        fake_waiter.state != PROS_THREAD_READY ||
        fake_waiter.wait_channel != 0 ||
        !thread_is_queued(&fake_waiter) ||
        thread_remove_queued(&fake_waiter) != 0 ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_EBUSY ||
        handle_close(&handles, revoked_handle) != 0 ||
        ipc_channel_destroy(&channel) != PROSENJIT_IPC_OK ||
        channel.object.type != PROS_OBJECT_NONE ||
        channel.object.refcount != 0u)
        return -12;

    fake_waiter.state = PROS_THREAD_DEAD;
    fake_waiter.owner_kind = PROS_THREAD_OWNER_PROCESS;
    fake_waiter.wait_channel = 0;
    fake_waiter.wait_kind = PROS_THREAD_WAIT_NONE;
    return 0;
}
