#include <string.h>
#include "abi/windows_module_registry.h"

#define WIN_MODULE_USER_MIN 0x0000008000000000ULL
#define WIN_MODULE_USER_MAX 0x0000800000000000ULL
#define WIN_MODULE_IMAGE_MAX (64u * 1024u * 1024u)
#define WIN_MODULE_FORWARDER_MAX 256u
#define WIN_MODULE_FORWARDER_DEPTH_MAX 8u

static int module_name_valid(const char *name, uint32_t *length_out)
{
    uint32_t length = 0u;
    if (!name || !length_out)
        return 0;
    while (length < PROS_WIN_MODULE_NAME_MAX && name[length] != '\0') {
        unsigned char c = (unsigned char)name[length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
        ++length;
    }
    if (length == 0u || length >= PROS_WIN_MODULE_NAME_MAX)
        return 0;
    *length_out = length;
    return 1;
}

static unsigned char module_fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int module_symbol_name_valid(const char *name)
{
    if (!name)
        return 0;
    for (uint32_t i = 0u; i < WIN_MODULE_FORWARDER_MAX; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c == 0u)
            return i != 0u;
        if (c < 0x21u || c > 0x7Eu)
            return 0;
    }
    return 0;
}

static int module_symbol_name_equal(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    for (uint32_t i = 0u; i < WIN_MODULE_FORWARDER_MAX; ++i) {
        if (a[i] != b[i])
            return 0;
        if (a[i] == '\0')
            return 1;
    }
    return 0;
}

static int module_name_equal(const char *a, const char *b)
{
    uint32_t i = 0u;
    while (a[i] && b[i]) {
        if (module_fold((unsigned char)a[i]) !=
            module_fold((unsigned char)b[i]))
            return 0;
        ++i;
    }
    return a[i] == b[i];
}

/*
 * Treat the caller-owned registry as untrusted mutable state at every public
 * entry point. A stale count or damaged slot must never cause underflow,
 * duplicate lookup, or an overlap check against wrapped image bounds.
 */
static int registry_consistent(
    const struct pros_win_module_registry *registry)
{
    static const struct pros_win_module zero_module = {0};
    uint32_t active_count = 0u;

    if (!registry || registry->reserved != 0u ||
        registry->count > PROS_WIN_MODULE_REGISTRY_MAX)
        return 0;

    /* Validate every slot before any pairwise string or range operation. */
    for (uint32_t i = 0u; i < PROS_WIN_MODULE_REGISTRY_MAX; ++i) {
        const struct pros_win_module *module = &registry->modules[i];
        uint32_t name_length = 0u;

        if (module->active == 0u) {
            if (memcmp(module, &zero_module, sizeof(zero_module)) != 0)
                return 0;
            continue;
        }
        if (module->active != 1u ||
            !module_name_valid(module->name, &name_length) ||
            module->reserved[0] != 0u || module->reserved[1] != 0u ||
            module->reserved[2] != 0u || module->reserved[3] != 0u ||
            module->reserved[4] != 0u || module->reserved[5] != 0u ||
            module->reserved[6] != 0u ||
            !module->mapped_image || module->image_size == 0u ||
            module->image_size > WIN_MODULE_IMAGE_MAX ||
            module->metadata.image_size != module->image_size ||
            module->metadata.section_count > PROS_WIN_PE_MAX_SECTIONS ||
            ((module->metadata.export_rva == 0u) !=
             (module->metadata.export_size == 0u)) ||
            module->metadata.export_rva > module->image_size ||
            module->metadata.export_size >
                module->image_size - module->metadata.export_rva ||
            module->image_base < WIN_MODULE_USER_MIN ||
            module->image_base >= WIN_MODULE_USER_MAX ||
            (module->image_base & 0xFFFu) != 0u ||
            module->image_size > WIN_MODULE_USER_MAX - module->image_base)
            return 0;
        ++active_count;
    }
    if (active_count != registry->count)
        return 0;

    /* All names are now bounded/terminated and all image ends cannot wrap. */
    for (uint32_t i = 0u; i < PROS_WIN_MODULE_REGISTRY_MAX; ++i) {
        const struct pros_win_module *module = &registry->modules[i];
        if (!module->active)
            continue;
        uint64_t end = module->image_base + module->image_size;
        for (uint32_t j = i + 1u; j < PROS_WIN_MODULE_REGISTRY_MAX; ++j) {
            const struct pros_win_module *other = &registry->modules[j];
            if (!other->active)
                continue;
            uint64_t other_end = other->image_base + other->image_size;
            if (module_name_equal(module->name, other->name) ||
                (module->image_base < other_end &&
                 other->image_base < end))
                return 0;
        }
    }
    return 1;
}

