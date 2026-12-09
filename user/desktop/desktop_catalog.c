#include "desktop_catalog.h"

#include <stddef.h>
#include <string.h>

static const struct pros_dml_desktop_profile profiles[] = {
    {
        "kde-plasma",
        "KDE Plasma",
        "https://kde.org/plasma-desktop/",
        PROS_DML_PROFILE_PLANNED
    },
    {
        "gnome",
        "GNOME",
        "https://www.gnome.org/",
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
    if (!id || id[0] == '\0')
        return NULL;

    for (uint32_t i = 0; i < pros_dml_catalog_count(); ++i) {
        if (strcmp(profiles[i].id, id) == 0)
            return &profiles[i];
    }
    return NULL;
}
