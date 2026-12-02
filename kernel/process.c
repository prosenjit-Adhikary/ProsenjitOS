#include "process.h"
#include "memory.h"
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "ipc.h"
#include "elf_loader.h"
#include "security_monitor.h"
#include "heap.h"

extern int paging_switch_kernel(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);

static struct pros_process *current_process;
static struct pros_process_spawn_diag_record
    process_spawn_diag_records[PROS_PROCESS_SPAWN_DIAG_CAPACITY];
static uint32_t process_spawn_diag_next_sequence;

static uint64_t process_irq_save(void);
static void process_irq_restore(uint64_t flags);

static void process_spawn_diag_record(uint32_t event, uint32_t phase,
                                      int32_t result, uint64_t pid) {
    uint64_t irq_flags = process_irq_save();
    uint32_t sequence = process_spawn_diag_next_sequence++;
    struct pros_process_spawn_diag_record *record =
        &process_spawn_diag_records[sequence %
                                    PROS_PROCESS_SPAWN_DIAG_CAPACITY];
    record->event = event;
    record->phase = phase;
    record->result = result;
    record->pid = pid;
    /* Publish sequence last so readers never accept a partial record. */
    record->sequence = sequence;
    process_irq_restore(irq_flags);
}

uint32_t process_spawn_diag_count(void) {
    uint64_t irq_flags = process_irq_save();
    uint32_t count = process_spawn_diag_next_sequence;
    uint32_t result = count < PROS_PROCESS_SPAWN_DIAG_CAPACITY
                          ? count : PROS_PROCESS_SPAWN_DIAG_CAPACITY;
    process_irq_restore(irq_flags);
    return result;
}

int process_spawn_diag_read(
    uint32_t index, struct pros_process_spawn_diag_record *record) {
    uint64_t irq_flags = process_irq_save();
    uint32_t count = process_spawn_diag_next_sequence;
    if (count > PROS_PROCESS_SPAWN_DIAG_CAPACITY)
        count = PROS_PROCESS_SPAWN_DIAG_CAPACITY;
    if (!record || index >= count) {
        process_irq_restore(irq_flags);
        return -1;
    }
    uint32_t first = process_spawn_diag_next_sequence - count;
    uint32_t expected = first + index;
    struct pros_process_spawn_diag_record *source =
        &process_spawn_diag_records[expected %
                                    PROS_PROCESS_SPAWN_DIAG_CAPACITY];
    if (source->sequence != expected) {
        process_irq_restore(irq_flags);
        return -2;
    }
    record->sequence = source->sequence;
    record->event = source->event;
    record->phase = source->phase;
    record->result = source->result;
    record->pid = source->pid;
    process_irq_restore(irq_flags);
    return 0;
}
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static int process_pid_registered(uint64_t pid);
static uint64_t process_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}
static void process_irq_restore(uint64_t flags) {
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
}
static struct pros_process *process_list;
/*
 * A private sidecar binds every published process address to a kernel-heap
 * allocation. The caller-owned pros_process storage remains compatible with
 * static/stack fixtures, but a copied or substituted supervisor-mapped object
 * cannot impersonate a published registry member merely by copying its PID,
 * type, refcount and list fields.
 */
struct process_identity_record {
    struct pros_process *owner;
    struct process_identity_record *next;
};
static struct process_identity_record *process_identity_list;
/* Trusted cardinality bounds every traversal without imposing a PID/process cap. */
static uint64_t process_registry_count;
static uint64_t next_pid = 1;

/*
 * Validate a parent relationship using pointer identity before dereferencing
 * the parent. A parent must remain in the process registry for the complete
 * lifetime of every registered child, including DEAD children awaiting reap.
 * Root processes have neither a parent pointer nor a parent PID.
 */
/*
 * Resolve one parent edge only after proving pointer identity in the trusted
 * process registry. The starting node may be an unpublished candidate passed
 * to process_register(); every non-NULL parent must already be registered.
 */
static int process_parent_next(const struct pros_process *process,
                               const struct pros_process **next) {
    if (!process || !next)
        return -1;
    *next = 0;

    struct pros_process *candidate = process->parent;
    if (!candidate)
        return process->parent_pid == 0u ? 0 : -1;
    if (candidate == process)
        return -1;

    uint64_t visited = 0u;
    uint32_t matches = 0u;
    struct pros_process *it = process_list;
    for (; it && visited < process_registry_count;
         it = it->next, ++visited) {
        if (it == candidate)
            ++matches;
    }
    if (it || visited != process_registry_count || matches != 1u ||
        candidate->state > PROS_PROCESS_DEAD ||
        process->parent_pid != candidate->pid)
        return -1;

    *next = candidate;
    return 0;
}

/*
 * Validate every edge in the ancestry chain and use Floyd's bounded
 * tortoise/hare walk to reject multi-process parent cycles. A direct
 * self-parent check alone is insufficient: A->B->A can otherwise pass
 * per-edge PID and registry-membership checks and permanently block reaping.
 */
static int process_parent_validate(const struct pros_process *process) {
    if (!process || process_registry_count == UINT64_MAX)
        return -1;

    const struct pros_process *slow = process;
    const struct pros_process *fast = process;
    const uint64_t max_steps = process_registry_count + 1u;
    for (uint64_t step = 0u; step < max_steps; ++step) {
        if (process_parent_next(slow, &slow) != 0)
            return -1;
        if (!slow)
            return 0;

        if (process_parent_next(fast, &fast) != 0)
            return -1;
        if (!fast)
            return 0;
        if (process_parent_next(fast, &fast) != 0)
            return -1;
        if (!fast)
            return 0;

        if (slow == fast)
            return -1;
    }
    /* A valid ancestry chain cannot contain more registered nodes than this. */
    return -1;
}

/*
 * A registry link is untrusted until its complete process object is mapped
 * supervisor memory. Check every page before reading fields such as next;
 * this makes non-canonical, unmapped and user-mapped corrupt links fail
 * closed instead of faulting during cycle detection.
 */
static int process_registry_node_supervisor_writable(const struct pros_process *process) {
    if (!process)
        return 0;

    uint64_t start = (uint64_t)(uintptr_t)process;
    if (start > UINT64_MAX - (uint64_t)sizeof(*process) + 1u)
        return 0;
    uint64_t end = start + (uint64_t)sizeof(*process) - 1u;
    uint64_t page = start & ~(PROSENJIT_PAGE_SIZE - 1u);
    uint64_t last_page = end & ~(PROSENJIT_PAGE_SIZE - 1u);

    for (;;) {
        uint64_t flags = 0u;
        if (paging_query_effective_page(page, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_PRESENT) ||
            !(flags & PROSENJIT_PAGE_WRITABLE) ||
            (flags & PROSENJIT_PAGE_USER))
            return 0;
        if (page == last_page)
            break;
        if (page > UINT64_MAX - PROSENJIT_PAGE_SIZE)
            return 0;
        page += PROSENJIT_PAGE_SIZE;
    }
    return 1;
}

/*
 * Validate the complete caller-owned process structure before any field is
 * trusted. Process metadata is mutable kernel state, so every page must be
 * effectively supervisor-writable, not merely readable at the leaf level.
 */
int process_validate_integrity(const struct pros_process *process) {
    if (!process_registry_node_supervisor_writable(process) ||
        !object_validate_header(&process->object) ||
        process->object.type != PROS_OBJECT_PROCESS ||
        process->fs_identity_valid > 1u ||
        process->fs_identity_reserved[0] != 0u ||
        process->fs_identity_reserved[1] != 0u ||
        process->fs_identity_reserved[2] != 0u)
        return -1;
    for (uint32_t i = 0u; i < sizeof(process->security_reserved); ++i)
        if (process->security_reserved[i] != 0u)
            return -1;
    return 0;
}

/* Identity records are private heap allocations; validate before following a
 * possibly corrupted sidecar link. */
static int process_identity_record_readable(
    const struct process_identity_record *record) {
    /*
     * Identity records are allocated only by process_register(). A readable
     * supervisor mapping is not sufficient authentication: a forged pointer
     * to an unrelated kernel object or stack fixture could otherwise provide
     * plausible owner/next fields. Require the exact live heap payload.
     */
    return heap_is_live_allocation(record, sizeof(*record));
}

/*
 * The process list is a singly linked ownership registry. Establish that it
 * is acyclic before any lookup/unlink traversal, then verify exact target
 * membership and every registered parent edge. Interrupt exclusion is
 * supplied by lifecycle callers.
 */
static int process_registry_validate(const struct pros_process *target,
                                     int expected_present) {
    const uint64_t expected_count = process_registry_count;
    if ((expected_count == 0u) != (process_list == 0) ||
        (expected_count == 0u) != (process_identity_list == 0))
        return -1;

    /* Validate the private sidecar chain with the same trusted cardinality. */
    uint64_t identity_visited = 0u;
    struct process_identity_record *identity = process_identity_list;
    for (; identity && identity_visited < expected_count;
         identity = identity->next, ++identity_visited) {
        if (!process_identity_record_readable(identity) || !identity->owner)
            return -1;
    }
    if (identity || identity_visited != expected_count)
        return -1;

    struct pros_process *slow = process_list;
    struct pros_process *fast = process_list;
    uint64_t cycle_steps = 0u;
    while (fast && cycle_steps < expected_count) {
        if (!process_registry_node_supervisor_writable(fast))
            return -1;
        struct pros_process *fast_next = fast->next;
        if (!fast_next) {
            fast = 0;
            break;
        }
        if (!process_registry_node_supervisor_writable(fast_next) ||
            !process_registry_node_supervisor_writable(slow))
            return -1;
        slow = slow->next;
        fast = fast_next->next;
        if (slow == fast)
            return -1;
        ++cycle_steps;
    }
    /* More links than the trusted publication count means corruption. */
    if (fast)
        return -1;

    uint32_t matches = 0u;
    uint64_t visited = 0u;
    struct pros_process *it = process_list;
    struct process_identity_record *identity_it = process_identity_list;
    for (; it && visited < expected_count;
         it = it->next, ++visited) {
        if (!process_registry_node_supervisor_writable(it) ||
            !identity_it || !process_identity_record_readable(identity_it) ||
            identity_it->owner != it)
            return -1;
        identity_it = identity_it->next;
        if (process_validate_integrity(it) != 0 ||
            it->pid == 0u || it->state > PROS_PROCESS_DEAD)
            return -1;
        if (it == target)
            ++matches;
        if (matches > 1u || process_parent_validate(it) != 0)
            return -1;
    }
    if (it || identity_it || visited != expected_count)
        return -1;
    return matches == (expected_present ? 1u : 0u) ? 0 : -1;
}

