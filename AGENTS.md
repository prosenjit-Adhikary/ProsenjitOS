# ProsenjitOS — Agent and Implementation Guidelines

These rules apply to every human contributor, coding agent, automated workflow, and implementation branch in this repository. They supplement (but do not replace) the subsystem specifications.

## 1. Read before changing code

Before starting a task:

1. Read this file and the relevant subsystem specification.
2. Read `README.md`, `docs/ARCHITECTURE.md`, and the relevant sections of `docs/ROADMAP.md`.
3. Inspect the current implementation, public headers, callers, tests, build rules, and recent history around the affected code.
4. Search for existing implementations and in-progress PRs/issues before creating duplicate work.
5. Identify dependencies, invariants, security boundaries, and the exact acceptance criteria.

For Linux/POSIX, Windows application, shared compatibility-service, or foreign-driver work, read `docs/COMPATIBILITY-FIRST-IMPLEMENTATION-MODEL.md` first, then the linked canonical subsystem documents it identifies. It is the master compatibility execution plan and coding-agent handoff contract.

For filesystem work, `docs/FILESYSTEM.md` is the single source of truth for design, status, gates, and evidence. Do not create a competing filesystem plan/status document. For other subsystems, update their existing canonical specification rather than creating duplicate status files.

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
- Inspect workflow logs and test output; distinguish source failures, infrastructure failures, cancellations, skipped jobs, and unavailable runners.
- Never report a test as passed if it did not execute. Never report a build, boot, hardware, or end-to-end test based only on static inspection.
- Record the exact commit SHA, commands/workflow run IDs, outcomes, and unverified limitations.

## 7. Documentation and implementation log

For each meaningful checkpoint:

- Update the subsystem's canonical document with scope, design decisions, implementation status, acceptance criteria, and remaining gates.
- Append a dated entry to `docs/DEBUG_LOG.md` describing files changed, rationale, tests actually run, exact-head evidence, failures, and next action.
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

### Mandatory per-PR progress record

This requirement applies to **every PR**, without exception, whether it is draft/open, active, blocked, completed, or merged. At every meaningful work checkpoint—and before pausing or handing work to another human/AI—update the PR's existing canonical subsystem documentation and the dated implementation log so a new contributor can determine exactly how much work is complete and what remains. Do not create duplicate status documents when a canonical one already exists.

Each PR progress record must identify:

1. PR number, title, branch, current head SHA, base branch, and the scope/acceptance criteria.
2. Work completed in this checkpoint, with changed files and relevant commit SHAs; distinguish source changes from documentation-only changes.
3. Work inspected or planned but **not implemented**.
4. Tests added and tests actually executed, with exact-head workflow/run IDs, job outcomes, and relevant evidence. Explicitly label queued, skipped, cancelled, infrastructure-blocked, or unrun checks; never imply they passed.
5. Open bugs/findings, unresolved review comments, dependencies, risks, conflicts, and reasons work is blocked.
6. Remaining implementation, regression, build, boot/runtime, hardware, documentation, and merge gates, each with a clear next action.
7. A concise evidence-backed completion assessment. Use percentages only when a defined checklist makes the calculation reproducible; otherwise use completed/remaining checklist items and status labels.

Keep the PR description/status synchronized with the canonical document when the state materially changes. Update the record again after each implementation or verification milestone and after merge, including the verified merge commit and post-merge checks. A PR is not complete merely because its code or tests were written; report each gate separately.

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
- [ ] Canonical subsystem documentation and `docs/DEBUG_LOG.md` are updated.
- [ ] Remaining limitations and separate release gates are clearly stated.
- [ ] PR is merged only after all required gates pass; otherwise it remains open.

When in doubt, stop before a risky write or merge, document the uncertainty, and request clarification rather than guessing.


## 11. Creator attribution and project identity

- Preserve the project creator's existing copyright and attribution notices: Prosenjit Adhikary.
- Do not remove, rewrite, or obscure existing authorship, copyright, provenance, or third-party attribution.
- Follow the exact licence text present on the target branch for every change. Do not describe a proposed or unmerged licence change as effective. If licence terms are unclear or conflict with a dependency's licence, stop and report the issue.
- Keep third-party components under their own licences and retain all required notices; the ProsenjitOS licence must not be applied to code the project does not own.
- Do not add `prosenjit_` prefixes to ordinary kernel symbols or rename working APIs merely to embed attribution.
- Any dedicated creator-identity metadata or release-authenticity mechanism must be a small, documented, non-invasive change. It must not alter kernel authority, boot flow, scheduler, memory management, IPC, syscall ABI, process lifecycle, or runtime security decisions. Never commit private signing keys or secrets.

## 12. Normal continuation workflow

When asked to continue, resume, or complete ProsenjitOS work:

1. Start from the repository's actual current default branch, open PRs, issues, recent commits, and exact-head CI state. Do not rely on an old chat summary as current repository state.
2. Read this file and the relevant canonical specifications, then inspect the actual source, tests, build integration, and dependency history.
3. Identify the next unfinished, dependency-ready task in the existing project plan. Prefer continuing an existing suitable branch/PR over creating duplicate work.
4. Check whether another PR already implements or is actively implementing the same scope. Reconcile dependencies and overlapping changes before editing.
5. Continue with the smallest safe, reviewable change. Preserve existing working implementation and architecture; do not redesign or rewrite functioning subsystems without source-backed evidence and an explicit requirement.
6. Run focused tests after each logical change. Run broader build, security, boot, and regression checks when the change reaches the appropriate integration gate.
7. Update the existing canonical subsystem document and `docs/DEBUG_LOG.md` with factual progress and evidence.
8. Open or update a PR when appropriate. Keep dependent work ordered and keep incomplete work Draft.
9. Report the exact branch, commit SHA, changed files, tests actually run, CI links/results, and remaining blockers. If a tool, runner, permission, or external approval prevents a step, state that limitation and the next concrete action.

A request to "continue" authorizes normal repository inspection and bounded, non-destructive development work. It does not authorize merging PRs, bypassing checks, force-pushing, deleting branches, changing project-wide licence terms, exposing secrets, or performing destructive actions. Obtain explicit owner approval for those actions when required.

## 13. Evidence and handoff continuity

- Treat GitHub as the source of truth for current implementation and review status; re-fetch relevant PRs and workflow runs before each new work session.
- Do not assume that a prior assistant's statement, an issue label, a PR description, or a test added to source proves implementation or test success.
- A test is evidence only when its workflow/job actually executed successfully on the exact code being evaluated. Record skipped jobs and separate hardware/SMP gates.
- If a task is blocked, leave the repository in a reviewable state, record the blocker in the canonical document/log, and identify the next dependency-ready action. Do not create placeholder commits or claim work is continuing in the background.
- Keep user-facing explanations concise and in plain language; explain only the next meaningful decision or blocker rather than asking the owner to restate repository context.
