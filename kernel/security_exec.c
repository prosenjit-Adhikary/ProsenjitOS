#include "security_exec.h"

#include <stdint.h>
#include "security_quarantine.h"
#include "intent.h"

int pros_security_exec_admit(
    struct pros_process *process,
    const struct pros_file_admission_record *record,
    uint64_t timestamp,
    uint64_t *quarantine_id) {
    if (quarantine_id)
        *quarantine_id = 0u;
    if (!process || !record)
        return -1;

    uint32_t state = process_state(process);
    if (state == PROS_PROCESS_DEAD || state == PROS_PROCESS_ZOMBIE)
        return -1;

    /* A prior quarantine is an enforcement state, not a file decision that
     * a later ALLOW record may override. Do not create another quarantine ID. */
    if (security_is_quarantined(process))
        return PROS_SECURITY_EXEC_QUARANTINE;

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

static int security_exec_selftest_process_release(struct pros_process *process)
{
    if (!process || address_space_destroy(&process->address_space) != 0)
        return -1;
    process->state = PROS_PROCESS_DEAD;
    return process_unregister(process);
}

int pros_security_exec_selftest(void) {
    struct pros_process process = {0};
    struct pros_file_admission_record record = {0};
    struct pros_quarantine_entry entry;
    uint64_t quarantine_id = 0;
    uint64_t original_quarantine_id = 0;

    /*
     * Keep this test local to the execution-security boundary. It proves
     * that ALLOW passes through, BLOCK creates no quarantine state, and
     * QUARANTINE records the evidence and contains the process.
     */
    if (process_init(&process, 0x1001u, PROS_SECURITY_LIMITED) != 0)
        return -1;
    if (process_register(&process) != 0) {
        (void)address_space_destroy(&process.address_space);
        (void)object_release(&process.object);
        return -2;
    }
    if (process_set_state(&process, PROS_PROCESS_READY) != 0)
        goto fail;

    record.security.state = PROS_FILE_TRUSTED;
    record.security.action = PROS_FILE_ALLOW;
    record.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                               PROS_FILE_EVIDENCE_LOCAL_TRUST;
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        record.sha256[i] = (uint8_t)i;

    quarantine_id = UINT64_C(0xA55AA55AA55AA55A);
    if (pros_security_exec_admit(&process, &record, 1u, &quarantine_id) !=
            PROS_SECURITY_EXEC_ALLOW ||
        quarantine_id != 0u ||
        security_is_quarantined(&process))
        goto fail;

    record.security.state = PROS_FILE_MALICIOUS;
    record.security.action = PROS_FILE_BLOCK;
    record.security.evidence = PROS_FILE_EVIDENCE_REPUTATION_MALICIOUS;
    quarantine_id = UINT64_C(0x5AA55AA55AA55AA5);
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
    original_quarantine_id = quarantine_id;

    if (pros_security_quarantine_get(original_quarantine_id, &entry) != 0 ||
        entry.owner_pid != process.pid ||
        entry.timestamp != 3u ||
        entry.state != PROS_FILE_SUSPICIOUS ||
        entry.action != PROS_FILE_QUARANTINE ||
        entry.evidence != PROS_FILE_EVIDENCE_REPUTATION_SUSPICIOUS)
        goto fail;

    /* A later trusted-file ALLOW must not bypass an existing quarantine. */
    record.security.state = PROS_FILE_TRUSTED;
    record.security.action = PROS_FILE_ALLOW;
    record.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                               PROS_FILE_EVIDENCE_LOCAL_TRUST;
    quarantine_id = UINT64_C(0x1122334455667788);
    if (pros_security_exec_admit(&process, &record, 4u, &quarantine_id) !=
            PROS_SECURITY_EXEC_QUARANTINE ||
        quarantine_id != 0u ||
        !security_is_quarantined(&process) ||
        process_state(&process) != PROS_PROCESS_BLOCKED)
        goto fail;

    if (pros_security_quarantine_release(original_quarantine_id) != 0 ||
        pros_security_quarantine_get(original_quarantine_id, &entry) == 0 ||
        security_clear_quarantine(&process) != 0 ||
        security_is_quarantined(&process) ||
        process_state(&process) != PROS_PROCESS_READY)
        goto fail;

    if (security_exec_selftest_process_release(&process) != 0)
        return -3;

    /*
     * A zombie has completed execution and is awaiting reap; it must never
     * cross the execution-admission boundary again.
     */
    if (process_init(&process, 0x1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;
    if (process_register(&process) != 0) {
        (void)address_space_destroy(&process.address_space);
        (void)object_release(&process.object);
        return -5;
    }
    /* process_set_state() intentionally rejects terminal transitions;
     * model an already-terminal process directly for this boundary test. */
    process.state = PROS_PROCESS_ZOMBIE;
    record.security.state = PROS_FILE_TRUSTED;
    record.security.action = PROS_FILE_ALLOW;
    record.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                               PROS_FILE_EVIDENCE_LOCAL_TRUST;
    if (pros_security_exec_admit(&process, &record, 4u, 0) == 
        PROS_SECURITY_EXEC_ALLOW)
        goto zombie_fail;
    if (security_exec_selftest_process_release(&process) != 0)
        return -6;

    return 0;

zombie_fail:
    (void)security_exec_selftest_process_release(&process);
    return -7;

fail:
    (void)security_exec_selftest_process_release(&process);
    return -8;
}