int process_manager_init(void) {
    uint64_t irq_flags = process_irq_save();
    /*
     * Manager initialization is valid only before the first publication or
     * after every process has been fully unregistered. Never discard live
     * registry links or a current-process reference during reinitialization.
     */
    if (process_list || process_identity_list || current_process ||
        process_registry_validate(0, 0) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    process_registry_count = 0u;
    next_pid = 1;
    process_irq_restore(irq_flags);
    return 0;
}

struct pros_process *process_lookup(uint64_t pid) {
    /*
     * Lookup is also used outside lifecycle transactions. Keep the registry
     * validation and pointer traversal in one IRQ-excluded snapshot so an
     * interrupt-side publication or reap cannot change links mid-walk.
     */
    uint64_t irq_flags = process_irq_save();
    if (process_registry_validate(0, 0) != 0) {
        process_irq_restore(irq_flags);
        return 0;
    }
    struct pros_process *found = 0;
    for (struct pros_process *p = process_list; p; p = p->next) {
        if (p->pid == pid && p->state != PROS_PROCESS_DEAD) {
            found = p;
            break;
        }
    }
    process_irq_restore(irq_flags);
    return found;
}

int process_register(struct pros_process *process) {
    /*
     * Publication is a single registry transaction. Lookup, parent validation,
     * PID uniqueness, and list insertion must observe one IRQ-excluded state;
     * callers may already hold the same exclusion, so save/restore preserves
     * the caller's original IF state.
     */
    uint64_t irq_flags = process_irq_save();
    if (process_validate_integrity(process) != 0 ||
        !process_is_live(process) ||
        process->state > PROS_PROCESS_READY || process->pid == 0 ||
        process_registry_count == UINT64_MAX ||
        process_registry_validate(process, 0) != 0 ||
        process_parent_validate(process) != 0 ||
        (process->parent && !process_is_active(process->parent)) ||
        process_pid_registered(process->pid)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    struct process_identity_record *identity =
        (struct process_identity_record *)kmalloc(sizeof(*identity));
    if (!identity) {
        process_irq_restore(irq_flags);
        return -1;
    }
    identity->owner = process;
    identity->next = process_identity_list;
    process_identity_list = identity;
    process->next = process_list;
    process_list = process;
    ++process_registry_count;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1;
    }
    process_irq_restore(irq_flags);
    return 0;
}

int process_unregister(struct pros_process *process) {
    if (!process) return -1;
    uint64_t irq_flags = process_irq_save();
    if (process_registry_validate(process, 1) != 0 ||
        process_has_children(process) ||
        process->state != PROS_PROCESS_DEAD ||
        process->address_space.root != 0 || process->object.refcount != 1 ||
        thread_process_has_live(process) || thread_process_is_current(process) ||
        !thread_process_reapable(process)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    struct pros_process **link = &process_list;
    while (*link != process)
        link = &(*link)->next;
    struct process_identity_record **identity_link = &process_identity_list;
    while (*identity_link && (*identity_link)->owner != process)
        identity_link = &(*identity_link)->next;
    if (!*identity_link) {
        process_irq_restore(irq_flags);
        return -1;
    }
    struct process_identity_record *identity = *identity_link;

    if (current_process == process && paging_switch_kernel() != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (thread_reap_process(process) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (object_release(&process->object) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    *link = process->next;
    process->next = 0;
    *identity_link = identity->next;
    identity->owner = 0;
    identity->next = 0;
    kfree(identity);
    --process_registry_count;
    if (current_process == process)
        current_process = 0;

    /* Security telemetry is scoped to one PID lifetime. */
    (void)pros_security_monitor_clear(process->pid);
    process_irq_restore(irq_flags);
    return 0;
}


static int process_is_live(const struct pros_process *process) {
    return process && process->object.type == PROS_OBJECT_PROCESS &&
           process->object.refcount != 0;
}

static int process_is_active(const struct pros_process *process) {
    /*
     * Public process operations may receive a caller-supplied pointer.
     * Authenticate registry identity before process_is_live() reads object
     * fields; mapped kernel memory alone does not establish process identity.
     */
    return process && process_registry_validate(process, 1) == 0 &&
           process_is_live(process) &&
           process->state != PROS_PROCESS_ZOMBIE &&
           process->state != PROS_PROCESS_DEAD;
}

static int process_has_children(const struct pros_process *process) {
    if (!process) return 0;
    if (process_registry_validate(0, 0) != 0) return 1;
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process)
            return 1;
    return 0;
}

/*
 * PID uniqueness is a registry-lifetime invariant, not a lookup visibility
 * rule. DEAD entries can remain registered after a failed final teardown and
 * must continue reserving their PID until process_unregister() unlinks them.
 */
static int process_pid_registered(uint64_t pid) {
    if (pid == 0u || process_registry_validate(0, 0) != 0)
        return 1;
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it->pid == pid)
            return 1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    if (!process || process_validate_integrity(process) != 0 ||
        handle_table_close_all_preflight(&process->handles) != 0 ||
        address_space_destroy_preflight(&process->address_space) != 0 ||
        thread_address_space_disjoint_preflight(&process->address_space) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    /* Both destructive operations have passed their complete read-only gate. */
    if (handle_table_close_all(&process->handles) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    int rc = address_space_destroy(&process->address_space);
    process_irq_restore(irq_flags);
    return rc;
}

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level) {
    uint64_t irq_flags = process_irq_save();
    if (!process || pid == 0u ||
        !process_registry_node_supervisor_writable(process) ||
        process_registry_validate(process, 0) != 0 ||
        process->object.type != PROS_OBJECT_NONE ||
        process->object.reserved != 0u || process->object.refcount != 0u ||
        process->address_space.root != 0 ||
        process->address_space.owned_pages != 0 ||
        process->next != 0 ||
        (process->state != PROS_PROCESS_NEW &&
         process->state != PROS_PROCESS_DEAD) ||
        (security_level != PROS_SECURITY_LIMITED &&
         security_level != PROS_SECURITY_SUPER)) {
        process_irq_restore(irq_flags);
        return -1;
    }

    /*
     * Do not overwrite an unpublished-but-live process either. Its object
     * reference, address space, or handle entries are still owned resources.
     * A caller may reuse storage only after complete teardown/release.
     */
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &process->handles.entries[i];
        if (entry->object || entry->rights != 0u || entry->reserved != 0u) {
            process_irq_restore(irq_flags);
            return -1;
        }
    }
    if (address_space_create(&process->address_space) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    object_init(&process->object, PROS_OBJECT_PROCESS);
    process->pid = pid;
    process->parent_pid = 0;
    process->security_level = security_level;
    /*
     * Bootstrap identity: privileged processes map to root; limited
     * processes use their kernel-assigned PID only while it fits the v1
     * 32-bit on-disk UID/GID fields. Unknown identity fails closed.
     */
    process->uid = security_level == PROS_SECURITY_SUPER ? 0u :
        ((pid != 0u && pid < UINT32_MAX) ? (uint32_t)pid : UINT32_MAX);
    process->gid = process->uid;
    /*
     * Filesystem authority is not implied by the legacy security-level label.
     * Until a user/group database exists, use the kernel-assigned nonzero PID
     * as a bootstrap identity; values outside v1 on-disk range fail closed.
     */
    process->fs_identity_valid =
        (pid != 0u && pid < UINT32_MAX) ? 1u : 0u;
    process->fs_uid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_gid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_identity_reserved[0] = 0u;
    process->fs_identity_reserved[1] = 0u;
    process->fs_identity_reserved[2] = 0u;
    process->state = PROS_PROCESS_NEW;
    process->exit_code = 0;
    process->quarantined = 0;
    process->quarantine_previous_state = 0;
    for (uint32_t i = 0u; i < sizeof(process->security_reserved); ++i)
        process->security_reserved[i] = 0u;
    process->user_entry = 0;
    process->user_stack_top = 0;
    process->parent = 0;
    process->next = 0;
    process->capability_policy = (security_level == PROS_SECURITY_SUPER)
        ? PROSENJIT_CAP_RIGHTS_ALL
        : (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN);
    process->syscall_policy = PROSENJIT_SYSCALL_POLICY_ALL;
    handle_table_init(&process->handles);
    process_irq_restore(irq_flags);
    return 0;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level) {
    /*
     * Keep admission, initialization, and publication in one lifecycle
     * snapshot. In particular, an apparently active but unregistered parent
     * must be rejected before child storage or address-space state is changed.
     */
    uint64_t irq_flags = process_irq_save();
    if (!child || pid == 0 || child == parent ||
        process_registry_validate(child, 0) != 0 ||
        (parent && (process_registry_validate(parent, 1) != 0 ||
                    !process_is_active(parent))) ||
        process_pid_registered(pid)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (process_init(child, pid, security_level) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    child->parent_pid = parent ? parent->pid : 0;
    child->parent = parent;
    child->state = PROS_PROCESS_READY;
    if (process_register(child) != 0) {
        if (process_release_resources(child) == 0) {
            child->state = PROS_PROCESS_DEAD;
            (void)object_release(&child->object);
        }
        process_irq_restore(irq_flags);
        return -1;
    }

    /*
     * Security-monitor state is keyed by PID. A PID may be reused only
     * after the previous process has been fully reaped, so discard any
     * historical monitor score before the new lifetime becomes observable.
     */
    (void)pros_security_monitor_clear(child->pid);
    process_irq_restore(irq_flags);
    return 0;
}



static uint32_t process_self_handle_references(
    const struct pros_process *process) {
    uint32_t references = 0u;
    for (uint32_t i = 1u; i < PROSENJIT_HANDLE_MAX; ++i)
        if (process->handles.entries[i].object == &process->object)
            ++references;
    return references;
}

/*
 * Compose the thread, handle-table, address-space, object-reference and
 * process-registry gates before spawn rollback performs its first mutation.
 * The caller holds process_irq_save() exclusion across preflight and commit.
 */
static int process_spawn_discard_unregistered(struct pros_process *child,
                                               struct pros_thread *thread,
                                               int thread_initialized) {
    /* Distinct negative codes preserve the exact failed rollback gate. */
    if (!child)
        return -101;
    if (child->state != PROS_PROCESS_NEW)
        return -102;
    if (current_process == child)
        return -103;
    if (process_registry_validate(child, 0) != 0 ||
        process_validate_integrity(child) != 0)
        return -104;
    if (child->object.refcount != process_self_handle_references(child) + 1u)
        return -105;
    if (handle_table_close_all_preflight(&child->handles) != 0)
        return -106;
    if (address_space_destroy_preflight(&child->address_space) != 0)
        return -107;
    if (thread_address_space_disjoint_preflight(&child->address_space) != 0)
        return -108;
    if (thread_initialized && !thread)
        return -109;
    if (thread_initialized && thread->process != child)
        return -110;
    if (thread_spawn_process_rollback_preflight(
            child, thread_initialized ? thread : 0, 0) != 0)
        return -111;

    if (thread_initialized && thread_abort_unpublished(thread) != 0)
        return -112;
    if (handle_table_close_all(&child->handles) != 0)
        return -113;
    if (address_space_destroy(&child->address_space) != 0)
        return -114;
    return object_release(&child->object);
}
static int process_spawn_discard_registered(struct pros_process *child,
                                             struct pros_thread *thread,
                                             int queued) {
    if (!child || !thread || child->state != PROS_PROCESS_READY ||
        current_process == child || thread->process != child ||
        process_registry_validate(child, 1) != 0 ||
        process_has_children(child) ||
        child->object.refcount != process_self_handle_references(child) + 1u ||
        handle_table_close_all_preflight(&child->handles) != 0 ||
        address_space_destroy_preflight(&child->address_space) != 0 ||
        thread_address_space_disjoint_preflight(&child->address_space) != 0 ||
        thread_spawn_process_rollback_preflight(child, thread, queued) != 0)
        return -1;

    if (queued && thread_remove_queued(thread) != 0)
        return -1;
    thread->state = PROS_THREAD_DEAD;
    child->state = PROS_PROCESS_DEAD;
    if (handle_table_close_all(&child->handles) != 0 ||
        address_space_destroy(&child->address_space) != 0 ||
        process_unregister(child) != 0)
        return -1;
    return 0;
}


/*
 * Exact, bounded graph snapshot for transactional spawn rollback rejection.
 * Non-zero entries are stored sparsely: a zero->non-zero or non-zero->zero
 * mutation changes the entry count, while every retained index/value pair is
 * compared. The fixed capacities are test bounds, not runtime process limits;
 * overflow fails the regression closed rather than truncating its snapshot.
 */
#define PROCESS_SPAWN_GRAPH_MAX_PROCESSES 256u
#define PROCESS_SPAWN_GRAPH_MAX_OWNED_PAGES 256u
#define PROCESS_SPAWN_GRAPH_MAX_TABLES 769u
#define PROCESS_SPAWN_GRAPH_MAX_ENTRIES 4096u
#define PROCESS_SPAWN_GRAPH_PAGE_MASK 0x000FFFFFFFFFF000ULL
#define PROCESS_SPAWN_GRAPH_LARGE_PAGE (1ULL << 7)

struct process_spawn_graph_process {
    struct pros_process *process;
    struct pros_process *next;
    struct pros_process *parent;
    uint64_t pid;
    uint64_t parent_pid;
    uint32_t state;
    uint32_t refs;
    uint64_t root;
    struct pros_owned_page *owned_pages;
    uint8_t bytes[sizeof(struct pros_process)];
};

struct process_spawn_graph_identity {
    struct process_identity_record *record;
    struct pros_process *owner;
    struct process_identity_record *next;
    uint8_t bytes[sizeof(struct process_identity_record)];
};

struct process_spawn_graph_owned {
    struct pros_owned_page *node;
    uint64_t virtual_address;
    uint64_t physical_address;
    struct pros_owned_page *next;
    uint8_t physical_allocated;
    uint8_t physical_is_page_table;
};

struct process_spawn_graph_table {
    uint64_t *table;
    uint32_t first_entry;
    uint32_t entry_count;
};

struct process_spawn_graph_entry {
    uint16_t index;
    uint16_t reserved;
    uint32_t reserved2;
    uint64_t value;
};

struct process_spawn_graph_snapshot {
    uint64_t registry_count;
    uint64_t next_pid_value;
    uint64_t heap_used_value;
    struct pros_process *current;
    struct pros_process *target;
    uint8_t target_bytes[sizeof(struct pros_process)];
    struct pros_address_space *space;
    uint64_t *root;
    uint32_t process_count;
    uint32_t identity_count;
    uint32_t owned_count;
    uint32_t table_count;
    uint32_t entry_count;
    struct process_spawn_graph_process processes[
        PROCESS_SPAWN_GRAPH_MAX_PROCESSES];
    struct process_spawn_graph_identity identities[
        PROCESS_SPAWN_GRAPH_MAX_PROCESSES];
    struct process_spawn_graph_owned owned[
        PROCESS_SPAWN_GRAPH_MAX_OWNED_PAGES];
    struct process_spawn_graph_table tables[
        PROCESS_SPAWN_GRAPH_MAX_TABLES];
    struct process_spawn_graph_entry entries[
        PROCESS_SPAWN_GRAPH_MAX_ENTRIES];
};

static struct process_spawn_graph_snapshot process_spawn_graph_before;
static struct process_spawn_graph_snapshot process_spawn_graph_after;

static int process_spawn_graph_add_table(
    struct process_spawn_graph_snapshot *snapshot, uint64_t *table,
    uint32_t level) {
    if (!snapshot || !table || level == 0u ||
        snapshot->table_count >= PROCESS_SPAWN_GRAPH_MAX_TABLES ||
        !physical_page_is_page_table((uint64_t)(uintptr_t)table))
        return -1;

    for (uint32_t i = 0u; i < snapshot->table_count; ++i)
        if (snapshot->tables[i].table == table)
            return -1;

    uint32_t table_index = snapshot->table_count++;
    struct process_spawn_graph_table *record =
        &snapshot->tables[table_index];
    record->table = table;
    record->first_entry = snapshot->entry_count;
    record->entry_count = 0u;

    for (uint32_t index = 0u; index < 512u; ++index) {
        uint64_t value = table[index];
        if (value == 0u)
            continue;
        if (snapshot->entry_count >= PROCESS_SPAWN_GRAPH_MAX_ENTRIES)
            return -1;
        struct process_spawn_graph_entry *entry =
            &snapshot->entries[snapshot->entry_count++];
        entry->index = (uint16_t)index;
        entry->reserved = 0u;
        entry->reserved2 = 0u;
        entry->value = value;
        ++record->entry_count;
    }

    if (level == 1u)
        return 0;

    for (uint32_t index = 0u; index < 512u; ++index) {
        uint64_t value = table[index];
        if (!(value & PROSENJIT_PAGE_PRESENT))
            continue;
        if (value & PROCESS_SPAWN_GRAPH_LARGE_PAGE)
            return -1;
        uint64_t child_physical =
            value & PROCESS_SPAWN_GRAPH_PAGE_MASK;
        if (!physical_page_is_page_table(child_physical) ||
            process_spawn_graph_add_table(
                snapshot, (uint64_t *)(uintptr_t)child_physical,
                level - 1u) != 0)
            return -1;
    }
    return 0;
}

static int process_spawn_graph_capture(
    struct process_spawn_graph_snapshot *snapshot,
    struct pros_process *target) {
    if (!snapshot || !target ||
        process_registry_count > PROCESS_SPAWN_GRAPH_MAX_PROCESSES ||
        process_registry_validate(0, 0) != 0)
        return -1;

    snapshot->registry_count = process_registry_count;
    snapshot->next_pid_value = next_pid;
    snapshot->heap_used_value = heap_used_bytes();
    snapshot->current = current_process;
    snapshot->target = target;
    const uint8_t *target_bytes = (const uint8_t *)target;
    for (uint32_t byte = 0u; byte < sizeof(*target); ++byte)
        snapshot->target_bytes[byte] = target_bytes[byte];
    snapshot->space = &target->address_space;
    snapshot->root = target->address_space.root;
    snapshot->process_count = 0u;
    snapshot->identity_count = 0u;
    snapshot->owned_count = 0u;
    snapshot->table_count = 0u;
    snapshot->entry_count = 0u;

    struct pros_process *process = process_list;
    struct process_identity_record *identity = process_identity_list;
    for (uint64_t i = 0u; i < process_registry_count; ++i) {
        if (!process || !identity ||
            !process_registry_node_supervisor_writable(process) ||
            !process_identity_record_readable(identity) ||
            identity->owner != process)
            return -1;

        struct process_spawn_graph_process *p =
            &snapshot->processes[snapshot->process_count++];
        p->process = process;
        p->next = process->next;
        p->parent = process->parent;
        p->pid = process->pid;
        p->parent_pid = process->parent_pid;
        p->state = process->state;
        p->refs = process->object.refcount;
        p->root = (uint64_t)(uintptr_t)process->address_space.root;
        p->owned_pages = process->address_space.owned_pages;
        const uint8_t *process_bytes = (const uint8_t *)process;
        for (uint32_t byte = 0u; byte < sizeof(*process); ++byte)
            p->bytes[byte] = process_bytes[byte];

        struct process_spawn_graph_identity *id =
            &snapshot->identities[snapshot->identity_count++];
        id->record = identity;
        id->owner = identity->owner;
        id->next = identity->next;
        const uint8_t *identity_bytes = (const uint8_t *)identity;
        for (uint32_t byte = 0u; byte < sizeof(*identity); ++byte)
            id->bytes[byte] = identity_bytes[byte];

        process = process->next;
        identity = identity->next;
    }
    if (process || identity ||
        snapshot->process_count != process_registry_count ||
        snapshot->identity_count != process_registry_count)
        return -1;

    struct pros_owned_page *owned = target->address_space.owned_pages;
    while (owned) {
        if (snapshot->owned_count >= PROCESS_SPAWN_GRAPH_MAX_OWNED_PAGES ||
            !heap_is_live_allocation(owned, sizeof(*owned)))
            return -1;
        for (uint32_t i = 0u; i < snapshot->owned_count; ++i)
            if (snapshot->owned[i].node == owned)
                return -1;
        struct process_spawn_graph_owned *record =
            &snapshot->owned[snapshot->owned_count++];
        record->node = owned;
        record->virtual_address = owned->virtual_address;
        record->physical_address = owned->physical_address;
        record->next = owned->next;
        record->physical_allocated =
            physical_page_is_allocated(owned->physical_address) ? 1u : 0u;
        record->physical_is_page_table =
            physical_page_is_page_table(owned->physical_address) ? 1u : 0u;
        owned = owned->next;
    }

    if (!target->address_space.root ||
        !physical_page_is_page_table(
            (uint64_t)(uintptr_t)target->address_space.root))
        return -1;

    /* Preserve every root slot, including shared kernel mappings. */
    if (process_spawn_graph_add_table(
            snapshot, target->address_space.root, 1u) != 0)
        return -1;

    /* User mappings begin at PML4[1]; kernel-shared branches are not walked. */
    for (uint32_t index = 1u; index < 256u; ++index) {
        uint64_t value = target->address_space.root[index];
        if (!(value & PROSENJIT_PAGE_PRESENT))
            continue;
        if ((value & PROCESS_SPAWN_GRAPH_LARGE_PAGE) ||
            !physical_page_is_page_table(
                value & PROCESS_SPAWN_GRAPH_PAGE_MASK) ||
            process_spawn_graph_add_table(
                snapshot,
                (uint64_t *)(uintptr_t)(
                    value & PROCESS_SPAWN_GRAPH_PAGE_MASK),
                3u) != 0)
            return -1;
    }
    return 0;
}

static int process_spawn_graph_matches(
    const struct process_spawn_graph_snapshot *before,
    struct pros_process *target) {
    if (!before ||
        process_spawn_graph_capture(&process_spawn_graph_after, target) != 0)
        return 0;
    const struct process_spawn_graph_snapshot *after =
        &process_spawn_graph_after;
    if (before->registry_count != after->registry_count ||
        before->next_pid_value != after->next_pid_value ||
        before->heap_used_value != after->heap_used_value ||
        before->current != after->current ||
        before->target != after->target ||
        before->space != after->space || before->root != after->root ||
        before->process_count != after->process_count ||
        before->identity_count != after->identity_count ||
        before->owned_count != after->owned_count ||
        before->table_count != after->table_count ||
        before->entry_count != after->entry_count)
        return 0;

    for (uint32_t byte = 0u;
         byte < sizeof(struct pros_process); ++byte)
        if (before->target_bytes[byte] != after->target_bytes[byte])
            return 0;
    for (uint32_t i = 0u; i < before->process_count; ++i) {
        const struct process_spawn_graph_process *a = &before->processes[i];
        const struct process_spawn_graph_process *b = &after->processes[i];
        if (a->process != b->process || a->next != b->next ||
            a->parent != b->parent || a->pid != b->pid ||
            a->parent_pid != b->parent_pid || a->state != b->state ||
            a->refs != b->refs || a->root != b->root ||
            a->owned_pages != b->owned_pages)
            return 0;
        for (uint32_t byte = 0u;
             byte < sizeof(struct pros_process); ++byte)
            if (a->bytes[byte] != b->bytes[byte])
                return 0;
    }
    for (uint32_t i = 0u; i < before->identity_count; ++i) {
        const struct process_spawn_graph_identity *a = &before->identities[i];
        const struct process_spawn_graph_identity *b = &after->identities[i];
        if (a->record != b->record || a->owner != b->owner ||
            a->next != b->next)
            return 0;
        for (uint32_t byte = 0u;
             byte < sizeof(struct process_identity_record); ++byte)
            if (a->bytes[byte] != b->bytes[byte])
                return 0;
    }
    for (uint32_t i = 0u; i < before->owned_count; ++i) {
        const struct process_spawn_graph_owned *a = &before->owned[i];
        const struct process_spawn_graph_owned *b = &after->owned[i];
        if (a->node != b->node ||
            a->virtual_address != b->virtual_address ||
            a->physical_address != b->physical_address ||
            a->next != b->next ||
            a->physical_allocated != b->physical_allocated ||
            a->physical_is_page_table != b->physical_is_page_table)
            return 0;
    }
    for (uint32_t i = 0u; i < before->table_count; ++i) {
        const struct process_spawn_graph_table *a = &before->tables[i];
        const struct process_spawn_graph_table *b = &after->tables[i];
        if (a->table != b->table ||
            a->first_entry != b->first_entry ||
            a->entry_count != b->entry_count)
            return 0;
    }
    for (uint32_t i = 0u; i < before->entry_count; ++i) {
        const struct process_spawn_graph_entry *a = &before->entries[i];
        const struct process_spawn_graph_entry *b = &after->entries[i];
        if (a->index != b->index || a->value != b->value)
            return 0;
    }
    return 1;
}

/*
 * Reuse the exact process/thread graph recorder for wait/reap rejection tests.
 * Capture the healthy zombie before injecting corruption; after restoring the
 * injected field, compare the complete graph to prove rejection was
 * non-destructive rather than relying only on selected scalar counters.
 */
static int process_lifecycle_graph_snapshot_begin(
    struct pros_process *target) {
    uint64_t irq_flags = process_irq_save();
    int rc = process_spawn_graph_capture(&process_spawn_graph_before, target);
    if (rc == 0)
        rc = thread_spawn_rollback_snapshot_begin();
    process_irq_restore(irq_flags);
    return rc;
}

static int process_lifecycle_graph_snapshot_matches(
    struct pros_process *target) {
    uint64_t irq_flags = process_irq_save();
    int matches = process_spawn_graph_matches(
        &process_spawn_graph_before, target) &&
        thread_spawn_rollback_snapshot_matches();
    process_irq_restore(irq_flags);
    return matches;
}

static int process_spawn_internal(struct pros_process *parent,
                                  struct pros_process *child,
                                  struct pros_thread *thread,
                                  uint64_t pid, uint64_t tid,
                                  uint32_t security_level,
                                  const uint8_t *image, uint64_t image_size,
                                  const char *const *argv, uint32_t argc,
                                  const char *const *envp, uint32_t envc,
                                  uint32_t fail_stage) {
    uint64_t irq_flags = process_irq_save();
    int thread_initialized = 0;
    int queued = 0;
    int failure_code = 0;
    int loader_rc = PROS_ELF_OK;
    struct pros_elf_load_result loaded;
    if (fail_stage >= 6u)
        process_spawn_diag_record(PROS_PROCESS_DIAG_FAILPOINT, 0u, 0, pid);

    /*
     * Keep admission checks individually diagnosable. The staged rollback
     * regression reuses static child/thread storage across failpoints; a
     * single aggregate -1 concealed which lifecycle invariant rejected it.
     */
    int admission_error = 0;
    if (!child || !thread || child == parent || pid == 0 || tid == 0)
        admission_error = 1;
    else if (!image || image_size == 0)
        admission_error = 2;
    else if (process_registry_validate(child, 0) != 0)
        admission_error = 3;
    else if (security_level != PROS_SECURITY_LIMITED &&
             security_level != PROS_SECURITY_SUPER)
        admission_error = 4;
    else if (parent && process_registry_validate(parent, 1) != 0)
        admission_error = 5;
    else if (parent && !process_is_active(parent))
        admission_error = 6;
    else if (parent && parent->quarantined)
        admission_error = 7;
    else if (parent && parent->state == PROS_PROCESS_BLOCKED)
        admission_error = 8;
    else if (parent && parent->security_level < security_level)
        admission_error = 9;
    else if (process_lookup(pid) != 0)
        admission_error = 10;
    if (admission_error) {
        if (fail_stage >= 6u)
            process_spawn_diag_record(PROS_PROCESS_DIAG_FAILPOINT, 1u,
                                      admission_error, pid);
        process_irq_restore(irq_flags);
        /*
         * Failpoint-6 probe: distinguish an unexpected zero stage argument
         * from ordinary admission rejection. This PID is reserved exclusively
         * by process_spawn_rollback_selftest().
         */
        if (fail_stage == 0u) {
            if (pid == 0xC106u)
                return -6800 - admission_error;
            return -6900 - admission_error;
        }
        return -6000 - (int)(fail_stage * 100u) - admission_error;
    }
    if (process_init(child, pid, security_level) != 0) {
        if (fail_stage >= 6u)
            process_spawn_diag_record(PROS_PROCESS_DIAG_FAILPOINT, 2u,
                                      -6200, pid);
        process_irq_restore(irq_flags);
        return fail_stage == 6u ? -6200 : -2;
    }
    child->parent = parent;
    child->parent_pid = parent ? parent->pid : 0;
    if (fail_stage == 6u)
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_CHECK, 1u, 0,
                                  pid);

    if (fail_stage == 1u)
        goto rollback_unregistered;
    loader_rc = pros_elf_load_with_args(child, image, image_size,
                                         argv, argc, envp, envc, &loaded);
    if (loader_rc != PROS_ELF_OK) {
        /* Preserve both the loader stage and exact ELF error for boot diagnostics. */
        failure_code = -1000 - (pros_elf_last_error_stage() * 100) + loader_rc;
        goto rollback_unregistered;
    }
    if (fail_stage == 2u)
        goto rollback_unregistered;

    if (thread_init_user(thread, child, tid, loaded.entry,
                         loaded.stack_top) != 0) {
        if (fail_stage >= 6u)
            process_spawn_diag_record(PROS_PROCESS_DIAG_FAILPOINT, 3u,
                                      -2001, pid);
        failure_code = -2001;
        goto rollback_unregistered;
    }
    thread_initialized = 1;
    if (fail_stage == 6u)
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_CHECK, 2u, 0,
                                  pid);
    /*
     * Test-only fault injection: make aggregate rollback preflight reject
     * before its first mutation. Each injected invariant is restored by the
     * selftest before it retries the same cleanup transaction.
     */
    if (fail_stage == 6u) {
        thread->wait_channel = (void *)(uintptr_t)1u;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            thread->wait_channel = 0;
            failure_code = -6606;
            goto rollback_unregistered;
        }
        goto rollback_unregistered;
    }
    if (fail_stage == 8u) {
        /* An empty slot with reserved metadata must reject close-all preflight. */
        child->handles.entries[1].reserved = 1u;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            child->handles.entries[1].reserved = 0u;
            failure_code = -6608;
            goto rollback_unregistered;
        }
        goto rollback_unregistered;
    }
    if (fail_stage == 9u) {
        /* A mismatched owned-page record must reject address-space preflight. */
        struct pros_owned_page *owned = child->address_space.owned_pages;
        if (!owned) {
            failure_code = -9001;
            goto rollback_unregistered;
        }
        owned->physical_address ^= PROSENJIT_PAGE_SIZE;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            owned->physical_address ^= PROSENJIT_PAGE_SIZE;
            failure_code = -6609;
            goto rollback_unregistered;
        }
        goto rollback_unregistered;
    }
    if (fail_stage == 3u)
        goto rollback_unregistered;

    /* Keep the unpublished child in NEW state until registry publication
     * succeeds. The unregistered rollback preflight requires NEW; publishing
     * READY before process_register() would make an ordinary identity-record
     * allocation failure impossible to clean up transactionally. */
    if (process_register(child) != 0) {
        failure_code = -3001;
        goto rollback_unregistered;
    }
    child->state = PROS_PROCESS_READY;
    if (fail_stage == 4u)
        goto rollback_registered;

    if (thread_enqueue(thread) != 0)
        goto rollback_registered;
    queued = 1;
    /*
     * Test-only fault injection: corrupt a preflight-only invariant after
     * registration and enqueue. The registered rollback must reject without
     * unlinking the run queue or destroying any child resource.
     */
    if (fail_stage == 7u) {
        thread->wait_channel = (void *)(uintptr_t)1u;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            thread->wait_channel = 0;
            failure_code = -6707;
            goto rollback_registered;
        }
        goto rollback_registered;
    }
    if (fail_stage == 10u) {
        /* An empty slot with reserved metadata must reject close-all preflight. */
        child->handles.entries[1].reserved = 1u;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            child->handles.entries[1].reserved = 0u;
            failure_code = -6710;
            goto rollback_registered;
        }
        goto rollback_registered;
    }
    if (fail_stage == 11u) {
        /* A mismatched owned-page record must reject address-space preflight. */
        struct pros_owned_page *owned = child->address_space.owned_pages;
        if (!owned) {
            failure_code = -11001;
            goto rollback_registered;
        }
        owned->physical_address ^= PROSENJIT_PAGE_SIZE;
        if (process_spawn_graph_capture(&process_spawn_graph_before,
                                        child) != 0 ||
            thread_spawn_rollback_snapshot_begin() != 0) {
            owned->physical_address ^= PROSENJIT_PAGE_SIZE;
            failure_code = -6711;
            goto rollback_registered;
        }
        goto rollback_registered;
    }
    if (fail_stage == 5u)
        goto rollback_registered;

    process_irq_restore(irq_flags);
    return 0;

