# Execution Trust and One-Shot User-Thread Authorization

**Status:** FROZEN — architecture and implementation plan approved, implementation not started  
**Decision date:** 2026-12-31  
**Plan revision:** Frozen baseline + Amendment A-1 + Amendment A-2  
**Source snapshot reviewed:** \`main\` at \`c8df220a8652356612c3ff6fe4fa100db6c67117\`  
**Scope:** Signed executable admission, authorized ELF loading, first CPL3 thread publication, unload and process-exit serialization.

This is the canonical implementation contract for future maintainers and AI contributors. It records approved decisions, the known source baseline, ordered implementation work, and mandatory acceptance evidence. It is not evidence that implementation or tests have passed.

## 1. Current status and source baseline

At the source snapshot above, the following are present but do **not** complete the execution-trust contract:

- Ed25519 and SHA-256 verification code, an INIT_IMAGE trust-store purpose, and a signed init manifest.
- A one-shot init-authorization registry that binds target process, image pointer, image length, image digest, release sequence and ABI. The registry pins the process while authorization is outstanding.
- A production init path that obtains manifest authorization, calls the authorized ELF loader, and then calls \`thread_init_user()\`.
- W^X/NX and process/address-space lifecycle primitives.

The following remain incomplete and must not be described as implemented:

- \`process->exec_authorized\` is currently a plain byte. It is touched from \`kernel/thread.c\`, \`kernel/elf_loader.c\`, and \`kernel/process.c\`; this is not the required all-path atomic/lifecycle protocol.
- \`thread_init_user()\` consumes the current flag only on its successful completion path. A failure after authorization can leave a retry path; N-16 is not yet satisfied.
- Generic ELF load entry points (\`pros_elf_load()\` and \`pros_elf_load_with_args()\`) remain declared in the loader header. The test-boot path calls the generic loader directly. Production and test-only entry points still need a strict boundary.
- The production manifest format is v1: 160 bytes, signature offset 96, offset 18 reserved, v1 domain tag, and a 125-byte message maximum. The verifier currently looks up only INIT_IMAGE purpose.
- Purpose and signer identity are not yet carried through the complete execution authorization evidence/token contract.
- A non-zero release sequence is checked, but there is no trusted per-purpose minimum release-sequence floor.
- ELF rollback/unload does not yet prove that every unmap succeeded and that ownership of pages which could not be unmapped remains retained.
- \`thread_process_has_live()\` has a fail-open result: CPU-admission failure can be returned as zero, indistinguishable from “no live thread.”
- The user address-space mutation/lifetime protocol and process/thread teardown must be considered together; the kernel paging lock alone does not serialize process lifecycle.

Relevant source files at the reviewed snapshot:

- \`kernel/include/process.h\`, \`kernel/process.c\`
- \`kernel/include/thread.h\`, \`kernel/thread.c\`
- \`kernel/include/elf_loader.h\`, \`kernel/elf_loader.c\`
- \`kernel/include/init_manifest.h\`, \`kernel/init_manifest.c\`
- \`kernel/init.c\`, \`kernel/kernel.c\`
- \`docs/SMP-LOCKING-DEPENDENCY-AUDIT.md\`
- \`docs/NATIVE-SPAWN-CONTRACT.md\`

Before implementation, re-read these files at the then-current \`main\` head. This source snapshot is a baseline, not a permanent substitute for a fresh code audit.

## 2. Frozen security decisions

### 2.1 Trust keys and purposes

The supported purpose identifiers are:

- \`INIT_IMAGE\`
- \`NATIVE_APP\`
- \`DRIVER\`
- \`PACKAGE\`

Rules:

- **R-KEY-1:** Public keys used for production authorization come only from the kernel-owned trust store. A caller may not supply a public key to authorize execution.
- **R-KEY-2:** The manifest purpose, trust-store key's permitted purpose, and the loader's expected purpose must all match. Unknown, disabled, revoked, unsupported, or mismatched keys/purposes deny.
- **R-KEY-3:** Private signing keys must never be committed to the repository, embedded in a kernel/image, placed in CI artifacts, or printed in CI logs.
- The current production trust store contains the INIT_IMAGE authority only. Do not silently enable NATIVE_APP, DRIVER, or PACKAGE merely because the enum exists; each purpose needs its own admission and loader policy.
- A development signing key is allowed only in a separate development build/trust configuration. Production binaries must contain no development public key. Production must reject a development-signed image. Do not add an unsigned development bypass.

### 2.2 Manifest v2

The production execution manifest is v2. Keep the existing fixed 160-byte envelope and signature offset 96 unless a separately dated amendment approves a format change.

| Offset | Width | Field |
|---:|---:|---|
| 0 | 8 | Magic |
| 8 | 2 | Version = 2 |
| 10 | 2 | Header length = 160 |
| 12 | 4 | Structure length = 160 |
| 16 | 2 | Signature algorithm (Ed25519) |
| 18 | 2 | Purpose, little-endian |
| 20 | 8 | Image length |
| 28 | 4 | ABI major |
| 32 | 4 | ABI minor |
| 36 | 8 | Release sequence |
| 44 | 16 | Key ID |
| 60 | 32 | Image SHA-256 |
| 92 | 4 | Reserved, all zero |
| 96 | 64 | Ed25519 signature |

Purpose values must be assigned stable 16-bit little-endian constants in the implementation/header; unknown values deny. Do not invent or reuse numeric values silently.

The signed message is:

1. Purpose-specific domain tag, including its terminating NUL byte.
2. Canonical manifest bytes from offset 0 through offset 95 (the 96-byte prefix before the signature).

Domain tag form:

- \`ProsenjitOS:execution-manifest:v2:INIT_IMAGE\`
- \`ProsenjitOS:execution-manifest:v2:NATIVE_APP\`
- \`ProsenjitOS:execution-manifest:v2:DRIVER\`
- \`ProsenjitOS:execution-manifest:v2:PACKAGE\`

The longest currently defined tag is 44 text bytes plus its NUL byte; plus the 96-byte canonical prefix, the signature-message buffer maximum must be **141 bytes**.

Production rules:

- v1 manifests are rejected in production. The old v1 domain tag is never accepted as a fallback.
- Re-sign the shipped \`/init\` artifact with a v2 INIT_IMAGE manifest as part of the migration.
- Verify exact image length and SHA-256 against the bytes that will be mapped.
- ABI incompatibility, unknown purpose, unknown key, key-policy failure, revoked key, malformed reserved bytes, and signature failure all deny.
- The public verification key is selected internally from the trusted store using key ID and purpose.

### 2.3 Verified-image evidence and execution pipeline

The approved trust chain is:

~~~text
immutable image snapshot + manifest
    -> strict v2 parse and ABI validation
    -> internal trust-store lookup (key ID + purpose + revocation policy)
    -> purpose-domain signature verification
    -> image length + SHA-256 match over the exact snapshot
    -> minimum release-sequence check
    -> internal verified-image admission context
    -> one-shot authorization/token issue
    -> authorized ELF mapping
    -> authorized first CPL3 thread publication
~~~

Requirements:

- **R-PIPE-1:** Bytes verified are the bytes mapped. The image must remain immutable for the entire verification-to-map interval, or the loader must own an immutable snapshot and map only from that snapshot. Pointer/length equality alone is not sufficient if bytes can change.
- **R-PIPE-2:** A verified-image context is created only by the manifest-verification implementation and remains private to that translation unit. Its existence is the proof that verification completed. Do not expose a caller-constructible context, a caller-supplied verification record, or a public “signature_verified” boolean.
- Token issuance must use that internal evidence. No external caller may mint an execution token by supplying a record, key, digest, purpose, or context.
- The existing file-admission API that verifies a caller-supplied signature/public key is not a substitute for this manifest trust chain. Metadata such as \`local_trusted\` may not authorize executable code.
- **R-PIPE-3:** DENY, BLOCK, QUARANTINE, malformed/error, missing evidence, and unknown states all fail closed.
- **R-PIPE-4:** Generic ELF mapping helpers are not production authorization APIs. Move raw mapping behind a private implementation boundary; production callers must use the verified/authorized path. Keep any direct test loader entry point test-only and absent from the production link/call graph.

### 2.4 One-shot authorization and process execution state

The existing \`exec_authorized\` byte is to be removed. There must be exactly one source of truth: an atomic per-process \`exec_state\`.

Approved states:

| State | Meaning |
|---|---|
| \`EMPTY\` | No authorized executable mapping is pending or active. |
| \`LOADING\` | One loader owns the mapping transaction. |
| \`AUTHORIZED\` | A verified mapping is ready for exactly one first-user-thread claim. |
| \`PUBLISHING\` | One thread-init operation has consumed the authorization and exclusively owns first-thread construction/publication. |
| \`SPENT\` | The one-shot authorization cannot be reused. This state follows successful or failed publication; a failed publication leaves no runnable user thread. |
| \`UNLOADING\` | One unload/exit cleanup transaction owns the executable mappings. |
| \`POISONED\` | Cleanup did not prove safe release. Permanent fail-closed process state; no scheduling or new thread attachment. |

Allowed transitions:

~~~text
EMPTY -> LOADING
LOADING -> AUTHORIZED              (verified load committed)
LOADING -> EMPTY                   (load failed; rollback fully succeeded)
LOADING -> POISONED                (rollback/cleanup failed)

AUTHORIZED -> PUBLISHING           (one-shot thread-init claim)
PUBLISHING -> SPENT                (success or any later failure; never restore)

AUTHORIZED -> UNLOADING
SPENT -> UNLOADING                 (only after all execution is quiescent)
UNLOADING -> EMPTY                 (all required cleanup succeeded)
UNLOADING -> POISONED              (any required cleanup failed)

POISONED -> no runtime recovery transition
~~~

No other transition is permitted. In particular:

- A second load, second thread-init claim, unload, or process exit must not cross an active \`LOADING\`, \`PUBLISHING\`, or \`UNLOADING\` transaction.
- \`SPENT\` denies another initial user-thread authorization. It does not by itself make a process/thread runnable; normal registry, ownership, process-state, and scheduler checks still apply.
- The scheduler may never run a user thread from \`LOADING\`, \`AUTHORIZED\`, \`PUBLISHING\`, \`UNLOADING\`, or \`POISONED\`. A valid already-published initial user thread may run while the process is \`SPENT\`, subject to all normal thread/process checks.
- A test-only or otherwise unauthorized loader path must never set \`AUTHORIZED\`. If it shares the process lifecycle object, it must leave the execution authorization non-reusable; preferably isolate the fixture in a test-owned process.

### 2.5 R-TOK requirements

- **R-TOK-1:** Bind authorization to the exact process object, immutable image snapshot/pointer, image length, and SHA-256 digest.
- **R-TOK-2:** Bind purpose and signer/key identity. Re-check that the loader's expected purpose matches.
- **R-TOK-3:** Consume the one-shot token before mapping. A failed load does not restore the token.
- **R-TOK-4:** Entering a load attempt must not expose AUTHORIZED prematurely. Only a completely successful authorized mapping transaction may commit \`LOADING -> AUTHORIZED\`.
- **R-TOK-5a (Amendment A-1):** Every concurrent read and write of the execution state uses one consistent atomic synchronization policy. No plain non-atomic access may remain in thread, loader, process, scheduler, or exit paths.
- **R-TOK-5b (Amendment A-1):** Load, unload, first-thread publication, and process exit for the same process are mutually serialized. The mapping cannot change between the \`AUTHORIZED -> PUBLISHING\` claim and the final thread-publication commit.
- **R-TOK-5 / Amendment A-2:** Replace the flag with atomic \`exec_state\`. State transitions are serialized using the existing process-registry admission mechanism unless a fresh complete lock-order audit proves that an additional primitive is unavoidable. Do not keep two competing authorization fields.
- Thread init performs pointer/basic argument checks first, then claims \`AUTHORIZED -> PUBLISHING\` before mapping validation or any operation that can fail. The claim is one-shot. Every later failure ends in \`SPENT\`; never restore AUTHORIZED and never allow a retry.
- Complete user interrupt-frame and stack validation/construction before the thread becomes externally publishable or runnable. Audit the current \`thread_initialize()\` split: a registry-visible NEW thread must not be schedulable before its CPL3 frame is complete.
- The final publication/commit must follow the established process-registry to thread-registry lock order. No path may take these locks in reverse order.
- **R-TOK-6:** Image pages and user-stack pages belong to one rollback/cleanup transaction. Check every unmap/destroy result. If any cleanup step fails, mark the process POISONED/unrunnable, report the cleanup error, retain all page/table/object references and ownership records that may still be needed, and never claim those resources were released. The scheduler, thread-attach entry points, process-exit path, and publication path must all enforce POISONED.

### 2.6 Anti-rollback

- **R-RB-1:** The trusted kernel carries a compile-time minimum release sequence for every enabled execution purpose.
- **R-RB-2:** A manifest below its purpose's minimum sequence is denied before authorization/token issuance.
- **R-RB-3 (future extension):** Multiple independently versioned apps/drivers require a signed artifact identity and per-artifact minimum sequence in a later manifest version. Do not overload the current v2 format silently.
- A compile-time floor is trustworthy only when the kernel itself is trusted. It does not prevent booting an older still-signed kernel. Secure Boot revocation (dbx/SBAT where applicable) and later TPM NV anti-rollback are separate future gates.

## 3. Amendment history

### Amendment A-1 — 2026-12-31

**Reason:** Atomic consume alone leaves data races on other accesses; an atomic flag alone also leaves a window in which another CPU could unload mappings between authorization consume and thread publication.

- **R-TOK-5a:** All concurrent execution-state reads/writes follow the same atomic synchronization policy.
- **R-TOK-5b:** Load, unload, thread publication, and process exit for one process are serialized. The mapping cannot change from consume through publication.
- Before choosing a lock, compare the complete call graph with \`docs/SMP-LOCKING-DEPENDENCY-AUDIT.md\`. Do not add a lock or new lock edge without that review.
- First implementation scope includes every access in \`kernel/thread.c\`, \`kernel/elf_loader.c\`, and \`kernel/process.c\`.
- N-18 must include the thread-init-versus-unload race.
- Any mapping that cannot safely be released retains its ownership/reference record.

### Amendment A-2 — 2026-12-31

**Reason:** Keeping the old flag beside a second state creates two sources of truth. A lifecycle state also makes load, unload, process exit, and thread publication exclusion explicit.

- Replace \`exec_authorized\` with the single atomic \`exec_state\` described above.
- Use the existing \`process_registry_lock\` for short state claims/commits, maintaining the established \`process_registry_lock -> thread_registry_lock\` order. No new lifecycle lock is approved by this design review.
- Use a claim/work/commit pattern: claim a state under the registry lock, release the lock for allocation/mapping/unmapping/TLB work, then reacquire it to commit the outcome. The intermediate state excludes competing operations.
- Do not hold the process registry or thread registry lock across PMM allocation/free, address-space mutation, paging, TLB shootdown/wait, blocking, or context switch.
- The state machine must cover process exit/resource release, not only the public ELF unload helper.
- \`thread_process_has_live()\` must distinguish “none” from error/unknown. CPU-admission failure, invalid CPU registry, or inability to inspect threads is not proof that there are no live threads. LIVE or ERROR/UNKNOWN blocks destructive unload.
- Audit every direct address-space map/unmap/destroy caller. Any caller outside the execution-state gate must be brought under lifecycle ownership or proven unable to touch the executable mapping.

### Amendment A-3.1 — 2026-12-31 — capability-formula scope clarification

**Reason:** Clarify which process class uses the parent permission formulas without changing the approved formula terms or expanding v1 authority.

- The **Parent Held** and **Parent Delegable** formulas apply only to the root supervisor process `/init`.
- Every other process derives its held authority using the **Child Held** formula. In v1, every non-`/init` process has an empty delegable set.
- Consequently, only root supervisor `/init` may spawn a child process in v1. A child process cannot spawn or delegate spawn authority.
- This is a scope clarification only. It does not alter any formula, capability bit, trust purpose, or other frozen security decision.

## 4. Lock-order and lifecycle constraints

The related SMP audit records these existing orders/boundaries:

1. Address-space mutation nesting: **address-space lock -> kernel paging lock -> PMM lock**.
2. Process/thread publication nesting: **process_registry_lock -> thread_registry_lock**.
3. Local interrupt masking is not cross-CPU exclusion.
4. The process registry lock is an admission/metadata lock, not a lock to hold while doing allocator, page-table, TLB, or long teardown work.
5. The thread registry lock protects registry traversal/lifetime; do not invert the process-to-thread lock order.
6. NMI and hard-IPI handlers must not acquire these contended lifecycle locks.

The state claim/work/commit sequence must be used instead of keeping a global registry lock held during mapping operations. An operation that observes LOADING, PUBLISHING, UNLOADING, or POISONED must fail closed or return an explicit retryable/busy outcome; it must not infer that no operation is active.

Before coding, produce a function-by-function lock/caller table covering:

- \`process_thread_attach_begin()\`, \`process_thread_attach_lock()\`, and their unlock/commit paths;
- \`process_thread_publish_begin()\` and \`process_thread_publish_end()\`;
- \`thread_initialize()\`, \`thread_init_user()\`, registry insertion, run-queue enqueue, and final CPU-local publication;
- \`pros_elf_load_init_authorized()\`, generic ELF mapping helpers, \`pros_elf_unload()\`, and rollback helpers;
- \`process_exit()\`, \`process_wait()\`, \`process_release_resources()\`, unregister/reap paths, and address-space destruction;
- every direct \`address_space_map*\`, \`address_space_unmap*\`, \`address_space_destroy()\`, and owned-page release caller.

Cross-reference: \`docs/NATIVE-SPAWN-CONTRACT.md\` already records process wait/reap ordering hazards where destructive resource release can precede a later thread-stack/TSS/RSP preflight. The execution-trust work must not claim process-exit serialization complete while that contract can leave partially released resources. Resolve the dependency or explicitly prove, with tests, that the executable mapping/ownership path is safe and retryable.

## 5. Required acceptance tests

Every negative test must assert all applicable properties: authorization DENIED; no unauthorized CPL3 thread registered, queued, or runnable; the token is not reusable; state is not AUTHORIZED/PUBLISHING; no resource is falsely reported free. The exact terminal state depends on the failure point as described below.

| ID | Attack/failure/race | Required result |
|---|---|---|
| N-01 | Unsigned ELF | DENY; no user thread; state remains non-authorized. |
| N-02 | Unsigned file marked \`local_trusted\` | DENY for execution; metadata trust cannot grant execute. |
| N-03 | Image bytes changed after verification/before map | DENY; mapped bytes must be the verified snapshot. |
| N-04 | Manifest bytes altered | DENY signature/parse. |
| N-05 | Unknown signer/key ID | DENY. |
| N-06 | Purpose mismatch between manifest, key policy, and loader | DENY. |
| N-07 | Revoked/disabled signer | DENY. |
| N-08 | Release sequence below trusted purpose floor | DENY before token issue. |
| N-09 | Production build given a development-signed image | DENY; production trust store/binary contains no development key. |
| N-10 | Reuse an already-consumed token | DENY; no second load/publication. |
| N-11 | Apply token to a different process | DENY; original process/token ownership remains correct. |
| N-12 | Substitute image pointer, length, or bytes/digest | DENY. |
| N-13 | Admission result is QUARANTINE, BLOCK, error, or unknown | DENY; never treat as ALLOW. |
| N-14 | Allocation/mapping fails halfway through load | DENY; full rollback leaves EMPTY; any rollback failure leaves POISONED and retains ownership. |
| N-15 | Production v1 manifest | DENY; no legacy fallback. |
| N-16 | Thread validation/initialization fails after AUTHORIZED claim, then caller retries | First attempt ends SPENT with no runnable thread; retry DENY; state is never restored to AUTHORIZED. |
| N-17 | Inject an unmap failure during rollback/unload | POISONED, permanently unrunnable; error reported; surviving mapping/page/table references remain owned and are not freed/reused. |
| N-18a | Two CPUs concurrently call first user-thread init for the same authorization | Exactly one PUBLISHING claim; at most one user-thread publication; loser DENY. |
| N-18b | Thread init races ELF unload | Exactly one lifecycle claim wins. If publication wins, unload is refused/retryable until safe; if unload wins, init is denied. No thread may reference an unmapped image or stack. |
| N-18c | Thread init races process exit/reap | Dead/reaping process never publishes a user thread; exit cannot release resources while PUBLISHING is active. |

N-18 barriers must deterministically exercise both winner orders at claim/commit boundaries. Repeated stress alone is insufficient. Include a real multi-vCPU QEMU runtime test (at least two CPUs) as well as host-side state-machine/concurrency tests; a pthread model alone does not prove kernel cross-CPU correctness.

### Positive acceptance (mandatory)

At least one correctly signed v2 image for an enabled purpose must:

1. pass the real production verification and trust-store path;
2. map exactly the immutable bytes whose length/digest were signed;
3. publish exactly one authorized initial user thread;
4. enter CPL3 and execute an expected marker/return path;
5. retain W^X/NX and normal process/thread/scheduler checks; and
6. prove that the production binary has no alternate unauthorized loader path.

A gate that makes all execution fail does not pass acceptance.

## 6. Ordered implementation plan

Do work in dependency order. Each phase requires source review, tests, exact-head CI evidence, and an updated checklist before moving on.

### Phase 0 — Rebase the plan against the actual implementation head

- Re-read this document, the lock audit, native-spawn contract, all listed source files, and every current open PR touching loader/process/thread/address-space paths.
- Record the exact base SHA, overlapping PRs/files, and dependency order. Preserve existing work; do not wholesale cherry-pick overlapping branches.
- Create a dedicated implementation branch/PR from the verified base. No force push, history rewrite, blind overwrite, or out-of-order merge.
- Map every existing \`exec_authorized\` read/write and every load/unload/thread-init/exit caller before editing.

### Phase 1 — R-TOK-5 + A-1/A-2 state machine + N-16

- Replace the byte with one atomic \`exec_state\`; remove every old-field access.
- Implement short claim/work/commit helpers using process-registry admission and the reviewed lock order.
- Cover loader start/commit/rollback, thread-init claim/commit/failure, unload, process exit, scheduler admission, and all attachment/publication paths.
- Construct and validate the user frame before any runnable/publication boundary.
- Make process/thread liveness inspection fail closed on ERROR/UNKNOWN.
- Add deterministic N-16 retry-after-failure regression.
- Add host-side state-transition tests, then N-18a/b/c barrier-controlled tests; follow with real two-or-more-vCPU QEMU races.
- Do not proceed with a partial fix that only changes the field type or only changes \`thread_init_user()\`.

### Phase 2 — R-TOK-6 rollback ownership and N-17

- Convert image, stack, page-table, and owned-page rollback into checked transactions.
- Check every unmap/release result; no ignored cleanup failure.
- Add the persistent POISONED/unrunnable enforcement at scheduler, thread attachment, publication, and process-exit boundaries.
- Preserve ownership/reference records for mappings/pages that could not safely be removed.
- Add deterministic unmap-failure injection and N-17 assertions.
- Reconcile the process wait/reap preflight/partial-release issue in \`docs/NATIVE-SPAWN-CONTRACT.md\`; no partial resource release may be mislabeled as successful teardown.

### Phase 3 — Manifest v2, purpose trust, verified-image context, and anti-rollback

- Implement the fixed v2 purpose field and exact purpose-specific domain tags; update message buffer maximum to 141.
- Reject v1 in production and re-sign the shipped /init image.
- Move verification evidence and token issuance behind the private verifier boundary.
- Bind signer identity and purpose into the issued one-shot authorization.
- Add revocation/disabled-key checks and a compile-time minimum release sequence for each enabled purpose.
- Keep development signing trust in a separate development-only build. Add the production negative test for a development-signed image.
- Keep unsupported purposes disabled until their corresponding loader and policy are complete.

### Phase 4 — Loader boundary, complete matrix, production acceptance

- Remove unchecked generic loader entry points from the production caller surface; retain only test-only helpers in the test build.
- Run N-01 through N-18 and the positive CPL3 acceptance.
- Build with the build-script environment selector **PROSENJITOS_TEST_BOOT** OFF. The C preprocessor macro is **PROSENJIT_TEST_BOOT**; do not confuse the two names.
- Inspect the production binary/link map: no development public key, embedded test harness, unsigned bypass, or production caller of the unchecked generic loader.
- Run the full required Build/Boot and Security Architecture workflows on the exact same final commit SHA. Include host tests, ISO QEMU, Native BIOS QEMU, and the applicable multi-vCPU UEFI/OVMF runtime race tests.
- No required test may be SKIPPED, silently path-filtered, or inferred from an older head. Record exact workflow run IDs, commit SHA, every test result, and any unsupported hardware boundary.
- Only after every acceptance item passes may the implementation PR be considered complete/mergeable.

## 7. Completion checklist

The work is **not complete** until every box below has exact-head evidence:

- [ ] No remaining \`exec_authorized\` field or non-atomic legacy access.
- [ ] Single atomic \`exec_state\`, all transitions enumerated and enforced.
- [ ] A-1/A-2 process lifecycle serialization covers loader, unload, publication, process exit/reap, scheduler, and direct address-space callers.
- [ ] Lock-order audit updated; no reverse edge or lock held across PMM/paging/TLB/block/context-switch work.
- [ ] \`thread_process_has_live()\` or replacement distinguishes NONE from ERROR/UNKNOWN and fails closed.
- [ ] First CPL3 frame complete before registry/runnable publication.
- [ ] N-16 and N-18a/b/c pass, including deterministic both-order barriers and real multi-vCPU QEMU.
- [ ] R-TOK-6 checked rollback, POISONED enforcement, and retained ownership verified.
- [ ] N-17 injected cleanup failure passes.
- [ ] v2 manifest parser/verifier, purpose-domain separation, trusted signer lookup, revocation and 141-byte message bound pass.
- [ ] v1 production deny and development-signed production deny pass.
- [ ] Per-purpose anti-rollback floor is enforced.
- [ ] All N-01 through N-18 pass.
- [ ] Positive signed v2 image reaches CPL3 and executes the expected marker.
- [ ] Production binary has no dev key, test harness, unsigned bypass, or unchecked production loader path.
- [ ] Build/Boot and Security Architecture pass on the exact same final SHA with no required skips.
- [ ] Relevant process teardown/native-spawn contract is resolved and documented.
- [ ] Documentation, PR dependency order, exact-head workflow IDs, and remaining limitations are recorded.

## 8. Explicit non-goals / future milestones

This plan does not claim to implement:

- UEFI native loader completion or the entire Secure Boot chain;
- measured boot, TPM PCR policy, TPM NV monotonic anti-rollback, or dbx/SBAT kernel revocation;
- a general driver loader or driver execution gate;
- package installation/update infrastructure;
- disk encryption, IOMMU policy, or compatibility sandboxing;
- arbitrary multi-artifact anti-rollback identity beyond the current purpose floor.

Until a dedicated driver loader and purpose-specific driver gate exist, external kernel-module loading remains disabled. A future milestone may extend the format or trust policy only through a separately dated amendment with a reason; do not silently rewrite this frozen contract.

## 9. Change-control rules

- This document is the canonical frozen execution-trust implementation plan.
- Amendments must be dated, numbered, state the reason, and preserve prior decisions unless the amendment explicitly supersedes them.
- A documentation update is not implementation evidence. Mark a requirement complete only with source references and exact-head test/CI evidence.
- Preserve existing passing changes and open PR work. Reconcile overlapping code path-by-path; do not merge stacked dependencies out of order.
- The implementation owner (human or AI) must report exact base/head SHA, files changed, tests executed/skipped, workflow run IDs, and unresolved risks.
