#ifndef PROSENJIT_ABI_WINDOWS_PE_H
#define PROSENJIT_ABI_WINDOWS_PE_H

#include <stdint.h>

#define PROS_WIN_PE_MACHINE_AMD64 0x8664u
#define PROS_WIN_PE_OPTIONAL_MAGIC_PE32_PLUS 0x020Bu
#define PROS_WIN_PE_MAX_SECTIONS 32u
#define PROS_WIN_PE_MAX_FILE_SIZE (64u * 1024u * 1024u)
#define PROS_WIN_PE_MAX_IMAGE_SIZE (64u * 1024u * 1024u)

enum pros_win_pe_status {
    PROS_WIN_PE_OK = 0,
    PROS_WIN_PE_EINVAL = -1,
    PROS_WIN_PE_EFORMAT = -2,
    PROS_WIN_PE_EBOUNDS = -3,
    PROS_WIN_PE_ENOTSUP = -4,
    PROS_WIN_PE_ECONFLICT = -5,
    PROS_WIN_PE_ENOTFOUND = -6
};

struct pros_win_pe_section {
    uint8_t name[8];
    uint32_t virtual_address;
    uint32_t virtual_size;
    uint32_t raw_offset;
    uint32_t raw_size;
    uint32_t characteristics;
};

struct pros_win_pe_image {
    uint64_t preferred_image_base;
    uint32_t entry_rva;
    uint32_t image_size;
    uint32_t headers_size;
    uint32_t section_alignment;
    uint32_t file_alignment;
    uint32_t export_rva;
    uint32_t export_size;
    uint32_t import_rva;
    uint32_t import_size;
    uint32_t relocation_rva;
    uint32_t relocation_size;
    /* Nonzero PE directories not implemented by the current loader. */
    uint32_t unsupported_directory_mask;
    uint16_t section_count;
    uint16_t subsystem;
    struct pros_win_pe_section sections[PROS_WIN_PE_MAX_SECTIONS];
};

struct pros_win_pe_export_result {
    uint32_t function_rva;
    uint32_t ordinal;
    uint32_t forwarder_rva;
    uint8_t is_forwarder;
};

/* Resolve an export by exact, case-sensitive ASCII name or public ordinal.
 * Forwarders are reported as data; they are not followed by this parser. */
int pros_win_pe_export_validate(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata);
int pros_win_pe_export_lookup_name(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata, const char *name,
    struct pros_win_pe_export_result *result);
int pros_win_pe_export_lookup_ordinal(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata, uint32_t ordinal,
    struct pros_win_pe_export_result *result);

#define PROS_WIN_PE_IMPORT_MODULE_MAX 31u /* one registry slot is reserved for the EXE */
#define PROS_WIN_PE_IMPORT_MODULE_NAME_MAX 64u

struct pros_win_pe_import_modules {
    uint32_t count;
    char names[PROS_WIN_PE_IMPORT_MODULE_MAX]
               [PROS_WIN_PE_IMPORT_MODULE_NAME_MAX];
};

/* Collect a bounded, case-insensitive-unique list of safe DLL basenames.
 * Only ASCII [A-Za-z0-9._-] names ending in .dll are admitted; paths,
 * drive prefixes, separators, empty names and overlong names fail closed. */
int pros_win_pe_import_collect_modules(
    const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata,
    struct pros_win_pe_import_modules *modules);

/* Validate the bounded PE import descriptor and thunk graph in a mapped
 * image. This performs structural validation only; it does not load DLLs,
 * resolve symbols, or modify the IAT. */
int pros_win_pe_import_validate(const uint8_t *mapped_image,
                                uint32_t image_size,
                                const struct pros_win_pe_image *metadata);

/* Resolve imports through a caller-owned module/API resolver and patch the
 * staged image's IAT. symbol_name is NULL for ordinal imports. On failure,
 * the caller must discard the staged image because earlier IAT slots may
 * already have been written. The resolver must return a nonzero user VA. */
typedef int (*pros_win_pe_import_resolver_fn)(
    void *context, const char *module_name, const char *symbol_name,
    uint16_t hint, uint16_t ordinal, uint64_t *address_out);
int pros_win_pe_import_bind(uint8_t *mapped_image, uint32_t image_size,
                            const struct pros_win_pe_image *metadata,
                            pros_win_pe_import_resolver_fn resolver,
                            void *context);

/* Bounds-checked PE32+ AMD64 file parser. It does not map or execute images. */
int pros_win_pe_parse(const uint8_t *file, uint64_t file_size,
                      struct pros_win_pe_image *out);

/* Build a zero-filled in-memory PE image from validated file metadata, then
 * apply base relocations for load_base. Discard destination on any error. */
int pros_win_pe_build_image(const uint8_t *file, uint64_t file_size,
                            uint8_t *mapped_image, uint64_t mapped_capacity,
                            uint64_t load_base);

/* Apply only validated AMD64 IMAGE_REL_BASED_DIR64 relocations in-place.
 * A zero relocation directory is accepted only when delta is zero. */
int pros_win_pe_apply_relocations(uint8_t *mapped_image,
                                  uint32_t image_size,
                                  uint32_t relocation_rva,
                                  uint32_t relocation_size,
                                  int64_t delta);

#endif
