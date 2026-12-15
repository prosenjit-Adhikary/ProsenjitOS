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

    {
        uint8_t mapping[PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE];
        const uint16_t cwd[] = {'C', ':', '\\'};
        const uint16_t image[] = {'C', ':', '\\', 'a', '.', 'e', 'x', 'e'};
        const uint16_t command[] = {'"', 'C', ':', '\\', 'a', '.', 'e', 'x', 'e', '"'};
        const uint16_t environment[] = {'A', '=', '1', 0, 0};
        struct pros_win_process_parameters_input input = {
            .current_directory = cwd,
            .current_directory_bytes = sizeof(cwd),
            .image_path = image,
            .image_path_bytes = sizeof(image),
            .command_line = command,
            .command_line_bytes = sizeof(command),
            .environment = environment,
            .environment_bytes = sizeof(environment)
        };
        struct pros_win64_process_parameters *built =
            (struct pros_win64_process_parameters *)mapping;
        if (pros_win_process_parameters_build(mapping,
                0x0000008000004000ULL, &input) != 0)
            return fail("valid normalized process-parameters mapping rejected");
        if (pros_win_process_parameters_validate(built) != 0 ||
            built->current_directory.dos_path.buffer !=
                0x0000008000004000ULL + PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE ||
            built->length != built->maximum_length ||
            built->length <= PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE ||
            built->length > PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE ||
            built->image_path_name.length != sizeof(image) ||
            built->command_line.length != sizeof(command) ||
            built->environment == 0u)
            return fail("process-parameters mapping pointers or lengths incorrect");
        if (((const uint16_t *)(uintptr_t)(mapping +
                (built->environment - 0x0000008000004000ULL)))[4] != 0u)
            return fail("environment block terminator missing");

        input.environment_bytes = 6u;
        if (pros_win_process_parameters_build(mapping,
                0x0000008000004000ULL, &input) == 0)
            return fail("unterminated environment block accepted");
        input.environment_bytes = sizeof(environment);

        input.command_line_bytes = 3u;
        if (pros_win_process_parameters_build(mapping,
                0x0000008000004000ULL, &input) == 0)
            return fail("odd command-line byte length accepted");
    }

    puts("Windows x64 process-parameters ABI and validation tests passed.");
    return 0;
}
