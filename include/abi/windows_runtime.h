#ifndef PROSENJIT_ABI_WINDOWS_RUNTIME_H
#define PROSENJIT_ABI_WINDOWS_RUNTIME_H

#include <stdint.h>
#include "abi/windows_teb.h"

/*
 * Native x86-64 user-mode accessors for the ProsenjitOS Windows TEB prefix.
 * GS_BASE must point at the current thread's mapped TEB before these are used.
 * TLS slots are the explicitly ProsenjitOS-owned extension in windows_teb.h.
 */
void *pros_win_get_teb(void);
uint32_t pros_win_get_last_error(void);
void pros_win_set_last_error(uint32_t value);
/* Win32-compatible entry-point spellings for KernelBase/kernel32 exports. */
uint32_t GetLastError(void);
void SetLastError(uint32_t value);
/* Initial fixed-slot TLS API; indices are currently limited to 0..63. */
void *TlsGetValue(uint32_t index);
int TlsSetValue(uint32_t index, void *value);

#define PROS_WIN_ERROR_INVALID_PARAMETER 87u
int pros_win_get_tls_slot(uint32_t index, uint64_t *value_out);
int pros_win_set_tls_slot(uint32_t index, uint64_t value);

#endif
