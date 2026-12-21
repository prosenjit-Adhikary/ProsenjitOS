#include "desktop_catalog.h"
#include "desktop_manager.h"

#include <stddef.h>
#include <string.h>

static int catalog_id_valid(const char *id)
{
    if (!id || id[0] == '\0')
        return 0;
    for (uint32_t i = 0u; i < PROS_DML_ID_MAX; ++i) {
        char c = id[i];
        if (c == '\0')
            return !(i == 1u && id[0] == '.') &&
                   !(i == 2u && id[0] == '.' && id[1] == '.');
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
    }
    return 0;
}

static const struct pros_dml_desktop_profile profiles[] = {
    {
        "kde-plasma",
        "KDE Plasma",
        "https://kde.org/plasma-desktop/",
        PROS_DML_PROFILE_PLANNED
    },
    {
        "windows-compatible-shell",
        "Windows-compatible shell (ReactOS Explorer reference)",
        "https://reactos.org/architecture/",
        PROS_DML_PROFILE_PLANNED
    },
    {
        "xfce",
        "Xfce",
        "https://www.xfce.org/",
        PROS_DML_PROFILE_PLANNED
    }
};

uint32_t pros_dml_catalog_count(void)
{
    return (uint32_t)(sizeof(profiles) / sizeof(profiles[0]));
}

const struct pros_dml_desktop_profile *
pros_dml_catalog_at(uint32_t index)
{
    if (index >= pros_dml_catalog_count())
        return NULL;
    return &profiles[index];
}

const struct pros_dml_desktop_profile *
pros_dml_catalog_find(const char *id)
{
    if (!catalog_id_valid(id))
        return NULL;

    for (uint32_t i = 0; i < pros_dml_catalog_count(); ++i) {
        if (strcmp(profiles[i].id, id) == 0)
            return &profiles[i];
    }
    return NULL;
}
