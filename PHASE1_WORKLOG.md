# Phase 1 Worklog

Chronological entries. No CI/CL is run by this agent under the current directive.

## 2026-11-28 — P1-AUDIT-001
- **Problem:** Resume Phase 1 audit against authoritative GitHub source and compare main with PR #642.
- **Verified baseline:** main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 branch `phase1/transactional-wait-reap-20261114` at `a1654c51a20a9d610ecde24f8b9361878762d303`.
- **Source facts:** main `process_wait()` releases handles/address space before `process_unregister()` and `thread_reap_process()`; main registry scans in `thread_process_has_live()`, `thread_process_reapable()`, and `thread_reap_process()` are unbounded. PR #642 adds aggregate preflight and bounded/validated registry checks; these are existing candidate fixes, not duplicates to reimplement.
- **Files changed:** Initial three tracking docs on `phase1/tracking-audit-20261128`; latest progress checkpoint in this PR.
- **Implementation:** Tracking branch created from main. Commits: `208380e4ca06b2e431bd2bfd2256d32b31a51821` (progress), `247d8601bfb230063cbb087f8f34d359ea400678` (worklog), `8fc3c40ca5f2ed352e1de71de44782ebeadda564` (handover), `c862564599de300fbae603e65d17009236cd2767` (comparative-audit handover), `5984d491ef60b0f55d3655595c5133b823598b1c` (latest progress checkpoint).
- **Push confirmation:** GitHub contents API accepted each commit; branch ref must be queried for final current head.
- **Tests:** None executed; user assigned CI/CL to separate workflow.
- **Remaining:** Complete comparative review of PR tests/dependencies; assess native launch gate; audit PMM/VMM/heap/ProsenjitFS crash recovery; implement remaining confirmed defects and prepare PRs with exact-head runtime verification pending.

## 2026-11-28 — P1-AUDIT-002
- **Problem:** Check whether the thread registry can hang lifecycle/reap processing and whether PR #642 already fixes it.
- **Root cause:** Main lifecycle helpers traverse the registry without a cycle/count check; `thread_process_reapable()` calls the live-thread scan first. A cyclic list can keep these checks from returning.
- **Classification:** Provisional Medium availability hardening under corrupted-registry conditions; scope of corrupt-pointer reachability requires continued review.
- **Correction:** No correction applied to main. PR #642’s branch already contains registry validation, fail-closed liveness check, bounded walk and cycle/corruption regressions. Avoid duplicating; audit its exact tests and overall patch scope.
- **Regression tests:** None run. PR test presence is not execution evidence.
- **Verification:** Source comparison through GitHub API only; runtime pending.


## 2026-11-28 — P1-DEPENDENCY-003
- **Problem:** Classify the 66-file PR #642 and establish lifecycle dependency boundaries before extraction.
- **Verified input:** PR #642 exact branch head a1654c51a20a9d610ecde24f8b9361878762d303; changed-file inventory contains 66 paths. Full inventory is grouped in PHASE1_HANDOVER.md.
- **Review result:** Process/thread lifecycle directly depends on scheduler/context-switch/IDT, address space/paging, PMM/heap, object/handle/IPC, syscall/usercopy/ABI, ELF/admission/VFS refs and boot self-test integration. Boot protocol producer/parser, storage/crash-record code, and workflow policy changes are independently reviewable; no lifecycle dependency is yet established for storage/crash records. Build/security workflow changes alter runner/concurrency configuration and should not be silently included in a lifecycle correctness decision.
- **Corruption test evidence:** PR branch contains registry identity/owner/stack corruption tests, bounded run-queue validation, stage 1-5 rollback cleanup assertions, additional preflight rejection/retry cases, and aggregate wait/reap preflight. Some fixtures use scalar snapshots/fingerprints rather than full graph snapshots; exact assertion coverage remains open. No tests executed.
- **Files changed:** PHASE1_HANDOVER.md and PHASE1_PROGRESS.md on tracking branch only.
- **Commit:** Handover map eba2a13327269d62e71830723596beb7cf65ea4f; progress checkpoint b447ea0a8ded867955a65a8214c5fa83fe8759e5.
- **Push status:** GitHub contents API accepted commits; verify actual ref after this worklog commit.
- **Tests:** None. Runtime verification PENDING; no CI workflows triggered.
- **Next:** Finish PR hunk/dependency review and zero-mutation assertions, then proceed with PMM/VMM/heap and ProsenjitFS source audit.


## 2026-11-28 — P1-ROLLBACK-004
- **Source change:** Replaced FNV handle-table fingerprints in the unpublished and queued spawn-rollback rejection fixtures with exact per-entry comparisons of object pointer, generation, rights, and reserved bits.
- **Reason:** A hash fingerprint can collide and does not prove zero mutation of every handle entry. The stronger assertion directly checks all fields used by handle-table validation and teardown.
- **PR:** #642, branch `phase1/transactional-wait-reap-20261114`, exact current head `462ef15fe32bf75e163cc2b84a50597395e62e0e`; PR remains open and draft.
- **Cross-check:** This reuses the existing rollback preflight tests; it adds no new lifecycle implementation and does not alter the workflow files.
- **Tests:** Not run by instruction. Runtime verification PENDING; no CI workflows triggered.
- **Remaining:** Full 66-file/hunk and dependency review, broader resource/registry zero-mutation assertions, PMM/VMM/heap/ProsenjitFS source audit, and independent exact-head verification.
- **Tracking branch base before this update:** `d4dd0adef60e0b91699cb4505d9496a938907df2`.


## 2026-11-28 — P1-WORKFLOW-SCOPE-005
- **Review:** Inspected both workflow diffs in PR #642. They removed the established runner selector, changed build timeout and concurrency cancellation, added branch push triggers, and added diagnostic steps. These are independent of kernel lifecycle correctness.
- **Change:** Restored `.github/workflows/build.yml` and `.github/workflows/security-design.yml` byte-for-byte to official main at `495291ecf1f2eda34d507e1c8ed09af641e9bb86`. PR #642 now changes 64 files; neither workflow appears in its changed-file list.
- **Verification:** GitHub ref and PR metadata both report head `58bcf8f808baa549cf3180af1a21e558c1afd562`; both workflow files compare equal to main; PR #642 remains open, unmerged, draft.
- **Tests:** None run. No workflow was triggered or awaited. Runtime verification PENDING.
- **Next:** Continue exact source/test review of the remaining PR files and dependency-ready PMM/VMM/heap/ProsenjitFS requirements.


## 2026-11-28 — P1-ROLLBACK-006
- **Source change:** Extended the existing stage 1–5 spawn rollback fixture with before/after checks for PMM free-page count, allocated and quarantined kernel-stack slot bitmaps, runnable-thread count, and process-registry cardinality.
- **Requirement:** Every failed construction/registration/enqueue stage must remove all resources and publication state.
- **PR #642 exact head:** `ac4c54be132bab45cd7f840f85aadc12e927c275`; branch ref and PR head match. The commit adds 18 lines to `kernel/process.c`.
- **Cross-check:** The snapshot uses the existing read-only stack allocator API and existing process/PMM/scheduler counters. No workflow files changed; PR remains draft.
- **Tests:** Not run under the no-CI/CL instruction. Runtime verification PENDING.
- **Remaining:** These scalar/bitmap checks improve leak detection but do not yet snapshot every page-table entry, ownership-list link, process/thread registry slot, or queue-neighbor link for each corruption rejection.


## 2026-11-28 — P1-CRASH-RECOVERY-007
- **Confirmed defect:** `pros_crash_record_attach_internal()` reset `crash_sequence` before scanning the two persistent slots while `pros_crash_record_capture()` remained callable from fatal exceptions, including NMI. A capture during slot I/O could create a pending sequence from the temporary zero value; attach then restored the persisted sequence/cursor, leaving the pending record stale.
- **Fix:** Attach claims the existing atomic capture guard through the entire slot scan and publishes the panic writer only after sequence/cursor discovery. Detach claims the same guard, clears panic readiness before state, and declines without mutation if capture/attach owns it.
- **Regression coverage added:** The crash-record mock block read attempts a capture during reattach; the fixture requires ENOTSUP, no pending record, retained persisted sequence, correct next-slot, and the same latest record. A second fixture proves detach while the guard is owned leaves the attachment/callback state intact.
- **PR #642:** exact current head `e5f8a24fa8fac336d4a44c0b2478919b29c6a465`; open, unmerged, draft.
- **Cross-check:** The crash-record integration audit states exception dispatch captures before fatal handoff and that NMI avoids storage I/O. The regression calls the actual attach path through the mock block-device reader.
- **Tests:** Not run under the explicit no-CI/CL instruction. Runtime verification PENDING.
- **Remaining:** Review pending-record operations against NMI interleaving and source-audit the full crash-write/recovery matrix; test code has not executed.


