# Native App Loader — Frozen Design and Implementation Plan

**Status:** Design frozen; implementation not started  
**Plan date:** 2026-12-31  
**Scope:** Native ELF64 application loading, execution authorization, process creation, and lifecycle  
**Implementation authority:** This document records the approved plan. Publishing this documentation does not authorize implementation, merging dependency PRs, or changing workflows.

## 1. Repository baseline and review discipline

The repository state was checked before preparing this plan:

- `main`: `c8df220a8652356612c3ff6fe4fa100db6c67117`
- [PR #1009 — VFS execute-authorized open](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/1009): head `2f76f9fa2db6de06016ce755b3ebf4f8585d31a0`
- [PR #1010 — hide staged NEW processes from PID lookup](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/1010): head `14fb58cd67fee02d9894e7ed7538538db7cc2d82`
- [PR #1012 — address-space destroy reservation](https://github.com/prosenjit-Adhikary/ProsenjitOS/pull/1012): head `9550f614ef8778fff0852b01685dfa17bff18271`

At the time of this plan, all three PRs were open Draft PRs based on the same `main` SHA. These SHAs are a recorded baseline, not a promise that the branches will remain unchanged. Before any review or test result is relied on, re-read `main`, each PR's base and head SHA, and the exact workflow run's tested SHA. If a PR head changes, earlier CI evidence does not validate the new head.

Never force-push, rewrite history, overwrite another contributor's work, or merge dependent PRs out of order. A clean textual merge is not proof of semantic correctness.

## 2. Frozen design status

The following design decisions are approved and frozen:

- Execution Trust Spec A-1 and A-2.
- A-3 and A-3.1, including the distinct held/delegable authority model below.
- Implementation sequence and acceptance gates in Sections 5–8.

This plan is the implementation tracker. It does not claim that the frozen design has already been fully implemented or that all required tests currently pass.

## 3. Frozen execution-trust and authority requirements

### 3.1 Manifest, signer, and artifact policy

1. Production execution requires a valid signed execution manifest. Unsigned executables are denied. A `local_trusted` classification is not executable authorization.
2. Production accepts the frozen v2 manifest format: exactly 160 bytes, with the Ed25519 signature beginning at offset 96. The canonical signed prefix is bytes 0–95; bytes 92–95 are reserved zeroes. The signed message is domain-separated with the exact purpose-specific tag `ProsenjitOS:execution-manifest:v2:<PURPOSE>\0`; the maximum signed-message size is 141 bytes. The purpose encoded in the manifest must match both the signing key's permitted purpose and the purpose expected by the loader.
3. Verification keys come only from the immutable kernel trust store, selected internally by key ID and purpose. No caller-supplied public key, trust record, or externally supplied verified-image context may mint execution authority.
4. The v2 manifest contains only the common fixed envelope: purpose, image size, ABI, release sequence, key ID, image digest, reserved bytes, and signature. It does not contain an artifact ID or requested capability/syscall masks. The kernel policy selected by trusted signer and purpose supplies the minimum release sequence and the independent held/delegable capability and syscall ceilings.
5. Unknown purposes, unsupported schema versions, unknown or unauthorized keys, disabled/revoked keys, wrong purpose, invalid signatures, image mismatch, ABI incompatibility, malformed reserved bytes, and rollback below the enabled purpose's floor are denied. Unsupported purposes remain disabled until their loader and policy are complete.
6. Capability rights and syscall rights are evaluated independently. Effective held/delegable authority must remain within the corresponding kernel execution-policy and system-policy ceilings; no manifest field can widen either domain.
7. Development signing keys are not present in the production trust store or production kernel image. A development-signed image must be denied by production. Development validation must use an explicit test/development build path, not an unsigned production bypass. Manifest v1 is denied in production.

**Frozen-format boundary:** R-RB-3 in `docs/EXECUTION-TRUST-SPEC.md` reserves signed artifact identity and per-artifact release floors for a later manifest version. Do not add those fields to v2 or implement N-19/N-20/N-21/N-23 by overloading the v2 envelope. The current v2 gate is purpose/signer policy plus a compile-time minimum release sequence for each enabled purpose.

### 3.2 Verified-image context and one-shot execution authorization

1. A verified-image context is private to the manifest-verifier implementation. It can exist only after the manifest signature is verified and the exact image length and digest are bound to the verification result.
2. Callers cannot construct, supply, or modify a verified-image context. A general file-admission result or a signature over image bytes using a caller-selected key is not a substitute for verification of the manifest and its artifact policy.
3. The one-shot execution token binds at least the target process identity, image identity, image length, image digest, purpose, and signer identity.
4. The token is consumed atomically and remains consumed even when a later load or thread-initialization operation fails. Failed validation must not leave a retryable authorization flag.
5. A-1/A-2 replace the loose authorization flag with a synchronized execution state. Every read and write—including loader, unload, thread initialization, process exit, scheduler publication, and failure cleanup—must use the same synchronization protocol. This is not limited to the user-thread entry function.
6. Concurrent attempts using one token must permit at most one successful consumption.

### 3.3 Rollback and POISONED state

1. Every mapped image page, stack page, permission change, and related address-space mutation must be covered by rollback ownership.
2. Check every unmap/rollback operation. Do not ignore cleanup failures.
3. If rollback cannot prove complete cleanup, mark the process `POISONED`, retain ownership/accounting for unreclaimed resources, report the failure, and make the process permanently unrunnable.
4. The unrunnable condition must be enforced at both thread initialization/publication and scheduler admission; a flag that is merely recorded but not enforced is insufficient.
5. Cleanup and retry paths must not double-free, lose references, or make a partially initialized process visible.

### 3.4 Held and delegable authority — A-3.1

The kernel execution policy selected by the authorized signer and purpose contains two separate ceilings:

- **Held ceiling:** the maximum permissions that the process itself may use.
- **Delegable ceiling:** the maximum permissions it may grant to a child.

For the current v2 format, these ceilings are kernel-owned policy and are never supplied by the manifest.

These ceilings are independent; the delegable ceiling is not required to be a subset of the held ceiling. Both remain within system policy. Delegable-only authority cannot be used by the parent for its own operations.

For the root supervisor `/init` only:

```text
Parent Held =
    Parent Requested Held
    ∩ Parent Held Ceiling
    ∩ System Held Policy

Parent Delegable =
    Parent Delegable Ceiling
    ∩ System Delegation Policy
```

For a child:

```text
Child Held =
    Child Requested Held
    ∩ Child Held Ceiling (kernel-selected by trusted signer/purpose)
    ∩ Parent Delegable
    ∩ System Grant Policy

Child Delegable = empty set  (v1)
```

**Normative clarification:** The “Parent Held” and “Parent Delegable” formulas apply only to the root supervisor `/init`. Other processes derive held permission from the “Child Held” formula, and their delegable permission is empty in v1. Therefore, only `/init` can spawn in v1. Do not apply the `/init` Parent Held formula to a child process; doing so would bypass the parent's delegable ceiling.

Additional rules:

- A child request beyond its own kernel-selected held ceiling is denied.
- A child permission not present in the parent's delegable set is not granted (N-24); attempting to use it is denied.
- A delegable-only permission is denied when the parent attempts to use it directly (N-25).
- A v1 child cannot delegate further (N-26).
- `/init` arguments are untrusted input. Arguments never prove authority or create permissions. Passed handles/resources require independent kernel-side type, ownership, and rights validation; an argument or handle transfer must not manufacture authority.

### 3.5 Anti-rollback boundary

The current v2 implementation uses a compile-time minimum release sequence for each enabled execution purpose in the trusted kernel policy. This protects against rollback while that trusted kernel is running. It does **not** by itself prevent booting an older, still-valid signed kernel that contains an older floor. Preventing that downgrade requires a separate platform trust mechanism such as Secure Boot revocation/dbx or a TPM-backed monotonic policy. Per-artifact floors require the later signed artifact-identity manifest extension defined by R-RB-3 and must not be simulated by caller-controlled v2 fields. This limitation must remain explicit in the specification and release notes.

## 4. Current implementation risks to verify

These are audit targets, not claims that a particular normal execution has already failed:

- PR #1010's staged-`NEW` visibility rules must be checked together with process registration, PID reservation, thread publication, and every lookup path.
- PR #1012's reservation and retryable teardown must be checked against the actual `process_wait` / thread-reap / handle / VFS / address-space ownership sequence. A late stack/TSS validation failure must not occur after irreversible resource release without a retryable progress record.
- PR #1009's `READ|EXEC` open must be reviewed for process-rooted path resolution and permission enforcement. Mount-root lookup alone is not proof that a process cannot escape its root.
- The image used for hashing/manifest verification must be the same immutable snapshot later passed to the ELF loader; reopening a mutable path after verification would create a time-of-check/time-of-use gap.
- Existing execution authorization failure paths must be audited so failed validation or thread initialization cannot preserve a reusable authorization state.
- ELF loading needs explicit ceilings for segment memory size, total mapped pages, virtual span, argument/environment size, and stack size, with checked arithmetic and boundary tests. The current single-page stack is not the final guarded-stack layout.
- Current test-only syscall behavior must not leak into production: `USER_TEST_COMPLETE` must be removed from production, and `HANDLE_TRANSFER` must be removed from the default syscall policy before any app is launched through the new path.

## 5. Implementation sequence and exit criteria

### Step 0 — Reconcile process/VFS prerequisite PRs

**Work:** Read-only semantic review of #1010 and #1012, including all affected process/thread/address-space/handle/VFS paths; review #1009 separately for execute-open semantics and process-rooted path enforcement. Record exact base/head SHAs, changed files, lock order, ownership transitions, cleanup retry behavior, and tests.

The first activity is read-only. Do not create an integration branch, rewrite PRs, or run combined-head tests as part of that read-only review. After the review findings are presented, obtain a separate go-ahead for any integration branch and combined-head testing.

**Exit criteria:** The integrated candidate has a reviewed `process.c` lifecycle/ownership model, a documented lock order, and passing CI on the exact combined head. Confirm that #1009's VFS behavior is either safely integrated or explicitly sequenced as a prerequisite to Step 6. CI must not contain silently skipped required tests.

### Step 1 — Atomic `exec_state` and one-shot token (A-1/A-2)

Replace the loose authorization flag with the approved synchronized state machine. Make token consumption atomic across CPUs and ensure every authorization access follows the same protocol.

**Exit tests:** N-10, N-11, N-12, N-16, N-18a, N-18b, N-18c.

### Step 2 — Complete rollback and `POISONED`

Implement complete rollback of mapped pages, stack, permissions, and owned resources. Verify every unmap result. On uncertain cleanup, preserve ownership, report the error, and enforce permanent unrunnable state.

**Exit tests:** N-14 and N-17, plus fault injection at every rollback boundary.

### Step 3 — Manifest v2, A-3/A-3.1, verified context, and `/init` re-sign

Implement purpose-bound 160-byte v2 manifest verification, kernel trust-store lookup by key ID and purpose, signer/purpose checks, per-purpose rollback floors, separate held/delegable ceilings from kernel policy, private verified-image context, and token minting only from that context. Re-sign `/init` using an authorized production key. Keep development signing isolated from production. Do not introduce an artifact ID or permission request masks into v2; per-artifact identity/floors are a later R-RB-3 extension.

**Exit tests for v2:** N-01 through N-09, N-13, N-15, and N-22. N-19, N-20, N-21, and N-23 are deferred until a separately approved artifact-identity manifest version exists; do not count them as v2 implementation requirements.

### Step 4 — PID allocator and transactional process lifecycle

Implement safe PID allocation/reservation, staged process construction, parent-child ownership, final commit/publication, abort, and consistent exit/wait/reap ownership. A child must not be externally visible or runnable before the commit point. Prove lock order across process registry, thread registry, and run queues. An abort must not leak a PID reservation, process, thread, stack, mapping, handle, or VFS reference.

**Exit criteria:** Lock ordering is documented and mechanically/testably enforced where possible; all abort paths are leak-free and retry-safe; PID exhaustion, collision, and reuse rules are tested.

### Step 5 — User memory layout and bounded resource accounting

Define and enforce ELF segment, total page, address-span, argument, environment, and stack limits. Use checked arithmetic for all size/range calculations. Add a deliberate stack/guard-page layout and enforce mapping permissions and user/kernel boundary rules.

**Exit criteria:** Boundary tests cover minimum, maximum, one-below, one-above, overflow, overlap, guard-page access, and allocation failure for every defined limit.

### Step 6 — Process-rooted executable open and image snapshot

Implement or reconcile process-rooted `READ|EXEC` file opening. Enforce caller credentials and execute permission, prevent root escape, and retain an immutable image snapshot so the bytes verified are exactly the bytes loaded.

**Exit criteria:** Tests prove process-root confinement, execute-permission denial, path traversal rejection, and no image substitution between verification and load.

### Step 7 — Kernel-internal spawn

Build the spawn path as a kernel-internal operation first. Only `/init` can spawn in v1. Construct the staged child, load the verified snapshot, apply the derived child rights and handle policy, initialize the first user frame, and publish/enqueue only at the final commit point.

**Exit criteria:** A correctly signed authorized image enters CPL3 at the verified entry point with the expected mapped bytes, stack, and initial ABI state. No failed attempt leaves a visible PID or runnable thread. Complete N-24, N-25, and N-26.

**Mandatory gate before any application launch through this path:** production must not contain/allow `USER_TEST_COMPLETE`, and `HANDLE_TRANSFER` must not be enabled by the default syscall policy.

### Step 8 — Public `exit`, `wait`, and `spawn` syscall ABI

Only after the kernel-internal lifecycle is proven, define and implement public syscall numbers, register/argument conventions, error codes, user-pointer handling, parent-child validation, and ABI versioning. Do not reuse existing syscall numbers. Validate all user buffers before irreversible state changes.

**Exit criteria:** Bad pointers, wrong parent, invalid child IDs, duplicate requests, permission failures, PID exhaustion, and concurrent lifecycle requests are tested. Wait/copy-out failure must not silently lose the child exit status or reap state.

**Mandatory gate before Step 8:** all Step 1–7 tests pass, and an independently linked production build (with the production selector off) has completed every applicable verification. Compiling a production object without linking and booting/testing the production image is not sufficient evidence.

## 6. Required security tests

All required tests must have explicit results on the exact tested commit. A required test may not be silently skipped; unsupported/not-applicable cases must be stated and justified.

| Test | Scenario | Required result |
|---|---|---|
| N-01 | Unsigned ELF | DENY |
| N-02 | Unsigned image marked `local_trusted` | DENY |
| N-03 | Image bytes altered after signing | DENY |
| N-04 | Manifest altered | DENY |
| N-05 | Unknown signer | DENY |
| N-06 | Wrong manifest purpose | DENY |
| N-07 | Revoked or disabled key | DENY |
| N-08 | Release sequence below permitted floor | DENY |
| N-09 | Production image signed by development key | DENY |
| N-10 | Reuse an execution token | DENY on reuse |
| N-11 | Use token for a different process | DENY |
| N-12 | Use token with a different image buffer or length | DENY |
| N-13 | Quarantined or blocked admission | DENY |
| N-14 | Allocation or mapping failure during load | DENY with safe cleanup |
| N-15 | Manifest v1 in production | DENY |
| N-16 | Thread validation/initialization fails, then retry is attempted | Authorization remains consumed; retry DENY |
| N-17 | Injected unmap/rollback failure | Process POISONED and unrunnable; error reported; ownership retained |
| N-18a/b/c | Concurrent attempts to consume one token on separate CPUs under the defined race interleavings | At most one succeeds |
| N-19 | Unknown artifact identity | Deferred: requires the later R-RB-3 manifest extension; v2 must not carry an artifact ID. |
| N-20 | Key not authorized for this artifact | Deferred: v2 authorizes by key ID and purpose, not artifact identity. |
| N-21 | Requested permission exceeds an artifact-specific ceiling | Deferred: v2 has no caller-requested authority fields; v2 authority is kernel-policy-derived. |
| N-22 | Unknown manifest schema or malformed/unknown reserved-field encoding | DENY |
| N-23 | Artifact release sequence below that artifact's floor | Deferred: v2 enforces the compile-time per-purpose floor. |
| N-24 | Child requests a bit absent from parent's delegable authority | Child does not receive the bit |
| N-25 | Parent attempts to use delegable-only authority itself | DENY |
| N-26 | A v1 child attempts to delegate onward | DENY |

In addition to the negative tests, positive acceptance must prove that an authorized production-signed image is actually entered at CPL3, that its loaded memory matches the verified image snapshot, and that the intended initial stack/ABI state is correct. A manifest-only pass or a boot-time test harness is not proof of a real authorized application launch.

## 7. Separate production and hardware-hardening gates

### Production syscall gate

Before Step 7 launches any application:

- Compile out or deny `USER_TEST_COMPLETE` in production while retaining its dedicated regression coverage in the test build.
- Remove `HANDLE_TRANSFER` from the default syscall policy. Any later availability must be explicitly authorized by the applicable policy and independently checked.

### Production-build gate

Before Step 8:

- Build and link a separate production image with the test selector disabled.
- Verify the production trust store excludes development keys.
- Run every applicable security, loader, process, and boot test against that exact production artifact.
- Record exact image/commit identity and all skipped/not-applicable cases; do not count a compile-only production object as a production-image test.

### Parallel hardware/compiler hardening

This is a separate track and must finish before third-party applications are allowed:

1. Enable and verify stack protector support with correct freestanding runtime/early-boot handling.
2. Enable SMEP after CPU capability detection and validation of all kernel/user transition paths.
3. Enable SMAP only after a complete usercopy audit, correct STAC/CLAC handling, interrupt/NMI/fault-path review, and per-CPU state validation.

Do not enable SMEP/SMAP by setting a control bit without proving that boot, interrupt, exception, NMI, syscall, usercopy, and recovery paths remain correct on every supported CPU.

## 8. Release acceptance

The native application-loader work is not complete merely because the kernel builds, an ELF parser accepts an image, a manifest verifies, or an existing boot-time CPL3 self-test passes.

Completion requires, at minimum:

- All steps and their exit criteria completed in dependency order.
- All v2-applicable tests (N-01–N-18, N-22, and N-24–N-26 when the child-spawn phase is enabled) executed and passing on exact identified commits, with no silent skips. Deferred N-19–N-21 and N-23 become mandatory only with the separately approved R-RB-3 artifact-identity extension.
- A real production-linked, authorized, signed native image entering CPL3 with verified bytes and correct initial process state.
- Correct process-rooted executable access and immutable image snapshot behavior.
- Transactional process publication and leak-free abort/exit/wait behavior.
- Production syscall gates and the separate stack protector/SMEP/SMAP hardening gate complete before third-party applications are enabled.
- Explicit documentation of the old-signed-kernel anti-rollback limitation and the future Secure Boot revocation/TPM requirement.

## 9. Non-authorization notice

This file is a documentation record of the frozen design and agreed work sequence. It does not itself authorize Step 0 review, integration branch creation, code changes, commits to implementation branches, workflow changes, PR merges, or application execution. Each such action must follow the user's explicit authorization and the gates above.
