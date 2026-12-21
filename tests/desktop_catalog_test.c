#include "desktop_catalog.h"
#include "desktop_manager.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

int main(void)
{
    static const char *const expected_ids[] = {
        "kde-plasma", "windows-compatible-shell", "xfce"
    };
    static const char *const expected_names[] = {
        "KDE Plasma", "Windows-compatible shell (ReactOS Explorer reference)", "Xfce"
    };

    CHECK(PROS_DML_CATALOG_ABI_VERSION == 1u, 1);
    CHECK(pros_dml_catalog_count() == PROS_DML_CATALOG_DESKTOP_COUNT, 1);
    CHECK(pros_dml_catalog_at(PROS_DML_CATALOG_DESKTOP_COUNT) == NULL, 2);
    CHECK(pros_dml_catalog_at(UINT32_MAX) == NULL, 3);
    CHECK(pros_dml_catalog_find(NULL) == NULL, 4);
    CHECK(pros_dml_catalog_find("") == NULL, 5);
    CHECK(pros_dml_catalog_find("not-a-desktop") == NULL, 6);
    {
        char unterminated[PROS_DML_ID_MAX];
        memset(unterminated, 'x', sizeof(unterminated));
        CHECK(pros_dml_catalog_find(unterminated) == NULL, 19);
        CHECK(pros_dml_catalog_find("../xfce") == NULL, 19);
        CHECK(pros_dml_catalog_find("bad/id") == NULL, 19);
    }

    for (uint32_t i = 0; i < PROS_DML_CATALOG_DESKTOP_COUNT; ++i) {
        const struct pros_dml_desktop_profile *profile =
            pros_dml_catalog_at(i);
        const struct pros_dml_desktop_profile *found;

        CHECK(profile != NULL, 7);
        CHECK(profile->id != NULL && profile->id[0] != '\0', 8);
        CHECK(profile->display_name != NULL &&
              profile->display_name[0] != '\0', 9);
        CHECK(profile->upstream_url != NULL &&
              strncmp(profile->upstream_url, "https://", 8u) == 0, 10);
        CHECK(profile->status == PROS_DML_PROFILE_PLANNED, 11);
        CHECK(strcmp(profile->id, expected_ids[i]) == 0, 12);
        CHECK(strcmp(profile->display_name, expected_names[i]) == 0, 13);

        found = pros_dml_catalog_find(expected_ids[i]);
        CHECK(found == profile, 14);
        CHECK(pros_dml_catalog_at(i) == profile, 15);

        for (uint32_t previous = 0; previous < i; ++previous) {
            const struct pros_dml_desktop_profile *other =
                pros_dml_catalog_at(previous);
            CHECK(strcmp(profile->id, other->id) != 0, 16);
        }
    }

    /* Catalog lookup is case-sensitive and never aliases a partial ID. */
    CHECK(pros_dml_catalog_find("Xfce") == NULL, 17);
    CHECK(pros_dml_catalog_find("xf") == NULL, 18);

    (void)puts("desktop catalog tests passed");
    return 0;
}