## 2026-11-28 — P1-HISTORY-REVIEW-008
- **Verified history shape:** GitHub compare from main `495291ecf1f2eda34d507e1c8ed09af641e9bb86` to PR #642 head `e5f8a24fa8fac336d4a44c0b2478919b29c6a465` reports 1,036 commits ahead, zero behind, and a 64-file tree diff. The compare response exposes at most 250 commit entries; its visible range includes repeated same-message commits.
- **Safety:** No history was rewritten, reset, or force-pushed. PR #642 remains draft/unmerged. Treat the commit graph as an outstanding review item; do not collapse or rewrite it without a separate, explicit branch strategy review.
- **Open PR cross-check:** PR #642 is the kernel/crash-record implementation branch; PR #652 is tracking documentation. No merge performed.
- **Next:** Continue exact hunk/dependency review with the complete current tree diff, and identify whether the long commit chain affects review/merge safety before proposing any branch restructuring.


## 2026-11-28 — P1-ROLLBACK-009
- **Source/test change:** Unpublished and registered peer-thread rejection fixtures now snapshot and compare the exact stack-slot allocation/quarantine bitmaps and process-registry cardinality, alongside existing free-page, runnable-count, exact handle-entry, process/thread and root checks.
- **PR #642 current head:** `b5320ccda63456c33b6f0c0cab8c572fc0549b41`; GitHub branch and PR refs match; PR remains draft/unmerged.
- **Tests:** Not run. Runtime verification PENDING.
- **Remaining zero-mutation gaps:** Page-table leaf snapshots, owned-page list contents, complete thread registry slots, and queue-neighbor links are not yet captured for every preflight rejection.



## 2026-11-28 — P1-SOURCE-REVIEW-010

