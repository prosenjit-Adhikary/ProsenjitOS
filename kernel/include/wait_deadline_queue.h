#ifndef PROSENJIT_WAIT_DEADLINE_QUEUE_H
#define PROSENJIT_WAIT_DEADLINE_QUEUE_H
#include <stdint.h>

/*
 * Bounded, allocation-free deadline min-heap.
 * Queue storage only: no references, locks, completion, or scheduling.
 * The timeout owner holds its own lock across operations and retains the
 * registration/thread before insertion. Detach the exact generation link
 * before dropping that reference.
 *
 * timer_dispatch() must NOT call these helpers. IRQ context may publish only
 * a bounded deferred-work indication; a worker pops due entries and claims
 * timeout through the shared coordinator.
 *
 * The caller lock must exclude same-CPU interrupt re-entry. Cross-CPU use
 * requires an SMP-capable owner lock; this primitive is not an SMP lock.
 */
#define PROS_WAIT_DEADLINE_QUEUE_CAPACITY 128u

struct pros_wait_deadline_entry {
    void *registration;
    uint64_t generation;
    uint32_t link_index;
    uint32_t reserved;
    uint64_t deadline;
    uint64_t order;
};

struct pros_wait_deadline_queue {
    uint32_t count;
    uint32_t reserved;
    uint64_t next_order;
    struct pros_wait_deadline_entry entries[PROS_WAIT_DEADLINE_QUEUE_CAPACITY];
};

static inline int pros_wait_deadline_less(
    const struct pros_wait_deadline_entry *a,
    const struct pros_wait_deadline_entry *b)
{
    return a->deadline < b->deadline ||
           (a->deadline == b->deadline && a->order < b->order);
}

static inline void pros_wait_deadline_swap(
    struct pros_wait_deadline_entry *a,
    struct pros_wait_deadline_entry *b)
{
    struct pros_wait_deadline_entry temporary = *a;
    *a = *b;
    *b = temporary;
}

static inline void pros_wait_deadline_sift_up(
    struct pros_wait_deadline_queue *queue, uint32_t index)
{
    while (index != 0u) {
        uint32_t parent = (index - 1u) / 2u;
        if (!pros_wait_deadline_less(&queue->entries[index],
                                     &queue->entries[parent]))
            break;
        pros_wait_deadline_swap(&queue->entries[index],
                                &queue->entries[parent]);
        index = parent;
    }
}

static inline void pros_wait_deadline_sift_down(
    struct pros_wait_deadline_queue *queue, uint32_t index)
{
    for (;;) {
        uint32_t left = index * 2u + 1u;
        uint32_t right = left + 1u;
        uint32_t smallest = index;
        if (left < queue->count &&
            pros_wait_deadline_less(&queue->entries[left],
                                    &queue->entries[smallest]))
            smallest = left;
        if (right < queue->count &&
            pros_wait_deadline_less(&queue->entries[right],
                                    &queue->entries[smallest]))
            smallest = right;
        if (smallest == index)
            return;
        pros_wait_deadline_swap(&queue->entries[index],
                                &queue->entries[smallest]);
        index = smallest;
    }
}

static inline int pros_wait_deadline_queue_consistent(
    const struct pros_wait_deadline_queue *queue)
{
    if (!queue || queue->reserved != 0u ||
        queue->count > PROS_WAIT_DEADLINE_QUEUE_CAPACITY ||
        queue->next_order == 0u)
        return 0;
    for (uint32_t i = 0u; i < queue->count; ++i) {
        const struct pros_wait_deadline_entry *entry = &queue->entries[i];
        if (!entry->registration || entry->generation == 0u ||
            entry->reserved != 0u || entry->order == 0u ||
            entry->order >= queue->next_order)
            return 0;
        if (i != 0u) {
            uint32_t parent = (i - 1u) / 2u;
            if (pros_wait_deadline_less(entry, &queue->entries[parent]))
                return 0;
        }
        for (uint32_t j = i + 1u; j < queue->count; ++j) {
            const struct pros_wait_deadline_entry *other = &queue->entries[j];
            if ((entry->registration == other->registration &&
                 entry->generation == other->generation) ||
                entry->order == other->order)
                return 0;
        }
    }
    return 1;
}

static inline void pros_wait_deadline_queue_init(
    struct pros_wait_deadline_queue *queue)
{
    if (!queue)
        return;
    queue->count = 0u;
    queue->reserved = 0u;
    queue->next_order = 1u;
}

