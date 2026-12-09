#ifndef PROSENJIT_USER_DESKTOP_CATALOG_H
#define PROSENJIT_USER_DESKTOP_CATALOG_H

#include <stdint.h>

#define PROS_DML_CATALOG_ABI_VERSION 1u
#define PROS_DML_CATALOG_DESKTOP_COUNT 3u

enum pros_dml_profile_status {
    /*
     * A catalog entry is a release target only. It is not installable or
     * supported until its package, session, graphics, input and lifecycle
     * acceptance gates have passed on ProsenjitOS.
     */
    PROS_DML_PROFILE_PLANNED = 0
};

struct pros_dml_desktop_profile {
    const char *id;
    const char *display_name;
    const char *upstream_url;
    uint32_t status;
};

/* Immutable target catalog; returned pointers remain valid for process life. */
uint32_t pros_dml_catalog_count(void);
const struct pros_dml_desktop_profile *
pros_dml_catalog_at(uint32_t index);
const struct pros_dml_desktop_profile *
pros_dml_catalog_find(const char *id);

#endif