- **Refs verified:** official main/base `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 head `b5320ccda63456c33b6f0c0cab8c572fc0549b41`, open/unmerged/draft, 64 files; PR #652 tracking head before this update `d5edf0e4c6aa408e0b60cd3d230f3cdb1d1514c1`.
- **Hunks/source reviewed:** PR #642 thread registry integrity and process stack/reap preflight, process spawn rollback preflight, address-space destroy/owned-page preflight and commit, PMM allocation/free batch and mixed-free paths, heap live-allocation authentication, plus the Phase 1 master and native-spawn contract sections.
- **Verified implementation evidence:** thread registry validates a bounded maximum of 64 trusted identity slots before following links, rejects cycles/aliases and duplicate stack pages, and validates allocator-slot agreement. Spawn rollback composes process, handle-table, address-space, stack and queue preflights before destructive cleanup. Address-space destroy validates private page-table/leaf ownership, heap-live metadata identity and cross-alias with registered kernel stacks before a mixed PMM release. PMM batch and mixed release validate the full set before changing bits; heap allocation liveness requires membership in a validated allocator chain.
- **Finding classification:** no new defect confirmed in this source slice. This is not a full PR review: remaining changed-file hunks, complete corruption fixture assertions, ProsenjitFS exact source comparison, and the 64-file dependency map still require review.
- **Tests:** none executed. No CI/CL, Build/QEMU or Security workflow was triggered or awaited. Runtime verification PENDING.
- **Next:** continue hunk review across ATA/block/crash-record/panic handoff, filesystem, boot and script changes; compare with main and authoritative subsystem contracts; patch only confirmed gaps.
- **Tracking branch commit will be recorded after all three documents are committed; PR #652 remains open and draft.


## 2026-11-28 — P1-CRASH-TEST-011

- **Gap:** The two-boot crash-record recovery fixture validated sequence, vector, error code, RIP and CR2 but did not assert the documented deterministic zero timestamp for its early-boot trigger.
- **Change:** Added `record.timestamp != 0u` to the existing Boot 2 failure predicate in `kernel/kernel.c`; reused the existing test path and marker. No production behavior changed.
- **PR #642:** commit/head `ec1834f0e436040c34b54aefc54202d0efc296e5`, verified through PR metadata and GitHub compare from prior head `b5320ccda63456c33b6f0c0cab8c572fc0549b41` (one commit, one changed file, one added and one removed line). PR remains draft/unmerged.
- **Evidence boundary:** Source contract states the gate runs before hardware IRQs and zero timestamp is valid; current test now checks the persisted value through `pros_crash_record_peek()` on Boot 2. No tests/workflows executed; runtime remains PENDING.
- **Remaining:** Complete all 64-file hunk/dependency review and compare exact ProsenjitFS recovery source with its canonical contract.


## 2026-11-28 — P1-DEPENDENCY-REVIEW-012 (refreshed)

- **Current refs:** main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 `c9e0635b9b64bc7cf4761b3674c056b9f6a1d769`; PR #648 `971e3ddbabffe335272814954c7871eefbbf3f1b`; PR #652 prior head `ed9156e114ae77f3956e5f8afa0eb2d48ec5cb12`.
- **New PR #642 coverage:** duplicate-target journal corruption rejection now checks exact durable and volatile bytes for the two candidate home blocks and four journal blocks, exact dirty bitmap bytes, and full medium/cache CRCs. Diff since prior #642 head `17b4c629b0e3f521c960b73d2524475ebc168e20` is one file, `kernel/prosenjitfs.c`.
- **New #642 boot hunk:** commit `7a06c179c396b2485abad4d6f904def876bd45f0` restores the exact ELF64 userspace marker searched by current main's Build/QEMU workflow. Source search confirmed the workflow expectation; no workflow was run.
- **ProsenjitFS source review:** replay validates target ranges/uniqueness and journal exclusion, commit/header IDs and counts, checksums and reserved padding before applying home images. Replay failure retains the journal for retry; mount aborts before publishing a root on error. Existing mock-device tests cover interrupted write/replay, accepted-then-EIO, journal-clear write/flush errors, retry and integrity/remount controls. The full architecture and corruption matrix remains under review; no production defect confirmed in this pass.
- **PR #648 source review:** parser C, parser header, layout test and parser test consume the parser-facing header; it now imports canonical ABI structs. Scripts compile with `-Ikernel/include`; the relative include resolves to root `include/abi/boot.h`. Parser-specific limit aliases remain local. Source compatibility was checked; no test/build run.
- **Additional #642 semantic review this pass:** syscall ABI/dispatch, usercopy C/assembly, IPC receive reservation/cancel/commit flow, security quarantine and exec fixtures, and build/stack/timer/crash-record script hunks. This does not complete all 64 changed-file hunks.
- **Paths inspected in this pass (partial hunk review, not full-file signoff):** `include/abi/syscall.h`; `kernel/syscall.c`; `kernel/usercopy.c`; `kernel/usercopy.asm`; `kernel/ipc.c`; `kernel/intent.c`; `kernel/security_exec.c`; `kernel/security_hardening.c`; `kernel/prosenjitfs.c`; `boot/native_stage2.asm`; `scripts/build.sh`; `scripts/test_timer_irq_assembly.sh`; `scripts/test_kernel_stack_guard.sh`; `scripts/test_crash_record_two_boot.sh`. PR #648 consumer paths inspected: `kernel/include/pros_boot_protocol_v1.h`, `kernel/include/pros_boot_protocol_v1_parser.h`, `kernel/boot_protocol_v1.c`, `tests/boot_protocol_abi_test.c`, `tests/boot_protocol_v1_parser_test.c`, both boot protocol test scripts and `Makefile`.
- **Still open:** semantic review of all 64 #642 files; exact rollback snapshots for full process/thread registry and queue order, page-table/owned-page state, and PMM/object references; remaining ProsenjitFS corruption cases.
- **Tests/workflows:** not executed or triggered. Runtime verification PENDING.


## 2026-11-28 — P1-CURRENT-REFS-013

- **Live GitHub refs checked:** main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 `c9e0635b9b64bc7cf4761b3674c056b9f6a1d769`; PR #648 `971e3ddbabffe335272814954c7871eefbbf3f1b`; PR #652 `1ff66b708a16b45f4800022aaec8f006727eabbe` before this documentation checkpoint. PR #642 remains open/draft/unmerged with 64 files; #648 and #652 remain open/draft/unmerged.
- **SHA reconciliation:** Earlier worklog sections record the heads that were current at their respective checkpoints. They are historical references, superseded by the live refs above; they do not identify the current heads.
- **Source reviewed this pass:** PR #642 `kernel/prosenjitfs.c` duplicate-target journal-mount rejection hunk; official-main `docs/FILESYSTEM.md` canonical journal/recovery contract. The fixture checks exact bytes for candidate home/journal sectors and the complete dirty map, retaining whole-medium/cache CRC comparisons. This pass found no additional production defect. The ProsenjitFS architecture/crash matrix and all-64-file semantic review remain open.
- **Tests/workflows:** none executed or triggered. Runtime verification remains **PENDING**.
- **Next:** continue semantic hunk review of remaining boot, ATA/block, crash/panic and filesystem changes; then inspect exact lifecycle rejection/retry snapshots and continue subsystem gaps. No PR merge, history rewrite, or workflow execution.


## 2026-11-28 — P1-BOOT-STORAGE-PANIC-014

- **Live refs before this checkpoint:** main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 `c9e0635b9b64bc7cf4761b3674c056b9f6a1d769`; PR #648 `971e3ddbabffe335272814954c7871eefbbf3f1b`; PR #652 `2e6d1212841914e60cfd398fcbc5952b5c77f293`. All remain open/draft/unmerged.
- **Selected PR #642 hunks reviewed:** `boot/entry.asm` (BSS clear ordering, segment setup, IST4 stack and normal SYS_EXIT test route); `boot/native_stage2.asm` (E820 range checks, EDD path collection and bounded boot handoff); `kernel/ata_pio.c` (IDENTIFY sector-size/identity parsing and bounded panic write); `kernel/block.c` (active-I/O accounting on public read/write/flush paths); `kernel/crash_record.c` (attach/capture guard, pending persistence, clear/consume paths); `kernel/panic_handoff.c` and `.asm` (frame normalization/validation, claim, stack switch and fatal continuation); `kernel/partition.c` (GPT detection and MBR rejection); `kernel/pci.c` (interrupt exclusion around config lock).
- **Cross-check:** Read official-main `docs/FILESYSTEM.md` journal/recovery contract and the PR's crash-record integration audit. Current interrupt/storage design is single-CPU/fail-fast. These were selected changed hunks and dependency-oriented source checks, not complete per-file or all-64-file signoff.
- **Finding:** no additional production defect confirmed from these hunks. Crash persistence still requires independent current-head runtime/reboot evidence; filesystem corruption/torn-write matrix and all-file semantic review remain incomplete.
- **Tests:** none executed; no workflow triggered. Runtime verification remains **PENDING**.
- **Next:** continue semantic review of the remaining changed hunks and tests, then close exact lifecycle state-snapshot and ProsenjitFS recovery gaps only when source evidence establishes a concrete omission.


## 2026-11-29 — P1-LIFECYCLE-ROLLBACK-REVIEW-015

- **Live refs verified:** official main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 `c9e0635b9b64bc7cf4761b3674c056b9f6a1d769` (64 files, open/draft/unmerged); PR #648 `971e3ddbabffe335272814954c7871eefbbf3f1b` (open/draft/unmerged).
- **Source reviewed:** PR #642 `kernel/process.c` spawn rollback helpers and `process_spawn_rollback_selftest()`; `kernel/thread.c` process-wide rollback preflight, per-thread rollback preflight, unpublished abort and bounded registry validation; `kernel/kernel.c` scheduler-created CPL3 launch/exit regression markers; native spawn contract.
- **Verified rollback coverage:** preflight composes process registry/identity and children, self-handle reference count, handle-table close-all, address-space destroy, address-space/stack disjointness, thread registry and run-queue integrity before destructive rollback. Tests include stages 1–5, PMM free pages, stack-slot/quarantine bitmaps, runnable/process-registry counts, wait-channel rejection/retry, peer-thread rejection/retry, handle metadata rejection/retry, address-space ownership rejection/retry, registered rollback, and descendant-child rejection/retry.
- **Remaining gap:** rejection fixtures still do not capture exact full snapshots for every page-table entry, owned-page node/link, process-registry identity slot, thread-registry identity slot, and run-queue neighbor link. The scalar/bitmap/counter checks are useful but are not a complete graph-level zero-mutation proof. No new production bug was confirmed in this source slice.
- **ProsenjitFS cross-check:** official-main `docs/FILESYSTEM.md` records five-barrier plus pre-persist/accepted-then-EIO recovery coverage across create/mkdir, append, truncate, rename/rmdir, preallocation, multi-block writes, journal replay and unmount. This pass did not execute tests or complete the full source-vs-contract matrix; physical power-loss durability remains outside simulated tests.
- **Files changed:** tracking documentation only (`PHASE1_PROGRESS.md`, `PHASE1_HANDOVER.md`, `PHASE1_WORKLOG.md`).
- **Tests/workflows:** none run, per current project checkpoint. Runtime verification remains **PENDING**.
- **Next:** continue remaining 64-file semantic hunk review; design exact lifecycle graph snapshots at the real preflight boundaries; continue ProsenjitFS replay/torn-write/remount audit. No PR merge or history rewrite.


## 2026-11-29 — P1-PMM-PAGE-TYPE-INTEGRITY-016

- **Live refs:** official main remains `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; PR #642 source branch `phase1/transactional-wait-reap-20261114`; source fix commit `f9d878a480d4c2160711c4396520eb77f57a9403`. PR #642 remains open/draft/unmerged with 64 changed files.
- **Confirmed defect:** PMM page-table ownership and user-mappable classification were not enforced as mutually exclusive at all API boundaries. A corrupted overlap bit could make a page-table page appear user-mappable; direct table free and both mixed-free preflight forms did not consistently reject the overlap, potentially normalizing corrupted allocator metadata during release.
- **Fix in `kernel/memory.c`:** `physical_page_is_page_table_unlocked()` and `physical_page_is_user_mappable_unlocked()` now both reject overlapping type bits; `physical_page_free_table_unlocked()`, array mixed-free preflight and bitmap mixed-free preflight reject a table page with a user bit set.
- **Regression source:** PMM self-test allocates a table page, deliberately sets its user bitmap bit, and requires the type queries, direct table free, array mixed-free preflight/free, and bitmap mixed-free preflight/free all to reject. It checks unchanged free-page count, allocated state and page-table bit, restores the corruption, and then requires normal table release.
- **Additional audit:** reviewed address-space destruction preflight (page-table tree bounds/type/alias validation, owned-page mapping correspondence, stack disjointness and PMM batch preflight), PMM mixed release atomicity, heap allocator chain reachability and heap-growth rollback/poison behavior. No second confirmed defect was established in these reviewed slices.
- **Files changed in PR #642:** `kernel/memory.c` only for this implementation checkpoint. PR #652 tracking docs are updated separately.
- **Tests/workflows:** none executed or triggered under the current project instruction. Regression is source-added but **NOT RUN**; exact-head Build/QEMU and Security remain PENDING for this source head.
- **Next:** continue the remaining PR #642 semantic review, then close lifecycle graph-level snapshots and the ProsenjitFS replay/torn-write/remount cross-check. No merge or workflow execution.


### PMM fixture cleanup follow-up — 2026-11-29

The injected page-type-conflict self-test now restores the corrupted bitmap and attempts to release the allocated test page before evaluating the overall fixture result, so even an expected-test failure does not intentionally leak the fixture allocation. Follow-up source commit: `de8a665e168a821ff5addcc7e79f89253a4f5230`. Still source-only; no test or workflow was run.


### Changed-file inventory reconciliation — 2026-11-29

A fresh GitHub paginated PR file listing reports **67 changed paths** for PR #642, not 64 as stated in earlier checkpoint summaries. Treat 67 as the current authoritative inventory count; prior “64-file” references are historical/stale and are superseded. The latest PMM implementation commit on the PR branch is `de8a665e168a821ff5addcc7e79f89253a4f5230`. The new PMM change modifies the existing `kernel/memory.c` path; it does not add a new path. Continue the semantic audit against the full 67-path inventory.


