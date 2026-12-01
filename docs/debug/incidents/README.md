# Debug Incidents

Create an incident file only when an issue needs a persistent lifecycle record. Use IDs in the form `INC-YYYYMMDD-NNN`, with the next unused sequence for that date.

## When to create one

- reproducible crash, hang, corruption, data-loss or recovery failure;
- security boundary, privilege, isolation, trust, or driver-safety defect;
- regression that blocks a required build, boot, or subsystem gate;
- unresolved failure with meaningful cross-PR or cross-subsystem impact.

Routine queued CI, a one-off transient warning, or an unconfirmed suspicion belongs in the daily log unless it becomes a tracked blocker.

## Incident file template

```markdown
# INC-YYYYMMDD-NNN — Short title

- **Status:** OPEN | INVESTIGATING | FIX IN REVIEW | BLOCKED | VERIFIED CLOSED
- **Severity:** S0 critical | S1 high | S2 medium | S3 low
- **First observed (UTC):** ...
- **Affected component(s):** ...
- **First known commit / current commit:** ...
- **Related PRs / issues:** ...

## Summary
...

## Impact and safety
...

## Reproduction
1. ...

## Evidence
- Exact commands / workflow IDs / artifacts:
- Relevant output and exit status:
- Expected:
- Actual:

## Root cause
- **Confidence:** UNKNOWN | HYPOTHESIS | CONFIRMED
- Evidence:

## Mitigation and fix
...

## Regression coverage
...

## Verification
- Exact commit:
- Tests actually executed:
- Results:
- Not tested / blocked:

## Residual risk and follow-up
...

## Timeline
- YYYY-MM-DD HH:MM UTC — ...
```

## Closure requirements

- Root cause is confirmed, or the incident is explicitly reclassified as not reproducible with evidence.
- A fix or accepted mitigation is identified.
- Regression coverage exists where technically appropriate.
- Relevant tests pass on the exact candidate commit.
- Remaining limitations and any accepted risk are documented.
- Add the closure timestamp and verification links; never delete the incident record.
