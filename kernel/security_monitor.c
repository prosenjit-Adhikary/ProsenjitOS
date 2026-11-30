#include "security_monitor.h"
#include "health.h"
#include "intent.h"

#include <stdint.h>

static struct pros_security_monitor_state states[
    PROS_SECURITY_MONITOR_MAX_PROCESSES];

/* Distinguish the policy decision event from the action actually enforced. */
#define PROS_SECURITY_MONITOR_ENFORCEMENT_SOURCE 0x53444D45u

static void record_enforcement_result(
    uint64_t pid, enum pros_security_monitor_action action) {
    (void)pros_health_record_security(
        PROS_SECURITY_MONITOR_ENFORCEMENT_SOURCE,
        (uint32_t)action, pid);
}

static int enforcement_result_recorded(
    uint64_t pid, enum pros_security_monitor_action action) {
    struct pros_health_snapshot snapshot;
    struct pros_health_event event;

    if (pros_health_snapshot(&snapshot) != PROS_HEALTH_OK)
        return 0;
    for (uint32_t i = 0u; i < snapshot.event_count; ++i) {
        if (pros_health_get_event(i, &event) != PROS_HEALTH_OK)
            return 0;
        if (event.category == PROS_HEALTH_SECURITY &&
            event.source == PROS_SECURITY_MONITOR_ENFORCEMENT_SOURCE &&
            event.code == (uint32_t)action && event.value == pid)
            return 1;
    }
    return 0;
}

static uint32_t event_weight(enum pros_security_event_type type) {
    switch (type) {
    case PROS_SECURITY_EVENT_MASS_FILE_MODIFY: return 40u;
    case PROS_SECURITY_EVENT_PERSISTENCE_CHANGE: return 60u;
    case PROS_SECURITY_EVENT_PRIVILEGE_ESCALATION: return 90u;
    case PROS_SECURITY_EVENT_PROCESS_INJECTION: return 140u;
    case PROS_SECURITY_EVENT_SECURITY_TAMPER: return 180u;
    case PROS_SECURITY_EVENT_ABNORMAL_NETWORK: return 50u;
    case PROS_SECURITY_EVENT_CREDENTIAL_ACCESS: return 80u;
    case PROS_SECURITY_EVENT_POLICY_VIOLATION: return 70u;
    default: return 0u;
    }
}

static struct pros_security_monitor_state *find_state(uint64_t pid) {
    if (pid == 0u) return 0;
    for (uint32_t i = 0u; i < PROS_SECURITY_MONITOR_MAX_PROCESSES; ++i)
        if (states[i].active && states[i].pid == pid)
            return &states[i];
    return 0;
}

static struct pros_security_monitor_state *alloc_state(uint64_t pid) {
    for (uint32_t i = 0u; i < PROS_SECURITY_MONITOR_MAX_PROCESSES; ++i) {
        if (!states[i].active) {
            states[i].active = 1u;
            states[i].pid = pid;
            states[i].last_timestamp = 0u;
            states[i].score = 0u;
            states[i].event_count = 0u;
            states[i].action = PROS_SECURITY_MONITOR_ALLOW;
            return &states[i];
        }
    }
    return 0;
}

static enum pros_security_monitor_action decide(
    enum pros_security_event_type type, uint32_t score) {
    if (type == PROS_SECURITY_EVENT_SECURITY_TAMPER ||
        type == PROS_SECURITY_EVENT_PROCESS_INJECTION ||
        score >= PROS_SECURITY_MONITOR_BLOCK_SCORE)
        return PROS_SECURITY_MONITOR_BLOCK;
    if (score >= PROS_SECURITY_MONITOR_QUARANTINE_SCORE)
        return PROS_SECURITY_MONITOR_QUARANTINE;
    return PROS_SECURITY_MONITOR_ALLOW;
}