void pros_win_module_registry_init(struct pros_win_module_registry *registry)
{
    if (registry)
        memset(registry, 0, sizeof(*registry));
}

int pros_win_module_registry_lookup(
    const struct pros_win_module_registry *registry, const char *module_name,
    const struct pros_win_module **module_out)
{
    uint32_t length;
    if (!module_out)
        return PROS_WIN_MODULE_EINVAL;
    *module_out = 0;
    if (!registry || !module_name_valid(module_name, &length) ||
        !registry_consistent(registry))
        return PROS_WIN_MODULE_EINVAL;
    (void)length;
    for (uint32_t i = 0u; i < PROS_WIN_MODULE_REGISTRY_MAX; ++i) {
        const struct pros_win_module *module = &registry->modules[i];
        if (module->active && module_name_equal(module->name, module_name)) {
            *module_out = module;
            return PROS_WIN_MODULE_OK;
        }
    }
    return PROS_WIN_MODULE_ENOTFOUND;
}

int pros_win_module_registry_add(
    struct pros_win_module_registry *registry, const char *module_name,
    uint64_t image_base, const uint8_t *mapped_image, uint32_t image_size,
    const struct pros_win_pe_image *metadata)
{
    uint32_t name_length;
    uint32_t free_slot = PROS_WIN_MODULE_REGISTRY_MAX;
    uint64_t image_end;
    const struct pros_win_module *existing = 0;
    if (!registry || !mapped_image || !metadata ||
        !module_name_valid(module_name, &name_length) ||
        !registry_consistent(registry) ||
        image_size == 0u || image_size > WIN_MODULE_IMAGE_MAX ||
        metadata->image_size != image_size ||
        metadata->section_count > PROS_WIN_PE_MAX_SECTIONS ||
        ((metadata->export_rva == 0u) != (metadata->export_size == 0u)) ||
        metadata->export_rva > image_size ||
        metadata->export_size > image_size - metadata->export_rva ||
        image_base < WIN_MODULE_USER_MIN ||
        image_base >= WIN_MODULE_USER_MAX ||
        (image_base & 0xFFFu) != 0u ||
        image_size > WIN_MODULE_USER_MAX - image_base)
        return PROS_WIN_MODULE_EINVAL;
    image_end = image_base + image_size;
    if (pros_win_module_registry_lookup(registry, module_name, &existing) ==
        PROS_WIN_MODULE_OK)
        return PROS_WIN_MODULE_ECONFLICT;
    for (uint32_t i = 0u; i < PROS_WIN_MODULE_REGISTRY_MAX; ++i) {
        const struct pros_win_module *module = &registry->modules[i];
        if (!module->active) {
            if (free_slot == PROS_WIN_MODULE_REGISTRY_MAX)
                free_slot = i;
            continue;
        }
        uint64_t other_end = module->image_base + module->image_size;
        if (image_base < other_end && module->image_base < image_end)
            return PROS_WIN_MODULE_ECONFLICT;
    }
    if (free_slot == PROS_WIN_MODULE_REGISTRY_MAX)
        return PROS_WIN_MODULE_EFULL;
    if (metadata->export_rva != 0u &&
        pros_win_pe_export_validate(mapped_image, image_size, metadata) !=
            PROS_WIN_PE_OK)
        return PROS_WIN_MODULE_EBOUNDS;

    struct pros_win_module *slot = &registry->modules[free_slot];
    memset(slot, 0, sizeof(*slot));
    memcpy(slot->name, module_name, name_length);
    slot->image_base = image_base;
    slot->image_size = image_size;
    slot->mapped_image = mapped_image;
    slot->metadata = *metadata;
    slot->active = 1u;
    ++registry->count;
    return PROS_WIN_MODULE_OK;
}

