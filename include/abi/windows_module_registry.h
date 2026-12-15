#ifndef PROSENJIT_ABI_WINDOWS_MODULE_REGISTRY_H
#define PROSENJIT_ABI_WINDOWS_MODULE_REGISTRY_H

#include <stdint.h>
#include "windows_pe.h"

#define PROS_WIN_MODULE_REGISTRY_MAX 32u
#define PROS_WIN_MODULE_NAME_MAX 64u
#define PROS_WIN_MODULE_OK 0
#define PROS_WIN_MODULE_EINVAL -1
#define PROS_WIN_MODULE_EBOUNDS -2
#define PROS_WIN_MODULE_ECONFLICT -3
#define PROS_WIN_MODULE_ENOTFOUND -4
#define PROS_WIN_MODULE_EUNSUPPORTED -5
#define PROS_WIN_MODULE_EFULL -6

/*
 * Caller-owned, per-process registry. Image bytes must remain mapped and
 * immutable for the registration lifetime. The registry owns no mappings.
 * Forwarded exports are resolved through a bounded, cycle-checked chain; API
 * set contracts require an explicitly registered target module.
 */
struct pros_win_module {
    char name[PROS_WIN_MODULE_NAME_MAX];
    uint64_t image_base;
    uint32_t image_size;
    const uint8_t *mapped_image;
    struct pros_win_pe_image metadata;
    uint8_t active;
    uint8_t reserved[7];
};

struct pros_win_module_registry {
    struct pros_win_module modules[PROS_WIN_MODULE_REGISTRY_MAX];
    uint32_t count;
    uint32_t reserved;
};

void pros_win_module_registry_init(struct pros_win_module_registry *registry);
int pros_win_module_registry_add(
    struct pros_win_module_registry *registry, const char *module_name,
    uint64_t image_base, const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata);
int pros_win_module_registry_remove(
    struct pros_win_module_registry *registry, const char *module_name);
int pros_win_module_registry_lookup(
    const struct pros_win_module_registry *registry, const char *module_name,
    const struct pros_win_module **module_out);
int pros_win_module_registry_resolve(
    const struct pros_win_module_registry *registry, const char *module_name,
    const char *symbol_name, uint32_t ordinal, uint64_t *address_out);
/* Ordinal lookup has an explicit selector so public ordinal zero is valid. */
int pros_win_module_registry_resolve_ordinal(
    const struct pros_win_module_registry *registry, const char *module_name,
    uint32_t ordinal, uint64_t *address_out);
int pros_win_module_registry_import_resolver(
    void *context, const char *module_name, const char *symbol_name,
    uint16_t hint, uint16_t ordinal, uint64_t *address_out);

#endif
