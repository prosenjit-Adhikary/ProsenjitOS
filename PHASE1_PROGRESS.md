# Phase 1 Progress

Updated: 2026-11-29 (authoritative checkpoint)

## Current verified GitHub state
- Repository: `prosenjit-Adhikary/ProsenjitOS`; official `main`: `495291ecf1f2eda34d507e1c8ed09af641e9bb86`.
- PR #642: `phase1/transactional-wait-reap-20261114`; current source head `43bdfbd97493ade633227d13b1f2ff5deebb3165`; 67 changed files; **Open/Draft/Unmerged**.
- Exact-head Build/boot run `46219979277`: **SUCCESS**. Warnings-as-errors kernel build, ProsenjitFS block-init diagnostic, exFAT formatter, ISO QEMU, Native BIOS QEMU, isolated production crash-record image, production crash-record write/flush, two-boot recovery, and post-checkout all passed.
- Exact-head Security architecture run `46219979278`: **SUCCESS**.
- PR #642 now contains the integrated process/thread rollback graph snapshot regression. The boot workflow passed on the exact head; Phase 1 is nevertheless **not complete** because the remaining semantic/integration gates are open.
- PR #642 still changes `.github/workflows/build.yml` (GDB install/check and crash-record two-boot steps). This is a known workflow-scope review item, not a claim that workflow files were restored.
- PR #648: `phase1/boot-protocol-parser-tests-20261117`; head `477fda0648de2ac1eb4df3546435e672aae84d4b`; 14 changed files; **Open/Draft/Unmerged**. Canonical ABI/header and parser view-name source fixes are present, but integration validation remains pending.
- PR #652 tracking branch: `phase1/tracking-audit-20261128`. All PRs remain unmerged; no merge is authorized.
- Workflows observed here were automatically triggered by source commits and inspected; no manual rerun was requested.

## Evidence and findings
- PR #642 process source contains aggregate preflight for both unpublished and registered spawn rollback: process registry/identity, self-reference count, handle table, address-space teardown, cross-subsystem stack/address-space disjointness, thread registry and run-queue membership are checked before destructive cleanup.
- PR #642 rollback self-tests cover construction stages 1–5, PMM free-page count, stack-slot/quarantine bitmaps, runnable count, process-registry count, controlled wait-channel rejection/retry, peer-thread rejection, handle metadata rejection/retry, address-space ownership rejection/retry, registered-child rollback, and registered-descendant rejection/retry.
- The same tests still do not provide a complete exact snapshot of every page-table entry, owned-page list node/link, process-registry identity slot, thread-registry identity slot, and run-queue neighbor link for every aggregate-preflight rejection. Treat lifecycle zero-mutation acceptance as **PARTIAL**, not closed.
- PR #642 source includes bounded thread-registry validation (64-slot bound), duplicate/cycle rejection, stack-slot identity checks, and cross-thread physical stack-page alias rejection. Source presence is not execution evidence.
- Canonical `docs/FILESYSTEM.md` on main documents operation-specific transaction flush-barrier and accepted-then-EIO recovery matrices for metadata, create/mkdir, unlink, append, truncate, rename/rmdir, preallocation, multi-block writes, journal replay and unmount. These are documented source/test contracts; this continuation did not execute them or prove physical-media durability.
- PR #648 canonical Boot Protocol ABI reuse and parser consumer/include paths were source-reviewed; the missing canonical header and parser-view type collision were fixed at source level; host tests remain unexecuted.
- **PR #648 integration defect fixed at source level:** the branch referenced `../../include/abi/boot.h`, but that canonical header was absent from the branch. The exact header content was copied from current `main` (byte-for-byte comparison confirmed), and the parser-specific view type was renamed to `pros_boot_v1_validation_view` in its header, implementation and test to avoid colliding with the canonical ABI's `pros_boot_v1_view`. New PR #648 head: `477fda0648de2ac1eb4df3546435e672aae84d4b`, 14 changed files. No host tests/build/workflows were run; fix remains source-only pending validation.
- **Confirmed PMM type-integrity defect fixed in PR #642:** page-table allocator metadata could overlap the user-mappable bitmap; the public type query and direct/mixed table-free preflights did not consistently reject the conflict. `kernel/memory.c` now makes the classifications mutually exclusive and rejects conflicting table pages in direct free, array mixed-free and bitmap mixed-free paths. A self-test injects the conflicting bit and checks all release APIs reject without changing allocation/free-count state, then restores the fixture and frees the page. Source-reviewed; not executed.
- Additional source audit of PMM mixed release, address-space teardown preflight, heap-chain validation and transactional heap growth found the expected all-or-nothing preflight/rollback structure; no second confirmed defect in those reviewed paths.
- Latest continuation re-read `kernel/thread.c` registry validation, run-queue validation, process-wide and per-thread spawn rollback preflights, unpublished-thread abort, aggregate process-thread reapability and batch stack teardown. The 64-slot bound, pointer identity, queue endpoint/link checks, per-stack mappings, global physical stack-page uniqueness, and preflight-before-release ordering are present in source. No new confirmed defect was established in this slice; this is source review only.
- Rechecked `kernel/address_space.c` and `kernel/paging.c` self-tests: they already contain targeted no-mutation probes for invalid/cyclic/mismatched/duplicate owned-page metadata, shared page-table subtree aliases, invalid intermediate page-table ownership, active-CR3 rejection, effective permission aggregation, and wrong-expected-PA batch unmap. These are useful subsystem-specific checks, but they do not replace the still-missing single aggregate lifecycle snapshot across process/thread registries, run-queue links, address-space PTE graph, and owned-page records during each process rollback rejection.

