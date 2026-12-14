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
  accessors. The host regression proves two TEB instances do not share state.

## Not yet implemented

This ABI/data-model foundation does not yet allocate/map a TEB page in each
process address space, install the user GS base, preserve GS base across
thread switches, or expose Win32 `GetLastError`/`SetLastError`. Those steps
depend on scheduler-safe CPL3 context switching, per-thread address-space
selection, and a reviewed user-to-kernel entry/exit `swapgs` contract.
The runtime must not claim Windows application execution until those paths,
the PE loader, DLL resolver and API implementations are integrated and tested.

## Regression

Run `tests/windows_teb_test.c` with `user/windows/teb.c` as a host C11 test.
