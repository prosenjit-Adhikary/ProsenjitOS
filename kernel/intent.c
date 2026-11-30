#include "intent.h"
#include "process.h"
#include "thread.h"
#include "ipc.h"
#include "health.h"
#include "timer.h"
#include "security_file.h"
#include "sha512.h"
#include "ed25519_field.h"
#include "ed25519_point.h"
#include "ed25519_scalar.h"
#include "ed25519_scalar.h"
#include "security_signature.h"
#include "security_provider.h"
#include "security_admission.h"
#include "security_quarantine.h"
#include "security_exec.h"
#include "security_monitor.h"
#include "security_hardening.h"
#include "vfs.h"
#include "partition.h"


static uint64_t next_intent_id = 1;
static uint64_t ledger_sequence;
static uint64_t ledger_count_value;
static struct pros_reason_record ledger[PROS_REASON_LEDGER_SIZE];

static int security_monitor_authorization_selftest(void);

static uint64_t intent_required_rights(uint32_t operation) {
    switch (operation) {
    case PROS_INTENT_READ: return PROSENJIT_CAP_READ;
    case PROS_INTENT_WRITE: return PROSENJIT_CAP_WRITE;
    case PROS_INTENT_EXECUTE: return PROSENJIT_CAP_EXECUTE;
    case PROS_INTENT_ADMIN: return PROSENJIT_CAP_ADMIN;
    case PROS_INTENT_TRANSFER: return PROSENJIT_CAP_TRANSFER;
    case PROS_INTENT_DUPLICATE: return PROSENJIT_CAP_DUPLICATE;
    default: return 0;
    }
}

static int ledger_record(const struct pros_process *process,
                          const struct pros_intent *intent,
                          uint64_t tid,
                          enum pros_security_decision decision,
                          uint32_t reason) {
    /*
     * Keep sequence 0 reserved as the initial state and make wraparound
     * explicit. A wrapped sequence would make audit ordering ambiguous.
     * This bounded ledger therefore stops recording rather than silently
     * reusing sequence numbers.
     */
    if (ledger_sequence == UINT64_MAX)
        return -1;

    uint64_t slot = ledger_sequence % PROS_REASON_LEDGER_SIZE;
    struct pros_reason_record *r = &ledger[slot];
    r->sequence = ledger_sequence++;
    r->tick = timer_ticks();
    r->pid = process ? process->pid : 0;
    r->tid = tid;
    r->intent_id = intent ? intent->id : 0;
    r->handle = intent ? intent->handle : 0;
    r->requested_rights = intent ? intent->requested_rights : 0;
    r->operation = intent ? intent->operation : 0;
    r->object_type = intent ? (uint16_t)intent->object_type : 0;
    r->decision = (uint8_t)decision;
    r->reason = (uint8_t)reason;
    if (ledger_count_value < PROS_REASON_LEDGER_SIZE) ++ledger_count_value;
    (void)pros_health_record_security(
        0x53454341u,
        ((uint32_t)decision << 16) | (uint32_t)reason,
        r->intent_id);
    return 0;
}

