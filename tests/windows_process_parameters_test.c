#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_process_parameters.h"

static int fail(const char *message)
{
    fprintf(stderr, "windows_process_parameters_test: %s\n", message);
    return 1;
}

int main(void)
{
    struct pros_win64_process_parameters parameters;
    memset(&parameters, 0, sizeof(parameters));
    parameters.length = PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE;
    parameters.maximum_length = PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE;
    parameters.flags = PROS_WIN_PROCESS_PARAMETERS_NORMALIZED;

    if (pros_win_process_parameters_validate(&parameters) != 0)
        return fail("empty normalized process parameters rejected");

    parameters.command_line.length = 6u;
    parameters.command_line.maximum_length = 8u;
    parameters.command_line.buffer = 0x0000008000002000ULL;
    if (pros_win_process_parameters_validate(&parameters) != 0)
        return fail("valid UTF-16 command-line descriptor rejected");

    parameters.command_line.length = 3u;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("odd UTF-16 byte length accepted");
    parameters.command_line.length = 6u;

    parameters.command_line.maximum_length = 4u;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("Length greater than MaximumLength accepted");
    parameters.command_line.maximum_length = 8u;

    parameters.command_line.buffer = 0x0000800000000000ULL - 4u;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("overflowing user string range accepted");
    parameters.command_line.buffer = 0x0000008000002000ULL;

    parameters.environment = 0x0000008000003001ULL;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("unaligned environment pointer accepted");
    parameters.environment = 0x0000008000003000ULL;

    parameters.flags = 0u;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("non-normalized process parameters accepted");
    parameters.flags = PROS_WIN_PROCESS_PARAMETERS_NORMALIZED;

    parameters.reserved_1c = 1u;
    if (pros_win_process_parameters_validate(&parameters) == 0)
        return fail("nonzero reserved field accepted");

    puts("Windows x64 process-parameters ABI and validation tests passed.");
    return 0;
}