### 2026-11-29 — thread lifecycle / run-queue semantic audit continuation

- Verified live PR #642 head `de8a665e168a821ff5addcc7e79f89253a4f5230`; PR is open/draft/unmerged with 67 changed paths. PR #648 and PR #652 also remain open/draft/unmerged.
- Re-read `kernel/thread.c`: `thread_registry_validate()` bounds the registry to 64 stack slots, authenticates each node against the slot identity table, rejects repeated/cyclic nodes, duplicate slots, duplicate physical stack pages, and bitmap/registry disagreement. `thread_runq_validate()` checks head/tail consistency, registered membership, bidirectional predecessor links, READY state, and bounded traversal.
- Re-read process-wide/per-thread spawn rollback preflight and `thread_abort_unpublished()`: stack/PTE/PMM release preflight and queue membership are checked before registry unlink/release. Re-read aggregate process-thread reapability and `thread_reap_process()`: target stacks are collected and released in one paging/PMM batch before registry metadata is cleared.
- No additional confirmed defect was established in this inspected slice. Full graph-level zero-mutation snapshots across every lifecycle rejection remain incomplete; source review is not runtime proof.
- No tests, CI/CL, Build/QEMU, or Security workflows were run. PRs remain unmerged; no merge authorization is implied.


### 2026-11-29 — PR #648 missing ABI header and type collision fix

- Confirmed PR #648's parser header included `../../include/abi/boot.h`, but the path did not exist in the branch. The canonical header was added from main's `495291ecf1f2eda34d507e1c8ed09af641e9bb86`; fetched branch content was byte-for-byte identical to main.
- The newly added canonical header defines `struct pros_boot_v1_view`, which collided with the standalone parser header's separate definition of the same tag. Renamed the standalone parser result type to `struct pros_boot_v1_validation_view` in `kernel/include/pros_boot_protocol_v1_parser.h`, `kernel/boot_protocol_v1.c`, and `tests/boot_protocol_v1_parser_test.c`.
- Source commits: `ef64a5cb22d4e8f5b5538083fa0a47ab23afcfad` (canonical header), `85bfcc1cebac385cbbd0a0ccb9b49b940348b5fe`, `e1e7abee11ee1a5c0dbb85b1a813a26c70198836`, `477fda0648de2ac1eb4df3546435e672aae84d4b` (parser type rename).
- Current PR #648 head `477fda0648de2ac1eb4df3546435e672aae84d4b`, 14 changed files, open/draft/unmerged. The branch remains one main-only commit behind the shared base; integration/reconciliation is still outstanding.
- No tests, build, CI/CL, QEMU or Security workflows were run. The change is source-only and not build-verified.


## 2026-11-29 — P1-AUDIT-017: Reconcile current workflow diff and subsystem corruption evidence

- Re-fetched the live PR #642 changed-file inventory and exact patches at head `de8a665e168a821ff5addcc7e79f89253a4f5230`. The inventory is 67 paths and includes `.github/workflows/build.yml`. Its current patch adds GDB installation/verification and invokes the crash-record two-boot test image/harness on native-boot changes. Therefore earlier worklog wording saying the workflow was restored byte-for-byte is stale for the current PR head. The current change is documented as a separate workflow-scope review item; no workflow was run.
- Re-read `kernel/address_space.c` self-tests and confirmed targeted corruption/no-mutation cases for invalid ownership-list head, cyclic list, mismatched VA-to-PA ownership, duplicate ownership records, shared page-table subtree, intermediate entry pointing at a non-table page, and active-CR3 destroy rejection. Re-read `kernel/paging.c` tests for hierarchy permission aggregation and wrong-expected-PA batch-unmap rejection.
- These tests improve component-level coverage but do not close the aggregate process rollback snapshot gap across the process identity list, thread identity slots, run-queue neighbor links, full page-table entry graph and owned-page list nodes for every rejection/retry path.
- No source change, test execution, CI/CL, Build/QEMU, or Security workflow was performed in this checkpoint. Runtime remains PENDING. PRs #642/#648/#652 remain open, draft and unmerged.


## 2026-11-29 — P1-PMM-BUILD-018: Fix exact-head compile failure

- Inspected exact-head Build run `46217033252` for PR #642 commit `de8a665e168a821ff5addcc7e79f89253a4f5230`. All preceding CI mapping, docs, desktop, security-service, timer/IRQ, stack-guard and assembly-source checks passed; the build stopped in the PMM host fixture compile.
- Compiler diagnostic: `kernel/memory.c:717:43: error: 'mask' undeclared` in `physical_page_free_mixed_bitmaps_preflight_unlocked()` table-bitmap loop. The user-bitmap loop declared its bit mask; the corresponding table-bitmap loop did not.
- Fixed by declaring `uint64_t mask = 1ULL << bit;` immediately after extracting the table bitmap bit. Commit: `bf57efde37dcbd665da3404e12e89677e4462acf`.
- Previous exact-head Security architecture check `46217033212` completed successfully on `de8a665e...`; it does not validate the newer commit. No new workflow run/check was visible for `bf57efde...` at checkpoint time. Do not claim the fix builds until a new exact-head result is available.
- PR #642 remains open/draft/unmerged. No manual rerun was requested or triggered. Runtime/build gate remains PENDING.


## 2026-11-29 — P1-PMM-BUILD-019: Exact-head workflow follow-up

- Current PR #642 source head: `bf57efde37dcbd665da3404e12e89677e4462acf`.
- Exact-head Security architecture run `46218684874`: **SUCCESS**.
- Exact-head Build/boot run `46218684838`: **IN PROGRESS** at last poll. Completed successfully: merge-checkout/head identity, docs/architecture, CI mapping, desktop/security-service, timer/IRQ and stack-guard checks, warnings-as-errors kernel/build artifacts, ProsenjitFS block-init diagnostic, exFAT formatter verification, ISO QEMU boot. Native BIOS QEMU was still in progress; isolated crash-record image and two-boot recovery steps had not started.
- No manual rerun was triggered. Exact-head Build/QEMU is not PASS until all remaining steps complete. Phase 1 still has the aggregate lifecycle snapshot gap; do not mark complete yet.


## 2026-11-29 — exact-head Build PASS and lifecycle graph snapshot implementation

- Commit bf57efde37dcbd665da3404e12e89677e4462acf: exact-head Build/boot run 46218684838 SUCCESS and Security architecture run 46218684874 SUCCESS. The Build job completed warnings-as-errors build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, native BIOS QEMU, isolated production crash-record image, and production crash-record write/flush plus two-boot recovery.
- Commit a86956127f9fc22ae7fcf59a96373ec9b7c41147 adds a bounded exact graph snapshot in kernel/process.c: process registry nodes and private identity sidecar links, child owned-page node addresses/VA/PA/next fields, the complete PML4 root entry set, and every non-zero entry in recursively walked user page-table branches. The sparse snapshot rejects capacity overflow, duplicate/cyclic table references, invalid table-page ownership, and malformed owned-page chains rather than truncating.
- The snapshot is captured after controlled rollback-preflight corruption and compared after rejection for unregistered failpoints 6/8/9 and registered failpoints 7/10/11. This is a source/test implementation change; it is not yet runtime-verified.
- Exact-head Security run 46219244556 for a86956127f9fc22ae7fcf59a96373ec9b7c41147: SUCCESS. Exact-head Build/boot run 46219244503: IN PROGRESS at this checkpoint; do not claim the new snapshot tests passed until the full Build/QEMU workflow completes.
- Remaining: verify the new graph snapshot in QEMU, finish the aggregate cross-structure zero-mutation coverage review (including thread identity/queue state in the same rollback acceptance matrix), and continue remaining Phase 1 gates. PR #642/#648/#652 remain open and unmerged; no merge is authorized.


## 2026-11-29 — exact-head verification PASS for lifecycle graph snapshot

- Current PR #642 source head a86956127f9fc22ae7fcf59a96373ec9b7c41147.
- Build and boot-test workflow run 46219244503: SUCCESS on this exact head. Warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, native BIOS QEMU, isolated crash-record test-image build, production crash-record write/flush, two-boot recovery, and post-checkout all completed successfully.
- Security architecture workflow run 46219244556: SUCCESS on this exact head.
- Therefore the new process registry / identity-sidecar / owned-page / user-page-table graph snapshot code compiled and passed the exact-head Build/QEMU workflow. This verifies the workflow's exercised regression path; it does not close all Phase 1 gates or prove SMP safety.
- Remaining lifecycle gap: integrate/extend exact thread registry identity-slot and run-queue neighbor-link snapshots with the process/address-space graph rejection/retry matrix, and finish semantic review of the full PR #642 diff. PR #642 remains draft/open/unmerged. PR #648 integration remains separate and pending. Do not merge or start Phase 2.