int security_manager_init(void) {
    /*
     * Keep the last failing security/filesystem self-test observable by the
     * boot diagnostics.  Several filesystem self-tests intentionally return
     * negative, subsystem-specific codes; collapsing those through a small
     * wrapper code made a real boot failure difficult to identify.
     */
    int rc;
    rc = pros_file_security_selftest(); if (rc != 0) return -1000 + rc;
    rc = pros_sha512_selftest(); if (rc != 0) return -1100 + rc;
    rc = pros_ed25519_fe_selftest(); if (rc != 0) return -1200 + rc;
    rc = pros_ed25519_point_selftest(); if (rc != 0) return -1300 + rc;
    rc = pros_ed25519_scalar_selftest(); if (rc != 0) return -1400 + rc;
    rc = pros_security_signature_selftest(); if (rc != 0) return -1500 + rc;
    rc = pros_security_provider_selftest(); if (rc != 0) return -2000 + rc;
    rc = pros_file_admission_selftest(); if (rc != 0) return -3000 + rc;
    rc = vfs_security_selftest(); if (rc != 0) return -4000 + rc;
    rc = pros_security_quarantine_selftest(); if (rc != 0) return -9000 + rc;
    rc = pros_security_exec_selftest(); if (rc != 0) return -10000 + rc;
    rc = pros_security_monitor_selftest(); if (rc != 0) return -11000 + rc;
    rc = security_quarantine_selftest(); if (rc != 0) return -11500 + rc;
    rc = pros_security_hardening_init(); if (rc != 0) return -12000 + rc;
    rc = pros_security_hardening_selftest(); if (rc != 0) return -13000 + rc;
    next_intent_id = 1;
    /*
     * Sequence zero is reserved as the never-written state. Start the first
     * audit record at one so the sentinel and real sequence numbers cannot
     * be confused by consumers of the ledger.
     */
    ledger_sequence = 1;
    ledger_count_value = 0;
    for (uint32_t i = 0; i < PROS_REASON_LEDGER_SIZE; ++i)
        ledger[i].sequence = UINT64_MAX;

    rc = security_monitor_authorization_selftest();
    if (rc != 0) return -14000 + rc;

    /* The self-test exercises the live audit path; restore clean counters. */
    next_intent_id = 1;
    ledger_sequence = 1;
    ledger_count_value = 0;
    for (uint32_t i = 0; i < PROS_REASON_LEDGER_SIZE; ++i)
        ledger[i].sequence = UINT64_MAX;
    return 0;
}

uint64_t security_next_intent_id(void) {
    /*
     * Intent IDs are security-audit references. Zero is reserved, and a
     * wrapped counter must never silently recreate an ID still represented
     * by the bounded reason ledger.
     */
    for (uint32_t probe = 0u;
         probe < PROS_REASON_LEDGER_SIZE + 1u; ++probe) {
        uint64_t id = next_intent_id++;
        if (id == 0u)
            continue;

        int collision = 0;
        for (uint32_t i = 0u; i < PROS_REASON_LEDGER_SIZE; ++i) {
            if (ledger[i].sequence != UINT64_MAX &&
                ledger[i].intent_id == id) {
                collision = 1;
                break;
            }
        }
        if (!collision)
            return id;
    }

    /*
     * The bounded ledger has no free audit namespace. Fail closed rather
     * than returning an ambiguous identifier.
     */
    return 0u;
}

int security_make_intent(struct pros_intent *intent,
                         uint32_t operation,
                         uint16_t object_type,
                         uint64_t handle,
                         uint64_t requested_rights) {
    if (!intent || operation < PROS_INTENT_READ ||
        operation > PROS_INTENT_DUPLICATE || object_type == PROS_OBJECT_NONE ||
        handle == PROSENJIT_HANDLE_INVALID || requested_rights == 0 ||
        (requested_rights & ~PROSENJIT_CAP_RIGHTS_ALL) != 0)
        return -1;
    intent->id = security_next_intent_id();
    if (intent->id == 0u)
        return -2;
    intent->operation = operation;
    intent->object_type = object_type;
    intent->handle = handle;
    intent->requested_rights = requested_rights;
    intent->tick = timer_ticks();
    return 0;
}