int pros_security_monitor_record(
    const struct pros_security_event *event,
    struct pros_security_monitor_state *state) {
    struct pros_security_monitor_state *current;
    uint32_t weight;
    uint32_t contribution;
    uint32_t severity;

    if (!event || event->pid == 0u ||
        event->type <= PROS_SECURITY_EVENT_NONE ||
        event->type > PROS_SECURITY_EVENT_POLICY_VIOLATION)
        return -1;

    weight = event_weight(event->type);
    if (weight == 0u) return -1;

    current = find_state(event->pid);
    if (!current) current = alloc_state(event->pid);
    if (!current) return -2;
    if (current->event_count != 0u &&
        event->timestamp < current->last_timestamp)
        return -3;

    /*
     * Severity is a bounded multiplier supplied by a trusted kernel
     * telemetry producer. Zero is normalized to one so an event can never
     * disappear merely because a producer omitted severity.
     */
    severity = event->severity == 0u ? 1u : event->severity;
    if (severity > PROS_SECURITY_MONITOR_MAX_SCORE / weight)
        contribution = PROS_SECURITY_MONITOR_MAX_SCORE;
    else
        contribution = weight * severity;

    if (current->score >
        PROS_SECURITY_MONITOR_MAX_SCORE - contribution)
        current->score = PROS_SECURITY_MONITOR_MAX_SCORE;
    else
        current->score += contribution;

    /*
     * event_count is telemetry state, not a security score. Saturate it
     * instead of allowing uint32 wrap to make a long-lived process appear
     * to have a small event history again.
     */
    if (current->event_count != UINT32_MAX)
        ++current->event_count;
    current->last_timestamp = event->timestamp;
    current->action = decide(event->type, current->score);

    (void)pros_health_record_security(
        0x53444D4Eu, (uint32_t)current->action,
        ((uint64_t)event->type << 32) | current->score);

    if (state) *state = *current;
    return (int)current->action;
}

int pros_security_monitor_enforce(
    struct pros_process *process,
    const struct pros_security_event *event,
    struct pros_security_monitor_state *state) {
    int action;

    if (!process || !event ||
        (process_state(process) != PROS_PROCESS_READY &&
         process_state(process) != PROS_PROCESS_RUNNING &&
         process_state(process) != PROS_PROCESS_BLOCKED) ||
        process->pid != event->pid)
        return -1;

    action = pros_security_monitor_record(event, state);
    if (action < 0)
        return action;

    if (action == PROS_SECURITY_MONITOR_QUARANTINE) {
        if (security_quarantine(process) != 0)
            return -2;
        record_enforcement_result(process->pid,
                                  PROS_SECURITY_MONITOR_QUARANTINE);
        return action;
    }

    if (action == PROS_SECURITY_MONITOR_BLOCK) {
        if (process_exit(process, -0x5344) != 0) {
            /*
             * Termination can be refused without making the target safe to
             * continue (for example, a parent with a live child). Preserve
             * the child and parent/child wait semantics, but fail closed for
             * the target by applying the scheduler-enforced quarantine.
             */
            if (security_quarantine(process) != 0)
                return -3;

            struct pros_security_monitor_state *current =
                find_state(process->pid);
            if (!current)
                return -4;
            current->action = PROS_SECURITY_MONITOR_QUARANTINE;
            if (state)
                *state = *current;
            record_enforcement_result(
                process->pid, PROS_SECURITY_MONITOR_QUARANTINE);
            return PROS_SECURITY_MONITOR_QUARANTINE;
        }
        record_enforcement_result(process->pid,
                                  PROS_SECURITY_MONITOR_BLOCK);
        return action;
    }

    return action;
}

int pros_security_monitor_get(
    uint64_t pid,
    struct pros_security_monitor_state *state) {
    struct pros_security_monitor_state *current = find_state(pid);
    if (!current || !state) return -1;
    *state = *current;
    return 0;
}

int pros_security_monitor_clear(uint64_t pid) {
    struct pros_security_monitor_state *current = find_state(pid);
    if (!current) return -1;
    current->active = 0u;
    current->action = PROS_SECURITY_MONITOR_ALLOW;
    current->score = 0u;
    current->event_count = 0u;
    return 0;
}