rollback_registered:
    if (process_spawn_discard_registered(child, thread, queued) != 0) {
        if (fail_stage >= 7u && fail_stage <= 11u &&
            failure_code != -6707 && failure_code != -6710 &&
            failure_code != -6711 &&
            (!process_spawn_graph_matches(&process_spawn_graph_before, child) ||
             !thread_spawn_rollback_snapshot_matches())) {
            process_irq_restore(irq_flags);
            return -6712;
        }
        process_irq_restore(irq_flags);
        return fail_stage == 6u ? -6300 : -5;
    }
    process_irq_restore(irq_flags);
    return fail_stage == 6u ? -6400 :
           (fail_stage ? -100 - (int)fail_stage : -4);

rollback_unregistered:
    if (fail_stage == 6u)
        process_spawn_diag_record(PROS_PROCESS_DIAG_PREFLIGHT_BEGIN, 1u, 0,
                                  pid);
    int rollback_discard_rc = process_spawn_discard_unregistered(
        child, thread, thread_initialized);
    if (fail_stage == 6u)
        process_spawn_diag_record(PROS_PROCESS_DIAG_PREFLIGHT_RESULT, 1u,
                                  rollback_discard_rc, pid);
    if (rollback_discard_rc != 0 &&
        (fail_stage == 6u || fail_stage == 8u || fail_stage == 9u) &&
        (!process_spawn_graph_matches(&process_spawn_graph_before, child) ||
         !thread_spawn_rollback_snapshot_matches())) {
        process_irq_restore(irq_flags);
        return -6612;
    }
    if (rollback_discard_rc != 0) {
        process_irq_restore(irq_flags);
        /*
         * Failpoint 6 deliberately injects a thread wait-channel invariant
         * violation. The -111 gate is the expected non-destructive rejection:
         * preserve the complete NEW child/thread state so the selftest can
         * clear the injected field and retry the same cleanup transaction.
         * Any other rollback error remains a hard failure and is not masked.
         */
        if (fail_stage == 6u && rollback_discard_rc == -111)
            return -6;
        return fail_stage == 6u ? -6301 : -6;
    }
    process_irq_restore(irq_flags);
    /* Never let a requested failpoint hide an earlier setup failure. */
    if (fail_stage == 6u)
        return -6401;
    return failure_code ? failure_code :
           (fail_stage ? -100 - (int)fail_stage : -7);
}

int process_spawn(struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc) {
    return process_spawn_internal(parent, child, thread, pid, tid,
                                  security_level, image, image_size,
                                  argv, argc, envp, envc, 0u);
}

