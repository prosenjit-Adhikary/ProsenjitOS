# ProsenjitOS Debug Record System

This directory is the active home for dated debugging and verification evidence. It is deliberately separate from the three authoritative design documents.

## Directory layout

```text
docs/debug/
├── README.md
├── daily/
│   └── YYYY/
│       └── MM/
│           └── YYYY-MM-DD.md
└── incidents/
    ├── README.md
    └── INC-YYYYMMDD-NNN.md
```

- **Daily records**: one append-only file per UTC date. Record meaningful inspection sessions, implementation checkpoints, test runs, failures, and handoffs. Tag entries by subsystem, for example `[BOOT]`, `[KERNEL]`, `[FS]`, `[DRIVER]`, `[USB]`, `[SECURITY]`, `[RUNTIME]`, `[DESKTOP]`, `[CI]`, or `[DOCS]`.
- **Incident records**: create a separate incident file only for a significant unresolved defect, regression, security concern, data-integrity risk, or failure needing a tracked root-cause/fix/verification lifecycle. Do not create an incident for every ordinary warning.
- **Historical archive**: `docs/DEBUG_LOG.md` is retained as the pre-cutover chronological archive. New entries go into the dated files under this directory; do not keep extending the monolithic file.

## Required evidence rules

1. Every entry identifies the exact repository, branch, commit SHA, and PR/issue when applicable.
2. Separate **observed facts**, **hypotheses**, and **confirmed root cause**. Never promote a hypothesis to a confirmed cause without evidence.
3. Record exact commands, workflow/run IDs, test names, relevant output, exit status, and whether the test actually executed. Mark skipped, queued, cancelled, infrastructure-blocked, and not-run distinctly from failed or passed.
4. Distinguish **planned**, **implemented**, **built**, **tested**, and **verified**. A successful older commit is historical evidence, not proof for the current head.
5. Record changed paths, expected versus actual behavior, reproduction steps, fix commit, regression test, residual risk, and next action where relevant.
6. Link to GitHub Actions runs, PRs, issues, and artifacts rather than copying huge raw logs into Git. Preserve concise, relevant excerpts only.
7. Never record passwords, access tokens, private keys, session cookies, personal data, or unredacted secrets. Redact sensitive paths/identifiers when necessary.
8. Keep records chronological and append-only. Correct an earlier entry by adding a dated correction that references it; do not silently rewrite history.
9. Do not place durable architecture, product requirements, or roadmap decisions here. Update exactly one of the three core documents for those changes, then link the decision from the debug entry.

## Daily entry template

```markdown
## HH:MM UTC — [SUBSYSTEM] Short factual title

- **Repository / branch / commit:** ...
- **PR / issue:** ...
- **Scope:** ...
- **Observed facts:** ...
- **Hypotheses (if any):** ...
- **Commands / workflow runs:** ...
- **Expected vs actual:** ...
- **Result:** PASS | FAIL | BLOCKED | QUEUED | CANCELLED | NOT RUN | UNKNOWN
- **Fix / changed paths:** ...
- **Verification and exact evidence:** ...
- **Limitations / residual risk:** ...
- **Next action:** ...
```

Use a clear UTC timestamp. Local time may be added in parentheses, but UTC is the ordering authority.

## Incident lifecycle

Use the incident template in [incidents/README.md](incidents/README.md). An incident is not closed merely because a patch was committed; close it only after the fix is tested on the exact candidate commit and the relevant regression gate passes. If verification is blocked, keep it open and state why.
