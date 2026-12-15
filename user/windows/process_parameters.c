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


static int append_utf16_string(uint8_t *mapping, uint32_t *cursor,
                               uint64_t user_base,
                               const uint16_t *source, uint16_t bytes,
                               struct pros_win_unicode_string *target)
{
    uint32_t required;
    if (!source && bytes != 0u)
        return -1;
    if ((bytes & 1u) != 0u || bytes > PROS_WIN_PROCESS_PARAMETERS_MAX_STRING - 2u)
        return -1;
    if (bytes == 0u) {
        target->length = 0u;
        target->maximum_length = 0u;
        target->reserved = 0u;
        target->buffer = 0u;
        return 0;
    }
    required = (uint32_t)bytes + 2u;
    if (*cursor > PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE ||
        required > PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE - *cursor)
        return -1;
    if ((user_base + *cursor) < user_base ||
        !user_range_valid(user_base + *cursor, required))
        return -1;
    target->length = bytes;
    target->maximum_length = (uint16_t)required;
    target->reserved = 0u;
    target->buffer = user_base + *cursor;
    for (uint32_t i = 0u; i < bytes; ++i)
        mapping[*cursor + i] = ((const uint8_t *)source)[i];
    mapping[*cursor + bytes] = 0u;
    mapping[*cursor + bytes + 1u] = 0u;
    *cursor += required;
    return 0;
}

int pros_win_process_parameters_build(
    void *mapping, uint64_t user_base,
    const struct pros_win_process_parameters_input *input)
{
    struct pros_win64_process_parameters *parameters;
    uint32_t cursor = PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE;
    if (!mapping || !input ||
        (user_base & 0xFFFu) != 0u ||
        !user_range_valid(user_base, PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE) ||
        (input->environment_bytes & 1u) != 0u ||
        input->environment_bytes > PROS_WIN_PROCESS_PARAMETERS_MAX_ENVIRONMENT ||
        (input->environment_bytes != 0u && !input->environment))
        return -1;

    for (uint32_t i = 0u; i < PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE; ++i)
        ((uint8_t *)mapping)[i] = 0u;
    parameters = (struct pros_win64_process_parameters *)mapping;
    parameters->maximum_length = PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE;
    parameters->length = PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE;
    parameters->flags = PROS_WIN_PROCESS_PARAMETERS_NORMALIZED;

    if (append_utf16_string((uint8_t *)mapping, &cursor, user_base,
            input->current_directory, input->current_directory_bytes,
            &parameters->current_directory.dos_path) != 0 ||
        append_utf16_string((uint8_t *)mapping, &cursor, user_base,
            input->dll_path, input->dll_path_bytes,
            &parameters->dll_path) != 0 ||
        append_utf16_string((uint8_t *)mapping, &cursor, user_base,
            input->image_path, input->image_path_bytes,
            &parameters->image_path_name) != 0 ||
        append_utf16_string((uint8_t *)mapping, &cursor, user_base,
            input->command_line, input->command_line_bytes,
            &parameters->command_line) != 0)
        return -1;

    if (input->environment_bytes != 0u) {
        const uint8_t *environment = (const uint8_t *)input->environment;
        uint32_t n = input->environment_bytes;
        if (n < 4u || environment[n - 1u] != 0u ||
            environment[n - 2u] != 0u ||
            environment[n - 3u] != 0u || environment[n - 4u] != 0u ||
            cursor > PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE ||
            n > PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE - cursor ||
            !user_range_valid(user_base + cursor, n))
            return -1;
        parameters->environment = user_base + cursor;
        for (uint32_t i = 0u; i < n; ++i)
            ((uint8_t *)mapping)[cursor + i] = environment[i];
        cursor += n;
    }

    /* Both RTL length fields describe the complete normalized block,
     * including the packed strings and environment that follow the prefix. */
    parameters->length = cursor;
    parameters->maximum_length = cursor;
    return pros_win_process_parameters_validate(parameters);
}
