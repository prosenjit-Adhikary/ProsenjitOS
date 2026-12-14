# Windows x64 user-mode runtime

This directory starts the native ProsenjitOS Windows user-mode compatibility
runtime. It is separate from kernel PE metadata inspection and from the native
kernel syscall ABI.

## TEB foundation (initial ABI slice)

- `include/abi/windows_teb.h` defines a deliberately bounded x64 TEB prefix:
  `NT_TIB`, `ClientId`, TLS/PEB pointers and `LastErrorValue`.
- The prefix preserves the required x64 offsets, including
  `NT_TIB.Self == 0x30` and `LastErrorValue == 0x68`.
- The 64 TLS slots in this first slice are explicitly a ProsenjitOS-owned
  extension. They are not represented as the undocumented Windows TLS-array
  offset, and this structure is not claimed to be a complete Windows TEB.
- `teb.c` provides initialization and bounds-checked per-thread LastError/TLS
  accessors. Initialization validates canonical user bounds, full-page fit,
  stack-bound ordering, and rejects TEB/stack overlap. The host regression
  covers two-instance state isolation and malformed virtual-range boundaries.
- A compile-time assertion ensures the compatibility prefix fits in one 4 KiB
  page; this is a prerequisite for a future single-page TEB mapping, not proof
  that a page is currently allocated or mapped.

## GS transition foundation (partial)

- Each thread now carries an explicit `user_gs_base` field, initialized to
  zero. The field is appended after the assembly-sensitive context prefix.
- The scheduler publishes the selected thread's value to
  `IA32_KERNEL_GS_BASE` only after the address-space activation transaction
  succeeds. Rollback and bootstrap-stack activation restore the matching
  value.
- `thread_set_user_gs_base()` accepts only a page-aligned, fully mapped,
  writable 4 KiB user page in that thread's own process address space. Updating
  the current thread also updates `IA32_KERNEL_GS_BASE` immediately.
- Process and kernel-thread reapers reject a nonzero user GS base. The future
  TEB teardown path must unmap/release the page, clear the base, and only then
  allow descriptor reaping.
- Boot initializes `IA32_GS_BASE` and `IA32_KERNEL_GS_BASE` to a known zero
  sentinel. Initial CPL3 entry, INT 0x80, timer IRQ, and common exception
  entry/IRET paths now use CPL-aware `swapgs` transitions.

This is only the transition plumbing: user GS remains zero until a TEB is
allocated and mapped into the owning process. The kernel does not yet consume
per-CPU data through GS. Before adding any such consumer, NMI/MCE and other
paranoid-entry windows around `swapgs` must be hardened and tested. TEB page
mapping/lifetime, Win32 `GetLastError`/`SetLastError`, and PE/DLL/API runtime
integration remain outstanding. No Windows application execution claim is
made until those pieces are integrated and tested.

## Regression

Run `tests/windows_teb_test.c` with `user/windows/teb.c` as a host C11 test.