int process_spawn_rollback_selftest(struct pros_process *parent,
                                    const uint8_t *image, uint64_t image_size,
                                    const char *const *argv, uint32_t argc,
                                    const char *const *envp, uint32_t envc) {
    static struct pros_process child;
    static struct pros_process rollback_descendant;
    static struct pros_thread thread;
    static struct pros_thread rollback_peer_thread;
    static struct pros_handle_entry rollback_handle_snapshot[PROSENJIT_HANDLE_MAX];

    process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_BEGIN, 0u, 0, 0);
    if (!parent) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 1u,
                                  -7101, 0);
        return -7101;
    }
    if (!image) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 2u,
                                  -7102, 0);
        return -7102;
    }
    if (image_size == 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 3u,
                                  -7103, 0);
        return -7103;
    }

    /*
     * The direct spawn entry point must reject an already-registered process
     * destination before process_init() can overwrite its live resources.
     * Use a distinct registered child (not child == parent) to exercise the
     * registry-membership guard, then prove it remains normally reapable.
     */
    static struct pros_process registered_probe;
    static struct pros_thread registered_probe_thread;
    const uint64_t registered_probe_pid = 0xC0F0u;
    int probe_create_rc = process_create(parent, &registered_probe,
                                          registered_probe_pid,
                                          PROS_SECURITY_LIMITED);
    process_spawn_diag_record(PROS_PROCESS_DIAG_PROBE_CREATE, 0u,
                              probe_create_rc, registered_probe_pid);
    if (probe_create_rc != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 4u,
                                  -7, registered_probe_pid);
        return -7;
    }
    uint64_t registered_probe_root =
        (uint64_t)(uintptr_t)registered_probe.address_space.root;
    uint32_t registered_probe_refs = registered_probe.object.refcount;
    int spawn_reuse_rc = process_spawn_internal(
        parent, &registered_probe, &registered_probe_thread,
        registered_probe_pid + 1u, registered_probe_pid + 1u,
        PROS_SECURITY_LIMITED, image, image_size, argv, argc, envp, envc, 1u);
    process_spawn_diag_record(PROS_PROCESS_DIAG_PROBE_REUSE, 0u,
                              spawn_reuse_rc, registered_probe_pid + 1u);
    if (spawn_reuse_rc == 0 ||
        registered_probe.pid != registered_probe_pid ||
        registered_probe.state != PROS_PROCESS_READY ||
        registered_probe.address_space.root !=
            (void *)(uintptr_t)registered_probe_root ||
        registered_probe.object.refcount != registered_probe_refs ||
        registered_probe.parent != parent ||
        registered_probe.parent_pid != parent->pid ||
        process_lookup(registered_probe_pid) != &registered_probe) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 5u,
                                  -8, registered_probe_pid);
        return -8;
    }
    int32_t registered_probe_exit = 0;
    if (process_exit(&registered_probe, 0) != 0 ||
        process_wait(parent, registered_probe_pid,
                     &registered_probe_exit) != 0 ||
        registered_probe_exit != 0 ||
        process_lookup(registered_probe_pid) != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_PROBE_REAP, 0u,
                                  -9, registered_probe_pid);
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 6u,
                                  -9, registered_probe_pid);
        return -9;
    }
    process_spawn_diag_record(PROS_PROCESS_DIAG_PROBE_REAP, 1u, 0,
                              registered_probe_pid);

    for (uint32_t stage = 1u; stage <= 5u; ++stage) {
        uint64_t pid = 0xC100u + stage;
        uint64_t free_pages_before = physical_memory_free_pages();
        uint64_t slots_before = 0u;
        uint64_t quarantine_before = 0u;
        uint64_t runnable_before = thread_runnable_count();
        uint64_t registry_before = process_registry_count;
        if (thread_stack_allocator_snapshot(&slots_before,
                                            &quarantine_before) != 0)
            return -2050 - (int)stage;
        int rc = process_spawn_internal(parent, &child, &thread, pid, pid,
                                        PROS_SECURITY_LIMITED, image,
                                        image_size, argv, argc, envp, envc,
                                        stage);
        process_spawn_diag_record(PROS_PROCESS_DIAG_FAILPOINT, stage, rc, pid);
        if (rc != -100 - (int)stage) {
            int result = -2000 - (int)(stage * 100u) - rc;
            process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN,
                                      10u + stage, result, pid);
            return result;
        }
        if (process_lookup(pid) != 0)
            return -2100 - (int)stage;
        if (child.address_space.root != 0)
            return -2200 - (int)stage;
        if (child.object.refcount != 0)
            return -2300 - (int)stage;
        if (child.next != 0)
            return -2400 - (int)stage;
        if (thread.kernel_stack_base != 0)
            return -2500 - (int)stage;
        if (thread.process != 0)
            return -2600 - (int)stage;
        if (thread.registry_next != 0)
            return -2700 - (int)stage;
        if (thread.next != 0 || thread.prev != 0)
            return -2800 - (int)stage;
        uint64_t slots_after = 0u;
        uint64_t quarantine_after = 0u;
        if (thread_stack_allocator_snapshot(&slots_after,
                                            &quarantine_after) != 0 ||
            slots_after != slots_before ||
            quarantine_after != quarantine_before ||
            physical_memory_free_pages() != free_pages_before ||
            thread_runnable_count() != runnable_before ||
            process_registry_count != registry_before)
            return -2850 - (int)stage;
    }

    /*
     * Force the aggregate rollback preflight to reject on a live unpublished
     * thread. Rejection must leave the process, address space, registry node,
     * stack ownership and thread state intact. Restore the injected field and
     * retry the exact cleanup path to prove the transaction remains recoverable.
     */
    const uint64_t preflight_pid = 0xC106u;
    process_spawn_diag_record(PROS_PROCESS_DIAG_PREFLIGHT_BEGIN, 0u, 0,
                              preflight_pid);
    int rejected = process_spawn_internal(parent, &child, &thread,
                                          preflight_pid, preflight_pid,
                                          PROS_SECURITY_LIMITED, image,
                                          image_size, argv, argc, envp, envc,
                                          6u);
    process_spawn_diag_record(PROS_PROCESS_DIAG_PREFLIGHT_RESULT, 0u,
                              rejected, preflight_pid);
    if (rejected != -6) {
        int result = ((rejected <= -6200 && rejected >= -6610) ||
                      (rejected <= -6800 && rejected >= -6810) ||
                      (rejected <= -6900 && rejected >= -6910)) ? rejected :
                     -300 - rejected;
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 20u,
                                  result, preflight_pid);
        return result;
    }
    if (process_lookup(preflight_pid) != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 21u,
                                  -32, preflight_pid);
        return -32;
    }
    if (child.state != PROS_PROCESS_NEW)
        return -33;
    if (child.address_space.root == 0)
        return -34;
    if (child.object.refcount == 0)
        return -35;
    if (thread.process != &child)
        return -36;
    if (thread.state != PROS_THREAD_NEW)
        return -37;
    if (thread.wait_channel != (void *)(uintptr_t)1u)
        return -38;
    if (thread.kernel_stack_base == 0)
        return -39;
    if (thread.kernel_stack_size == 0)
        return -40;

    /* Clear the prior local wait-channel injection: the peer below must be
     * the sole reason the aggregate ownership preflight rejects. */
    thread.wait_channel = 0;
    if (thread_init(&rollback_peer_thread, &child, 0xC1061u,
                    (uint64_t)(uintptr_t)process_spawn_rollback_selftest) != 0)
        return -41;
    if (process_lifecycle_graph_snapshot_begin(&child) != 0)
        return -420;
    void *unregistered_root_before_peer = child.address_space.root;
    void *unregistered_stack_before_peer = thread.kernel_stack_base;
    uint32_t unregistered_refs_before_peer = child.object.refcount;
    uint64_t unregistered_free_pages_before_peer = physical_memory_free_pages();
    uint64_t unregistered_runnable_before_peer = thread_runnable_count();
    uint64_t unregistered_registry_before_peer = process_registry_count;
    uint64_t unregistered_slots_before_peer = 0u;
    uint64_t unregistered_quarantine_before_peer = 0u;
    if (thread_stack_allocator_snapshot(&unregistered_slots_before_peer,
                                        &unregistered_quarantine_before_peer) != 0)
        return -42;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        rollback_handle_snapshot[i] = child.handles.entries[i];
    uint64_t unregistered_irq_flags = process_irq_save();
    int unregistered_rollback_rc =
        process_spawn_discard_unregistered(&child, &thread, 1);
    process_irq_restore(unregistered_irq_flags);
    uint64_t unregistered_slots_after_peer = 0u;
    uint64_t unregistered_quarantine_after_peer = 0u;
    int unregistered_stack_snapshot_ok =
        thread_stack_allocator_snapshot(&unregistered_slots_after_peer,
                                        &unregistered_quarantine_after_peer) == 0 &&
        unregistered_slots_after_peer == unregistered_slots_before_peer &&
        unregistered_quarantine_after_peer == unregistered_quarantine_before_peer;
    int unregistered_handles_unchanged = 1;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *before = &rollback_handle_snapshot[i];
        const struct pros_handle_entry *after = &child.handles.entries[i];
        if (before->object != after->object ||
            before->generation != after->generation ||
            before->rights != after->rights ||
            before->reserved != after->reserved)
            unregistered_handles_unchanged = 0;
    }
    int unregistered_graph_unchanged =
        process_lifecycle_graph_snapshot_matches(&child);
    if (unregistered_rollback_rc == 0 ||
        child.address_space.root != unregistered_root_before_peer ||
        child.object.refcount != unregistered_refs_before_peer ||
        thread.kernel_stack_base != unregistered_stack_before_peer ||
        child.state != PROS_PROCESS_NEW ||
        thread.state != PROS_THREAD_NEW ||
        process_lookup(preflight_pid) != 0 ||
        physical_memory_free_pages() != unregistered_free_pages_before_peer ||
        thread_runnable_count() != unregistered_runnable_before_peer ||
        process_registry_count != unregistered_registry_before_peer ||
        !unregistered_stack_snapshot_ok ||
        !unregistered_handles_unchanged ||
        !unregistered_graph_unchanged ||
        thread_abort_unpublished(&rollback_peer_thread) != 0 ||
        thread_spawn_process_rollback_preflight(&child, &thread, 0) != 0)
        return -42;

    /*
     * The injected sentinel has served its purpose: the preflight rejection
     * preserved it, and the peer-thread rejection was tested with it cleared.
     * Clear it permanently before retrying the cleanup transaction.
     */
    thread.wait_channel = 0;
    if (process_spawn_discard_unregistered(&child, &thread, 1) != 0 ||
        child.address_space.root != 0 || child.object.refcount != 0 ||
        thread.kernel_stack_base != 0 || thread.process != 0 ||
        thread.registry_next != 0 || thread.wait_channel != 0)
        return -4;

    /*
     * Exercise handle-table close-all rejection independently of thread
     * rollback validation. The corrupt empty-slot metadata must be preserved
     * by the rejected preflight, then the same child must cleanly retry.
     */
    const uint64_t handle_preflight_pid = 0xC109u;
    int handle_rejected = process_spawn_internal(
        parent, &child, &thread, handle_preflight_pid, handle_preflight_pid,
        PROS_SECURITY_LIMITED, image, image_size, argv, argc, envp, envc, 8u);
    if (handle_rejected != -6 ||
        process_lookup(handle_preflight_pid) != 0 ||
        child.state != PROS_PROCESS_NEW || !child.address_space.root ||
        child.object.refcount == 0u || thread.state != PROS_THREAD_NEW ||
        !thread.kernel_stack_base ||
        child.handles.entries[1].reserved != 1u)
        return -45;
    child.handles.entries[1].reserved = 0u;
    if (process_spawn_discard_unregistered(&child, &thread, 1) != 0 ||
        child.address_space.root || child.object.refcount ||
        thread.kernel_stack_base || thread.process || thread.registry_next)
        return -46;

    /*
     * Exercise address-space ownership rejection independently of handle
     * metadata and thread rollback. Restore the exact mapped PA before retry.
     */
    const uint64_t address_preflight_pid = 0xC10Au;
    int address_rejected = process_spawn_internal(
        parent, &child, &thread, address_preflight_pid, address_preflight_pid,
        PROS_SECURITY_LIMITED, image, image_size, argv, argc, envp, envc, 9u);
    struct pros_owned_page *corrupt_owned = child.address_space.owned_pages;
    if (address_rejected != -6 ||
        process_lookup(address_preflight_pid) != 0 ||
        child.state != PROS_PROCESS_NEW || !child.address_space.root ||
        child.object.refcount == 0u || thread.state != PROS_THREAD_NEW ||
        !thread.kernel_stack_base || !corrupt_owned)
        return -47;
    uint64_t mapped_owned_physical = 0u;
    if (address_space_translate_user(&child.address_space,
                                     corrupt_owned->virtual_address,
                                     &mapped_owned_physical, 0) != 0 ||
        !mapped_owned_physical ||
        mapped_owned_physical == corrupt_owned->physical_address)
        return -48;
    corrupt_owned->physical_address = mapped_owned_physical;
    if (process_spawn_discard_unregistered(&child, &thread, 1) != 0 ||
        child.address_space.root || child.object.refcount ||
        thread.kernel_stack_base || thread.process || thread.registry_next)
        return -49;

    /*
     * Repeat the aggregate-preflight rejection after the child is registered
     * and queued. Rejection must preserve process lookup, run-queue integrity,
     * address space, handle/object lifetime and the complete thread stack.
     */
    const uint64_t registered_pid = 0xC107u;
    int registered_rejected =
        process_spawn_internal(parent, &child, &thread, registered_pid,
                               registered_pid, PROS_SECURITY_LIMITED, image,
                               image_size, argv, argc, envp, envc, 7u);
    if (registered_rejected != -5 ||
        process_lookup(registered_pid) != &child ||
        child.state != PROS_PROCESS_READY || child.address_space.root == 0 ||
        child.object.refcount == 0 || thread.process != &child ||
        thread.state != PROS_THREAD_READY ||
        thread.wait_channel != (void *)(uintptr_t)1u ||
        thread.kernel_stack_base == 0 || thread.kernel_stack_size == 0 ||
        thread_spawn_rollback_preflight(&thread, 1) == 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 30u,
                                  -5, registered_pid);
        return -5;
    }

    thread.wait_channel = 0;

    /*
     * Inject a second registry-owned thread on the registered/queued path.
     * The complete rollback must reject before queue removal or resource
     * destruction; aborting the peer restores the valid fixture.
     */
    if (thread_init(&rollback_peer_thread, &child, 0xC1071u,
                    (uint64_t)(uintptr_t)process_spawn_rollback_selftest) != 0)
        return -43;
    if (process_lifecycle_graph_snapshot_begin(&child) != 0)
        return -430;
    void *registered_root_before_peer = child.address_space.root;
    void *registered_stack_before_peer = thread.kernel_stack_base;
    uint32_t registered_refs_before_peer = child.object.refcount;
    uint64_t registered_free_pages_before_peer = physical_memory_free_pages();
    uint64_t registered_runnable_before_peer = thread_runnable_count();
    uint64_t registered_registry_before_peer = process_registry_count;
    uint64_t registered_slots_before_peer = 0u;
    uint64_t registered_quarantine_before_peer = 0u;
    if (thread_stack_allocator_snapshot(&registered_slots_before_peer,
                                        &registered_quarantine_before_peer) != 0)
        return -43;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i)
        rollback_handle_snapshot[i] = child.handles.entries[i];
    uint64_t registered_irq_flags = process_irq_save();
    int registered_rollback_rc =
        process_spawn_discard_registered(&child, &thread, 1);
    process_irq_restore(registered_irq_flags);
    uint64_t registered_slots_after_peer = 0u;
    uint64_t registered_quarantine_after_peer = 0u;
    int registered_stack_snapshot_ok =
        thread_stack_allocator_snapshot(&registered_slots_after_peer,
                                        &registered_quarantine_after_peer) == 0 &&
        registered_slots_after_peer == registered_slots_before_peer &&
        registered_quarantine_after_peer == registered_quarantine_before_peer;
    int registered_handles_unchanged = 1;
    for (uint32_t i = 0u; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *before = &rollback_handle_snapshot[i];
        const struct pros_handle_entry *after = &child.handles.entries[i];
        if (before->object != after->object ||
            before->generation != after->generation ||
            before->rights != after->rights ||
            before->reserved != after->reserved)
            registered_handles_unchanged = 0;
    }
    int registered_graph_unchanged =
        process_lifecycle_graph_snapshot_matches(&child);
    if (registered_rollback_rc == 0 ||
        child.address_space.root != registered_root_before_peer ||
        child.object.refcount != registered_refs_before_peer ||
        child.state != PROS_PROCESS_READY ||
        thread.state != PROS_THREAD_READY ||
        thread.kernel_stack_base != registered_stack_before_peer ||
        process_lookup(registered_pid) != &child ||
        physical_memory_free_pages() != registered_free_pages_before_peer ||
        thread_runnable_count() != registered_runnable_before_peer ||
        process_registry_count != registered_registry_before_peer ||
        !registered_stack_snapshot_ok ||
        !registered_handles_unchanged ||
        !registered_graph_unchanged ||
        thread_abort_unpublished(&rollback_peer_thread) != 0 ||
        thread_spawn_process_rollback_preflight(&child, &thread, 1) != 0)
        return -44;

    /*
     * A registered spawn rollback must include the final unregister
     * no-children invariant in its aggregate preflight. Give the new process
     * a real registered descendant, then prove rollback rejects without
     * changing the queued thread, handles, mappings, object or process links.
     */
    static const uint64_t rollback_descendant_pid = 0xC108u;
    if (process_create(&child, &rollback_descendant,
                       rollback_descendant_pid,
                       PROS_SECURITY_LIMITED) != 0)
        return -6108;

    if (process_lifecycle_graph_snapshot_begin(&child) != 0)
        return -61080;
    void *saved_child_root = child.address_space.root;
    uint32_t saved_child_refs = child.object.refcount;
    void *saved_thread_stack = thread.kernel_stack_base;
    int descendant_reap_rejected =
        process_spawn_discard_registered(&child, &thread, 1);
    if (descendant_reap_rejected == 0 ||
        process_lookup(registered_pid) != &child ||
        process_lookup(rollback_descendant_pid) != &rollback_descendant ||
        rollback_descendant.parent != &child ||
        child.state != PROS_PROCESS_READY ||
        child.address_space.root != saved_child_root ||
        child.object.refcount != saved_child_refs ||
        thread.state != PROS_THREAD_READY ||
        thread.kernel_stack_base != saved_thread_stack ||
        !process_lifecycle_graph_snapshot_matches(&child) ||
        thread_spawn_rollback_preflight(&thread, 1) != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 32u,
                                  -6108, registered_pid);
        return -6108;
    }

    int32_t descendant_exit = 0;
    if (process_exit(&rollback_descendant, 0) != 0 ||
        process_wait(&child, rollback_descendant_pid, &descendant_exit) != 0 ||
        descendant_exit != 0 ||
        process_lookup(rollback_descendant_pid) != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 33u,
                                  -6109, rollback_descendant_pid);
        return -6109;
    }

    if (thread_spawn_rollback_preflight(&thread, 1) != 0 ||
        process_spawn_discard_registered(&child, &thread, 1) != 0 ||
        process_lookup(registered_pid) != 0 ||
        child.address_space.root != 0 || child.object.refcount != 0 ||
        child.next != 0 || thread.kernel_stack_base != 0 ||
        thread.process != 0 || thread.registry_next != 0 ||
        thread.next != 0 || thread.prev != 0 ||
        thread.wait_channel != 0) {
        process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 31u,
                                  -6, registered_pid);
        return -6;
    }
    /*
     * Exercise registered rollback's handle-table preflight independently
     * from thread/queue validation. The rejected transaction must preserve
     * registration and queue membership; restoring the slot permits retry.
     */
    const uint64_t registered_handle_pid = 0xC10Bu;
    int registered_handle_rejected = process_spawn_internal(
        parent, &child, &thread, registered_handle_pid, registered_handle_pid,
        PROS_SECURITY_LIMITED, image, image_size, argv, argc, envp, envc, 10u);
    if (registered_handle_rejected != -5 ||
        process_lookup(registered_handle_pid) != &child ||
        child.state != PROS_PROCESS_READY || !child.address_space.root ||
        child.object.refcount == 0u || thread.state != PROS_THREAD_READY ||
        !thread.kernel_stack_base || child.handles.entries[1].reserved != 1u)
        return -50;
    child.handles.entries[1].reserved = 0u;
    if (process_spawn_discard_registered(&child, &thread, 1) != 0 ||
        process_lookup(registered_handle_pid) != 0 ||
        child.address_space.root || child.object.refcount ||
        thread.kernel_stack_base || thread.process || thread.registry_next ||
        thread.next || thread.prev)
        return -51;

    /*
     * Exercise registered rollback's address-space ownership gate. Resolve
     * the authoritative child mapping only after rejection, restore the exact
     * PA, then retry the same registered teardown.
     */
    const uint64_t registered_address_pid = 0xC10Cu;
    int registered_address_rejected = process_spawn_internal(
        parent, &child, &thread, registered_address_pid,
        registered_address_pid, PROS_SECURITY_LIMITED, image, image_size,
        argv, argc, envp, envc, 11u);
    struct pros_owned_page *registered_corrupt_owned =
        child.address_space.owned_pages;
    if (registered_address_rejected != -5 ||
        process_lookup(registered_address_pid) != &child ||
        child.state != PROS_PROCESS_READY || !child.address_space.root ||
        child.object.refcount == 0u || thread.state != PROS_THREAD_READY ||
        !thread.kernel_stack_base || !registered_corrupt_owned)
        return -52;
    uint64_t registered_mapped_physical = 0u;
    if (address_space_translate_user(&child.address_space,
                                     registered_corrupt_owned->virtual_address,
                                     &registered_mapped_physical, 0) != 0 ||
        !registered_mapped_physical ||
        registered_mapped_physical ==
            registered_corrupt_owned->physical_address)
        return -53;
    registered_corrupt_owned->physical_address = registered_mapped_physical;
    if (process_spawn_discard_registered(&child, &thread, 1) != 0 ||
        process_lookup(registered_address_pid) != 0 ||
        child.address_space.root || child.object.refcount ||
        thread.kernel_stack_base || thread.process || thread.registry_next ||
        thread.next || thread.prev)
        return -54;


    process_spawn_diag_record(PROS_PROCESS_DIAG_SELFTEST_RETURN, 0u, 0, 0);
    return 0;
}