int pros_win_module_registry_remove(
    struct pros_win_module_registry *registry, const char *module_name)
{
    uint32_t length;
    if (!registry || !module_name_valid(module_name, &length) ||
        !registry_consistent(registry))
        return PROS_WIN_MODULE_EINVAL;
    (void)length;
    for (uint32_t i = 0u; i < PROS_WIN_MODULE_REGISTRY_MAX; ++i) {
        struct pros_win_module *module = &registry->modules[i];
        if (!module->active || !module_name_equal(module->name, module_name))
            continue;
        memset(module, 0, sizeof(*module));
        --registry->count;
        return PROS_WIN_MODULE_OK;
    }
    return PROS_WIN_MODULE_ENOTFOUND;
}

struct module_forwarder_target {
    char module[PROS_WIN_MODULE_NAME_MAX];
    char symbol[WIN_MODULE_FORWARDER_MAX];
    uint32_t ordinal;
    uint8_t by_ordinal;
};

static int module_forwarder_parse(
    const struct pros_win_module *module, uint32_t forwarder_rva,
    struct module_forwarder_target *target)
{
    uint64_t export_end;
    uint32_t length = 0u;
    uint32_t separator = UINT32_MAX;
    uint32_t dll_separator = UINT32_MAX;
    uint32_t module_length;
    uint32_t symbol_offset;
    uint32_t symbol_length;
    uint32_t normalized_length;

    if (!module || !target || module->metadata.export_size == 0u ||
        module->metadata.export_rva > module->image_size ||
        module->metadata.export_size >
            module->image_size - module->metadata.export_rva)
        return PROS_WIN_MODULE_EBOUNDS;
    export_end = (uint64_t)module->metadata.export_rva +
                 module->metadata.export_size;
    if (forwarder_rva < module->metadata.export_rva ||
        forwarder_rva >= export_end)
        return PROS_WIN_MODULE_EBOUNDS;

    while (length < WIN_MODULE_FORWARDER_MAX &&
           (uint64_t)forwarder_rva + length < export_end &&
           module->mapped_image[forwarder_rva + length] != 0u) {
        unsigned char c = module->mapped_image[forwarder_rva + length];
        if (c < 0x21u || c > 0x7Eu)
            return PROS_WIN_MODULE_EUNSUPPORTED;
        if (c == '.') {
            separator = length;
            if (length + 4u < WIN_MODULE_FORWARDER_MAX &&
                (uint64_t)forwarder_rva + length + 4u < export_end &&
                module_fold(module->mapped_image[forwarder_rva + length + 1u]) == 'd' &&
                module_fold(module->mapped_image[forwarder_rva + length + 2u]) == 'l' &&
                module_fold(module->mapped_image[forwarder_rva + length + 3u]) == 'l' &&
                module->mapped_image[forwarder_rva + length + 4u] == '.' &&
                dll_separator == UINT32_MAX) {
                dll_separator = length;
            }
        }
        ++length;
    }
    if (length == 0u || length >= WIN_MODULE_FORWARDER_MAX ||
        (uint64_t)forwarder_rva + length >= export_end)
        return PROS_WIN_MODULE_EUNSUPPORTED;

    /*
     * Prefer the explicit ".dll." boundary. Without an extension, split at
     * the final dot so dotted API-set contract names remain intact.
     */
    if (dll_separator != UINT32_MAX) {
        module_length = dll_separator + 4u;
        symbol_offset = dll_separator + 5u;
    } else {
        if (separator == UINT32_MAX || separator == 0u)
            return PROS_WIN_MODULE_EUNSUPPORTED;
        module_length = separator;
        symbol_offset = separator + 1u;
    }
    if (module_length >= PROS_WIN_MODULE_NAME_MAX ||
        symbol_offset >= length)
        return PROS_WIN_MODULE_EUNSUPPORTED;

    memcpy(target->module, module->mapped_image + forwarder_rva,
           module_length);
    target->module[module_length] = '\0';
    if (!module_name_valid(target->module, &normalized_length))
        return PROS_WIN_MODULE_EUNSUPPORTED;

