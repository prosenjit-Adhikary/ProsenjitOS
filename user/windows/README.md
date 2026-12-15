# Windows x64 user-mode compatibility runtime

This directory contains the native ProsenjitOS Windows compatibility
foundation. It is separate from kernel PE driver inspection and the native
kernel syscall ABI. No Windows application execution claim is made yet.

## Thread environment block

- `include/abi/windows_teb.h` defines a bounded x64 compatibility prefix with
  ABI assertions for NT_TIB, ClientId, TLS/PEB pointers, LastErrorValue, and
  TlsSlots at offset `0x1480`.
- The 64 inline TLS slots are an explicitly bounded first implementation;
  `TlsAlloc`/`TlsFree`, expansion slots, and DLL static TLS are not present.
- `thread_attach_windows_teb()` maps two contiguous user-mappable pages as
  writable + NX, initializes the per-thread TEB, and installs its user GS base.
  TEB mappings are owned by the process address space and reclaimed once at
  address-space teardown. Native ELF thread creation is unchanged.
- The scheduler publishes each selected thread's user GS value through
  `IA32_KERNEL_GS_BASE`. CPL-aware `swapgs` handling exists for initial user
  entry, INT 0x80, timer IRQ, and common exception entry/return.
- Host and boot regressions cover ABI offsets, per-thread LastError/TLS
  isolation, stack overlap/bounds, independent TEB mappings, PEB linkage,
  and mapping teardown.
- The kernel does not yet consume per-CPU data through GS. NMI/MCE paranoid
  entry hardening is required before introducing such consumers.

## Process environment block and startup parameters

- `include/abi/windows_peb.h` defines a bounded x64 PEB prefix with asserted
  offsets. `process_attach_windows_peb()` initializes and maps one writable
  + NX process-owned page, publishing it only after successful mapping.
- `include/abi/windows_process_parameters.h` defines the leading x64
  `RTL_USER_PROCESS_PARAMETERS` and `UNICODE_STRING` ABI fields.
- `process_attach_windows_parameters()` builds a normalized two-page
  process-owned block containing packed UTF-16 current-directory, DLL-path,
  image-path, command-line, and double-NUL-terminated environment data.
  Both `Length` and `MaximumLength` describe the populated block.
- PEB attachment requires its ProcessParameters pointer to equal the exact
  process-owned mapping. Partial mapping failure has rollback regression
  coverage. This is a bounded startup block, not a complete Windows locale,
  heap, handle, or environment implementation.

## PE32+ image parser foundation

- `include/abi/windows_pe.h` and `pe_image.c` implement a bounds-checked
  AMD64 PE32+ file parser. It validates DOS/PE headers, optional-header and
  directory bounds, alignment, image/header sizes, section raw/virtual ranges,
  page-level section overlap, and an entry point inside an executable section.
- `pros_win_pe_build_image()` stages validated headers and section raw
  bytes into a zero-filled in-memory image, preserves BSS zero-fill, checks
  supplied metadata again before writing, and applies the validated DIR64
  relocation set for the selected load base. The caller must discard the
  staging buffer on any error; this is not yet a kernel virtual-memory mapper.
- `tests/windows_pe_test.c` exercises valid input plus section staging,
  header copying, BSS zero-fill, relocation rebasing, and invalid-base
  no-write behavior, as well as truncated headers,
  invalid offsets, wrong machine/format, image-size and entry-point errors,
  out-of-image directories, writable+executable sections, overlapping raw
  ranges, and overlapping virtual pages.
- `pe_reloc.c` applies only AMD64 `IMAGE_REL_BASED_DIR64` entries. It
  validates every relocation block and target, rejects unsupported types,
  prevents relocation targets from overwriting the relocation directory, and
  preflights arithmetic for the entire set before mutating any image bytes.
  Missing relocation data is rejected for a nonzero load delta.
- `tests/windows_pe_reloc_test.c` covers positive/negative deltas, malformed
  blocks, unsupported types, out-of-range targets, arithmetic overflow, and
  all-or-nothing failure behavior. Both parser and relocation tests run in
  the host build pipeline.

## Export registry and remaining runtime integration

- `include/abi/windows_module_registry.h` and
  `module_registry.c` provide a bounded caller-owned registry for already
  mapped module images. Host tests cover case-insensitive module lookup,
  named/ordinal exports (including public ordinal zero), executable-section
  enforcement, duplicate/overlap rejection, bounded forwarder chains, cycle
  rejection, extension normalization, dotted `.dll` API-set contract names,
  and fail-closed lookup when an API-set target is not explicitly registered.
  The import adapter distinguishes name imports from ordinal imports explicitly
  so ordinal zero is not confused with a missing selector.
- The registry does not own image mappings. Every registered image must stay
  mapped and immutable until the registration is removed. This implementation
  is currently exercised as a host-side component; it is not yet wired into
  kernel process creation or process teardown.
- The VFS path launcher currently admits and snapshots the executable image.
  It does not yet resolve, admit, snapshot, or map dependent DLL files.
  Kernel PE startup still rejects import directories before user entry.

Outstanding integration work is to define process-owned module mapping and
backing-image lifetimes, load dependencies from a bounded trusted VFS search
policy, apply relocations, bind imports only while the child is unpublished,
build multi-module LDR data, and roll back every mapping and registry entry on
any failure. Process teardown must release every module image and mapping
exactly once. API-set contracts require an explicit trusted mapping; no
implicit host Windows API-set database is assumed.

TLS callbacks and static TLS, unwind metadata, process heap setup, complete
initial Windows process/thread register state, and ntdll/KernelBase/kernel32
API coverage also remain outstanding. Expand the bounded PEB/TEB prefixes
only as required by verified ABI contracts. The native ELF spawn path must
remain unchanged.


## Import dependency inventory

The PE import parser now exposes
`pros_win_pe_import_collect_modules()`. It first runs the complete bounded
import-descriptor/thunk validator, then returns a bounded list of unique DLL
basenames (case-insensitive deduplication, maximum 32 entries, maximum 63
characters per name). Only ASCII letters, digits, period, underscore and
hyphen are accepted, and names must end in `.dll`. Directory separators,
drive prefixes, path traversal, non-ASCII bytes, malformed names and capacity
overflow fail closed.

The kernel process path now also defines a deliberately narrow first-stage
DLL search policy: a validated basename is joined only to
`/Windows/System32/`. It rejects path separators, drive/path prefixes,
consecutive dots, malformed suffixes, non-ASCII names and output truncation.
It does not consult the application directory, current directory, PATH or
ambient host paths. This path-construction helper is self-tested, but it is
not yet connected to VFS open/admission or dependency loading.

The process now has bounded ownership slots for up to 31 DLL shadow images
(the remaining slot in the 32-entry module registry is reserved for the main
EXE). Attach validates the user image range, page alignment, image size,
metadata bounds, strict DLL basename and duplicate name/base constraints.
Backing allocations are released after address-space teardown; failed frees
retain ownership fields for retry. This is ownership infrastructure only:
there is not yet a complete staged DLL snapshot, mapping, registry/import
binding, or multi-module publication transaction.

This is a dependency-discovery primitive only. It does not yet authorize or
snapshot DLL files, load dependencies, resolve API-set contracts, or make the
kernel PE loader accept import-bearing images. The execution path
continues to reject unsupported import directories until the full staged
multi-module transaction is implemented and tested.