## 2026-11-29 — integrated process + thread rollback graph snapshot

- Current PR #642 source head: 43bdfbd97493ade633227d13b1f2ff5deebb3165.
- The rollback snapshot now captures the complete unpublished target process object byte-for-byte (including handle table and address-space ownership roots), every registered process's identity-relevant registry fields, and every identity-sidecar record byte-for-byte. It also captures owned-page node address/VA/PA/next state and every non-zero entry in the child's user page-table graph plus all PML4 root entries.
- Thread-side snapshot now captures every registered thread descriptor byte-for-byte (including registry and runqueue neighbor links), all trusted identity-slot pointers, runqueue head/tail, current thread, TSS RSP0, allocator/quarantine bitmaps, per-thread stack-page allocation state, and physical/effective mapping state for all reserved stack slots. The recorder deliberately does not call lifecycle validators because failpoints 6/7 intentionally inject a nonzero wait-channel field; it authenticates descriptor mappings and bounds/cycle-checks the registry walk while preserving the injected state.
- Process and thread snapshots are paired around unregistered rollback rejection failpoints 6/8/9 and registered rollback rejection failpoints 7/10/11. Existing selftests restore the injected field and retry cleanup.
- Exact-head Security architecture run 46219979278: SUCCESS. Exact-head Build/boot run 46219979277: IN PROGRESS at this checkpoint; do not claim the new integrated snapshot passed runtime until that exact-head workflow completes.
- PR #642 remains Draft/Open/Unmerged. Phase 1 is not complete; other lifecycle/reap gates and full review remain open.


## 2026-11-29 — exact-head integrated process/thread snapshot verification PASS

- Exact PR #642 source head: 43bdfbd97493ade633227d13b1f2ff5deebb3165.
- Build and boot-test run 46219979277: **SUCCESS** on this exact head. Warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, Native BIOS QEMU, isolated production crash-record test image, production crash-record write/flush and two-boot recovery, and post-checkout all completed successfully.
- Security architecture run 46219979278: **SUCCESS** on this exact head.
- This verifies the integrated process/thread rollback graph snapshot code in the exact-head Build/QEMU workflow, including the boot-time process-spawn rollback regression paths exercised by the workflow. It does not establish SMP safety or close all Phase 1 requirements.
- Remaining: full PR #642 semantic hunk review; verify any remaining rollback/retry cases not exercised by the current failpoint matrix; finish the ProsenjitFS recovery-matrix source/test cross-check and PR #648 integration review; preserve all merge gates. PRs #642/#648/#652 remain open and unmerged.


## 2026-11-29 — heap coalescing gap defect found and fixed at source

- PR #642 source commit `2f065f87e6fff596e50c2a491975ca37ab96dcb7` corrected `kfree()` coalescing so a free block absorbs the full gap between page-growth epochs, not only the next block header/payload. Commit `927543e1cfac56dc8975fa582974e5e1e9c0c09b` additionally makes a free tail block absorb trailing mapped page slack up to the committed `heap_end`.
- Regression added to `heap_selftest()`: allocate blocks in separate page-growth epochs, free/coalesce them, then request a 512-byte allocation and assert `heap_end` does not advance. This detects the old behavior, where the gap-free coalesced size was too small and a new heap page was required.
- Exact-head Build/boot run `46220501158` and Security run `46220501153` are automatically queued/pending for source head `927543e1cfac56dc8975fa582974e5e1e9c0c09b`; the heap fix is not runtime-verified until those exact-head checks finish.
- Phase 1 remains open; no PR merge is authorized.


## 2026-11-29 — heap regression fixture refined for isolated gap coverage

- PR #642 source head `fd451edd08060bbf492c21328201a150e3387001` refines the heap regression: it consumes the initial free extent, creates two actual separate growth-epoch blocks plus a later live guard, frees the first two, and verifies 512-byte reuse does not grow the heap. A second assertion requests the entire committed free-tail extent to validate trailing slack reuse.
- Exact-head Build/boot run `46220710516` is pending; Security architecture run `46220710532` is in progress. The refined heap regression is not runtime-verified until exact-head Build/QEMU completes.


## 2026-11-29 — graph snapshot and exact-head verification update

- PR #642 source head `99f0834be38ceced8cbf0c9947da4db404820c89`: Build/Boot run `46221213682` **SUCCESS**; Security run `46221213646` **SUCCESS**. This verifies the process graph snapshot plus thread registry identity-slot, run-queue, full descriptor and stack-arena snapshots on the exact head. The heap retry regression was corrected: retry may reuse a coalesced free extent, so the test now verifies live allocation, writable boundary bytes, and restored heap accounting; failed-growth rollback checks independently verify the saved frontier remains unmapped.
- Follow-up head `26e633b77dc7be97aba0642b538a8c905bdadef5` adds PMM allocation/page-table classification state for each owned-page record and heap-used accounting to the graph snapshot. Security run `46221455180` **SUCCESS**. Exact-head Build/Boot run `46221455169` is **IN PROGRESS** at this checkpoint; do not claim the new PMM/heap snapshot fields runtime-verified until completion.
- PR #642 remains Draft/Open/Unmerged. Phase 1 remains IN PROGRESS; no merge or Phase 2 start is authorized.


## 2026-11-29 — all-slot thread arena snapshot hardening

- Latest PR #642 source head: ce47d444fe146d0c07dc1b9520b0ee244123cc8f.
- The thread-side rollback snapshot now records all 64 × 6 virtual pages in the complete 1.5 MiB thread-stack arena, including currently-unreserved slots, rather than only slots marked reserved/quarantined. The spawned thread guarantees the shared PT for this arena exists during both snapshots; absent leaf PTEs are recorded as unmapped.
- Each arena leaf records physical translation, effective permissions, and whether its physical page remains PMM-allocated. The snapshot also compares all registered thread descriptor bytes (including registry/runqueue links), identity-slot pointers, current/runqueue endpoints, TSS RSP0, slot/quarantine bitmaps, per-thread stack-page allocation state, and all arena leaf state.
- This closes a blind spot where an unexpected PTE in a slot whose allocation bit remained clear could otherwise evade the thread arena snapshot. The process-side graph snapshot separately records the child address-space root/user page-table graph, process/identity registries, owned-page chain and process descriptor state.
- Exact-head Build/boot run 46221920093 and Security architecture run 46221920086 are currently IN PROGRESS. The prior head 26e633b77dc7be97aba0642b538a8c905bdadef5 passed Build/boot run 46221455169 and Security run 46221455180. Do not claim the all-slot enhancement passed until both current-head workflows complete.
- PR #642 remains Draft/Open/Unmerged. Remaining Phase 1 work includes current-head verification, reviewing remaining lifecycle rollback/retry paths beyond injected spawn failpoints, and final exit-gate audit. No merge or Phase 2 work is authorized.


## 2026-11-29 — process descriptor and shared arena table-path snapshot extension

- Latest PR #642 source head: 07665d0d8309185d9990e0184a3ee95629a4d608.
- Process graph snapshot now records and compares every byte of every registered process descriptor, not only selected list/identity/refcount/address-space fields. It continues to record every process identity-record byte, child owned-page node/VA/PA/next and allocation/type state, and the full child user page-table graph (all non-zero entries with table identities).
- Thread graph snapshot scans all 384 leaves across the 64-slot/1.5 MiB stack arena, records each PA/effective permission/PMM allocation bit, and records the exact shared kernel page-table path (kernel root pointer, PML4 entry, PDPT entry and PD entry) backing that arena. It also compares all registered thread descriptor bytes, identity slots, runqueue links/endpoints, TSS RSP0, and stack allocator/quarantine state.
- Exact-head Security run 46222062162: SUCCESS. Exact-head Build/boot run 46222062142: IN PROGRESS at this checkpoint. Earlier Build run 46221920093 was cancelled when newer commits superseded it; it is not a failure result and does not verify the final head.
- Current-head Build/QEMU remains required before treating these snapshot enhancements as runtime-verified. PR #642 stays draft/open/unmerged; Phase 1 exit gates remain open.