    if (normalized_length < 4u ||
        module_fold((unsigned char)target->module[normalized_length - 4u]) != '.' ||
        module_fold((unsigned char)target->module[normalized_length - 3u]) != 'd' ||
        module_fold((unsigned char)target->module[normalized_length - 2u]) != 'l' ||
        module_fold((unsigned char)target->module[normalized_length - 1u]) != 'l') {
        if (normalized_length + 4u >= PROS_WIN_MODULE_NAME_MAX)
            return PROS_WIN_MODULE_EUNSUPPORTED;
        memcpy(target->module + normalized_length, ".dll", 5u);
    }

    symbol_length = length - symbol_offset;
    if (symbol_length == 0u || symbol_length >= sizeof(target->symbol))
        return PROS_WIN_MODULE_EUNSUPPORTED;
    target->ordinal = 0u;
    target->by_ordinal = 0u;
    if (module->mapped_image[forwarder_rva + symbol_offset] == '#') {
        uint32_t value = 0u;
        if (symbol_length == 1u)
            return PROS_WIN_MODULE_EUNSUPPORTED;
        for (uint32_t i = 1u; i < symbol_length; ++i) {
            unsigned char c =
                module->mapped_image[forwarder_rva + symbol_offset + i];
            if (c < '0' || c > '9' || value > (UINT32_MAX - (c - '0')) / 10u)
                return PROS_WIN_MODULE_EUNSUPPORTED;
            value = value * 10u + (uint32_t)(c - '0');
        }
        target->ordinal = value;
        target->by_ordinal = 1u;
        target->symbol[0] = '\0';
        return PROS_WIN_MODULE_OK;
    }

    for (uint32_t i = 0u; i < symbol_length; ++i) {
        unsigned char c =
            module->mapped_image[forwarder_rva + symbol_offset + i];
        if (c < 0x21u || c > 0x7Eu)
            return PROS_WIN_MODULE_EUNSUPPORTED;
        target->symbol[i] = (char)c;
    }
    target->symbol[symbol_length] = '\0';
    return PROS_WIN_MODULE_OK;
}

static int module_registry_resolve_recursive(
    const struct pros_win_module_registry *registry, const char *module_name,
    const char *symbol_name, uint32_t ordinal,
    const struct pros_win_module *visited_modules[WIN_MODULE_FORWARDER_DEPTH_MAX],
    const char *visited_symbols[WIN_MODULE_FORWARDER_DEPTH_MAX],
    uint32_t visited_ordinals[WIN_MODULE_FORWARDER_DEPTH_MAX],
    uint32_t depth, uint64_t *address_out)
{
    const struct pros_win_module *module = 0;
    struct pros_win_pe_export_result result;
    int rc;

    if (depth >= WIN_MODULE_FORWARDER_DEPTH_MAX)
        return PROS_WIN_MODULE_EUNSUPPORTED;
    rc = pros_win_module_registry_lookup(registry, module_name, &module);
    if (rc != PROS_WIN_MODULE_OK)
        return rc;
    for (uint32_t i = 0u; i < depth; ++i) {
        int same_symbol = symbol_name
            ? (visited_symbols[i] &&
               module_symbol_name_equal(visited_symbols[i], symbol_name))
            : (!visited_symbols[i] && visited_ordinals[i] == ordinal);
        if (visited_modules[i] == module && same_symbol)
            return PROS_WIN_MODULE_EUNSUPPORTED;
    }
    visited_modules[depth] = module;
    visited_symbols[depth] = symbol_name;
    visited_ordinals[depth] = ordinal;

    if (module->metadata.export_rva == 0u)
        return PROS_WIN_MODULE_ENOTFOUND;
    if (symbol_name)
        rc = pros_win_pe_export_lookup_name(module->mapped_image,
                module->image_size, &module->metadata, symbol_name, &result);
    else
        rc = pros_win_pe_export_lookup_ordinal(module->mapped_image,
                module->image_size, &module->metadata, ordinal, &result);
    if (rc == PROS_WIN_PE_ENOTFOUND)
        return PROS_WIN_MODULE_ENOTFOUND;
    if (rc != PROS_WIN_PE_OK)
        return PROS_WIN_MODULE_EBOUNDS;

    if (result.is_forwarder) {
        struct module_forwarder_target target = {0};
        rc = module_forwarder_parse(module, result.forwarder_rva, &target);
        if (rc != PROS_WIN_MODULE_OK)
            return rc;
        return module_registry_resolve_recursive(registry, target.module,
            target.by_ordinal ? 0 : target.symbol,
            target.by_ordinal ? target.ordinal : 0u,
            visited_modules, visited_symbols, visited_ordinals,
            depth + 1u, address_out);
    }

    if (result.function_rva >= module->image_size ||
        module->image_base > WIN_MODULE_USER_MAX - result.function_rva)
        return PROS_WIN_MODULE_EBOUNDS;

    /* Only executable, non-writable sections may supply callable addresses. */
    int executable_target = 0;
    for (uint16_t i = 0u; i < module->metadata.section_count; ++i) {
        const struct pros_win_pe_section *section =
            &module->metadata.sections[i];
        uint64_t extent = section->virtual_size > section->raw_size
                              ? section->virtual_size : section->raw_size;
        uint64_t end = (uint64_t)section->virtual_address + extent;
        if (result.function_rva >= section->virtual_address &&
            result.function_rva < end &&
            (section->characteristics & 0x20000000u) != 0u &&
            (section->characteristics & 0x80000000u) == 0u) {
            executable_target = 1;
            break;
        }
    }
    if (!executable_target)
        return PROS_WIN_MODULE_EUNSUPPORTED;
    *address_out = module->image_base + result.function_rva;
    return PROS_WIN_MODULE_OK;
}