static uint64_t security_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void security_irq_restore(uint64_t flags) {
    if (flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

int security_quarantine(struct pros_process *process) {
    if (!process)
        return -1;

    uint64_t irq_flags = security_irq_save();
    /*
     * Revalidate only after disabling local interrupts. Otherwise a timer
     * preemption could let process_exit() publish ZOMBIE between the first
     * state check and this transition, after which quarantine could mark an
     * already-exited process as quarantined.
     */
    uint32_t previous_state = process_state(process);
    if (previous_state != PROS_PROCESS_READY &&
        previous_state != PROS_PROCESS_RUNNING &&
        previous_state != PROS_PROCESS_BLOCKED) {
        security_irq_restore(irq_flags);
        return -1;
    }

    /* Repeated quarantine is idempotent and preserves the original snapshot. */
    if (process->quarantined) {
        security_irq_restore(irq_flags);
        return 0;
    }
    /*
     * Snapshot/unlink every process-owned runnable thread before publishing
     * the process quarantine flag. Interrupts remain disabled across both
     * transitions so the local scheduler cannot requeue a thread in between.
     */
    if (thread_quarantine_process(process) != 0) {
        security_irq_restore(irq_flags);
        return -2;
    }

    if (previous_state == PROS_PROCESS_RUNNING ||
        previous_state == PROS_PROCESS_READY)
        process->quarantine_previous_state = (uint8_t)previous_state + 1u;
    else
        process->quarantine_previous_state = 0u;

    process->quarantined = 1u;
    if (previous_state == PROS_PROCESS_RUNNING ||
        previous_state == PROS_PROCESS_READY)
        process->state = PROS_PROCESS_BLOCKED;

    security_irq_restore(irq_flags);
    return 0;
}

int security_clear_quarantine(struct pros_process *process) {
    if (!process)
        return -1;

    uint64_t irq_flags = security_irq_save();
    /*
     * As with quarantine entry, validate lifecycle state inside the
     * interrupt-disabled section. A preemption between an unlocked check and
     * the transition could otherwise clear quarantine on a ZOMBIE process.
     */
    uint32_t current_state = process_state(process);
    if (current_state != PROS_PROCESS_READY &&
        current_state != PROS_PROCESS_RUNNING &&
        current_state != PROS_PROCESS_BLOCKED) {
        security_irq_restore(irq_flags);
        return -1;
    }
    if (!process->quarantined) {
        security_irq_restore(irq_flags);
        return -1;
    }

    uint8_t previous_state = process->quarantine_previous_state;
    process->quarantined = 0u;
    if (previous_state != 0u)
        process->state = (uint32_t)previous_state - 1u;

    /*
     * Restore the process state first so thread_enqueue()/thread_wake() see
     * the process as eligible. The helper preflights queue ownership and
     * rolls back its own publications if any enqueue fails.
     */
    if (thread_unquarantine_process(process) != 0) {
        process->quarantined = 1u;
        process->state = PROS_PROCESS_BLOCKED;
        security_irq_restore(irq_flags);
        return -2;
    }

    process->quarantine_previous_state = 0u;
    security_irq_restore(irq_flags);
    return 0;
}

int security_is_quarantined(const struct pros_process *process) {
    return process && process->quarantined != 0;
}

int security_quarantine_selftest(void) {
    struct pros_process process = {0};

    /*
     * process_state() intentionally treats an uninitialized process object as
     * DEAD. Use a real initialized process so this test exercises quarantine
     * transitions rather than failing the live-object guard.
     */
    if (process_init(&process, 0x5151u, PROS_SECURITY_LIMITED) != 0)
        return -12;
    process.state = PROS_PROCESS_READY;
    if (security_quarantine(&process) != 0 ||
        !process.quarantined ||
        process.state != PROS_PROCESS_BLOCKED ||
        process.quarantine_previous_state != (PROS_PROCESS_READY + 1u))
        return -1;
    /* A repeated quarantine must preserve the saved READY state. */
    if (security_quarantine(&process) != 0 ||
        process.quarantine_previous_state != (PROS_PROCESS_READY + 1u) ||
        process.state != PROS_PROCESS_BLOCKED)
        return -11;
    if (security_clear_quarantine(&process) != 0 ||
        process.quarantined ||
        process.state != PROS_PROCESS_READY ||
        process.quarantine_previous_state != 0u)
        return -2;
    if (security_clear_quarantine(&process) == 0)
        return -3;

    process.state = PROS_PROCESS_RUNNING;
    if (security_quarantine(&process) != 0 ||
        process.state != PROS_PROCESS_BLOCKED ||
        process.quarantine_previous_state != (PROS_PROCESS_RUNNING + 1u))
        return -4;
    if (security_clear_quarantine(&process) != 0 ||
        process.state != PROS_PROCESS_RUNNING ||
        process.quarantine_previous_state != 0u)
        return -5;

    process.state = PROS_PROCESS_BLOCKED;
    if (security_quarantine(&process) != 0 ||
        process.state != PROS_PROCESS_BLOCKED ||
        process.quarantine_previous_state != 0u)
        return -6;
    if (security_clear_quarantine(&process) != 0 ||
        process.state != PROS_PROCESS_BLOCKED ||
        process.quarantine_previous_state != 0u)
        return -7;

    process.state = PROS_PROCESS_NEW;
    if (security_quarantine(&process) == 0)
        return -8;
    process.state = PROS_PROCESS_ZOMBIE;
    if (security_quarantine(&process) == 0)
        return -9;
    process.state = PROS_PROCESS_DEAD;
    if (security_quarantine(&process) == 0)
        return -10;

    if (address_space_destroy(&process.address_space) != 0 ||
        object_release(&process.object) != 0)
        return -13;

    /*
     * Exercise the live scheduler/IPC integration: READY and RUNNING threads
     * must be parked then restored; ordinary BLOCKED stays blocked; an IPC
     * waiter with a message queued during quarantine is retried after clear.
     */
    {
        struct pros_process threaded_process = {0};
        struct pros_thread ready_thread = {0};
        struct pros_thread running_thread = {0};
        struct pros_thread ipc_thread = {0};
        struct pros_thread ipc_thread2 = {0};
        struct pros_thread ordinary_blocked_thread = {0};
        struct pros_ipc_channel channel;
        uint64_t runnable_before = thread_runnable_count();
        int threaded_result = 0;
        int process_initialized = 0;

        if (process_init(&threaded_process, 0x5152u,
                         PROS_SECURITY_LIMITED) != 0)
            return -14;
        process_initialized = 1;
        threaded_process.state = PROS_PROCESS_READY;

        if (ipc_channel_init(&channel) != PROSENJIT_IPC_OK ||
            thread_init(&ready_thread, &threaded_process, 0x51520001u,
                        (uint64_t)(uintptr_t)security_quarantine_selftest) != 0 ||
            thread_init(&running_thread, &threaded_process, 0x51520002u,
                        (uint64_t)(uintptr_t)security_quarantine_selftest) != 0 ||
            thread_init(&ipc_thread, &threaded_process, 0x51520003u,
                        (uint64_t)(uintptr_t)security_quarantine_selftest) != 0 ||
            thread_init(&ipc_thread2, &threaded_process, 0x51520005u,
                        (uint64_t)(uintptr_t)security_quarantine_selftest) != 0 ||
            thread_init(&ordinary_blocked_thread, &threaded_process,
                        0x51520004u,
                        (uint64_t)(uintptr_t)security_quarantine_selftest) != 0 ||
            thread_set_state(&ready_thread, PROS_THREAD_READY) != 0 ||
            thread_enqueue(&ready_thread) != 0 ||
            thread_set_state(&running_thread, PROS_THREAD_RUNNING) != 0 ||
            thread_set_state(&ipc_thread, PROS_THREAD_BLOCKED) != 0 ||
            thread_set_state(&ipc_thread2, PROS_THREAD_BLOCKED) != 0 ||
            thread_set_state(&ordinary_blocked_thread,
                             PROS_THREAD_BLOCKED) != 0) {
            threaded_result = -15;
            goto threaded_cleanup;
        }

        ipc_thread.wait_channel = &channel;
        ipc_thread2.wait_channel = &channel;
        channel.waiters[0] = &ipc_thread;
        channel.waiters[1] = &ipc_thread2;
        channel.waiter_count = 2u;

        if (thread_runnable_count() != runnable_before + 2u ||
            security_quarantine(&threaded_process) != 0 ||
            threaded_process.state != PROS_PROCESS_BLOCKED ||
            ready_thread.state != PROS_THREAD_BLOCKED ||
            running_thread.state != PROS_THREAD_BLOCKED ||
            thread_runnable_count() != runnable_before) {
            threaded_result = -16;
            goto threaded_cleanup;
        }

        {
            const uint8_t message = 0x5Au;
            if (ipc_channel_send(&channel, &message, sizeof(message)) !=
                    PROSENJIT_IPC_OK ||
                channel.count != 1u || channel.waiter_count != 2u ||
                ipc_thread.state != PROS_THREAD_BLOCKED ||
                ipc_thread2.state != PROS_THREAD_BLOCKED ||
                ipc_thread.wait_channel != &channel ||
                ipc_thread2.wait_channel != &channel) {
                threaded_result = -17;
                goto threaded_cleanup;
            }
        }

        if (security_clear_quarantine(&threaded_process) != 0 ||
            threaded_process.quarantined ||
            threaded_process.state != PROS_PROCESS_READY ||
            ready_thread.state != PROS_THREAD_READY ||
            running_thread.state != PROS_THREAD_READY ||
            ipc_thread.state != PROS_THREAD_READY ||
            ipc_thread2.state != PROS_THREAD_BLOCKED ||
            ordinary_blocked_thread.state != PROS_THREAD_BLOCKED ||
            ipc_thread.wait_channel != 0 ||
            ipc_thread2.wait_channel != &channel ||
            channel.waiter_count != 1u ||
            channel.waiters[0] != &ipc_thread2 || channel.count != 1u ||
            thread_runnable_count() != runnable_before + 3u) {
            threaded_result = -18;
            goto threaded_cleanup;
        }

threaded_cleanup:
        if (process_initialized) {
            if (thread_terminate_process(&threaded_process) != 0 &&
                threaded_result == 0)
                threaded_result = -19;
            if (thread_reap_process(&threaded_process) != 0 &&
                threaded_result == 0)
                threaded_result = -20;
            if (address_space_destroy(&threaded_process.address_space) != 0 &&
                threaded_result == 0)
                threaded_result = -21;
            if (object_release(&threaded_process.object) != 0 &&
                threaded_result == 0)
                threaded_result = -22;
        }
        if (thread_runnable_count() != runnable_before &&
            threaded_result == 0)
            threaded_result = -23;
        if (threaded_result != 0)
            return threaded_result;
    }
    return 0;
}


enum pros_security_decision security_authorize(
    struct pros_process *process,
    const struct pros_intent *intent,
    uint64_t tid,
    uint64_t *reason_out) {
    uint32_t reason = PROS_REASON_NONE;
    enum pros_security_decision decision = PROS_DECISION_DENY;
    int quarantine_applied_here = 0;

    if (!process || process_state(process) == PROS_PROCESS_DEAD ||
        process_state(process) == PROS_PROCESS_ZOMBIE) {
        reason = PROS_REASON_PROCESS_INVALID;
        goto record;
    }
    if (pros_security_hardening_ready() &&
        pros_security_hardening_check_process(process) != 0) {
        pros_security_hardening_note_violation(2u, process->pid);
        reason = PROS_REASON_POLICY_RESTRICTED;
        goto record;
    }
    if (process->quarantined) {
        reason = PROS_REASON_PROCESS_QUARANTINED;
        decision = PROS_DECISION_QUARANTINE;
        goto record;
    }
    if (!intent || intent->id == 0 || intent->requested_rights == 0) {
        reason = PROS_REASON_INTENT_INVALID;
        goto record;
    }

    {
        uint64_t required = intent_required_rights(intent->operation);
        uint64_t check_rights = intent->requested_rights;

        if (intent->operation == PROS_INTENT_DUPLICATE ||
            intent->operation == PROS_INTENT_TRANSFER) {
            if (required == 0) {
                reason = PROS_REASON_POLICY_RESTRICTED;
                goto record;
            }
            check_rights |= required;
        } else if (required == 0 ||
                   (intent->requested_rights & required) != required) {
            reason = PROS_REASON_POLICY_RESTRICTED;
            goto record;
        }

        if (handle_check(&process->handles, intent->handle,
                         check_rights,
                         (uint16_t)intent->object_type) != 0) {
            reason = PROS_REASON_CAPABILITY_MISSING;
            if (intent->operation == PROS_INTENT_ADMIN ||
                (intent->requested_rights & PROSENJIT_CAP_ADMIN) != 0) {
                decision = PROS_DECISION_QUARANTINE;
                reason = PROS_REASON_QUARANTINE_REQUEST;
            }
            goto record;
        }
        if ((intent->requested_rights & ~process->capability_policy) != 0) {
            reason = PROS_REASON_POLICY_RESTRICTED;
            goto record;
        }
    }

    decision = PROS_DECISION_ALLOW;
    reason = PROS_REASON_ALLOWED;

record:
    /*
     * A quarantine decision is an enforcement action, not merely an audit
     * label. Apply it before committing the decision to the ledger, while
     * remembering whether this authorization call changed the process state.
     * Pre-existing quarantine must never be rolled back by an audit failure.
     */
    if (decision == PROS_DECISION_QUARANTINE &&
        !security_is_quarantined(process)) {
        if (security_quarantine(process) != 0) {
            decision = PROS_DECISION_DENY;
            reason = PROS_REASON_QUARANTINE_FAILED;
        } else {
            quarantine_applied_here = 1;
        }
    }

    /*
     * Every authorization decision must have an auditable reason record.
     * If the bounded ledger is exhausted, fail closed and expose the real
     * audit infrastructure failure rather than misreporting it as policy.
     */
    if (ledger_record(process, intent, tid, decision, reason) != 0) {
        if (quarantine_applied_here)
            (void)security_clear_quarantine(process);
        if (reason_out) *reason_out = PROS_REASON_AUDIT_UNAVAILABLE;
        return PROS_DECISION_DENY;
    }

    /*
     * A denied attempt to obtain ADMIN rights without a matching capability
     * is a high-confidence privilege-escalation signal. The authorization
     * path has already quarantined the process; feed the monitor the same
     * event so its score/action and the reason ledger agree.
     */
    if (process && reason == PROS_REASON_QUARANTINE_REQUEST) {
        const struct pros_security_event event = {
            .pid = process->pid,
            .timestamp = timer_ticks(),
            .type = PROS_SECURITY_EVENT_PRIVILEGE_ESCALATION,
            .severity = 2u
        };
        (void)pros_security_monitor_enforce(process, &event, 0);
    } else if (process && reason == PROS_REASON_POLICY_RESTRICTED) {
        /*
         * A rejected request that violates the operation/capability policy
         * is a monitor signal. One event contributes 70 points; repeated
         * violations cross the existing quarantine threshold. Keep the
         * authorization decision DENY even when monitoring adds quarantine.
         */
        const struct pros_security_event event = {
            .pid = process->pid,
            .timestamp = timer_ticks(),
            .type = PROS_SECURITY_EVENT_POLICY_VIOLATION,
            .severity = 1u
        };
        (void)pros_security_monitor_enforce(process, &event, 0);
    }

    if (reason_out) *reason_out = reason;
    return decision;
}

static int security_monitor_authorization_selftest(void) {
    const uint64_t pid = 0x534D4155u;
    struct pros_process process = {0};
    struct pros_intent intent;
    struct pros_security_monitor_state monitor_state;
    struct pros_reason_record latest;
    uint64_t reason = PROS_REASON_NONE;
    int result = 0;

    (void)pros_security_monitor_clear(pid);
    if (process_init(&process, pid, PROS_SECURITY_LIMITED) != 0)
        return -1;
    process.state = PROS_PROCESS_READY;

    if (security_make_intent(&intent, PROS_INTENT_ADMIN,
                             PROS_OBJECT_PROCESS, 1u,
                             PROSENJIT_CAP_ADMIN) != 0) {
        result = -2;
        goto cleanup;
    }
    if (security_authorize(&process, &intent, 1u, &reason) !=
            PROS_DECISION_QUARANTINE ||
        reason != PROS_REASON_QUARANTINE_REQUEST ||
        !security_is_quarantined(&process)) {
        result = -3;
        goto cleanup;
    }
    if (pros_security_monitor_get(pid, &monitor_state) != 0 ||
        monitor_state.pid != pid ||
        monitor_state.event_count != 1u ||
        monitor_state.score != 180u ||
        monitor_state.action != PROS_SECURITY_MONITOR_QUARANTINE) {
        result = -4;
        goto cleanup;
    }
    if (security_ledger_latest(&latest) != 0 ||
        latest.pid != pid ||
        latest.reason != PROS_REASON_QUARANTINE_REQUEST ||
        latest.decision != PROS_DECISION_QUARANTINE) {
        result = -5;
        goto cleanup;
    }

cleanup:
    if (security_is_quarantined(&process) &&
        security_clear_quarantine(&process) != 0 && result == 0)
        result = -6;
    (void)pros_security_monitor_clear(pid);
    if (address_space_destroy(&process.address_space) != 0 && result == 0)
        result = -7;
    if (object_release(&process.object) != 0 && result == 0)
        result = -8;
    if (result != 0)
        return result;

    /*
     * Policy violations are scored without quarantining on the first event.
     * The second independent denied request crosses the 100-point threshold
     * and must quarantine the same live process.
     */
    {
        const uint64_t policy_pid = pid + 1u;
        struct pros_process policy_process = {0};
        struct pros_security_monitor_state policy_state;
        struct pros_intent policy_intent;
        uint64_t policy_reason = PROS_REASON_NONE;

        (void)pros_security_monitor_clear(policy_pid);
        if (process_init(&policy_process, policy_pid,
                         PROS_SECURITY_LIMITED) != 0)
            return -9;
        policy_process.state = PROS_PROCESS_READY;

        if (security_make_intent(&policy_intent, PROS_INTENT_READ,
                                 PROS_OBJECT_PROCESS, 1u,
                                 PROSENJIT_CAP_WRITE) != 0) {
            result = -10;
            goto policy_cleanup;
        }
        if (security_authorize(&policy_process, &policy_intent, 2u,
                               &policy_reason) != PROS_DECISION_DENY ||
            policy_reason != PROS_REASON_POLICY_RESTRICTED ||
            pros_security_monitor_get(policy_pid, &policy_state) != 0 ||
            policy_state.score != 70u || policy_state.event_count != 1u ||
            policy_state.action != PROS_SECURITY_MONITOR_ALLOW ||
            security_is_quarantined(&policy_process)) {
            result = -11;
            goto policy_cleanup;
        }

        if (security_make_intent(&policy_intent, PROS_INTENT_READ,
                                 PROS_OBJECT_PROCESS, 1u,
                                 PROSENJIT_CAP_WRITE) != 0 ||
            security_authorize(&policy_process, &policy_intent, 3u,
                               &policy_reason) != PROS_DECISION_DENY ||
            policy_reason != PROS_REASON_POLICY_RESTRICTED ||
            pros_security_monitor_get(policy_pid, &policy_state) != 0 ||
            policy_state.score != 140u || policy_state.event_count != 2u ||
            policy_state.action != PROS_SECURITY_MONITOR_QUARANTINE ||
            !security_is_quarantined(&policy_process)) {
            result = -12;
            goto policy_cleanup;
        }

policy_cleanup:
        if (security_is_quarantined(&policy_process) &&
            security_clear_quarantine(&policy_process) != 0 && result == 0)
            result = -13;
        (void)pros_security_monitor_clear(policy_pid);
        if (address_space_destroy(&policy_process.address_space) != 0 &&
            result == 0)
            result = -14;
        if (object_release(&policy_process.object) != 0 && result == 0)
            result = -15;
    }
    return result;
}

uint64_t security_ledger_count(void) {
    return ledger_count_value;
}

int security_ledger_latest(struct pros_reason_record *record) {
    if (!record || ledger_count_value == 0) return -1;
    *record = ledger[(ledger_sequence - 1) % PROS_REASON_LEDGER_SIZE];
    return 0;
}
