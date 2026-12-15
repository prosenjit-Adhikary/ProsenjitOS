#include "abi/windows_process_parameters.h"

static int user_range_valid(uint64_t address, uint64_t size)
{
    if (size == 0u)
        return address == 0u ||
               (address >= PROS_WIN_PROCESS_PARAMETERS_USER_MIN &&
                address < PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT);
    return address >= PROS_WIN_PROCESS_PARAMETERS_USER_MIN &&
           address < PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT &&
           size <= PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT - address;
}

int pros_win_unicode_string_validate(
    const struct pros_win_unicode_string *string)
{
    if (!string || string->reserved != 0u ||
        (string->length & 1u) != 0u ||
        (string->maximum_length & 1u) != 0u ||
        string->length > string->maximum_length ||
        string->maximum_length > PROS_WIN_PROCESS_PARAMETERS_MAX_STRING)
        return -1;

    if (string->maximum_length == 0u)
        return string->length == 0u && string->buffer == 0u ? 0 : -1;

    if ((string->buffer & 1u) != 0u ||
        !user_range_valid(string->buffer, string->maximum_length))
        return -1;
    return 0;
}

int pros_win_process_parameters_validate(
    const struct pros_win64_process_parameters *parameters)
{
    if (!parameters ||
        parameters->length < PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE ||
        parameters->maximum_length < parameters->length ||
        parameters->maximum_length > PROS_WIN_PROCESS_PARAMETERS_MAX_STRING ||
        (parameters->flags & ~PROS_WIN_PROCESS_PARAMETERS_NORMALIZED) != 0u ||
        parameters->reserved_1c != 0u ||
        (parameters->environment != 0u &&
         ((parameters->environment & 1u) != 0u ||
          !user_range_valid(parameters->environment, 2u))) ||
        pros_win_unicode_string_validate(
            &parameters->current_directory.dos_path) != 0 ||
        pros_win_unicode_string_validate(&parameters->dll_path) != 0 ||
        pros_win_unicode_string_validate(&parameters->image_path_name) != 0 ||
        pros_win_unicode_string_validate(&parameters->command_line) != 0)
        return -1;

    if ((parameters->flags & PROS_WIN_PROCESS_PARAMETERS_NORMALIZED) == 0u)
        return -1;
    return 0;
}
