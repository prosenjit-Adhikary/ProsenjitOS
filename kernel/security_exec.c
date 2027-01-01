#include "security_exec.h"

#include <stdint.h>
#include "security_quarantine.h"
#include "intent.h"
#include "process.h"

int pros_security_exec_admit(
    struct pros_process *process,
    const struct pros_file_admission_record *record,
    uint64_t timestamp,
    uint64_t *quarantine_id) {
    if (!process || !record || process_state(process) == PROS_PROCESS_DEAD ||
        process_state(process) == PROS_PROCESS_ZOMBIE)
        return -1;

    if (record->security.action == PROS_FILE_ALLOW)
        return PROS_SECURITY_EXEC_ALLOW;

    if (record->security.action == PROS_FILE_QUARANTINE) {
        uint64_t id = 0;
        if (pros_security_quarantine_add(process->pid, record, timestamp, &id) != 0)
            return -1;
        if (security_quarantine(process) != 0) {
            (void)pros_security_quarantine_release(id);
            return -1;
        }
        if (quarantine_id) *quarantine_id = id;
        return PROS_SECURITY_EXEC_QUARANTINE;
    }

    if (record->security.action == PROS_FILE_BLOCK)
        return PROS_SECURITY_EXEC_BLOCK;

    return -1;
}

static int security_exec_selftest_process_cleanup(
    struct pros_process *process, uint64_t quarantine_id)
{
    if (!process)
        return -1;
    if (quarantine_id != 0u)
        (void)pros_security_quarantine_release(quarantine_id);
    if (security_is_quarantined(process))
        (void)security_clear_quarantine(process);
    __atomic_store_n(&process->state, PROS_PROCESS_DEAD, __ATOMIC_RELEASE);
    if (address_space_destroy(&process->address_space) != 0)
        return -1;
    return process_unregister(process);
}

int pros_security_exec_selftest(void) {
    struct pros_process process;
    struct pros_process zombie_process;
    struct pros_file_admission_record record;
    struct pros_quarantine_entry entry;
    uint64_t quarantine_id = 0;

    /*
     * This policy self-test needs a live, registered READY process, but it
     * intentionally has no scheduler thread. Publish the fixture directly
     * after registration rather than weakening process_set_state()'s
     * production NEW->READY thread-publication requirement.
     */
    if (process_init(&process, 0x1001u, PROS_SECURITY_LIMITED) != 0)
        return -1;
    if (process_register(&process) != 0) {
        (void)address_space_destroy(&process.address_space);
        (void)object_release(&process.object);
        return -2;
    }
    __atomic_store_n(&process.state, PROS_PROCESS_READY, __ATOMIC_RELEASE);

    record.security.state = PROS_FILE_TRUSTED;
    record.security.action = PROS_FILE_ALLOW;
    record.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                               PROS_FILE_EVIDENCE_LOCAL_TRUST;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        record.sha256[i] = (uint8_t)i;

    if (pros_security_exec_admit(&process, &record, 1u, 0) !=
            PROS_SECURITY_EXEC_ALLOW ||
        security_is_quarantined(&process))
        goto fail;

    record.security.state = PROS_FILE_MALICIOUS;
    record.security.action = PROS_FILE_BLOCK;
    record.security.evidence = PROS_FILE_EVIDENCE_REPUTATION_MALICIOUS;
    if (pros_security_exec_admit(&process, &record, 2u, &quarantine_id) !=
            PROS_SECURITY_EXEC_BLOCK ||
        quarantine_id != 0u ||
        security_is_quarantined(&process))
        goto fail;

    record.security.state = PROS_FILE_SUSPICIOUS;
    record.security.action = PROS_FILE_QUARANTINE;
    record.security.evidence = PROS_FILE_EVIDENCE_REPUTATION_SUSPICIOUS;
    if (pros_security_exec_admit(&process, &record, 3u, &quarantine_id) !=
            PROS_SECURITY_EXEC_QUARANTINE ||
        quarantine_id == 0u ||
        !security_is_quarantined(&process) ||
        process_state(&process) != PROS_PROCESS_BLOCKED)
        goto fail;

    if (pros_security_quarantine_get(quarantine_id, &entry) != 0 ||
        entry.owner_pid != process.pid ||
        entry.timestamp != 3u ||
        entry.state != PROS_FILE_SUSPICIOUS ||
        entry.action != PROS_FILE_QUARANTINE ||
        entry.evidence != PROS_FILE_EVIDENCE_REPUTATION_SUSPICIOUS)
        goto fail;

    if (pros_security_quarantine_release(quarantine_id) != 0 ||
        pros_security_quarantine_get(quarantine_id, &entry) == 0 ||
        security_clear_quarantine(&process) != 0 ||
        security_is_quarantined(&process) ||
        process_state(&process) != PROS_PROCESS_READY)
        goto fail;
    quarantine_id = 0u;

    if (security_exec_selftest_process_cleanup(&process, 0u) != 0)
        return -3;

    /*
     * A zombie has completed execution and is awaiting reap; it must never
     * cross the execution-admission boundary again. Register the fixture so
     * process_state() observes ZOMBIE rather than the unregistered DEAD view.
     */
    if (process_init(&zombie_process, 0x1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;
    if (process_register(&zombie_process) != 0) {
        (void)address_space_destroy(&zombie_process.address_space);
        (void)object_release(&zombie_process.object);
        return -5;
    }
    __atomic_store_n(&zombie_process.state, PROS_PROCESS_ZOMBIE,
                     __ATOMIC_RELEASE);
    record.security.state = PROS_FILE_TRUSTED;
    record.security.action = PROS_FILE_ALLOW;
    record.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                               PROS_FILE_EVIDENCE_LOCAL_TRUST;
    if (pros_security_exec_admit(&zombie_process, &record, 4u, 0) ==
        PROS_SECURITY_EXEC_ALLOW) {
        __atomic_store_n(&zombie_process.state, PROS_PROCESS_DEAD,
                         __ATOMIC_RELEASE);
        (void)address_space_destroy(&zombie_process.address_space);
        (void)process_unregister(&zombie_process);
        return -6;
    }
    __atomic_store_n(&zombie_process.state, PROS_PROCESS_DEAD,
                     __ATOMIC_RELEASE);
    if (address_space_destroy(&zombie_process.address_space) != 0 ||
        process_unregister(&zombie_process) != 0)
        return -7;
    return 0;

fail:
    (void)security_exec_selftest_process_cleanup(&process, quarantine_id);
    return -8;
}
