# ProsenjitOS — Agent and Implementation Guidelines

These rules apply to every human contributor, coding agent, automated workflow, and implementation branch in this repository. They enforce and supplement the three authoritative core documents.

## 1. Read before changing code

Before starting a task:

1. Read this file and all three core documents.
2. Read `README.md`, `docs/MASTER-PLAN.md`, `docs/ARCHITECTURE.md`, and `docs/TECHNICAL-SPECIFICATION.md`.
3. Inspect the current implementation, public headers, callers, tests, build rules, and recent history around the affected code.
4. Search for existing implementations and in-progress PRs/issues before creating duplicate work.
5. Identify dependencies, invariants, security boundaries, and the exact acceptance criteria.

The three authoritative design/planning documents are `docs/MASTER-PLAN.md` (only roadmap and dependency order), `docs/ARCHITECTURE.md` (whole-OS topology and ownership), and `docs/TECHNICAL-SPECIFICATION.md` (normative subsystem contracts and acceptance tests). Read all three before any implementation. Do not create new subsystem plan/status/specification files or maintain competing roadmaps. Put durable requirements in the relevant one of these three files; put dated implementation evidence in `docs/debug/daily/YYYY/MM/YYYY-MM-DD.md`; create a separate `docs/debug/incidents/INC-YYYYMMDD-NNN.md` only for significant tracked incidents. `docs/DEBUG_LOG.md` is the pre-cutover historical archive.

## 2. Architecture and scope

- Preserve the documented ProsenjitOS architecture and subsystem boundaries.
- Prefer extending an existing, appropriate interface over adding a parallel framework.
- Keep compatibility implementations outside kernel core when the architecture specifies provider or user-space boundaries.
- Do not claim a feature is implemented merely because an interface, stub, design, or test fixture exists.
- Separate independent release gates (for example, filesystem format support versus USB transport and physical-device support).
- Do not silently expand the task scope. Record necessary follow-up work explicitly.

## 3. Research and third-party code

- Research mature upstream implementations, standards, official documentation, and established OS behavior before writing substantial low-level code.
- Prefer reuse of a suitable, maintained library over reimplementing a complex standard from scratch, when its architecture and license are compatible.
- Record upstream project, exact release/commit, source URL, license, required notices, configuration, local patches, and update procedure before vendoring.
- Review license compatibility and relevant patent/distribution obligations; escalate uncertainty instead of assuming permission.
- Do not copy source code from another OS or project without verifying its license and complying with its terms. Treat reference implementations as behavioral/architectural references unless copying is explicitly approved.
- Never remove attribution, copyright notices, or license files.

## 4. Correctness, security, and failure behavior

- Treat all external input, disk structures, device responses, file metadata, and user-space data as untrusted.
- Validate lengths, bounds, integer overflow, alignment, identifiers, state transitions, and resource ownership before use.
- Fail closed on malformed, unsupported, or ambiguous input. Do not guess or silently repair persistent data.
- Preserve least privilege, permission checks, capability boundaries, authentication/authorization, audit logging, and data-admission/security policy.
- Preserve object lifetime, reference counts, locking, cancellation, and teardown invariants. Do not introduce use-after-free, double-release, lock-order, or stale-handle hazards.
- Make writes and destructive operations explicit, bounded, and recoverable where the design requires it.
- Keep error codes and failure semantics consistent with the existing subsystem contract.
- Do not weaken security checks merely to make a test pass.

## 5. Implementation discipline

- Work in a dedicated feature branch; do not commit feature work directly to `main`.
- Make small, reviewable changes with focused commit messages.
- Inspect the diff after each logical change. Avoid unrelated formatting or broad refactors.
- Update headers, callers, build integration, documentation, and tests together when an interface changes.
- Do not add speculative APIs or dead code without a documented need.
- Keep generated files and build artifacts out of source control unless the project explicitly requires them.
- Do not overwrite another contributor's changes. Refresh the branch and reconcile conflicts before retrying a write.

## 6. Tests and verification

- Identify the relevant existing tests and add focused tests for every new behavior and important failure path.
- Include malformed-input, boundary, overflow, permission-denied, resource-exhaustion, and teardown tests where applicable.
- Run the narrowest relevant tests first, then the required regression/build/boot suite.
- Verify on the exact commit/PR head being reviewed. A successful run on an older commit is historical evidence only.
- Follow the runner-selection policy defined by the workflows: prefer the configured self-hosted Linux x64 runner when confirmed online, otherwise use the configured GitHub-hosted fallback. Record which runner actually executed; queued, skipped, cancelled-before-steps or unavailable-runner checks are not passes.
- Inspect workflow logs and test output; distinguish source failures, infrastructure failures, cancellations, skipped jobs, and unavailable runners.
- Never report a test as passed if it did not execute. Never report a build, boot, hardware, or end-to-end test based only on static inspection.
- Record the exact commit SHA, commands/workflow run IDs, outcomes, and unverified limitations.