## 2026-11-29 — exact-head Build/QEMU and Security PASS

- Latest PR #642 head 07665d0d8309185d9990e0184a3ee95629a4d608 passed Build/boot run 46222062142 and Security architecture run 46222062162.
- Build workflow completed warnings-as-errors kernel build, ProsenjitFS block-init diagnostics, exFAT formatter, ISO QEMU, Native BIOS QEMU, isolated production crash-record image, production crash-record write/flush and two-boot recovery, plus post-checkout.
- This verifies the current process-descriptor and thread-arena snapshot implementation at the exact tested head. It does not by itself close Phase 1: wait/reap rejection tests still need the same aggregate graph snapshot assertions; full final exit-gate audit remains open.
- PR #642 remains draft/open/unmerged. No Phase 2 start or merge.


## 2026-11-29 — wait/reap rejection graph snapshot coverage

- Latest PR #642 source head: cc3e7414b37f804b7ca11d494e022e097d8a1bc6.
- Added shared wait/reap snapshot helpers that capture the complete process registry and all process descriptor bytes, process identity records, child owned-page records and user page-table graph, together with all thread descriptors/identity slots/runqueue links/TSS RSP0 and the complete 64-slot stack-arena mapping graph.
- Integrated baseline-before-corruption / restore / exact-graph-compare assertions into process_wait rejection paths for zombie-with-descendant, runqueue endpoint corruption, reserved handle slot, missing address-space root, invalid and cyclic process-list links, process object header, handle generation/reserved/rights corruption, external-object refcount underflow, invalid stack slot/page ownership, duplicate stack-page ownership, invalid stack size and TSS.RSP0 alias. The duplicate external object is also byte-compared explicitly.
- Exact-head Security run 46222472047: SUCCESS. Exact-head Build/boot run 46222472016: IN PROGRESS. Current-head runtime verification is pending until the complete Build/QEMU workflow finishes.
- PR #642 remains draft/open/unmerged; Phase 1 exit gates remain open.


## 2026-11-29 — exact-head wait/reap graph verification PASS

- Latest PR #642 source head cc3e7414b37f804b7ca11d494e022e097d8a1bc6.
- Exact-head Build/boot workflow run 46222472016: SUCCESS. Warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, Native BIOS QEMU, isolated crash-record image, production crash-record write/flush and two-boot recovery, and post-checkout all passed.
- Exact-head Security architecture run 46222472047: SUCCESS.
- Therefore the wait/reap graph-snapshot rejection tests (zombie-with-descendant, queue endpoints, reserved handle, missing root, process-list pointer/cycle, process header, handle generation/reserved/rights, external object refcount, stack slot/page/duplicate-page/size, and TSS.RSP0 alias) compiled and passed the exact-head Build/QEMU workflow. This verifies the workflow's exercised self-tests; it is not an SMP-safety claim.
- Remaining Phase 1 work: audit the other lifecycle rollback/retry paths and compare them to the acceptance contract; final exit-gate review. PR #642 stays draft/open/unmerged.


## 2026-11-29 — current lifecycle gate status after canonical documentation update

- Source/test checkpoint `ad8b468f031fde475103b63c8e8f3f4ee8137578` passed exact-head Build/boot run `46223016123` and Security run `46223016152`. QEMU logs confirm process lifecycle self-test, scheduler-created CPL3 native process launch, native SYS_EXIT, spawn exit/wait/reap, CPL3 fault isolation/exit/wait/reap, and crash-record two-boot recovery PASS.
- The same verified source checkpoint adds aggregate exact graph snapshots for process/thread registries, all process/thread descriptor bytes, process identity records, child owned-page/PTE graph, all stack arena leaves and page-table path, wait/reap rejection matrix, peer/descendant spawn rollback rejection, and IPC waiter rejection/channel byte preservation.
- Canonical docs (`PROCESS-LIFECYCLE.md`, `NATIVE-SPAWN-CONTRACT.md`, `NATIVE-SPAWN-IMPLEMENTATION-LOG.md`, `DEBUG_LOG.md`) were synchronized in docs-only commit `d9124ec0457f2c6812049982d2888050a6590606`. Exact-head Build run `46223434773` and Security run `46223434766` are IN PROGRESS on that docs-only head; wait for both before claiming the final PR head is green.
- Phase 1 native process-execution exit gate is evidenced as met on the tested source checkpoint; integration remains open because PR #642 is still Draft/Open/Unmerged. No merge, Phase 2 or SMP claim.


## 2026-11-29 — latest canonical foundation-audit sync

- PR #642 source/test head `ad8b468f031fde475103b63c8e8f3f4ee8137578` passed Build/boot `46223016123` and Security `46223016152`; canonical lifecycle/spawn/debug docs were synced in `d9124ec0457f2c6812049982d2888050a6590606`, which also passed Build/boot `46223434773` and Security `46223434766`.
- `docs/FOUNDATION-AUDIT.md` was refreshed in docs-only commit `bafb38f67a8ffdb351b71f008bdaf3b4414a9d1c` to point at the latest exact-head evidence and limitations. Its exact-head Build run `46223725200` and Security run `46223725182` are IN PROGRESS; wait for both before final current-head status.
- PR #642 remains Draft/Open/Unmerged. The Phase 1 native process-execution exit gate is evidenced as met on the previously tested source head; latest docs-only head verification is pending. No merge or Phase 2 authorization.


## 2026-11-29 — authoritative Phase 1 gate reached; latest head revalidated

- PR #642 source/test head `d9124ec0457f2c6812049982d2888050a6590606` contains the integrated process/thread rollback graph snapshots and lifecycle acceptance tests. Its exact-head Build/Boot run `46223434773` and Security Architecture run `46223434766` both passed. The Build log includes warnings-as-errors build, ISO QEMU, native BIOS QEMU, process lifecycle self-test, scheduler-created CPL3 launch, SYS_EXIT, spawn exit/wait/reap, CPL3 fault isolation/exit/wait/reap, and production crash-record write/flush plus two-boot recovery.
- Current PR #642 head is `bafb38f67a8ffdb351b71f008bdaf3b4414a9d1c`, exactly one documentation-only commit beyond `d9124ec...` (`docs/FOUNDATION-AUDIT.md`; compare confirms no source changes). Current-head Build/Boot run `46223725200` and Security Architecture run `46223725182` both completed **SUCCESS**. The Build workflow repeated the warnings-as-errors build, ProsenjitFS diagnostic, exFAT formatter, ISO/native BIOS QEMU, and crash-record two-boot recovery.
- The master specification's Phase 1 exit gate is the **native process-execution foundation**; that scoped gate is now evidenced as met on PR #642. This is not a claim that the full OS/microkernel is complete. SMP/TLB shootdown, dynamic ELF, general public spawn/wait/exit launcher ABI, full user-space microkernel separation, Linux/Windows compatibility and physical ATA power-loss durability remain outside this gate or untested.
- **Integration is still open:** PR #642 remains Draft/Open/Unmerged. No merge was performed. User approval is required before merge; Phase 2 remains blocked until integration is explicitly authorized. PR #648 remains a separate boot-protocol parser/integration review item; it is not silently merged into the Phase 1 process-execution gate.


## 2026-11-29 — latest exact-head crash-path gate completed

- PR #642 current head: `45d0d2cc24b291ab9ce73b5583e10e7a7458da53`; still Draft/Open/Unmerged.
- Exact-head Build/Boot run [46229572434](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46229572434): **SUCCESS**. The workflow verified its merge checkout matched the tested PR head and completed architecture/docs contracts, CI mapping and QEMU timeout tests, desktop/DML, Security Control Center, timer IRQ, warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, native BIOS QEMU, isolated production crash-test image and production crash-record recovery.
- Exact-head Security Architecture run [46229572457](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46229572457): **SUCCESS**.
- Build log confirms Boot 1 performed the production ATA sector write + flush; Boot 2 ran in a new QEMU process against the retained raw image; the production reader recovered sequence=1, vector=6; reserved crash-record sectors remained byte-identical; explicit result: `REAL PANIC WRITE+FLUSH AND TWO-BOOT RECOVERY PASS`.
- This proves the tested QEMU path only. Physical ATA hardware, actual power-loss behavior and torn-sector durability remain unqualified.
- The scoped Master Phase 1 native process-execution exit gate is already evidenced as met on this branch; integration is still pending. Do not merge PR #642 or start Phase 2 without explicit owner authorization. PR #648 remains a separate boot-protocol parser workstream and is not integrated.