int pros_security_monitor_selftest(void) {
    struct pros_security_event event = {
        .pid = 0x9001u,
        .timestamp = 1u,
        .type = PROS_SECURITY_EVENT_MASS_FILE_MODIFY,
        .severity = 1u
    };
    struct pros_security_monitor_state state;

    (void)pros_security_monitor_clear(event.pid);

    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_ALLOW)
        return -1;

    event.type = PROS_SECURITY_EVENT_PERSISTENCE_CHANGE;
    event.timestamp = 2u;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_QUARANTINE)
        return -2;

    event.type = PROS_SECURITY_EVENT_PROCESS_INJECTION;
    event.timestamp = 3u;
    event.severity = 2u;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_BLOCK)
        return -3;

    if (state.score < PROS_SECURITY_MONITOR_BLOCK_SCORE ||
        state.event_count != 3u)
        return -4;

    if (pros_security_monitor_clear(event.pid) != 0 ||
        pros_security_monitor_get(event.pid, &state) == 0)
        return -5;

    event.pid = 0x9002u;
    event.timestamp = 10u;
    event.type = PROS_SECURITY_EVENT_MASS_FILE_MODIFY;
    event.severity = 1u;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_ALLOW)
        return -6;
    event.timestamp = 9u;
    if (pros_security_monitor_record(&event, &state) != -3)
        return -7;
    event.timestamp = 11u;
    event.severity = UINT32_MAX;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_BLOCK ||
        state.score != PROS_SECURITY_MONITOR_MAX_SCORE)
        return -8;
    (void)pros_security_monitor_clear(event.pid);

    /*
     * Saturated telemetry counters must remain saturated rather than wrap.
     * Seed one slot directly to UINT32_MAX and verify another event cannot
     * make the lifetime counter appear small again.
     */
    event.pid = 0x9003u;
    event.timestamp = 1u;
    event.type = PROS_SECURITY_EVENT_MASS_FILE_MODIFY;
    event.severity = 1u;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_ALLOW)
        return -9;
    {
        struct pros_security_monitor_state *internal = find_state(event.pid);
        if (!internal)
            return -10;
        internal->event_count = UINT32_MAX;
    }
    event.timestamp = 2u;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_ALLOW ||
        state.event_count != UINT32_MAX)
        return -11;
    (void)pros_security_monitor_clear(event.pid);

    /*
     * The monitor table is bounded. Verify exhaustion fails closed and that
     * releasing one lifetime immediately restores capacity.
     */
    for (uint32_t i = 0u; i < PROS_SECURITY_MONITOR_MAX_PROCESSES; ++i) {
        event.pid = 0xA000u + i;
        event.timestamp = 1u;
        event.type = PROS_SECURITY_EVENT_MASS_FILE_MODIFY;
        event.severity = 1u;
        if (pros_security_monitor_record(&event, &state) !=
            PROS_SECURITY_MONITOR_ALLOW)
            return -9;
    }
    event.pid = 0xB000u;
    if (pros_security_monitor_record(&event, &state) != -2)
        return -10;
    if (pros_security_monitor_clear(0xA000u) != 0)
        return -11;
    if (pros_security_monitor_record(&event, &state) !=
        PROS_SECURITY_MONITOR_ALLOW)
        return -12;

    for (uint32_t i = 0u; i < PROS_SECURITY_MONITOR_MAX_PROCESSES; ++i)
        (void)pros_security_monitor_clear(0xA000u + i);
    (void)pros_security_monitor_clear(0xB000u);

    /*
     * A BLOCK decision must not silently fail open when process_exit refuses
     * to terminate a parent that still owns a live child. The child remains
     * intact/reapable while the parent is scheduler-quarantined.
     */
    {
        struct pros_process parent = {0};
        struct pros_process child = {0};
        struct pros_security_event block_event = {
            .pid = 0xC001u,
            .timestamp = 1u,
            .type = PROS_SECURITY_EVENT_SECURITY_TAMPER,
            .severity = 1u
        };
        struct pros_security_monitor_state enforced_state;
        int child_created = 0;
        int parent_initialized = 0;
        int parent_registered = 0;
        int test_result = 0;
        int32_t child_exit = 0;

        (void)pros_security_monitor_clear(block_event.pid);
        if (process_init(&parent, block_event.pid,
                         PROS_SECURITY_LIMITED) != 0) {
            test_result = -13;
            goto enforcement_cleanup;
        }
        parent_initialized = 1;
        parent.state = PROS_PROCESS_READY;
        if (process_register(&parent) != 0) {
            test_result = -14;
            goto enforcement_cleanup;
        }
        parent_registered = 1;
        if (process_create(&parent, &child, 0xC002u,
                           PROS_SECURITY_LIMITED) != 0) {
            test_result = -14;
            goto enforcement_cleanup;
        }
        child_created = 1;

        if (pros_security_monitor_enforce(&parent, &block_event,
                                          &enforced_state) !=
                PROS_SECURITY_MONITOR_QUARANTINE ||
            !parent.quarantined ||
            process_state(&parent) != PROS_PROCESS_BLOCKED ||
            enforced_state.action != PROS_SECURITY_MONITOR_QUARANTINE ||
            process_state(&child) != PROS_PROCESS_READY ||
            !enforcement_result_recorded(
                parent.pid, PROS_SECURITY_MONITOR_QUARANTINE)) {
            test_result = -15;
            goto enforcement_cleanup;
        }

enforcement_cleanup:
        if (child_created) {
            if (process_exit(&child, -0xC002) != 0) {
                if (test_result == 0)
                    test_result = -16;
            } else if (process_wait(&parent, child.pid, &child_exit) != 0 ||
                       child_exit != -0xC002) {
                if (test_result == 0)
                    test_result = -17;
            }
        }
        if (parent_initialized && parent.quarantined &&
            security_clear_quarantine(&parent) != 0 && test_result == 0)
            test_result = -18;
        if (parent_initialized &&
            parent.address_space.root != 0 &&
            address_space_destroy(&parent.address_space) != 0 &&
            test_result == 0)
            test_result = -20;
        if (parent_registered) {
            parent.state = PROS_PROCESS_DEAD;
            if (process_unregister(&parent) != 0 && test_result == 0)
                test_result = -21;
        } else if (parent_initialized) {
            if (object_release(&parent.object) != 0 && test_result == 0)
                test_result = -21;
        }
        (void)pros_security_monitor_clear(block_event.pid);
        if (test_result != 0)
            return test_result;
    }

    /*
     * Also cover the ordinary BLOCK path: a process without live children
     * must be terminated, not quarantined, and the monitor must retain the
     * BLOCK action that was actually enforced.
     */
    {
        struct pros_process target = {0};
        struct pros_security_event block_event = {
            .pid = 0xC003u,
            .timestamp = 1u,
            .type = PROS_SECURITY_EVENT_PROCESS_INJECTION,
            .severity = 1u
        };
        struct pros_security_monitor_state enforced_state;
        int initialized = 0;
        int registered = 0;
        int block_result = 0;

        (void)pros_security_monitor_clear(block_event.pid);
        if (process_init(&target, block_event.pid,
                         PROS_SECURITY_LIMITED) != 0) {
            block_result = -22;
            goto normal_block_cleanup;
        }
        initialized = 1;
        target.state = PROS_PROCESS_READY;
        if (process_register(&target) != 0) {
            block_result = -23;
            goto normal_block_cleanup;
        }
        registered = 1;

        if (pros_security_monitor_enforce(&target, &block_event,
                                          &enforced_state) !=
                PROS_SECURITY_MONITOR_BLOCK ||
            process_state(&target) != PROS_PROCESS_ZOMBIE ||
            target.quarantined ||
            enforced_state.action != PROS_SECURITY_MONITOR_BLOCK ||
            !enforcement_result_recorded(
                target.pid, PROS_SECURITY_MONITOR_BLOCK)) {
            block_result = -24;
            goto normal_block_cleanup;
        }

normal_block_cleanup:
        if (initialized && target.state != PROS_PROCESS_ZOMBIE &&
            target.state != PROS_PROCESS_DEAD &&
            process_exit(&target, -0xC003) != 0 && block_result == 0)
            block_result = -25;
        if (initialized && target.address_space.root != 0 &&
            address_space_destroy(&target.address_space) != 0 &&
            block_result == 0)
            block_result = -26;
        if (registered) {
            target.state = PROS_PROCESS_DEAD;
            if (process_unregister(&target) != 0 && block_result == 0)
                block_result = -27;
        } else if (initialized) {
            if (object_release(&target.object) != 0 && block_result == 0)
                block_result = -28;
        }
        (void)pros_security_monitor_clear(block_event.pid);
        if (block_result != 0)
            return block_result;
    }

    return 0;
}