static inline int pros_wait_deadline_queue_insert(
    struct pros_wait_deadline_queue *queue, void *registration,
    uint64_t generation, uint32_t link_index, uint64_t deadline)
{
    struct pros_wait_deadline_entry *entry;
    if (!pros_wait_deadline_queue_consistent(queue) || !registration ||
        generation == 0u ||
        queue->count >= PROS_WAIT_DEADLINE_QUEUE_CAPACITY ||
        queue->next_order == UINT64_MAX)
        return -1;
    for (uint32_t i = 0u; i < queue->count; ++i) {
        const struct pros_wait_deadline_entry *existing = &queue->entries[i];
        if (existing->registration == registration &&
            existing->generation == generation)
            return -1;
    }
    entry = &queue->entries[queue->count];
    entry->registration = registration;
    entry->generation = generation;
    entry->link_index = link_index;
    entry->reserved = 0u;
    entry->deadline = deadline;
    entry->order = queue->next_order++;
    ++queue->count;
    pros_wait_deadline_sift_up(queue, queue->count - 1u);
    return pros_wait_deadline_queue_consistent(queue) ? 0 : -1;
}

static inline int pros_wait_deadline_queue_remove_at(
    struct pros_wait_deadline_queue *queue, uint32_t index,
    struct pros_wait_deadline_entry *removed_out)
{
    if (!queue || index >= queue->count)
        return -1;
    if (removed_out)
        *removed_out = queue->entries[index];
    --queue->count;
    if (index != queue->count) {
        queue->entries[index] = queue->entries[queue->count];
        if (index != 0u &&
            pros_wait_deadline_less(&queue->entries[index],
                &queue->entries[(index - 1u) / 2u]))
            pros_wait_deadline_sift_up(queue, index);
        else
            pros_wait_deadline_sift_down(queue, index);
    }
    return pros_wait_deadline_queue_consistent(queue) ? 0 : -1;
}

/* Remove only the exact registration generation and its deadline link. */
static inline int pros_wait_deadline_queue_remove(
    struct pros_wait_deadline_queue *queue, const void *registration,
    uint64_t generation, uint32_t link_index,
    struct pros_wait_deadline_entry *removed_out)
{
    if (!pros_wait_deadline_queue_consistent(queue) || !registration ||
        generation == 0u)
        return -1;
    for (uint32_t i = 0u; i < queue->count; ++i) {
        const struct pros_wait_deadline_entry *entry = &queue->entries[i];
        if (entry->registration == registration &&
            entry->generation == generation &&
            entry->link_index == link_index)
            return pros_wait_deadline_queue_remove_at(queue, i, removed_out) == 0
                ? 1 : -1;
    }
    return 0;
}

/*
 * Exact membership probe for the typed timeout-owner validate_locked path.
 * Return 1 only for the full registration/generation/link tuple, 0 when absent,
 * and -1 for invalid input or corrupt queue state. This never mutates the heap.
 */
static inline int pros_wait_deadline_queue_contains(
    const struct pros_wait_deadline_queue *queue, const void *registration,
    uint64_t generation, uint32_t link_index)
{
    if (!pros_wait_deadline_queue_consistent(queue) || !registration ||
        generation == 0u)
        return -1;
    for (uint32_t i = 0u; i < queue->count; ++i) {
        const struct pros_wait_deadline_entry *entry = &queue->entries[i];
        if (entry->registration == registration &&
            entry->generation == generation &&
            entry->link_index == link_index)
            return 1;
    }
    return 0;
}

/* Pop the earliest entry only when its absolute tick deadline is due. */
static inline int pros_wait_deadline_queue_pop_due(
    struct pros_wait_deadline_queue *queue, uint64_t now,
    struct pros_wait_deadline_entry *entry_out)
{
    if (!pros_wait_deadline_queue_consistent(queue) || !entry_out)
        return -1;
    if (queue->count == 0u || queue->entries[0].deadline > now)
        return 0;
    return pros_wait_deadline_queue_remove_at(queue, 0u, entry_out) == 0
        ? 1 : -1;
}

static inline int pros_wait_deadline_queue_peek(
    const struct pros_wait_deadline_queue *queue,
    struct pros_wait_deadline_entry *entry_out)
{
    if (!pros_wait_deadline_queue_consistent(queue) || !entry_out)
        return -1;
    if (queue->count == 0u)
        return 0;
    *entry_out = queue->entries[0];
    return 1;
}
#endif