## 2026-11-29 — latest PR #642 exact-head GPT fixture correction and verification

- PR #642 current head: `5bcfb56584fbd252dffb90567ff67fe45534d8cb`; state verified **Open/Draft/Unmerged**, mergeable. No merge was performed.
- Compared with the preceding documented exact-head checkpoint `45d0d2cc24b291ab9ce73b5583e10e7a7458da53`, the current incremental diff is confined to `kernel/partition.c`. The GPT boundary fixture now uses a 384-byte entry stride (a multiple of the GPT-required 128-byte granularity) and keeps its cross-sector read case. The 1000-byte, 8-byte-aligned but nonconforming entry-size case remains a negative regression. This is a GPT entry-array conformance fix; no out-of-bounds defect is claimed.
- Exact-head Build/Boot run [46235160330](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46235160330): **SUCCESS** on `5bcfb56584fbd252dffb90567ff67fe45534d8cb`. The full workflow completed warnings-as-errors build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, native BIOS QEMU, isolated production crash-record image, production ATA write+flush and independent second-QEMU-boot recovery, plus post-checkout.
- Exact-head Security Architecture run [46235160335](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46235160335): **SUCCESS** on the same SHA.
- Crash-record recovery is QEMU evidence only. Physical ATA hardware, power-cut behavior, torn-sector durability, and SMP safety are not established.
- PR #642 remains unmerged; no Phase 2 or dependent PR implementation is authorized until explicit owner integration approval. PR #648 remains a separate, unvalidated boot-protocol parser workstream.
- This checkpoint does not mark the whole OS, microkernel, or all Phase 1 requirements complete. Continue the remaining semantic/release-gate audit without weakening any acceptance criteria.


## 2026-11-29 — GPT parser conformance and capacity-overflow fixes verified