## Requirement status — authoritative current view
| Area | Source status | Regression status | Runtime / gate |
|---|---|---|---|
| Native spawn / wait-reap lifecycle | Aggregate rollback and process wait/reap paths reviewed in source slices | Process + thread graph snapshots integrated for failpoints 6/8/9/7/10/11; existing retry tests retained | Exact-head Build/QEMU PASS; overall Phase 1 lifecycle gate PARTIAL |
| PMM/VMM/heap | PMM mixed-bitmap type-conflict fix and transactional address-space/heap paths source-reviewed | PMM conflict selftest and lifecycle graph regression included | Exact-head warnings-as-errors Build PASS; remaining full matrix review pending |
| ProsenjitFS recovery | Canonical `docs/FILESYSTEM.md` transaction/recovery contracts reviewed | Duplicate-target journal zero-mutation fixture exists; complete journal/torn-write/retry/remount matrix cross-check open | NOT VERIFIED as a complete recovery matrix |
| Boot Protocol PR #648 | Canonical ABI reuse and parser consumer/include fixes source-reviewed | Host tests/build not executed on PR #648 head | PENDING |
| PR #642 67-file semantic review | Selected source areas reviewed; full hunk-by-hunk audit incomplete | Current exact-head boot workflow passed; additional targeted coverage may remain | PENDING |

## Exact next actions
1. Continue PR #642 semantic hunk review against official main, subsystem contracts and direct consumers; record reviewed/outstanding paths without assuming the passing boot workflow covers every changed hunk.
2. Review process wait/reap and thread termination retry edges, including IPC waiter interactions, object-reference release and PMM ownership; add tests only for source-confirmed gaps.
3. Continue ProsenjitFS journal replay, torn-write, retry and remount source/test matrix cross-check; keep filesystem recovery separate from crash-record recovery.
4. Finish PR #648 integration/dependency review and arrange exact-head host/build validation before treating it as complete.
5. Keep PRs #642/#648/#652 open and unmerged. Do not manually rerun workflows while the local runner policy says to avoid manual CI; inspect automatic exact-head checks when source commits trigger them.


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


## 2026-11-30 — current GitHub integration and dependency checkpoint

- PR #642 head `a6df5f13d26d30a2f21587ad893b75f8089179ac`: Open, Ready for Review, mergeable, unmerged. Exact-head Build/Boot run [46412287902](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46412287902) and Security Architecture run [46412288029](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46412288029) both **SUCCESS**. GitHub rejected the merge attempt because the protected `main` branch requires at least one approving review from a reviewer with write access. Keep #642 pending; do not bypass branch protection.
- PR #653 head `b9e18abb9f839fd1f7c8dd922705ec55ae8223ed` is Draft/Open and targets the #642 branch. Its recorded Build/Boot and Security runs [46178198515](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46178198515) and [46178198544](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46178198544) predate the combined #642 base and do **not** validate the combined source. GitHub reports the PR non-mergeable; resolve by a careful port/rebase after #642 integration, never by wholesale file replacement.
- PRs #658–#662 form a dependency chain (#658 → #659 → #660 → #661 → #662). Their respective exact-head Build/Boot and Security runs all report **SUCCESS**: #658 [46397480657](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46397480657) / [46397480495](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46397480495); #659 [46402443795](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46402443795) / [46402443809](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46402443809); #660 [46403049035](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46403049035) / [46403049072](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46403049072); #661 [46403451371](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46403451371) / [46403451313](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46403451313); #662 [46405754625](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46405754625) / [46405754789](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46405754789). These are test evidence, not merge authorization.
- Source-file overlap is confirmed between #642 and #658–#661 (IPC/thread/syscall/kernel files); #651 also overlaps #642 in object/handle-table/security-hardening files. Preserve dependency order and revalidate each combined head after integration. #648 is still Draft/Open, based on an older main SHA, overlaps #642 in boot ABI/CI/docs files, and has no exact-head workflow runs in the current fetch. Its parser admission/CI-selector findings remain open. #651 has successful recorded exact-head CI but is not independent of #642. #652 remains documentation-only and Draft/Open.
- This checkpoint does not declare Phase 1 complete. No PR was merged, no branch protection was bypassed, and SMP/physical power-loss durability are not claimed.