int process_exit(struct pros_process *process, int32_t exit_code) {
    uint64_t irq_flags = process_irq_save();
    /*
     * Only a published process may enter the terminal lifecycle. A merely
     * initialized caller-owned object can be live/refcounted without owning a
     * registry identity; transitioning it to ZOMBIE would create an orphan
     * that no parent can wait for or unregister through the normal path.
     */
    if (!process || process_registry_validate(process, 1) != 0 ||
        !process_is_live(process) ||
        process->state == PROS_PROCESS_DEAD ||
        process->state == PROS_PROCESS_ZOMBIE ||
        process_has_children(process)) {
        process_irq_restore(irq_flags);
        return -1;
    }

    /*
     * Validate every process-owned thread and external IPC waiter link before
     * changing CR3/current_process. A failed termination preflight must leave
     * the still-running process fully active in its original address space.
     */
    if (thread_terminate_process_preflight(process) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    if (current_process == process) {
        /*
         * Return to the kernel address space before terminating the current
         * process. A failed CR3 transition leaves process/thread state intact.
         */
        if (paging_switch_kernel() != 0) {
            process_irq_restore(irq_flags);
            return -1;
        }
        current_process = 0;
    }

    if (thread_terminate_process(process) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    process->exit_code = exit_code;
    process->quarantined = 0u;
    process->quarantine_previous_state = 0u;
    process->state = PROS_PROCESS_ZOMBIE;
    process_irq_restore(irq_flags);
    return 0;
}
int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    uint64_t irq_flags = process_irq_save();
    if (!parent || process_registry_validate(parent, 1) != 0 ||
        !process_is_active(parent) || !exit_code || pid == 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    struct pros_process *child = process_lookup(pid);
    if (!child || child->parent != parent) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (child->state != PROS_PROCESS_ZOMBIE) {
        process_irq_restore(irq_flags);
        return -2;
    }

    /*
     * The process's own handle table may contain handles to the process
     * object itself. Those references are released by this teardown;
     * references held by other processes must be closed before wait/reap.
     */
    uint32_t self_handle_refs = 0u;
    for (uint32_t i = 1; i < PROSENJIT_HANDLE_MAX; ++i)
        if (child->handles.entries[i].object == &child->object)
            ++self_handle_refs;
    /*
     * Aggregate the read-only gates before the first destructive operation.
     * In particular, process-list membership/cycle checks must not be left
     * until process_unregister(), which runs after handles and mappings have
     * already been released.
     */
    if (child->object.refcount != self_handle_refs + 1u ||
        current_process == child ||
        process_registry_validate(child, 1) != 0 ||
        process_has_children(child) ||
        handle_table_close_all_preflight(&child->handles) != 0 ||
        address_space_destroy_preflight(&child->address_space) != 0 ||
        thread_address_space_disjoint_preflight(&child->address_space) != 0 ||
        !thread_process_reapable(child)) {
        process_irq_restore(irq_flags);
        return -3;
    }

    int32_t child_exit_code = child->exit_code;
    if (process_release_resources(child) != 0) {
        process_irq_restore(irq_flags);
        return -4;
    }
    child->state = PROS_PROCESS_DEAD;
    if (process_unregister(child) != 0) {
        /* Keep a fully reaped process visible if final unlinking fails. */
        child->state = PROS_PROCESS_ZOMBIE;
        process_irq_restore(irq_flags);
        return -5;
    }
    *exit_code = child_exit_code;
    process_irq_restore(irq_flags);
    return 0;
}

int process_set_state(struct pros_process *process, uint32_t state) {
    uint64_t irq_flags = process_irq_save();
    /*
     * Terminal transitions belong exclusively to process_exit()/process_wait().
     * A generic state setter must not bypass thread termination, zombie
     * publication, or the transactional reap path, nor resurrect a terminal
     * process. Keep the state check and update inside the lifecycle exclusion.
     */
    if (!process || process_registry_validate(process, 1) != 0 ||
        !process_is_live(process) ||
        process->state > PROS_PROCESS_BLOCKED ||
        state > PROS_PROCESS_BLOCKED) {
        process_irq_restore(irq_flags);
        return -1;
    }
    /* A quarantined process must remain scheduler-blocked until the security
     * quarantine is explicitly cleared. */
    if (process->quarantined && state != PROS_PROCESS_BLOCKED) {
        process_irq_restore(irq_flags);
        return -1;
    }
    process->state = state;
    process_irq_restore(irq_flags);
    return 0;
}

uint32_t process_state(const struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    uint32_t result = process && process_registry_validate(process, 1) == 0 &&
                              process_is_live(process)
                          ? process->state : PROS_PROCESS_DEAD;
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_allowed_capabilities(const struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = process && process_registry_validate(process, 1) == 0 &&
                              process_is_live(process)
                          ? process->capability_policy : 0;
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_allowed_syscalls(const struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = process && process_registry_validate(process, 1) == 0 &&
                              process_is_live(process)
                          ? process->syscall_policy : 0;
    process_irq_restore(irq_flags);
    return result;
}

int process_set_syscall_policy(struct pros_process *process, uint64_t policy) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0 ||
        process->security_level != PROS_SECURITY_SUPER) {
        process_irq_restore(irq_flags);
        return -1;
    }
    /* Only a Super process may tighten its own policy at this layer. */
    process->syscall_policy = policy;
    process_irq_restore(irq_flags);
    return 0;
}

int process_apply_syscall_policy(struct pros_process *actor,
                                 struct pros_process *target,
                                 uint64_t policy) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(actor) || !process_is_active(target) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0 ||
        actor->security_level != PROS_SECURITY_SUPER) {
        process_irq_restore(irq_flags);
        return -1;
    }
    target->syscall_policy = policy;
    process_irq_restore(irq_flags);
    return 0;
}

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) || !object || !handle_out || rights == 0 ||
        (rights & ~process->capability_policy) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    uint64_t handle = handle_alloc(&process->handles, object, rights);
    if (handle == PROSENJIT_HANDLE_INVALID) {
        process_irq_restore(irq_flags);
        return -1;
    }
    *handle_out = handle;
    process_irq_restore(irq_flags);
    return 0;
}


int process_check_handle(const struct pros_process *process,
                         uint64_t handle,
                         uint64_t required_rights,
                         uint16_t expected_type) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) ||
        (required_rights & ~process->capability_policy) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }
    int result = handle_check(&process->handles, handle, required_rights,
                              expected_type);
    process_irq_restore(irq_flags);
    return result;
}

int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) || !type_out ||
        handle == PROSENJIT_HANDLE_INVALID) {
        process_irq_restore(irq_flags);
        return -1;
    }

    uint32_t slot = (uint32_t)(handle & 0xFFULL);
    uint16_t generation = (uint16_t)(handle >> 8);
    if (slot == 0 || slot >= PROSENJIT_HANDLE_MAX || generation == 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    const struct pros_handle_entry *entry = &process->handles.entries[slot];
    if (!entry->object || entry->generation != generation ||
        entry->reserved != 0u ||
        !object_pointer_is_supervisor_writable(entry->object) ||
        entry->object->type == PROS_OBJECT_NONE ||
        entry->object->type > PROS_OBJECT_IPC ||
        entry->object->reserved != 0u ||
        entry->object->refcount == 0u ||
        entry->rights == 0u ||
        (entry->rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0u) {
        process_irq_restore(irq_flags);
        return -1;
    }

    *type_out = entry->object->type;
    process_irq_restore(irq_flags);
    return 0;
}

int process_close_handle(struct pros_process *process, uint64_t handle) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    int result = handle_close(&process->handles, handle);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) || requested_rights == 0 ||
        (requested_rights & ~process->capability_policy) != 0) {
        process_irq_restore(irq_flags);
        return PROSENJIT_HANDLE_INVALID;
    }
    uint64_t result = handle_duplicate(&process->handles, source_handle,
                                       requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(source) || !process_is_active(target) ||
        source == target || requested_rights == 0 ||
        (requested_rights & ~target->capability_policy) != 0) {
        process_irq_restore(irq_flags);
        return PROSENJIT_HANDLE_INVALID;
    }

    /*
     * The object layer validates TRANSFER authority, attenuates rights, and
     * allocates the destination while the source entry and object reference
     * remain in one interrupt-excluded transaction.
     */
    uint64_t result = handle_transfer_copy(&source->handles, &target->handles,
                                           source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
}


uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(source) || !process_is_active(target) ||
        source == target || requested_rights == 0 ||
        (requested_rights & ~target->capability_policy) != 0) {
        process_irq_restore(irq_flags);
        return PROSENJIT_HANDLE_INVALID;
    }

    /*
     * The object layer validates source authority, allocates the target entry,
     * and consumes the source in one nested IRQ-excluded transaction.
     */
    uint64_t result = handle_transfer_move(&source->handles, &target->handles,
                                           source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

void process_set_current(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    /* A forged non-NULL pointer must not be treated as a request to clear the
     * current process, which would unnecessarily switch the active CR3. */
    if (process && process_registry_validate(process, 1) != 0) {
        process_irq_restore(irq_flags);
        return;
    }
    struct pros_process *next = process_is_active(process) ? process : 0;
    if (next == current_process) {
        process_irq_restore(irq_flags);
        return;
    }
    if (next) {
        if (address_space_switch(&next->address_space) != 0) {
            process_irq_restore(irq_flags);
            return;
        }
        current_process = next;
    } else {
        if (paging_switch_kernel() != 0) {
            process_irq_restore(irq_flags);
            return;
        }
        current_process = 0;
    }
    process_irq_restore(irq_flags);
}

struct pros_process *process_current(void) {
    uint64_t irq_flags = process_irq_save();
    struct pros_process *result = current_process;
    process_irq_restore(irq_flags);
    return result;
}

/*
 * Verify that a failed IPC waiter preflight leaves process_exit's current
 * process and CR3 untouched. The child is temporarily named current_process
 * without switching CR3; the deliberately missing waiter entry must reject
 * before process_exit attempts that transition.
 */
static int process_exit_ipc_preflight_selftest(struct pros_process *parent) {
    static struct pros_process child;
    static struct pros_thread thread;
    static struct pros_ipc_channel channel;
    if (!parent || child.object.refcount || child.address_space.root ||
        thread.kernel_stack_base || thread.registry_next)
        return -1;

    if (process_create(parent, &child, 0xC1F0u,
                       PROS_SECURITY_LIMITED) != 0)
        return -2;
    if (thread_init(&thread, &child, 0xC1F0u,
                    (uint64_t)(uintptr_t)process_selftest) != 0)
        return -3;
    if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK)
        return -4;

    thread.state = PROS_THREAD_BLOCKED;
    thread.wait_channel = &channel;

    /*
     * A non-null but unregistered pointer is not a valid channel waiter even
     * when the target thread is also present exactly once. The registered
     * target with a matching BLOCKED/channel back-pointer must pass.
     */
    channel.waiters[0] = (struct pros_thread *)(uintptr_t)1u;
    channel.waiters[1] = &thread;
    channel.waiter_count = 2u;
    if (ipc_channel_cancel_waiter_preflight(&channel, &thread) !=
        PROSENJIT_IPC_EINVAL)
        return -9;

    if (object_retain(&channel.object) != 0)
        return -11; /* Match the pin acquired by ipc_channel_wait(). */
    channel.waiters[0] = &thread;
    channel.waiters[1] = 0;
    channel.waiter_count = 1u;
    if (ipc_channel_cancel_waiter_preflight(&channel, &thread) !=
        PROSENJIT_IPC_OK)
        return -10;

    channel.waiters[0] = 0;
    channel.waiter_count = 0u;
    if (object_release(&channel.object) != 0)
        return -12;
    struct pros_process *saved_current = current_process;
    current_process = &child;

    uint64_t cr3_before = 0u;
    uint64_t cr3_after = 0u;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_before));
    uint8_t channel_before[sizeof(channel)];
    const uint8_t *channel_source = (const uint8_t *)&channel;
    for (uint32_t byte = 0u; byte < sizeof(channel); ++byte)
        channel_before[byte] = channel_source[byte];
    if (process_lifecycle_graph_snapshot_begin(&child) != 0)
        return -50;
    int exit_rc = process_exit(&child, 0x51);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_after));

    int rejected_without_mutation =
        exit_rc != 0 && current_process == &child &&
        child.state == PROS_PROCESS_READY &&
        thread.state == PROS_THREAD_BLOCKED &&
        thread.wait_channel == &channel &&
        channel.waiter_count == 0u && cr3_after == cr3_before;
    int process_thread_graph_unchanged =
        process_lifecycle_graph_snapshot_matches(&child);
    current_process = saved_current;
    int channel_unchanged = 1;
    const uint8_t *channel_after = (const uint8_t *)&channel;
    for (uint32_t byte = 0u; byte < sizeof(channel); ++byte)
        if (channel_before[byte] != channel_after[byte])
            channel_unchanged = 0;
    if (!rejected_without_mutation || !channel_unchanged ||
        !process_thread_graph_unchanged)
        return -5;

    thread.wait_channel = 0;
    thread.state = PROS_THREAD_NEW;
    if (thread_abort_unpublished(&thread) != 0)
        return -6;
    if (process_release_resources(&child) != 0)
        return -7;
    child.state = PROS_PROCESS_DEAD;
    if (process_unregister(&child) != 0)
        return -8;

    /*
     * Positive-path regression: a registered blocked thread must be detached
     * from its IPC channel before process_exit publishes ZOMBIE. The earlier
     * fixture proves corrupt waiter state is rejected; this proves a valid
     * waiter is actually removed and the resulting process remains reapable.
     */
    static struct pros_process success_child;
    static struct pros_thread success_thread;
    static struct pros_ipc_channel success_channel;
    if (success_child.object.refcount || success_child.address_space.root ||
        success_thread.kernel_stack_base || success_thread.registry_next)
        return -11;
    if (process_create(parent, &success_child, 0xC1F2u,
                       PROS_SECURITY_LIMITED) != 0)
        return -12;
    if (thread_init(&success_thread, &success_child, 0xC1F2u,
                    (uint64_t)(uintptr_t)process_selftest) != 0)
        return -13;
    if (ipc_channel_init(&success_channel) != PROSENJIT_IPC_OK)
        return -14;

    success_thread.state = PROS_THREAD_BLOCKED;
    if (object_retain(&success_channel.object) != 0)
        return -28; /* Match the pin acquired by ipc_channel_wait(). */
    success_thread.wait_channel = &success_channel;
    success_channel.waiters[0] = &success_thread;
    success_channel.waiter_count = 1u;

    if (process_exit(&success_child, 0x52) != 0 ||
        success_child.state != PROS_PROCESS_ZOMBIE ||
        success_thread.state != PROS_THREAD_DEAD ||
        success_thread.wait_channel != 0 ||
        success_channel.waiter_count != 0u ||
        success_channel.waiters[0] != 0)
        return -15;

    int32_t success_exit_code = 0;
    if (process_wait(parent, success_child.pid, &success_exit_code) != 0 ||
        success_exit_code != 0x52 ||
        process_lookup(0xC1F2u) != 0 ||
        success_thread.kernel_stack_base != 0 ||
        success_thread.registry_next != 0)
        return -16;

    /*
     * Multi-waiter regression: two threads owned by one process share a
     * channel with a waiter owned by a different process between them. Exiting
     * the first process must remove both of its waiters, preserve the
     * unrelated waiter's position and back-pointer, and leave the channel
     * structurally valid for the surviving process to exit and be reaped.
     */
    static struct pros_process multi_child;
    static struct pros_process multi_survivor;
    static struct pros_thread multi_first;
    static struct pros_thread multi_second;
    static struct pros_thread multi_survivor_thread;
    static struct pros_ipc_channel multi_channel;
    static struct pros_ipc_channel multi_reject_channel;
    if (multi_child.object.refcount || multi_child.address_space.root ||
        multi_survivor.object.refcount || multi_survivor.address_space.root ||
        multi_first.kernel_stack_base || multi_first.registry_next ||
        multi_second.kernel_stack_base || multi_second.registry_next ||
        multi_survivor_thread.kernel_stack_base ||
        multi_survivor_thread.registry_next)
        return -17;
    if (process_create(parent, &multi_child, 0xC1F3u,
                       PROS_SECURITY_LIMITED) != 0)
        return -18;
    if (process_create(parent, &multi_survivor, 0xC1F4u,
                       PROS_SECURITY_LIMITED) != 0)
        return -19;
    if (thread_init(&multi_first, &multi_child, 0xC1F3u,
                    (uint64_t)(uintptr_t)process_selftest) != 0 ||
        thread_init(&multi_second, &multi_child, 0xC1F5u,
                    (uint64_t)(uintptr_t)process_selftest) != 0 ||
        thread_init(&multi_survivor_thread, &multi_survivor, 0xC1F4u,
                    (uint64_t)(uintptr_t)process_selftest) != 0)
        return -20;
    if (ipc_channel_init(&multi_channel) != PROSENJIT_IPC_OK ||
        ipc_channel_init(&multi_reject_channel) != PROSENJIT_IPC_OK)
        return -21;

    /*
     * Failure atomicity across distinct channels: registry order visits
     * multi_second first, whose channel membership is valid, then
     * multi_first, whose back-pointer names a channel that does not contain
     * it. process_exit must reject before removing the earlier valid waiter,
     * changing either thread, or publishing ZOMBIE.
     */
    multi_second.state = PROS_THREAD_BLOCKED;
    if (object_retain(&multi_channel.object) != 0)
        return -29; /* Match the pin acquired by ipc_channel_wait(). */
    multi_second.wait_channel = &multi_channel;
    multi_channel.waiters[0] = &multi_second;
    multi_channel.waiter_count = 1u;
    multi_first.state = PROS_THREAD_BLOCKED;
    multi_first.wait_channel = &multi_reject_channel;

    struct pros_process *multi_saved_current = process_current();
    uint64_t multi_cr3_before = 0u, multi_cr3_after = 0u;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(multi_cr3_before));
    int multi_rejected = process_exit(&multi_child, 0x52);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(multi_cr3_after));
    if (multi_rejected == 0 ||
        multi_child.state != PROS_PROCESS_READY ||
        multi_first.state != PROS_THREAD_BLOCKED ||
        multi_first.wait_channel != &multi_reject_channel ||
        multi_second.state != PROS_THREAD_BLOCKED ||
        multi_second.wait_channel != &multi_channel ||
        multi_channel.waiter_count != 1u ||
        multi_channel.waiters[0] != &multi_second ||
        multi_reject_channel.waiter_count != 0u ||
        process_current() != multi_saved_current ||
        multi_cr3_after != multi_cr3_before)
        return -22;

    /* Convert the repaired fixture into an interleaved shared-channel case. */
    multi_first.state = PROS_THREAD_BLOCKED;
    if (object_retain(&multi_channel.object) != 0)
        return -30; /* Match the pin acquired by ipc_channel_wait(). */
    multi_first.wait_channel = &multi_channel;
    multi_survivor_thread.state = PROS_THREAD_BLOCKED;
    if (object_retain(&multi_channel.object) != 0)
        return -31; /* Match the pin acquired by ipc_channel_wait(). */
    multi_survivor_thread.wait_channel = &multi_channel;
    multi_second.state = PROS_THREAD_BLOCKED;
    multi_second.wait_channel = &multi_channel;
    multi_channel.waiters[0] = &multi_first;
    multi_channel.waiters[1] = &multi_survivor_thread;
    multi_channel.waiters[2] = &multi_second;
    multi_channel.waiter_count = 3u;

    if (ipc_channel_cancel_waiter_preflight(&multi_channel, &multi_first) !=
            PROSENJIT_IPC_OK ||
        ipc_channel_cancel_waiter_preflight(&multi_channel, &multi_second) !=
            PROSENJIT_IPC_OK ||
        process_exit(&multi_child, 0x53) != 0 ||
        multi_child.state != PROS_PROCESS_ZOMBIE ||
        multi_first.state != PROS_THREAD_DEAD ||
        multi_first.wait_channel != 0 ||
        multi_second.state != PROS_THREAD_DEAD ||
        multi_second.wait_channel != 0 ||
        multi_survivor_thread.state != PROS_THREAD_BLOCKED ||
        multi_survivor_thread.wait_channel != &multi_channel ||
        multi_channel.waiter_count != 1u ||
        multi_channel.waiters[0] != &multi_survivor_thread ||
        multi_channel.waiters[1] != 0 ||
        multi_channel.waiters[2] != 0)
        return -27;

    int32_t multi_exit_code = 0;
    if (process_wait(parent, multi_child.pid, &multi_exit_code) != 0 ||
        multi_exit_code != 0x53 ||
        process_lookup(0xC1F3u) != 0 ||
        multi_first.kernel_stack_base != 0 ||
        multi_second.kernel_stack_base != 0 ||
        multi_first.registry_next != 0 ||
        multi_second.registry_next != 0 ||
        multi_channel.waiter_count != 1u ||
        multi_channel.waiters[0] != &multi_survivor_thread)
        return -23;

    if (process_exit(&multi_survivor, 0x54) != 0 ||
        multi_survivor.state != PROS_PROCESS_ZOMBIE ||
        multi_survivor_thread.state != PROS_THREAD_DEAD ||
        multi_survivor_thread.wait_channel != 0 ||
        multi_channel.waiter_count != 0u ||
        multi_channel.waiters[0] != 0)
        return -24;
    if (process_wait(parent, multi_survivor.pid, &multi_exit_code) != 0 ||
        multi_exit_code != 0x54 ||
        process_lookup(0xC1F4u) != 0 ||
        multi_survivor_thread.kernel_stack_base != 0 ||
        multi_survivor_thread.registry_next != 0 ||
        multi_channel.waiter_count != 0u)
        return -25;

    /* A fully drained channel must remain usable for ordinary message I/O. */
    uint32_t probe_message = 0x1ACu;
    uint32_t probe_received = 0u;
    uint32_t probe_length = 0u;
    if (ipc_channel_send(&multi_channel, &probe_message,
                         sizeof(probe_message)) != PROSENJIT_IPC_OK ||
        ipc_channel_receive(&multi_channel, &probe_received,
                            sizeof(probe_received), &probe_length) !=
            PROSENJIT_IPC_OK ||
        probe_length != sizeof(probe_message) ||
        probe_received != probe_message ||
        ipc_channel_count(&multi_channel) != 0u)
        return -26;

    /*
     * Positive multi-channel case: one process owns blocked threads on two
     * distinct channels. Both waiter lists must be detached during the same
     * process termination and both channels must remain independently valid.
     */
    static struct pros_process distinct_child;
    static struct pros_thread distinct_first;
    static struct pros_thread distinct_second;
    static struct pros_ipc_channel distinct_channel_a;
    static struct pros_ipc_channel distinct_channel_b;
    if (distinct_child.object.refcount || distinct_child.address_space.root ||
        distinct_first.kernel_stack_base || distinct_first.registry_next ||
        distinct_second.kernel_stack_base || distinct_second.registry_next)
        return -28;
    if (process_create(parent, &distinct_child, 0xC1F5u,
                       PROS_SECURITY_LIMITED) != 0)
        return -29;
    if (thread_init(&distinct_first, &distinct_child, 0xC1F6u,
                    (uint64_t)(uintptr_t)process_selftest) != 0 ||
        thread_init(&distinct_second, &distinct_child, 0xC1F7u,
                    (uint64_t)(uintptr_t)process_selftest) != 0)
        return -30;
    if (ipc_channel_init(&distinct_channel_a) != PROSENJIT_IPC_OK ||
        ipc_channel_init(&distinct_channel_b) != PROSENJIT_IPC_OK)
        return -31;

    distinct_first.state = PROS_THREAD_BLOCKED;
    if (object_retain(&distinct_channel_a.object) != 0)
        return -33; /* Match the pin acquired by ipc_channel_wait(). */
    distinct_first.wait_channel = &distinct_channel_a;
    distinct_channel_a.waiters[0] = &distinct_first;
    distinct_channel_a.waiter_count = 1u;
    distinct_second.state = PROS_THREAD_BLOCKED;
    if (object_retain(&distinct_channel_b.object) != 0)
        return -34; /* Match the pin acquired by ipc_channel_wait(). */
    distinct_second.wait_channel = &distinct_channel_b;
    distinct_channel_b.waiters[0] = &distinct_second;
    distinct_channel_b.waiter_count = 1u;

    if (process_exit(&distinct_child, 0x55) != 0 ||
        distinct_child.state != PROS_PROCESS_ZOMBIE ||
        distinct_first.state != PROS_THREAD_DEAD ||
        distinct_first.wait_channel != 0 ||
        distinct_second.state != PROS_THREAD_DEAD ||
        distinct_second.wait_channel != 0 ||
        distinct_channel_a.waiter_count != 0u ||
        distinct_channel_a.waiters[0] != 0 ||
        distinct_channel_b.waiter_count != 0u ||
        distinct_channel_b.waiters[0] != 0)
        return -32;

    if (process_wait(parent, distinct_child.pid, &multi_exit_code) != 0 ||
        multi_exit_code != 0x55 ||
        process_lookup(0xC1F5u) != 0 ||
        distinct_first.kernel_stack_base != 0 ||
        distinct_second.kernel_stack_base != 0 ||
        distinct_first.registry_next != 0 ||
        distinct_second.registry_next != 0)
        return -33;
    return 0;
}