- PR #642 current exact source head: `c1bf782657fc90c66d2c683ccc59c33f54d56c82`; PR remains Open/Draft/Unmerged and mergeable.
- UEFI GPT source cross-check: `SizeOfPartitionEntry` must be `128 × 2^n` (current UEFI specification; see [UEFI 2.10, GPT Disk Layout](https://uefi.org/specs/UEFI/2.10/05_GUID_Partition_Table_Format.html)). The earlier 384-byte fixture was invalid. The parser now accepts valid extended sizes without an arbitrary 1024-byte cap, reads the fixed 56-byte standard field prefix from the containing 512-byte sector, and CRC-checks the complete entry array before publishing results.
- Regression coverage accepts 1024-byte and 2048-byte entries and rejects 129-, 384-, and 1000-byte sizes. The 2048-byte test confirms a valid entry larger than the former buffer cap.
- A separate capacity bug was fixed: the GPT loop previously stopped when the output capacity was reached, so its explicit overflow rejection was unreachable and a truncated partition list could be returned as success. The loop now scans until it finds an additional used entry, rejects with EINVAL, and clears the already-populated output. A two-valid-nonoverlapping-entry / capacity-one regression verifies count zero and cleared output.
- Exact-head Build/boot run [46236784389](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46236784389): **SUCCESS** on the exact PR #642 SHA. Exact-head Security Architecture run [46236784397](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46236784397): **SUCCESS**. Build logs include partition discovery self-test PASS in ISO and native BIOS QEMU, plus production crash-record write/flush and independent two-boot recovery PASS.
- QEMU evidence does not establish physical ATA power-loss/torn-sector durability or SMP safety. The whole OS/microkernel and remaining Master Phase 1 requirements are not declared complete.
- PR #642 remains Draft/Open/Unmerged; no merge or dependent PR start is authorized. PR #648 remains a separate boot-protocol workstream with its own host-test/integration gate.


## 2026-11-29 — PR #642 cross-file CI mapping exact-head checkpoint

- PR #642 exact source head: `3b9cccdd0d6b9e8d0d5bf6b330a81a13df400aee` (67 changed files; Open/Draft/Unmerged).
- Updated `scripts/classify_ci_changes.sh` so kernel implementation, kernel-private headers and shared include/ABI changes also select the native integration build and boot tests. This protects the ELF userspace load, address-space, syscall-entry and CPL3 execution contract from being missed by narrow path selection.
- Updated `scripts/test_ci_change_mapping.sh` with process-execution and shared-syscall-ABI cases; refreshed the kernel-runtime and scheduler-ABI expectations to match the broader integration selection.
- First exact-head CI attempt exposed one stale scheduler-ABI test expectation; corrected that fixture and reran both required workflows on the resulting exact head.
- Build and boot-test run [46239994242](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46239994242): **SUCCESS** on the exact SHA. Security Architecture run [46239994301](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46239994301): **SUCCESS** on the same SHA.
- PR #642 remains Open/Draft/Unmerged. No merge was performed or authorized. PR #648's dependent parser implementation remains blocked pending PR #642 integration approval. This checkpoint does not declare the whole Phase 1 or OS/microkernel complete.


## 2026-11-29 — continued cross-file lifecycle/PMM audit

- Re-read PR #642 exact-head `kernel/memory.c`, `kernel/include/memory.h`, `kernel/address_space.c`, `kernel/include/address_space.h`, `kernel/thread.c`, and `kernel/process.c` together. The page-table allocator/type API and mixed bitmap-free API declarations match their implementations and address-space consumers. PMM and address-space bitmap dimensions derive from the same 1-GiB physical limit/page-size constants.
- Address-space destruction builds unique page-table and owned-leaf sets, rejects active CR3 and malformed/aliased page-table structures, checks thread-stack disjointness, then commits the combined PMM release under local interrupt exclusion. The thread registry separately rejects any registered kernel-stack page tagged as a page-table page; the cross-subsystem leaf ownership scan compares address-space-owned data pages against all registered thread stacks. No new confirmed defect was found in this reviewed slice. This remains a single-CPU/IRQ-exclusion contract, not SMP proof.
- Reconciled the ProsenjitFS namespace crash-matrix documentation: FS-51 unlink, FS-52 rename, FS-57 truncate, and FS-58 rmdir each document all five transaction flush boundaries, pre-persist and persist-then-EIO modes, remount/integrity checks, and a successful control. The earlier preliminary suspicion of missing operation-level flush matrices was incorrect; no new filesystem defect or missing matrix is claimed from that pass.
- Exact PR #642 source head remains `3b9cccdd0d6b9e8d0d5bf6b330a81a13df400aee`, with Build/Boot run [46239994242](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46239994242) and Security Architecture run [46239994301](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46239994301) both **SUCCESS** on that exact SHA. This source review does not add new runtime evidence.
- No source change was made because this pass found no confirmed safe-to-separate defect. PR #642 remains Open/Draft/Unmerged; PR #648 remains blocked pending explicit PR #642 integration approval. No merge is authorized.


## 2026-11-29 — PR #648 dependent parser contract revalidation

- Re-read the exact PR #648 head `477fda0648de2ac1eb4df3546435e672aae84d4b` across canonical `include/abi/boot.h`, parser implementation/header, parser tests, and CI path classifier.
- Confirmed parser admission still lacks pre-traversal enforcement of the ABI-declared mmap maximum (4096) and module maximum (256); module overlap validation is pairwise, making early count admission important. Boundary tests for MAX and MAX+1 and zeroed failure output are still required.
- Confirmed `include/abi/boot.h` is not currently in the dedicated `boot_protocol_tests` selector; add it with an isolated-path mapping regression when the dependent implementation is unblocked.
- PR #648 description now records these revalidated findings. Implementation remains blocked until PR #642 integration receives explicit owner approval. No PR was merged and no source code was changed.


## 2026-11-29 — process wait/reap, object handles, and IPC termination cross-check

- Re-read PR #642 exact source head `3b9cccdd0d6b9e8d0d5bf6b330a81a13df400aee` across `kernel/process.c`, `kernel/thread.c`, `kernel/object.c`, `kernel/ipc.c`, their public headers, and `docs/PROCESS-LIFECYCLE.md` / `docs/IPC.md`.
- Confirmed `process_wait()` completes the process-registry/parent/child checks, handle-table close preflight, address-space destruction preflight, cross-subsystem stack-alias preflight, and aggregate thread-reapability check before the first destructive resource release. The caller's exit-code output is published only after successful unregister.
- Confirmed `process_unregister()` requires a DEAD process with no address-space root, exactly the owner object reference, no children, and a reapable thread set; thread stack mappings are then released as one expected-VA/PA batch before registry unlink. Object release validates the live supervisor-writable header before decrementing the already-prechecked owner reference. Handle close-all validates the complete table before closing entries.
- Confirmed process termination preflights registered thread and IPC waiter ownership before changing CR3/current-process state; waiter cancellation and queue mutation remain explicitly scoped to the single-CPU interrupt-exclusion model. IPC docs correctly retain the limitations around dynamic channel lifetime and SMP safety.
- No new confirmed defect or safe-to-separate source patch was found in this cross-file slice. This is a source-level consistency review, not new runtime evidence and not proof of SMP safety, physical power-loss durability, or complete Phase 1.
- PR #642 remains Open/Draft/Unmerged. PR #648 remains blocked pending explicit approval to integrate PR #642. No PR was merged.


## 2026-11-29 — syscall, IPC reservation, and recoverable user-copy audit

- Re-read PR #642 exact source head `3b9cccdd0d6b9e8d0d5bf6b330a81a13df400aee` across `include/abi/syscall.h`, `kernel/syscall.c`, `kernel/usercopy.c`, `kernel/usercopy.asm`, `kernel/ipc.c`, `kernel/object.c`, `kernel/process.c`, and the exception-dispatch/usercopy regression in `kernel/kernel.c`.
- Confirmed syscall admission validates the CPL3 RSP0/IRET frame, applies the process syscall policy, validates capability type/rights before IPC operations, and rejects overlapping IPC receive data/length output ranges. Handle slot/generation validation is repeated before direct table access.
- Confirmed IPC receive uses a monotonic reservation token: reserve stages the message without dequeueing, user-copy failure cancels the reservation, and commit consumes only the matching token. Wait registration checks for a message under the channel lock before blocking; sender wakeup and scheduler post-frame-publication retry cover the early-wake window. Queue/waiter/reservation integrity is checked before array traversal or mutation.
- Confirmed recoverable user-copy page faults are accepted only when both the exact assembly access RIP and CR2 match the published fault state; the exception path changes only the saved RIP to the fixup and clears recovery state. Existing QEMU self-test covers the copy-from-user fault frame/provenance path.
- No new confirmed defect or safe-to-separate patch was found in this source slice. The copy-to-user fault path and SMP/per-CPU behavior are not independently demonstrated by the cited regression; current global fault state and IRQ exclusion remain explicitly single-CPU assumptions. No new runtime evidence was generated by this source review.
- PR #642 remains Open/Draft/Unmerged. PR #648 remains blocked pending explicit approval to integrate PR #642. No merge was performed.


## 2026-11-30 — GitHub-only integration audit and protected-branch result

- Re-fetched PR #642 and confirmed head `a6df5f13d26d30a2f21587ad893b75f8089179ac`, Open/Ready for Review, mergeable. Re-fetched exact-head Build/Boot run `46412287902` and Security Architecture run `46412288029`; both completed successfully.
- Attempted the owner-authorized #642 merge with expected-head SHA protection. GitHub returned HTTP 405 because the `main` branch ruleset requires at least one approving review from a reviewer with write access. No merge occurred and no branch-protection bypass was attempted.
- Re-fetched #653–#662 metadata and exact-head workflow runs. #653's successful runs are on its pre-integration base and do not validate its current combined base. #658–#662 each have successful Build/Boot and Security runs on their respective recorded heads.
- Compared changed-file sets: #642 overlaps #658–#661 in IPC/thread/syscall/kernel source; #642 overlaps #651 in object/handle-table/security-hardening files; #642 also overlaps #648 in boot ABI, CI classifier, and boot documentation. #659–#662 are chained by base branch in sequence. No unsafe file-level overwrite or out-of-order merge was attempted.
- #648 remains Draft/Open, targets an older main SHA, and currently has no workflow runs returned for its head. Existing audit findings remain: enforce mmap/module maximum counts before traversal and ensure canonical boot ABI header changes select the dedicated parser tests.
- Next action: keep #642 pending for required independent approval; once integrated, port #653, then reconcile dependent source PRs in dependency order and rerun exact-head Build/Boot + Security after each combined head. Continue to keep Phase 1 incomplete until integration gates pass.

## 2026-11-30 — CI selector correction and IPC dependency re-audit

- Updated PR #648 `scripts/classify_ci_changes.sh` so a full CI matrix explicitly enables `boot_protocol_tests`; updated `scripts/test_ci_change_mapping.sh` with a boot-protocol source mapping case and an assertion that workflow changes enable the boot-protocol test. Commits: `4bd623cf9b2c8513e1bc40484d9c058b827a1d6e` and `ee6d3bd723037b3da7a196a5838f79b752a3ab20`. Exact-head Actions runs and statuses were absent when checked; no CI-verification claim.
- Re-read #658/#659 patches and #642's corresponding IPC/thread/intent/syscall/kernel changes. #642 already contains receive reservation transactions, channel integrity checks, targeted IPC waiter validation/wakeup, retained waiter identity for receive retry, and scheduler-managed quarantine restoration. #658/#659 add overlapping simpler wake-selection and unquarantine machinery. Treat these as alternative implementations pending reconciliation, not additive patches.
- Verified #642's offset-88 context-switch ABI correction and compile-time guard. The older #658/#659 branch source still uses offset 80 in `kernel/context_switch.asm`; their old exact-head CI cannot prove compatibility with #642. Preserve #642's offset 88 during future integration.
- No dependent PR merged or cherry-picked. #642 remains pending the protected-main approval; #653 and the dependent chain remain gated behind it. Phase 1 remains incomplete.

## 2026-11-30 — Boot Protocol v1 parser count limits

- Canonical `include/abi/boot.h` already declares maximums of 4096 memory-map entries and 256 modules. The kernel parser did not enforce them. Added aliases in `kernel/include/pros_boot_protocol_v1.h`, early admission checks in `kernel/boot_protocol_v1.c`, and over-limit regression fixtures in `tests/boot_protocol_v1_parser_test.c`.
- PR #648 head after these changes: `374cfcd5c03546e51b04b24ea8f7ade5ded70c32`. No exact-head workflow run was present when checked; do not mark this verified until Build/Boot and Security complete on this SHA.



## 2026-11-30 — follow-up: Boot Protocol test coverage and CPL3 context-switch ABI dependency

- PR #648 current head is `6a69ac7107b6a0c96ec51af58ba86aa965a35cbb`. Added `include/abi/boot.h` to the dedicated `boot_protocol_tests` path selector and added an isolated canonical-ABI-header mapping regression. Strengthened the parser failure helper so every malformed-input rejection also asserts all returned view pointers remain cleared. Existing parser code now rejects mmap counts above 4096 and module counts above 256 before table traversal. Exact-head Build/Boot and Security runs are still absent; these commits are **not CI-verified**. PR #648 remains Draft/Open/non-mergeable on an older main base.
- Audited the full #658→#662 chain at exact current heads. #662 head `9dcf714db606aece32fe6525bf24ee89a8458cb2` is based on #661, ultimately on old `main`, and its `kernel/context_switch.asm` still saves/restores RSP at byte offset 80. Its `struct pros_cpu_context` layout places `rbp` at offset 80 and `rsp` at offset 88 from `struct pros_thread` (context base offset 40). Therefore offset 80 overwrites/loads the saved RBP slot instead of the saved RSP slot. PR #642 already carries the correct offset-88 operands and compile-time `offsetof(context.rsp)==88` guard. Preserve #642's correction when reconciling #662; do not mechanically merge the older chain or let its assembly overwrite the corrected ABI.
- Current exact-head workflow evidence remains: #658 #46397480657/#46397480495; #659 #46402443795/#46402443809; #660 #46403049035/#46403049072; #661 #46403451371/#46403451313; #662 #46405754625/#46405754789 (Build/Boot and Security respectively). These runs are for each branch's own old-base source, not proof of a combined #642-based integration.
- #642 remains Open/Ready for Review and pending the required write-access reviewer approval. No merge, cherry-pick, or branch-protection bypass was performed. Phase 1 remains incomplete.