## 2026-11-30 — follow-up audit: boot parser CI selector and IPC/quarantine chain

- PR #648 received a GitHub-only CI-selector correction at head `ee6d3bd723037b3da7a196a5838f79b752a3ab20`: the full validation matrix now explicitly selects `boot_protocol_tests`, and `scripts/test_ci_change_mapping.sh` covers both a boot-protocol source change and workflow-change selection. No Actions run or commit status was available for this exact head at audit time; do not call this change CI-verified. PR #648 remains Draft/Open/non-mergeable and is still based on an older main SHA.
- Re-audited #658 and #659 source against #642. #642 already changes the same IPC/thread/intent/syscall/kernel files and contains a more comprehensive IPC receive reservation/commit/cancel protocol, channel integrity validation, targeted waiter validation/wakeup preflight, retained waiter identity during receive retry, and scheduler-owned quarantine park/unpark tracking. #658's simpler waiter-scan helper and #659's separate `thread_unquarantine_process()` / `ipc_channel_wake_pending()` design are not safe to layer mechanically over #642.
- Confirmed #642 fixes the cooperative context-switch saved-RSP ABI at offset 88 and adds a compile-time `offsetof(struct pros_thread, context.rsp) == 88` guard plus assembly-source regression. The #658/#659 branch family is based on older main and its checked-out `kernel/context_switch.asm` still uses offset 80; its old-head CI cannot validate the #642-combined source. Preserve #642's offset-88 fix during any future reconciliation.
- Decision: do not merge, cherry-pick, or wholesale rebase #658–#662 now. After #642 receives its required independent approval and is integrated, compare each dependent PR against the integrated implementation and retain only genuinely missing behavior/tests. Re-run exact-head Build/Boot and Security on every resulting combined head.
- This is source-level audit evidence only. No claim of CI success for #648's new commit, no merge, and no Phase 1 completion.

## 2026-11-30 — Boot Protocol v1 parser count-budget hardening

- Source audit of PR #648 found the canonical ABI already defines `PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES=4096` and `PROSENJIT_BOOT_V1_MAX_MODULES=256`, but the kernel-side parser did not enforce either limit before validating/traversing the tables.
- Added parser aliases to those canonical ABI limits, rejected oversized mmap/module counts before entry traversal, and added regression fixtures for both over-limit cases. PR #648 current head: `374cfcd5c03546e51b04b24ea8f7ade5ded70c32`.
- No exact-head Actions run was available at the time of verification. The parser change is committed but **not CI-verified**. PR #648 remains Draft/Open/non-mergeable and based on older main; integration remains gated behind #642 and conflict reconciliation.



## 2026-11-30 — follow-up: Boot Protocol test coverage and CPL3 context-switch ABI dependency

- PR #648 current head is `6a69ac7107b6a0c96ec51af58ba86aa965a35cbb`. Added `include/abi/boot.h` to the dedicated `boot_protocol_tests` path selector and added an isolated canonical-ABI-header mapping regression. Strengthened the parser failure helper so every malformed-input rejection also asserts all returned view pointers remain cleared. Existing parser code now rejects mmap counts above 4096 and module counts above 256 before table traversal. Exact-head Build/Boot and Security runs are still absent; these commits are **not CI-verified**. PR #648 remains Draft/Open/non-mergeable on an older main base.
- Audited the full #658→#662 chain at exact current heads. #662 head `9dcf714db606aece32fe6525bf24ee89a8458cb2` is based on #661, ultimately on old `main`, and its `kernel/context_switch.asm` still saves/restores RSP at byte offset 80. Its `struct pros_cpu_context` layout places `rbp` at offset 80 and `rsp` at offset 88 from `struct pros_thread` (context base offset 40). Therefore offset 80 overwrites/loads the saved RBP slot instead of the saved RSP slot. PR #642 already carries the correct offset-88 operands and compile-time `offsetof(context.rsp)==88` guard. Preserve #642's correction when reconciling #662; do not mechanically merge the older chain or let its assembly overwrite the corrected ABI.
- Current exact-head workflow evidence remains: #658 #46397480657/#46397480495; #659 #46402443795/#46402443809; #660 #46403049035/#46403049072; #661 #46403451371/#46403451313; #662 #46405754625/#46405754789 (Build/Boot and Security respectively). These runs are for each branch's own old-base source, not proof of a combined #642-based integration.
- #642 remains Open/Ready for Review and pending the required write-access reviewer approval. No merge, cherry-pick, or branch-protection bypass was performed. Phase 1 remains incomplete.