/*
 * Direct process_unregister() must prove that every dead thread stack is
 * reclaimable before it switches away from current_process. A synthetic TSS
 * RSP0 alias makes the aggregate thread preflight reject; the CR3 and current
 * process must remain unchanged, and a clean retry must then reap successfully.
 */
static int process_unregister_stack_preflight_selftest(
    struct pros_process *parent) {
    static struct pros_process child;
    static struct pros_thread thread;
    if (!parent || child.object.refcount || child.address_space.root ||
        thread.kernel_stack_base || thread.registry_next)
        return -1;

    if (process_create(parent, &child, 0xC1F1u,
                       PROS_SECURITY_LIMITED) != 0)
        return -2;
    if (thread_init(&thread, &child, 0xC1F1u,
                    (uint64_t)(uintptr_t)process_selftest) != 0)
        return -3;
    if (thread_terminate_process(&child) != 0 ||
        process_release_resources(&child) != 0)
        return -4;
    child.state = PROS_PROCESS_DEAD;

    struct pros_process *saved_current = process_current();
    uint64_t saved_tss_stack = cpu_get_kernel_stack();
    process_set_current(parent);
    if (process_current() != parent)
        return -5;

    current_process = &child;
    uint64_t cr3_before = 0u;
    uint64_t cr3_after = 0u;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_before));
    uint64_t child_stack_top =
        (uint64_t)(uintptr_t)thread.kernel_stack_base +
        thread.kernel_stack_size;
    if (!child_stack_top || cpu_set_kernel_stack(child_stack_top) != 0)
        return -6;

    int unregister_rc = process_unregister(&child);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_after));
    int rejected_without_switch =
        unregister_rc != 0 && current_process == &child &&
        cr3_after == cr3_before &&
        process_registry_validate(&child, 1) == 0 &&
        child.object.refcount == 1u &&
        thread.state == PROS_THREAD_DEAD && thread.kernel_stack_base != 0;

    (void)cpu_set_kernel_stack(saved_tss_stack);
    process_set_current(saved_current);
    if (!rejected_without_switch)
        return -7;
    if (process_current() != saved_current)
        return -8;
    if (process_unregister(&child) != 0)
        return -9;
    return 0;
}

