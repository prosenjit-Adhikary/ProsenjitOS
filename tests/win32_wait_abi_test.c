#include <stdint.h>
#include <stdio.h>
#include "include/abi/syscall.h"

#define CHECK_STATUS(status, expected) do { \
    uint32_t actual = pros_win32_error_from_syscall((status)); \
    if (actual != (expected)) { \
        fprintf(stderr, "status 0x%016llx: expected %u, got %u\\n", \
                (unsigned long long)(status), (unsigned)(expected), \
                (unsigned)actual); \
        return 1; \
    } \
} while (0)

int main(void)
{
    CHECK_STATUS(PROSENJIT_SYSCALL_ENOSYS,
                 PROSENJIT_WIN32_ERROR_CALL_NOT_IMPLEMENTED);
    CHECK_STATUS(PROSENJIT_SYSCALL_EPERM,
                 PROSENJIT_WIN32_ERROR_ACCESS_DENIED);
    CHECK_STATUS(PROSENJIT_SYSCALL_EBADF,
                 PROSENJIT_WIN32_ERROR_INVALID_HANDLE);
    CHECK_STATUS(PROSENJIT_SYSCALL_EFAULT,
                 PROSENJIT_WIN32_ERROR_NOACCESS);
    CHECK_STATUS(PROSENJIT_SYSCALL_EINVAL,
                 PROSENJIT_WIN32_ERROR_INVALID_PARAMETER);
    CHECK_STATUS(PROSENJIT_SYSCALL_EIO,
                 PROSENJIT_WIN32_ERROR_GEN_FAILURE);
    CHECK_STATUS(PROSENJIT_SYSCALL_ENOMEM,
                 PROSENJIT_WIN32_ERROR_NOT_ENOUGH_MEMORY);
    CHECK_STATUS(PROSENJIT_SYSCALL_EBUSY,
                 PROSENJIT_WIN32_ERROR_BUSY);
    CHECK_STATUS(PROSENJIT_SYSCALL_EAGAIN,
                 PROSENJIT_WIN32_ERROR_RETRY);
    CHECK_STATUS(0xFFFFFFFFFFFFFFEEULL,
                 PROSENJIT_WIN32_ERROR_GEN_FAILURE);

    puts("Win32 wait ABI error translation: PASS");
    return 0;
}
