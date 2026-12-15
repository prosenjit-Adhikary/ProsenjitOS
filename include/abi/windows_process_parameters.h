#ifndef PROSENJIT_ABI_WINDOWS_PROCESS_PARAMETERS_H
#define PROSENJIT_ABI_WINDOWS_PROCESS_PARAMETERS_H

#include <stddef.h>
#include <stdint.h>

#define PROS_WIN_PROCESS_PARAMETERS_USER_MIN 0x0000008000000000ULL
#define PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT 0x0000800000000000ULL
#define PROS_WIN_PROCESS_PARAMETERS_MAX_STRING 0x0000FFFEu

/* Windows x64 UNICODE_STRING: byte lengths, not character counts. */
struct pros_win_unicode_string {
    uint16_t length;
    uint16_t maximum_length;
    uint32_t reserved;
    uint64_t buffer;
};

struct pros_win_curdir {
    struct pros_win_unicode_string dos_path;
    uint64_t handle;
};

/*
 * Bounded x64 RTL_USER_PROCESS_PARAMETERS prefix. The offsets below are
 * the stable leading fields used by process startup; this is not a complete
 * declaration of the version-specific Windows structure.
 */
struct pros_win64_process_parameters {
    uint32_t maximum_length;                         /* 0x00 */
    uint32_t length;                                 /* 0x04 */
    uint32_t flags;                                  /* 0x08 */
    uint32_t debug_flags;                            /* 0x0C */
    uint64_t console_handle;                         /* 0x10 */
    uint32_t console_flags;                          /* 0x18 */
    uint32_t reserved_1c;                            /* 0x1C */
    uint64_t standard_input;                         /* 0x20 */
    uint64_t standard_output;                        /* 0x28 */
    uint64_t standard_error;                         /* 0x30 */
    struct pros_win_curdir current_directory;        /* 0x38 */
    struct pros_win_unicode_string dll_path;         /* 0x50 */
    struct pros_win_unicode_string image_path_name;  /* 0x60 */
    struct pros_win_unicode_string command_line;     /* 0x70 */
    uint64_t environment;                            /* 0x80 */
};

#define PROS_WIN_PROCESS_PARAMETERS_NORMALIZED 0x00000001u
#define PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE 0x88u
#define PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE 8192u
#define PROS_WIN_PROCESS_PARAMETERS_MAX_ENVIRONMENT 4096u

struct pros_win_process_parameters_input {
    const uint16_t *current_directory;
    uint16_t current_directory_bytes;
    const uint16_t *dll_path;
    uint16_t dll_path_bytes;
    const uint16_t *image_path;
    uint16_t image_path_bytes;
    const uint16_t *command_line;
    uint16_t command_line_bytes;
    const uint16_t *environment;
    uint32_t environment_bytes;
};

/* Build a self-contained, normalized user mapping. All sizes are UTF-16 bytes. */
int pros_win_process_parameters_build(
    void *mapping, uint64_t user_base,
    const struct pros_win_process_parameters_input *input);

_Static_assert(sizeof(struct pros_win_unicode_string) == 0x10,
               "Windows x64 UNICODE_STRING size changed");
_Static_assert(offsetof(struct pros_win64_process_parameters, current_directory) == 0x38,
               "Windows x64 process parameters CurrentDirectory offset changed");
_Static_assert(offsetof(struct pros_win64_process_parameters, dll_path) == 0x50,
               "Windows x64 process parameters DllPath offset changed");
_Static_assert(offsetof(struct pros_win64_process_parameters, image_path_name) == 0x60,
               "Windows x64 process parameters ImagePathName offset changed");
_Static_assert(offsetof(struct pros_win64_process_parameters, command_line) == 0x70,
               "Windows x64 process parameters CommandLine offset changed");
_Static_assert(offsetof(struct pros_win64_process_parameters, environment) == 0x80,
               "Windows x64 process parameters Environment offset changed");
_Static_assert(sizeof(struct pros_win64_process_parameters) ==
                   PROS_WIN_PROCESS_PARAMETERS_PREFIX_SIZE,
               "Windows x64 process parameters prefix size changed");

int pros_win_unicode_string_validate(
    const struct pros_win_unicode_string *string);
int pros_win_process_parameters_validate(
    const struct pros_win64_process_parameters *parameters);

#endif
