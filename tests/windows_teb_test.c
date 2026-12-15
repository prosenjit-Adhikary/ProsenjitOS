#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <unistd.h>
#include "abi/windows_teb.h"
#include "abi/windows_runtime.h"

static struct pros_win64_teb teb_a;
static struct pros_win64_teb teb_b;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "windows_teb_test: %s\n", message); \
        return 1; \
    } \
} while (0)


/* Exercise the real GS-relative runtime against a host thread-local test TEB. */
static int test_gs_runtime_accessors(void)
{
    struct pros_win64_teb runtime_teb = {0};
    uintptr_t previous_gs = 0u;
    if (syscall(SYS_arch_prctl, ARCH_GET_GS, &previous_gs) != 0)
        return -1;

    runtime_teb.tib.self = (uint64_t)(uintptr_t)&runtime_teb;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS,
                (unsigned long)(uintptr_t)&runtime_teb) != 0)
        return -1;

    int rc = 0;
    uint64_t tls_value = 0u;
    if (pros_win_get_teb() != &runtime_teb)
        rc = -1;
    SetLastError(0xA55Au);
    if (GetLastError() != 0xA55Au ||
        pros_win_get_last_error() != 0xA55Au ||
        runtime_teb.last_error_value != 0xA55Au)
        rc = -1;
    if (pros_win_set_tls_slot(63u, 0x1122334455667788ULL) != 0 ||
        pros_win_get_tls_slot(63u, &tls_value) != 0 ||
        tls_value != 0x1122334455667788ULL ||
        runtime_teb.tls_slots[63] != tls_value)
        rc = -1;
    if (pros_win_get_tls_slot(64u, &tls_value) == 0 ||
        pros_win_set_tls_slot(64u, 1u) == 0 ||
        pros_win_get_tls_slot(0u, 0) == 0)
        rc = -1;
    SetLastError(0xBEEFu);
    if (TlsSetValue(12u, (void *)(uintptr_t)0x12345678u) != 1 ||
        TlsGetValue(12u) != (void *)(uintptr_t)0x12345678u ||
        GetLastError() != 0u)
        rc = -1;
    if (TlsGetValue(13u) != 0 || GetLastError() != 0u)
        rc = -1;
    if (TlsGetValue(64u) != 0 ||
        GetLastError() != PROS_WIN_ERROR_INVALID_PARAMETER)
        rc = -1;
    if (TlsSetValue(64u, (void *)(uintptr_t)1u) != 0 ||
        GetLastError() != PROS_WIN_ERROR_INVALID_PARAMETER)
        rc = -1;

    if (syscall(SYS_arch_prctl, ARCH_SET_GS,
                (unsigned long)previous_gs) != 0)
        return -1;
    return rc;
}