int process_selftest(void)
{
    struct pros_process parent = {0};
    struct pros_process child = {0};
    int32_t exit_code = 0;

    /*
     * The kernel boot path has already initialized the manager and registered
     * PID 1. A self-test must not reset or discard that live process registry.
     */
    if (!process_lookup(1u))
        return -1;

    /* PID zero is reserved; reject it before allocating an address space. */
    static struct pros_process zero_pid_process;
    if (process_init(&zero_pid_process, 0u, PROS_SECURITY_LIMITED) == 0 ||
        zero_pid_process.object.refcount != 0u ||
        zero_pid_process.object.type != PROS_OBJECT_NONE ||
        zero_pid_process.address_space.root != 0 ||
        zero_pid_process.address_space.owned_pages != 0)
        return -74;

    /*
     * Fail the first private page-table allocation used by address_space_create.
     * process_init must leave caller-owned process storage and PMM accounting
     * untouched when root creation cannot begin.
     */
    static struct pros_process address_space_alloc_failure;
    uint64_t process_init_free_before = physical_memory_free_pages();
    uint64_t process_init_failed_before = physical_memory_failed_allocations();
    physical_memory_test_fail_alloc_after(0u);
    int address_space_alloc_rc =
        process_init(&address_space_alloc_failure, 0xC1EEu,
                     PROS_SECURITY_LIMITED);
    physical_memory_test_fail_clear();
    if (address_space_alloc_rc == 0 ||
        physical_memory_failed_allocations() != process_init_failed_before + 1u ||
        address_space_alloc_failure.object.type != PROS_OBJECT_NONE ||
        address_space_alloc_failure.object.refcount != 0u ||
        address_space_alloc_failure.address_space.root != 0 ||
        address_space_alloc_failure.address_space.owned_pages != 0 ||
        address_space_alloc_failure.pid != 0u ||
        address_space_alloc_failure.next != 0 ||
        physical_memory_free_pages() != process_init_free_before)
        return -741;

    /*
     * process_init() creates a live object/address space but does not publish
     * it. Such an object must not enter ZOMBIE: it has no registry identity,
     * parent-visible PID lifetime, or supported wait/unregister path.
     */
    static struct pros_process unpublished;
    if (unpublished.object.refcount || unpublished.address_space.root)
        return -75;
    /* process_init() must normalize reserved metadata even in dirty storage. */
    for (uint32_t i = 0u; i < sizeof(unpublished.security_reserved); ++i)
        unpublished.security_reserved[i] = 0xA5u;
    if (process_init(&unpublished, 0xC1EFu, PROS_SECURITY_LIMITED) != 0)
        return -76;
    for (uint32_t i = 0u; i < sizeof(unpublished.security_reserved); ++i)
        if (unpublished.security_reserved[i] != 0u)
            return -760;
    {
        void *live_root = unpublished.address_space.root;
        uint64_t live_pid = unpublished.pid;
        uint32_t live_refs = unpublished.object.refcount;
        if (process_init(&unpublished, 0xC1F0u,
                         PROS_SECURITY_LIMITED) == 0 ||
            process_create(process_lookup(1u), &unpublished, 0xC1F0u,
                           PROS_SECURITY_LIMITED) == 0 ||
            unpublished.address_space.root != live_root ||
            unpublished.pid != live_pid ||
            unpublished.object.refcount != live_refs)
            return -765;
    }
    /*
     * Malformed process metadata must be rejected at publication and resource
     * teardown boundaries before the address space or object reference changes.
     */
    void *unpublished_root = unpublished.address_space.root;
    uint32_t unpublished_refs = unpublished.object.refcount;
    unpublished.object.reserved = 1u;
    if (process_register(&unpublished) == 0 ||
        process_release_resources(&unpublished) == 0 ||
        unpublished.address_space.root != unpublished_root ||
        unpublished.object.refcount != unpublished_refs)
        return -761;
    unpublished.object.reserved = 0u;
    unpublished.fs_identity_reserved[0] = 1u;
    if (process_register(&unpublished) == 0)
        return -762;
    unpublished.fs_identity_reserved[0] = 0u;
    unpublished.security_reserved[0] = 1u;
    if (process_register(&unpublished) == 0)
        return -763;
    unpublished.security_reserved[0] = 0u;
    unpublished.fs_identity_valid = 2u;
    if (process_register(&unpublished) == 0)
        return -764;
    unpublished.fs_identity_valid = 1u;

    /*
     * Registry publication accepts only a fresh NEW process or a prepared
     * READY process. Terminal/corrupt states must not acquire a PID identity
     * or mutate the registry allocator before their lifecycle is reset.
     */
    const uint64_t unpublished_registry_count = process_registry_count;
    const uint64_t unpublished_next_pid = next_pid;
    unpublished.state = PROS_PROCESS_ZOMBIE;
    if (process_register(&unpublished) == 0 ||
        unpublished.state != PROS_PROCESS_ZOMBIE ||
        process_registry_count != unpublished_registry_count ||
        next_pid != unpublished_next_pid ||
        unpublished.address_space.root != unpublished_root ||
        unpublished.object.refcount != unpublished_refs)
        return -765;
    unpublished.state = PROS_PROCESS_DEAD;
    if (process_register(&unpublished) == 0 ||
        unpublished.state != PROS_PROCESS_DEAD ||
        process_registry_count != unpublished_registry_count ||
        next_pid != unpublished_next_pid ||
        unpublished.address_space.root != unpublished_root ||
        unpublished.object.refcount != unpublished_refs)
        return -766;
    unpublished.state = PROS_PROCESS_READY + 1u;
    if (process_register(&unpublished) == 0 ||
        unpublished.state != PROS_PROCESS_READY + 1u ||
        process_registry_count != unpublished_registry_count ||
        next_pid != unpublished_next_pid ||
        unpublished.address_space.root != unpublished_root ||
        unpublished.object.refcount != unpublished_refs)
        return -767;
    unpublished.state = PROS_PROCESS_NEW;

    int unpublished_state_rc =
        process_set_state(&unpublished, PROS_PROCESS_READY);
    int unpublished_exit_rc = process_exit(&unpublished, 0xE1);
    int unpublished_exit_rejected =
        unpublished_state_rc != 0 && unpublished_exit_rc != 0 &&
        unpublished.state == PROS_PROCESS_NEW &&
        process_registry_validate(&unpublished, 0) == 0;
    if (process_release_resources(&unpublished) != 0 ||
        object_release(&unpublished.object) != 0 ||
        !unpublished_exit_rejected)
        return -77;

    /*
     * A corrupt handle object pointer must be rejected by the teardown
     * preflight without dereferencing a non-canonical address.
     */
    static struct pros_handle_table forged_handle_table;
    handle_table_init(&forged_handle_table);
    forged_handle_table.entries[1].object =
        (struct pros_object *)(uintptr_t)0x0000800000000000ULL;
    forged_handle_table.entries[1].rights = 1u;
    if (handle_table_close_all_preflight(&forged_handle_table) == 0)
        return -80;
    handle_table_init(&forged_handle_table);

    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;
    const uint64_t registry_count_before_child = process_registry_count;
    if (parent.state != PROS_PROCESS_READY ||
        process_lookup(1001u) != &parent)
        return -3;

    /*
     * Direct parent checks are not enough: two registered processes can each
     * point to the other with matching PIDs. Registry validation and ordinary
     * lookups must reject that ancestry cycle without changing either object;
     * after restoring the original edges, both processes must remain reapable.
     */
    /* Keep large process fixtures out of the bounded bootstrap kernel stack. */
    static struct pros_process ancestry_a;
    static struct pros_process ancestry_b;
    if (process_create(&parent, &ancestry_a, 0xC1F6u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_create(&ancestry_a, &ancestry_b, 0xC1F7u,
                       PROS_SECURITY_LIMITED) != 0)
        return -770;
    struct pros_process *ancestry_a_parent = ancestry_a.parent;
    uint64_t ancestry_a_parent_pid = ancestry_a.parent_pid;
    struct pros_process *ancestry_b_parent = ancestry_b.parent;
    uint64_t ancestry_b_parent_pid = ancestry_b.parent_pid;
    ancestry_a.parent = &ancestry_b;
    ancestry_a.parent_pid = ancestry_b.pid;
    ancestry_b.parent = &ancestry_a;
    ancestry_b.parent_pid = ancestry_a.pid;
    int ancestry_cycle_rejected =
        process_registry_validate(&ancestry_a, 1) != 0 &&
        process_lookup(ancestry_a.pid) == 0 &&
        process_lookup(ancestry_b.pid) == 0 &&
        ancestry_a.state == PROS_PROCESS_READY &&
        ancestry_b.state == PROS_PROCESS_READY &&
        ancestry_a.address_space.root != 0 &&
        ancestry_b.address_space.root != 0;
    ancestry_a.parent = ancestry_a_parent;
    ancestry_a.parent_pid = ancestry_a_parent_pid;
    ancestry_b.parent = ancestry_b_parent;
    ancestry_b.parent_pid = ancestry_b_parent_pid;
    if (!ancestry_cycle_rejected)
        return -772;
    if (process_registry_validate(0, 0) != 0)
        return -773;
    if (process_exit(&ancestry_b, 0xB2) != 0)
        return -774;
    if (process_wait(&ancestry_a, ancestry_b.pid, &exit_code) != 0)
        return -775;
    if (exit_code != 0xB2)
        return -776;
    if (process_exit(&ancestry_a, 0xA1) != 0)
        return -777;
    if (process_wait(&parent, ancestry_a.pid, &exit_code) != 0)
        return -778;
    if (exit_code != 0xA1)
        return -779;

    /*
     * A registered-but-terminal parent must not be used to publish a child,
     * even through the lower-level process_register() API.
     */
    static struct pros_process invalid_parent_child;
    if (process_init(&invalid_parent_child, 0x100Au,
                     PROS_SECURITY_LIMITED) != 0)
        return -768;
    invalid_parent_child.parent = &parent;
    invalid_parent_child.parent_pid = parent.pid;
    invalid_parent_child.state = PROS_PROCESS_READY;
    const uint64_t parent_state_before = parent.state;
    const uint64_t registry_before_invalid_parent = process_registry_count;
    parent.state = PROS_PROCESS_ZOMBIE;
    int invalid_parent_register_rc = process_register(&invalid_parent_child);
    parent.state = (uint32_t)parent_state_before;
    if (invalid_parent_register_rc == 0 ||
        process_registry_count != registry_before_invalid_parent ||
        process_lookup(0x100Au) != 0 ||
        invalid_parent_child.parent != &parent ||
        invalid_parent_child.parent_pid != parent.pid ||
        process_release_resources(&invalid_parent_child) != 0 ||
        object_release(&invalid_parent_child.object) != 0)
        return -769;

    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;

    /* A corrupt live handle must be rejected before process_handle_type reads it. */
    struct pros_object *saved_handle_object = child.handles.entries[1].object;
    uint64_t saved_handle_rights = child.handles.entries[1].rights;
    child.handles.entries[1].object =
        (struct pros_object *)(uintptr_t)0x0000800000000000ULL;
    child.handles.entries[1].rights = PROSENJIT_CAP_READ;
    uint16_t forged_handle_type = 0xBEEFu;
    int forged_type_rc = process_handle_type(&child, 0x101u,
                                              &forged_handle_type);
    child.handles.entries[1].object = saved_handle_object;
    child.handles.entries[1].rights = saved_handle_rights;
    if (forged_type_rc == 0 || forged_handle_type != 0xBEEFu)
        return -83;

    /* A mapped but malformed object header must not escape handle typing. */
    static struct pros_object malformed_type_object;
    malformed_type_object.type = (uint16_t)(PROS_OBJECT_IPC + 1u);
    malformed_type_object.reserved = 0u;
    malformed_type_object.refcount = 1u;
    child.handles.entries[1].object = &malformed_type_object;
    child.handles.entries[1].rights = PROSENJIT_CAP_READ;
    forged_handle_type = 0xBEEFu;
    forged_type_rc = process_handle_type(&child, 0x101u,
                                         &forged_handle_type);
    child.handles.entries[1].object = saved_handle_object;
    child.handles.entries[1].rights = saved_handle_rights;
    if (forged_type_rc == 0 || forged_handle_type != 0xBEEFu)
        return -84;

    /* Reject an untrusted parent address before reading process fields. */
    static struct pros_process invalid_address_parent_child;
    struct pros_process *invalid_parent =
        (struct pros_process *)(uintptr_t)0x0000800000000000ULL;
    if (process_create(invalid_parent, &invalid_address_parent_child, 0x100Au,
                       PROS_SECURITY_LIMITED) == 0 ||
        invalid_address_parent_child.object.refcount != 0u ||
        invalid_address_parent_child.address_space.root != 0 ||
        process_wait(invalid_parent, child.pid, &exit_code) == 0 ||
        process_exit(invalid_parent, 0xE2) == 0 ||
        process_set_state(invalid_parent, PROS_PROCESS_READY) == 0 ||
        process_state(invalid_parent) != PROS_PROCESS_DEAD ||
        process_allowed_capabilities(invalid_parent) != 0u ||
        process_allowed_syscalls(invalid_parent) != 0u ||
        process_set_syscall_policy(invalid_parent, 0u) == 0 ||
        process_apply_syscall_policy(&parent, invalid_parent, 0u) == 0)
        return -81;

    /* Active-process APIs and scheduler selection must authenticate before
     * dereferencing a caller-supplied process pointer. A forged pointer must
     * not change the current process or active address-space root. */
    struct pros_process *saved_current = process_current();
    uint64_t cr3_before_invalid_current = 0u;
    uint64_t cr3_after_invalid_current = 0u;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_before_invalid_current));
    process_set_current(invalid_parent);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3_after_invalid_current));
    if (process_current() != saved_current ||
        cr3_after_invalid_current != cr3_before_invalid_current)
        return -82;

    /*
     * Registry membership is bound to a private kernel-heap identity record,
     * not merely copied process fields. Substitute a byte-for-byte process
     * copy at the same list position: the list cardinality and links remain
     * plausible, but the copied object must not authenticate as the parent.
     */
    static struct pros_process forged_parent_copy;
    forged_parent_copy = parent;
    struct pros_process *saved_child_next = child.next;
    forged_parent_copy.next = parent.next;
    child.next = &forged_parent_copy;
    int forged_copy_accepted =
        process_registry_validate(&parent, 1) == 0;
    child.next = saved_child_next;
    if (forged_copy_accepted ||
        process_registry_validate(&parent, 1) != 0)
        return -74;

    /* A cycle in the private identity chain must reject within its count bound. */
    struct process_identity_record *saved_identity_next =
        process_identity_list->next;
    process_identity_list->next = process_identity_list;
    int identity_cycle_accepted = process_registry_validate(0, 0) == 0;
    process_identity_list->next = saved_identity_next;
    if (identity_cycle_accepted || process_registry_validate(0, 0) != 0)
        return -78;

    /*
     * A supervisor-readable stack object is not a valid identity sidecar.
     * Rebuild a structurally plausible chain with forged stack records and
     * require heap-allocation identity to reject it before owner/next use.
     */
    struct process_identity_record forged_parent_identity;
    struct process_identity_record forged_child_identity;
    forged_child_identity.owner = &child;
    forged_child_identity.next = &forged_parent_identity;
    forged_parent_identity.owner = &parent;
    forged_parent_identity.next = 0;
    struct process_identity_record *saved_identity_head =
        process_identity_list;
    process_identity_list = &forged_child_identity;
    int forged_identity_accepted = process_registry_validate(0, 0) == 0;
    process_identity_list = saved_identity_head;
    if (forged_identity_accepted || process_registry_validate(0, 0) != 0)
        return -79;

    /*
     * If the private identity sidecar cannot be allocated, process_create()
     * must roll back the already-created address space and object without
     * publishing a PID or leaving a registry record behind.
     */
    /* Keep this large handle-table-bearing fixture off the boot stack. */
    static struct pros_process identity_alloc_failure;
    if (identity_alloc_failure.object.refcount != 0u ||
        identity_alloc_failure.address_space.root != 0)
        return -77;
    heap_test_fail_after(0u);
    int identity_alloc_rc =
        process_create(&parent, &identity_alloc_failure, 0x1009u,
                       PROS_SECURITY_LIMITED);
    int identity_alloc_failed = heap_test_fail_was_triggered();
    heap_test_fail_clear();
    if (identity_alloc_rc == 0 || !identity_alloc_failed ||
        identity_alloc_failure.object.refcount != 0u ||
        identity_alloc_failure.address_space.root != 0 ||
        process_lookup(0x1009u) != 0 ||
        process_registry_validate(0, 0) != 0)
        return -76;

    /*
     * An initialized but unpublished process is not a valid parent. Rejection
     * must happen before process_create mutates the supplied child storage.
     */
    static struct pros_process unregistered_parent;
    static struct pros_process rejected_child;
    if (process_init(&unregistered_parent, 0x1007u,
                     PROS_SECURITY_LIMITED) != 0)
        return -69;
    if (process_create(&unregistered_parent, &rejected_child, 0x1008u,
                       PROS_SECURITY_LIMITED) == 0 ||
        rejected_child.object.refcount != 0u ||
        rejected_child.address_space.root != 0 ||
        rejected_child.next != 0 || rejected_child.parent != 0) {
        (void)address_space_destroy(&unregistered_parent.address_space);
        (void)object_release(&unregistered_parent.object);
        return -70;
    }
    if (address_space_destroy(&unregistered_parent.address_space) != 0 ||
        object_release(&unregistered_parent.object) != 0)
        return -71;

    int ipc_preflight_rc = process_exit_ipc_preflight_selftest(&parent);
    if (ipc_preflight_rc != 0)
        return -6700 + ipc_preflight_rc;
    int unregister_stack_rc =
        process_unregister_stack_preflight_selftest(&parent);
    if (unregister_stack_rc != 0)
        return -6800 + unregister_stack_rc;

    /*
     * A registered process object must never be reused as process_create()
     * storage. Admission must reject before process_init() can overwrite its
     * live object, handle table, address-space root, or parent/list metadata.
     */
    uint64_t parent_root_before = (uint64_t)(uintptr_t)parent.address_space.root;
    uint32_t parent_refs_before = parent.object.refcount;
    if (process_create(&parent, &parent, 1003u, PROS_SECURITY_LIMITED) == 0 ||
        parent.pid != 1001u || parent.state != PROS_PROCESS_READY ||
        parent.address_space.root != (void *)(uintptr_t)parent_root_before ||
        parent.object.refcount != parent_refs_before ||
        parent.parent != 0 || parent.parent_pid != 0u ||
        process_lookup(1001u) != &parent)
        return -65;

    uint64_t child_root_before = (uint64_t)(uintptr_t)child.address_space.root;
    uint32_t child_refs_before = child.object.refcount;
    if (process_create(&parent, &child, 1003u, PROS_SECURITY_LIMITED) == 0 ||
        child.pid != 1002u || child.state != PROS_PROCESS_READY ||
        child.address_space.root != (void *)(uintptr_t)child_root_before ||
        child.object.refcount != child_refs_before ||
        child.parent != &parent || child.parent_pid != parent.pid ||
        process_lookup(1002u) != &child)
        return -66;

    /*
     * Reinitialization must not drop already-published process ownership.
     * Both parent and child must remain discoverable after rejection.
     */
    if (process_manager_init() == 0 ||
        process_lookup(parent.pid) != &parent ||
        process_lookup(child.pid) != &child)
        return -47;

    /*
     * The trusted registry cardinality is the traversal bound. A mismatched
     * count must reject an otherwise acyclic list before any lifecycle action.
     */
    uint64_t saved_registry_count = process_registry_count;
    if (saved_registry_count == 0u)
        return -72;
    process_registry_count = saved_registry_count - 1u;
    int count_mismatch_accepted =
        process_registry_validate(0, 0) == 0;
    process_registry_count = saved_registry_count;
    if (count_mismatch_accepted ||
        process_registry_validate(0, 0) != 0)
        return -73;

    if (parent.uid != 0u || parent.gid != 0u ||
        child.uid != 1002u || child.gid != 1002u)
        return -30;
    if (!parent.fs_identity_valid || parent.fs_uid != 1001u ||
        parent.fs_gid != 1001u || !child.fs_identity_valid ||
        child.fs_uid != 1002u || child.fs_gid != 1002u)
        return -31;
    if (child.parent != &parent || child.parent_pid != parent.pid)
        return -5;

    /*
     * Lookup intentionally hides DEAD processes, but a still-registered DEAD
     * record continues to own its PID until final unlink. Creating another
     * process with that PID must fail rather than publish a duplicate ID.
     */
    static struct pros_process duplicate_pid_probe;
    child.state = PROS_PROCESS_DEAD;
    int duplicate_dead_pid_rc =
        process_create(&parent, &duplicate_pid_probe, child.pid,
                       PROS_SECURITY_LIMITED);
    child.state = PROS_PROCESS_READY;
    if (duplicate_dead_pid_rc == 0 ||
        process_registry_validate(&child, 1) != 0 ||
        process_lookup(child.pid) != &child)
        return -64;

    /* Parent pointers and parent PIDs must agree with registry membership. */
    uint64_t saved_child_parent_pid = child.parent_pid;
    child.parent_pid = parent.pid + 1u;
    if (process_registry_validate(&child, 1) == 0) {
        child.parent_pid = saved_child_parent_pid;
        return -48;
    }
    child.parent_pid = saved_child_parent_pid;
    struct pros_process *saved_child_parent = child.parent;
    child.parent = 0;
    if (process_registry_validate(&child, 1) == 0) {
        child.parent = saved_child_parent;
        return -49;
    }
    child.parent = saved_child_parent;
    uint64_t saved_root_parent_pid = parent.parent_pid;
    parent.parent_pid = 1u;
    if (process_registry_validate(&child, 1) == 0) {
        parent.parent_pid = saved_root_parent_pid;
        return -50;
    }
    parent.parent_pid = saved_root_parent_pid;

    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0)
        return -6;

    /* Quarantine must prevent an ordinary state transition from escaping
     * the security-enforced BLOCKED state. */
    child.quarantined = 1u;
    child.state = PROS_PROCESS_BLOCKED;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_set_state(&child, PROS_PROCESS_READY) == 0 ||
        process_state(&child) != PROS_PROCESS_BLOCKED)
        return -7;
    child.quarantined = 0u;
    child.quarantine_previous_state = 0u;
    child.state = PROS_PROCESS_READY;

    /* A registered DEAD child still owns a parent pointer until it is reaped. */
    uint32_t saved_child_state = child.state;
    child.state = PROS_PROCESS_DEAD;
    if (process_exit(&parent, 7) == 0) {
        child.state = saved_child_state;
        return -51;
    }
    child.state = saved_child_state;

    /* Parent cannot exit while it still has a live child. */
    if (process_exit(&parent, 7) == 0)
        return -7;

    /* Security quarantine metadata must be cleared when a process exits. */
    child.quarantined = 1u;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&child, 42) != 0 ||
        process_state(&child) != PROS_PROCESS_ZOMBIE ||
        child.quarantined ||
        child.quarantine_previous_state != 0u)
        return -8;
    if (process_wait(&parent, child.pid, &exit_code) != 0 ||
        exit_code != 42 ||
        process_lookup(child.pid) != 0 ||
        process_registry_count != registry_count_before_child ||
        process_registry_validate(0, 0) != 0)
        return -9;

    /*
     * process_unregister() refuses to unlink a process that still has
     * registered children. process_wait() must make the same check before
     * closing handles or destroying the address space; otherwise unregister
     * can fail only after the destructive half of reap has committed.
     *
     * Construct the otherwise-unreachable zombie-with-child state directly
     * as a corruption fixture, then prove wait rejects without mutation.
     */
    static struct pros_process nested_child;
    static struct pros_process nested_grandchild;
    if (process_create(&parent, &nested_child, 1008u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_create(&nested_child, &nested_grandchild, 1009u,
                       PROS_SECURITY_LIMITED) != 0)
        return -61;
    uint64_t nested_root =
        (uint64_t)(uintptr_t)nested_child.address_space.root;
    uint32_t nested_refs = nested_child.object.refcount;
    int32_t nested_exit = 0x71717171;
    if (process_lifecycle_graph_snapshot_begin(&nested_child) != 0)
        return -620;
    nested_child.state = PROS_PROCESS_ZOMBIE;
    int nested_wait_rc =
        process_wait(&parent, nested_child.pid, &nested_exit);
    nested_child.state = PROS_PROCESS_READY;
    if (nested_wait_rc != -3 || nested_exit != 0x71717171 ||
        nested_child.state != PROS_PROCESS_READY ||
        (uint64_t)(uintptr_t)nested_child.address_space.root != nested_root ||
        nested_child.object.refcount != nested_refs ||
        process_lookup(nested_child.pid) != &nested_child ||
        process_lookup(nested_grandchild.pid) != &nested_grandchild ||
        !process_lifecycle_graph_snapshot_matches(&nested_child))
        return -62;

    /* Restore a valid lifecycle and remove the fixture grandchild cleanly. */
    nested_grandchild.state = PROS_PROCESS_DEAD;
    if (address_space_destroy(&nested_grandchild.address_space) != 0 ||
        process_unregister(&nested_grandchild) != 0 ||
        process_exit(&nested_child, 29) != 0 ||
        process_wait(&parent, nested_child.pid, &nested_exit) != 0 ||
        nested_exit != 29 || process_lookup(nested_child.pid) != 0)
        return -63;

    /*
     * Exercise independent wait/reap preflight boundaries against the same
     * zombie. Every rejected attempt must leave the exit-code output,
     * lifecycle state, address-space root, object references and registry
     * membership unchanged; restoring the corrupted field must permit retry.
     */
    static struct pros_process matrix_child;
    if (process_create(&parent, &matrix_child, 1004u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_exit(&matrix_child, 23) != 0)
        return -32;
    /*
     * Exercise both run-queue endpoint corruption cases through the actual
     * wait/reap path, including a complete resource/registry zero-mutation
     * snapshot. Keep the same zombie for the remaining retry matrix.
     */
    if (process_lifecycle_graph_snapshot_begin(&matrix_child) != 0)
        return -450;
    int runq_corruption_rc =
        thread_runq_corruption_wait_selftest(&parent, &matrix_child);
    if (runq_corruption_rc != 0 ||
        !process_lifecycle_graph_snapshot_matches(&matrix_child))
        return -45;
    const uint64_t matrix_root = (uint64_t)(uintptr_t)matrix_child.address_space.root;
    const uint32_t matrix_refs = matrix_child.object.refcount;
    int32_t matrix_exit = 0x5A5A5A5A;

    struct pros_object *saved_reserved_handle =
        matrix_child.handles.entries[0].object;
    if (process_lifecycle_graph_snapshot_begin(&matrix_child) != 0)
        return -330;
    matrix_child.handles.entries[0].object = &matrix_child.object;
    int reserved_slot_wait_rc =
        process_wait(&parent, matrix_child.pid, &matrix_exit);
    matrix_child.handles.entries[0].object = saved_reserved_handle;
    if (reserved_slot_wait_rc != -3 || matrix_exit != 0x5A5A5A5A ||
        matrix_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)matrix_child.address_space.root != matrix_root ||
        matrix_child.object.refcount != matrix_refs ||
        process_lookup(matrix_child.pid) != &matrix_child ||
        !process_lifecycle_graph_snapshot_matches(&matrix_child))
        return -33;

    if (process_lifecycle_graph_snapshot_begin(&matrix_child) != 0)
        return -340;
    matrix_child.address_space.root = 0;
    int missing_root_wait_rc =
        process_wait(&parent, matrix_child.pid, &matrix_exit);
    matrix_child.address_space.root = (uint64_t *)(uintptr_t)matrix_root;
    if (missing_root_wait_rc != -3 || matrix_exit != 0x5A5A5A5A ||
        matrix_child.state != PROS_PROCESS_ZOMBIE ||
        matrix_child.object.refcount != matrix_refs ||
        process_lookup(matrix_child.pid) != &matrix_child ||
        !process_lifecycle_graph_snapshot_matches(&matrix_child))
        return -34;

    if (process_wait(&parent, matrix_child.pid, &matrix_exit) != 0 ||
        matrix_exit != 23 || process_lookup(matrix_child.pid) != 0 ||
        matrix_child.address_space.root != 0 ||
        matrix_child.object.refcount != 0)
        return -35;

    /*
     * A corrupted process-list cycle must reject wait before any child
     * resource or lifecycle state changes; restoring the link must permit
     * the exact same zombie to be reaped successfully.
     */
    static struct pros_process cycle_child;
    if (process_create(&parent, &cycle_child, 1003u,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_exit(&cycle_child, 17) != 0)
        return -15;
    struct pros_process *saved_parent_next = parent.next;

    /*
     * An arbitrary non-canonical next pointer must be rejected by the
     * mapping preflight before cycle detection dereferences it. The same
     * zombie must remain intact and be reapable after restoring the link.
     */
    if (process_lifecycle_graph_snapshot_begin(&cycle_child) != 0)
        return -640;
    parent.next = (struct pros_process *)(uintptr_t)0x0000800000000000ULL;
    int invalid_link_rejected =
        process_registry_validate(&cycle_child, 1) != 0;
    struct pros_process *invalid_link_lookup =
        process_lookup(cycle_child.pid);
    int invalid_link_wait_rc = process_wait(&parent, cycle_child.pid, &exit_code);
    parent.next = saved_parent_next;
    if (!invalid_link_rejected || invalid_link_lookup != 0 ||
        invalid_link_wait_rc == 0 ||
        cycle_child.state != PROS_PROCESS_ZOMBIE ||
        cycle_child.address_space.root == 0 ||
        cycle_child.object.refcount != 1u ||
        !process_lifecycle_graph_snapshot_matches(&cycle_child))
        return -64;

    if (process_lifecycle_graph_snapshot_begin(&cycle_child) != 0)
        return -160;
    parent.next = &parent;
    int cyclic_link_rejected =
        process_registry_validate(&cycle_child, 1) != 0;
    struct pros_process *cyclic_link_lookup =
        process_lookup(cycle_child.pid);
    int cyclic_link_wait_rc = process_wait(&parent, cycle_child.pid, &exit_code);
    parent.next = saved_parent_next;
    if (!cyclic_link_rejected || cyclic_link_lookup != 0 ||
        cyclic_link_wait_rc == 0 ||
        cycle_child.state != PROS_PROCESS_ZOMBIE ||
        cycle_child.address_space.root == 0 ||
        cycle_child.object.refcount != 1u ||
        !process_lifecycle_graph_snapshot_matches(&cycle_child))
        return -16;
    if (process_wait(&parent, cycle_child.pid, &exit_code) != 0 ||
        exit_code != 17 || process_lookup(cycle_child.pid) != 0)
        return -17;

    /*
     * Direct process_unregister() must reject a cyclic registry before
     * searching for an absent target. Without the bounded registry preflight,
     * the pointer-to-pointer membership walk would never terminate.
     */
    static struct pros_process unregister_probe;
    if (process_init(&unregister_probe, 0x1006u,
                     PROS_SECURITY_LIMITED) != 0 ||
        address_space_destroy(&unregister_probe.address_space) != 0)
        return -58;
    unregister_probe.state = PROS_PROCESS_DEAD;
    struct pros_process *registry_tail = process_list;
    if (!registry_tail)
        return -59;
    while (registry_tail->next)
        registry_tail = registry_tail->next;
    registry_tail->next = process_list;
    int unregister_cycle_rc = process_unregister(&unregister_probe);
    registry_tail->next = 0;
    if (unregister_cycle_rc == 0 ||
        unregister_probe.object.refcount != 1u ||
        unregister_probe.address_space.root != 0 ||
        process_registry_validate(0, 0) != 0 ||
        object_release(&unregister_probe.object) != 0)
        return -60;

    /*
     * A dead process thread owns a real guarded kernel stack. Corrupt each
     * independently validated stack descriptor and the active TSS RSP0;
     * every rejected wait must leave the zombie and its address space intact.
     */
    static struct pros_process stack_child;
    static struct pros_thread stack_thread;
    static struct pros_thread stack_peer_thread;
    int32_t stack_exit = 0x4B4B4B4B;
    if (process_create(&parent, &stack_child, 1005u,
                       PROS_SECURITY_LIMITED) != 0 ||
        thread_init(&stack_thread, &stack_child, 1005u,
                    (uint64_t)(uintptr_t)process_selftest) != 0 ||
        thread_init(&stack_peer_thread, &stack_child, 1006u,
                    (uint64_t)(uintptr_t)process_selftest) != 0 ||
        process_exit(&stack_child, 29) != 0)
        return -36;

    const uint64_t stack_child_root =
        (uint64_t)(uintptr_t)stack_child.address_space.root;
    uint32_t stack_child_refs = stack_child.object.refcount;
    const uint64_t stack_base = (uint64_t)(uintptr_t)stack_thread.kernel_stack_base;

    /*
     * A corrupt process object header must be rejected by process_wait()
     * before handles, address-space mappings, thread stacks, or exit status
     * are changed. Restore the byte and prove the ordinary retry still works.
     */
    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -360;
    stack_child.object.reserved = 1u;
    int corrupt_header_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    stack_child.object.reserved = 0u;
    if (corrupt_header_wait_rc == 0 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        !stack_thread.kernel_stack_base ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -361;
    if (process_registry_validate(&stack_child, 1) != 0 ||
        process_lookup(stack_child.pid) != &stack_child)
        return -362;

    /*
     * process_wait() must validate the child's complete handle table before
     * it releases any stack or address-space resource. Keep one legitimate
     * self-handle so the process refcount invariant remains satisfied while
     * independently corrupting generation, reserved bits, and rights.
     */
    uint64_t reap_self_handle = handle_alloc(
        &stack_child.handles, &stack_child.object, PROSENJIT_CAP_READ);
    if (reap_self_handle == PROSENJIT_HANDLE_INVALID)
        return -363;
    struct pros_handle_entry *reap_handle_entry =
        &stack_child.handles.entries[1];
    uint16_t reap_handle_generation = reap_handle_entry->generation;
    uint16_t reap_handle_reserved = reap_handle_entry->reserved;
    uint64_t reap_handle_rights = reap_handle_entry->rights;
    uint32_t reap_handle_refs = stack_child.object.refcount;
    /* Include the legitimate self-handle in later unchanged-state snapshots. */
    stack_child_refs = reap_handle_refs;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -3640;
    reap_handle_entry->generation = 0u;
    int bad_generation_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    reap_handle_entry->generation = reap_handle_generation;
    if (bad_generation_wait_rc != -3 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        stack_child.object.refcount != reap_handle_refs ||
        stack_child.address_space.root != (void *)(uintptr_t)stack_child_root ||
        !stack_thread.kernel_stack_base ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -364;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -3650;
    reap_handle_entry->reserved = 1u;
    int bad_reserved_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    reap_handle_entry->reserved = reap_handle_reserved;
    if (bad_reserved_wait_rc != -3 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        stack_child.object.refcount != reap_handle_refs ||
        stack_child.address_space.root != (void *)(uintptr_t)stack_child_root ||
        !stack_thread.kernel_stack_base ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -365;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -3660;
    reap_handle_entry->rights = UINT64_MAX;
    int bad_rights_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    reap_handle_entry->rights = reap_handle_rights;
    if (bad_rights_wait_rc != -3 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        stack_child.object.refcount != reap_handle_refs ||
        stack_child.address_space.root != (void *)(uintptr_t)stack_child_root ||
        !stack_thread.kernel_stack_base ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -366;

    /*
     * Two child handles may legitimately reference the same external object.
     * If its reference count is corrupted below the number of table entries,
     * close-all preflight must reject before releasing any process resource.
     * Restoring the count must allow the same zombie to be reaped, releasing
     * both duplicate references exactly once.
     */
    static struct pros_object duplicate_handle_object;
    object_init(&duplicate_handle_object, PROS_OBJECT_FILE);
    uint64_t duplicate_handle_a = handle_alloc(
        &stack_child.handles, &duplicate_handle_object, PROSENJIT_CAP_READ);
    uint64_t duplicate_handle_b = handle_alloc(
        &stack_child.handles, &duplicate_handle_object, PROSENJIT_CAP_READ);
    uint32_t duplicate_handle_refs = duplicate_handle_object.refcount;
    if (duplicate_handle_a == PROSENJIT_HANDLE_INVALID ||
        duplicate_handle_b == PROSENJIT_HANDLE_INVALID ||
        duplicate_handle_a == duplicate_handle_b ||
        duplicate_handle_refs != 3u)
        return -367;
    uint8_t duplicate_object_before[sizeof(struct pros_object)];
    const uint8_t *duplicate_object_source =
        (const uint8_t *)&duplicate_handle_object;
    for (uint32_t byte = 0u; byte < sizeof(duplicate_handle_object); ++byte)
        duplicate_object_before[byte] = duplicate_object_source[byte];
    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -3680;
    duplicate_handle_object.refcount = 1u;
    int duplicate_underflow_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    duplicate_handle_object.refcount = duplicate_handle_refs;
    int duplicate_object_unchanged = 1;
    const uint8_t *duplicate_after_bytes =
        (const uint8_t *)&duplicate_handle_object;
    for (uint32_t byte = 0u; byte < sizeof(duplicate_handle_object); ++byte)
        if (duplicate_object_before[byte] != duplicate_after_bytes[byte])
            duplicate_object_unchanged = 0;
    if (duplicate_underflow_wait_rc != -3 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        stack_child.object.refcount != stack_child_refs ||
        stack_child.address_space.root != (void *)(uintptr_t)stack_child_root ||
        !stack_thread.kernel_stack_base ||
        duplicate_handle_object.refcount != duplicate_handle_refs ||
        !duplicate_object_unchanged ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -368;

    const uint64_t stack_size = stack_thread.kernel_stack_size;
    const uint32_t stack_slot = stack_thread.kernel_stack_slot;
    const uint64_t stack_page0 = stack_thread.kernel_stack_pages[0];
    enum { REAP_TEST_STACK_PAGE_COUNT =
        sizeof(((struct pros_thread *)0)->kernel_stack_pages) / sizeof(uint64_t) };
    /*
     * Exercise the aggregate paging transaction with two complete stacks.
     * Corrupt only the final expected mapping: rejection must happen before
     * any earlier PTE is cleared or any owned page is freed.
     */
    uint64_t reap_test_virtual[2u * REAP_TEST_STACK_PAGE_COUNT];
    uint64_t reap_test_expected[2u * REAP_TEST_STACK_PAGE_COUNT];
    uint64_t reap_test_allocated[2u * REAP_TEST_STACK_PAGE_COUNT];
    struct pros_thread *reap_test_threads[2] = {
        &stack_thread, &stack_peer_thread
    };
    uint32_t reap_test_index = 0u;
    for (uint32_t t = 0u; t < 2u; ++t) {
        uint64_t base = (uint64_t)(uintptr_t)reap_test_threads[t]->kernel_stack_base;
        for (uint32_t p = 0u; p < REAP_TEST_STACK_PAGE_COUNT; ++p) {
            reap_test_virtual[reap_test_index] =
                base + (uint64_t)p * PROSENJIT_PAGE_SIZE;
            reap_test_expected[reap_test_index] =
                reap_test_threads[t]->kernel_stack_pages[p];
            reap_test_allocated[reap_test_index] =
                reap_test_threads[t]->kernel_stack_pages[p];
            ++reap_test_index;
        }
    }
    const uint64_t final_expected =
        reap_test_expected[reap_test_index - 1u];
    reap_test_expected[reap_test_index - 1u] =
        final_expected ^ PROSENJIT_PAGE_SIZE;
    if (paging_unmap_pages_expected_and_free(
            reap_test_virtual, reap_test_expected, reap_test_index,
            reap_test_allocated, reap_test_index) == 0) {
        reap_test_expected[reap_test_index - 1u] = final_expected;
        return -56;
    }
    reap_test_expected[reap_test_index - 1u] = final_expected;
    for (uint32_t i = 0u; i < reap_test_index; ++i) {
        uint64_t actual = 0u;
        if (paging_query_physical_checked(reap_test_virtual[i], &actual) != 0 ||
            actual != reap_test_expected[i])
            return -57;
    }

    /* Inject both live-RSP and TSS.RSP0 aliases into the read-only reap gate. */
    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -440;
    int reap_context_rc = thread_process_reap_context_selftest(&stack_child);
    if (reap_context_rc != 0 ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -44;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -370;
    stack_thread.kernel_stack_slot = 64u;
    int bad_slot_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    stack_thread.kernel_stack_slot = stack_slot;
    if (bad_slot_wait_rc != -3 || stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -37;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -380;
    stack_thread.kernel_stack_pages[0] = 0u;
    int bad_stack_page_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    stack_thread.kernel_stack_pages[0] = stack_page0;
    if (bad_stack_page_wait_rc != -3 || stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -38;

    /*
     * Two distinct thread records must never claim the same physical stack
     * page. The global registry preflight must reject this cross-record alias
     * before either stack can be released.
     */
    const uint64_t peer_page0 = stack_peer_thread.kernel_stack_pages[0];
    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -430;
    stack_peer_thread.kernel_stack_pages[0] = stack_page0;
    int duplicate_stack_page_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    stack_peer_thread.kernel_stack_pages[0] = peer_page0;
    if (duplicate_stack_page_wait_rc != -3 || stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -43;

    if (process_lifecycle_graph_snapshot_begin(&stack_child) != 0)
        return -390;
    stack_thread.kernel_stack_size = UINT64_MAX;
    int bad_stack_size_wait_rc =
        process_wait(&parent, stack_child.pid, &stack_exit);
    stack_thread.kernel_stack_size = stack_size;
    if (bad_stack_size_wait_rc != -3 || stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -39;

    uint64_t saved_rsp0 = cpu_get_kernel_stack();
    uint64_t child_stack_top = stack_base + stack_size;
    if (!saved_rsp0 || process_lifecycle_graph_snapshot_begin(&stack_child) != 0 ||
        cpu_set_kernel_stack(child_stack_top) != 0)
        return -40;
    int32_t tss_wait_rc = process_wait(&parent, stack_child.pid, &stack_exit);
    int tss_restore_rc = cpu_set_kernel_stack(saved_rsp0);
    if (tss_wait_rc != -3 || tss_restore_rc != 0 ||
        stack_exit != 0x4B4B4B4B ||
        stack_child.state != PROS_PROCESS_ZOMBIE ||
        (uint64_t)(uintptr_t)stack_child.address_space.root != stack_child_root ||
        stack_child.object.refcount != stack_child_refs ||
        process_lookup(stack_child.pid) != &stack_child ||
        !process_lifecycle_graph_snapshot_matches(&stack_child))
        return -41;

    if (process_wait(&parent, stack_child.pid, &stack_exit) != 0 ||
        stack_exit != 29 || process_lookup(stack_child.pid) != 0 ||
        stack_child.address_space.root != 0 ||
        stack_child.object.refcount != 0 ||
        stack_thread.kernel_stack_base != 0 ||
        stack_thread.kernel_stack_pages[0] != 0u ||
        stack_thread.registry_next != 0 ||
        stack_peer_thread.kernel_stack_base != 0 ||
        stack_peer_thread.kernel_stack_pages[0] != 0u ||
        stack_peer_thread.registry_next != 0 ||
        duplicate_handle_object.refcount != 1u)
        return -42;
    if (object_release(&duplicate_handle_object) != 0 ||
        duplicate_handle_object.refcount != 0u ||
        duplicate_handle_object.type != PROS_OBJECT_NONE)
        return -369;

    parent.quarantined = 1u;
    parent.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&parent, 7) != 0 ||
        parent.quarantined ||
        parent.quarantine_previous_state != 0u ||
        process_state(&parent) != PROS_PROCESS_ZOMBIE)
        return -10;

    if (process_wait(&parent, child.pid, &exit_code) == 0)
        return -11;
    if (process_wait(&parent, parent.pid, &exit_code) == 0)
        return -12;
    if (process_release_resources(&parent) != 0)
        return -13;
    parent.state = PROS_PROCESS_DEAD;
    if (process_unregister(&parent) != 0)
        return -14;

    /*
     * Direct unregister must not bypass the parent-lifetime rule, even when
     * the child is already DEAD. The child may then be unregistered first.
     */
    static struct pros_process unregister_parent;
    static struct pros_process unregister_child;
    if (process_create(0, &unregister_parent, 1010u,
                       PROS_SECURITY_SUPER) != 0 ||
        process_create(&unregister_parent, &unregister_child, 1011u,
                       PROS_SECURITY_LIMITED) != 0)
        return -52;
    unregister_parent.state = PROS_PROCESS_DEAD;
    unregister_child.state = PROS_PROCESS_DEAD;
    if (process_release_resources(&unregister_parent) != 0 ||
        process_unregister(&unregister_parent) == 0)
        return -53;
    if (process_release_resources(&unregister_child) != 0 ||
        process_unregister(&unregister_child) != 0)
        return -54;
    if (process_unregister(&unregister_parent) != 0)
        return -55;

    /*
     * A DEAD process with released resources still must not be unregistered
     * when its own object header is corrupt. The registry membership and final
     * object reference must survive rejection, allowing a clean retry.
     */
    static struct pros_process metadata_unregister_probe;
    if (process_create(0, &metadata_unregister_probe, 1013u,
                       PROS_SECURITY_SUPER) != 0)
        return -581;
    metadata_unregister_probe.state = PROS_PROCESS_DEAD;
    if (process_release_resources(&metadata_unregister_probe) != 0)
        return -582;
    metadata_unregister_probe.object.reserved = 1u;
    if (process_unregister(&metadata_unregister_probe) == 0 ||
        metadata_unregister_probe.object.refcount != 1u ||
        process_lookup(1013u) != 0) {
        metadata_unregister_probe.object.reserved = 0u;
        return -583;
    }
    metadata_unregister_probe.object.reserved = 0u;
    if (process_unregister(&metadata_unregister_probe) != 0 ||
        process_lookup(1013u) != 0)
        return -584;

    /*
     * Direct unregister must reject a cyclic global thread registry without
     * consuming the DEAD process's final object reference. A clean retry
     * after the fixture restores the registry must then succeed.
     */
    static struct pros_process registry_cycle_process;
    if (process_create(0, &registry_cycle_process, 1012u,
                       PROS_SECURITY_SUPER) != 0)
        return -56;
    registry_cycle_process.state = PROS_PROCESS_DEAD;
    if (process_release_resources(&registry_cycle_process) != 0 ||
        thread_process_unregister_registry_cycle_selftest(
            &registry_cycle_process) != 0)
        return -57;
    if (process_unregister(&registry_cycle_process) != 0)
        return -58;

    return 0;
}