## 7. Documentation and implementation log

For each meaningful checkpoint:

- Update the relevant section in exactly one of the three core documents with durable scope, design decisions, implementation status, acceptance criteria, and remaining gates. Do not recreate a standalone subsystem document.
- Append a dated entry to `docs/debug/daily/YYYY/MM/YYYY-MM-DD.md` describing files changed, rationale, tests actually run, exact-head evidence, failures, and next action. Follow `docs/debug/README.md`; use UTC timestamps, distinguish facts from hypotheses, and never log secrets.
- Create a separate incident record under `docs/debug/incidents/` only for significant unresolved defects, regressions, security concerns, or data-integrity risks. Keep incident records open until exact-head verification passes; do not create a new incident for every routine warning.
- Treat `docs/DEBUG_LOG.md` as the pre-cutover historical archive; do not append new entries to it.
- Clearly label work as **planned**, **implemented**, **built**, **tested**, **verified**, or **not tested**. These states are not interchangeable.
- Record upstream dependencies and license decisions when third-party code is introduced.
- Keep the log factual and chronological; do not erase unresolved failures or historical evidence.

## 8. Pull requests and merges

- Prefer one coherent PR at a time for dependent work. Keep unrelated changes separate.
- Before opening a PR, check the diff, build impact, tests, documentation, and whether the branch is based on the current intended base.
- Before merging, inspect the complete PR diff, conflicts, required checks, review comments, and exact-head workflow results.
- Merge only when the required checks have actually passed and the change is compatible with the target branch. If checks are blocked by infrastructure, leave the PR open and report the limitation.
- After merging, verify the merge commit and confirm the intended changes are present on the target branch. Then update the log.
- Do not force-push, bypass required checks, or close another PR as a substitute for resolving its work without an explicit reason.

> **Source-PR preservation note — PR #650:** These mandatory progress, test-evidence and handover requirements preserve the intent of PR #650. The PR description/comment and dated debug log remain the evidence trail; this policy is canonical here and does not create a fourth status document.

### Mandatory per-PR progress record

Every PR must maintain an evidence-backed progress record at each meaningful checkpoint and before a handoff, regardless of whether it is draft, open, blocked, ready, or merged. Keep the record in the PR description/comments and the relevant dated debug log; update exactly one core document only when a durable plan, architecture or technical contract changes. Do not create a competing subsystem status document.

Each checkpoint records:
1. PR number/title, branch, exact head SHA, base branch, scope and acceptance criteria.
2. Changed files and commits; distinguish source changes from documentation-only changes.
3. Work completed versus inspected/planned but not implemented.
4. Tests actually executed, exact-head workflow/run IDs, job outcomes and evidence; explicitly label queued, skipped, cancelled, infrastructure-blocked and not-run checks.
5. Open findings, review threads, dependencies, overlaps, conflicts and residual risks.
6. Remaining implementation, regression, build, boot/runtime, hardware, documentation and merge gates with the next action.
7. A completion assessment based on a defined checklist, not an invented percentage.

After merge, record the merge commit and post-merge verification. A PR is not complete merely because code, tests or documentation were written.

## 9. Status reporting

Every progress report must distinguish:
- what was inspected;
- what code or documentation changed;
- what was actually built/tested;
- exact commit/PR/workflow evidence;
- what remains and why.

Use measured, evidence-backed status. Do not invent percentages, completion claims, test results, hardware support, or merge success.

## 10. Task completion checklist

Before declaring a task complete, confirm:

- [ ] Scope and acceptance criteria match the canonical specification.
- [ ] Existing architecture and security invariants are preserved.
- [ ] Third-party code/license obligations are recorded, if applicable.
- [ ] Implementation, callers, build integration, and tests are consistent.
- [ ] Relevant tests ran successfully on the exact candidate head.
- [ ] Diff and workflow logs were reviewed.
- [ ] One of the three core documents is updated only if a durable requirement/architecture/plan changed; the structured daily/incident logs record dated implementation evidence under `docs/debug/`.
- [ ] Remaining limitations and separate release gates are clearly stated.
- [ ] PR is merged only after all required gates pass; otherwise it remains open.

When in doubt, stop before a risky write or merge, document the uncertainty, and request clarification rather than guessing.