int main(void)
{
    const uint64_t teb_a_va = 0x0000008000004000ULL;
    const uint64_t teb_b_va = 0x0000008000008000ULL;
    const uint64_t stack_a_base = 0x0000008000003000ULL;
    const uint64_t stack_a_limit = 0x0000008000002000ULL;
    const uint64_t stack_b_base = 0x0000008000007000ULL;
    const uint64_t stack_b_limit = 0x0000008000006000ULL;
    uint32_t error = UINT32_MAX;
    uint64_t tls = UINT64_MAX;

    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va, stack_a_base,
                                  stack_a_limit, 10u, 101u) == 0,
          "initialize first TEB");
    CHECK(pros_win_teb_initialize(&teb_b, teb_b_va, stack_b_base,
                                  stack_b_limit, 10u, 102u) == 0,
          "initialize second TEB");
    CHECK(teb_a.tib.self == teb_a_va && teb_b.tib.self == teb_b_va,
          "NT_TIB.Self must identify each thread's TEB");
    CHECK(pros_win_teb_set_peb(&teb_a, 0x000000800000A000ULL) == 0 &&
          teb_a.process_environment_block == 0x000000800000A000ULL,
          "set the process-shared PEB pointer");
    CHECK(pros_win_teb_set_peb(&teb_a, 0x000000800000A001ULL) != 0 &&
          teb_a.process_environment_block == 0x000000800000A000ULL,
          "reject unaligned PEB pointer without corrupting the prior value");
    CHECK(pros_win_teb_set_peb(&teb_b, 0u) == 0 &&
          teb_b.process_environment_block == 0u,
          "allow an unattached PEB during staged initialization");
    CHECK(teb_a.client_id.thread_id != teb_b.client_id.thread_id,
          "thread IDs must remain distinct");

    CHECK(pros_win_teb_set_last_error(&teb_a, 0x1234u) == 0,
          "set first thread LastErrorValue");
    CHECK(pros_win_teb_set_last_error(&teb_b, 0x5678u) == 0,
          "set second thread LastErrorValue");
    CHECK(pros_win_teb_get_last_error(&teb_a, &error) == 0 &&
          error == 0x1234u, "first LastErrorValue must be isolated");
    CHECK(pros_win_teb_get_last_error(&teb_b, &error) == 0 &&
          error == 0x5678u, "second LastErrorValue must be isolated");

    CHECK(pros_win_teb_set_tls_slot(&teb_a, 63u, 0xABCDEFu) == 0,
          "set final TLS slot");
    CHECK(pros_win_teb_get_tls_slot(&teb_a, 63u, &tls) == 0 &&
          tls == 0xABCDEFu, "read final TLS slot");
    CHECK(pros_win_teb_get_tls_slot(&teb_b, 63u, &tls) == 0 && tls == 0u,
          "TLS slots must be per-thread");
    CHECK(pros_win_teb_set_tls_slot(&teb_a, 64u, 1u) != 0,
          "reject out-of-range TLS slot");
    CHECK(pros_win_teb_get_tls_slot(&teb_a, 64u, &tls) != 0,
          "reject out-of-range TLS read");
    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va + 1u, stack_a_base,
                                  stack_a_limit, 10u, 103u) != 0,
          "reject unaligned TEB virtual address");
    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va, stack_a_limit,
                                  stack_a_base, 10u, 104u) != 0,
          "reject inverted stack bounds");
    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va, 0u,
                                  stack_a_limit, 10u, 105u) != 0,
          "reject zero stack base without unsigned underflow");
    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va,
                                  PROS_WIN_TEB_USER_LIMIT + 16u,
                                  stack_a_limit, 10u, 106u) != 0,
          "reject stack base beyond canonical user limit");
    CHECK(pros_win_teb_initialize(&teb_a, teb_a_va,
                                  teb_a_va + 0x3000u,
                                  teb_a_va + 0x1000u,
                                  10u, 107u) != 0,
          "reject two-page TEB mapping overlapping the thread stack");
    CHECK(pros_win_teb_initialize(&teb_a,
                                  PROS_WIN_TEB_USER_LIMIT -
                                      PROS_WIN_TEB_MAPPING_SIZE,
                                  stack_a_base, stack_a_limit,
                                  10u, 108u) == 0,
          "accept final complete two-page TEB mapping below canonical user limit");
    CHECK(pros_win_teb_initialize(&teb_a,
                                  PROS_WIN_TEB_USER_LIMIT,
                                  stack_a_base, stack_a_limit,
                                  10u, 108u) != 0,
          "reject TEB mapping at the exclusive canonical user limit");
    CHECK(pros_win_teb_get_last_error(0, &error) != 0,
          "reject null TEB");
    CHECK(pros_win_teb_get_last_error(&teb_a, 0) != 0,
          "reject null output pointer");

    CHECK(test_gs_runtime_accessors() == 0,
          "GS-based LastError/TLS runtime accessors");

    puts("Windows TEB ABI/isolation/runtime tests: PASS");
    return 0;
}