static int module_registry_resolve_selected(
    const struct pros_win_module_registry *registry, const char *module_name,
    const char *symbol_name, uint32_t ordinal, int by_ordinal,
    uint64_t *address_out)
{
    const struct pros_win_module *visited_modules[WIN_MODULE_FORWARDER_DEPTH_MAX] = {0};
    const char *visited_symbols[WIN_MODULE_FORWARDER_DEPTH_MAX] = {0};
    uint32_t visited_ordinals[WIN_MODULE_FORWARDER_DEPTH_MAX] = {0};

    if (!address_out || (!by_ordinal &&
        (!symbol_name || !module_symbol_name_valid(symbol_name))))
        return PROS_WIN_MODULE_EINVAL;
    *address_out = 0u;
    return module_registry_resolve_recursive(registry, module_name,
        by_ordinal ? 0 : symbol_name, by_ordinal ? ordinal : 0u,
        visited_modules, visited_symbols, visited_ordinals, 0u, address_out);
}

int pros_win_module_registry_resolve(
    const struct pros_win_module_registry *registry, const char *module_name,
    const char *symbol_name, uint32_t ordinal, uint64_t *address_out)
{
    if (symbol_name) {
        if (ordinal != 0u) {
            if (address_out)
                *address_out = 0u;
            return PROS_WIN_MODULE_EINVAL;
        }
        return module_registry_resolve_selected(registry, module_name,
            symbol_name, 0u, 0, address_out);
    }
    if (ordinal == 0u) {
        if (address_out)
            *address_out = 0u;
        return PROS_WIN_MODULE_EINVAL;
    }
    return pros_win_module_registry_resolve_ordinal(
        registry, module_name, ordinal, address_out);
}

int pros_win_module_registry_resolve_ordinal(
    const struct pros_win_module_registry *registry, const char *module_name,
    uint32_t ordinal, uint64_t *address_out)
{
    return module_registry_resolve_selected(registry, module_name, 0,
        ordinal, 1, address_out);
}

int pros_win_module_registry_import_resolver(
    void *context, const char *module_name, const char *symbol_name,
    uint16_t hint, uint16_t ordinal, uint64_t *address_out)
{
    (void)hint;
    if (!address_out)
        return -1;
    *address_out = 0u;
    if (!context)
        return -1;
    if (symbol_name) {
        if (ordinal != 0u)
            return -1;
        return pros_win_module_registry_resolve(
            (const struct pros_win_module_registry *)context, module_name,
            symbol_name, 0u, address_out) == PROS_WIN_MODULE_OK ? 0 : -1;
    }
    return pros_win_module_registry_resolve_ordinal(
        (const struct pros_win_module_registry *)context, module_name,
        ordinal, address_out) == PROS_WIN_MODULE_OK ? 0 : -1;
}
