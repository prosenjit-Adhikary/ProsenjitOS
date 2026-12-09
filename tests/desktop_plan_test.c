#include "desktop_plan.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition, code) do { \
    if (!(condition)) { \
        (void)fprintf(stderr, "FAIL line %d: %s\\n", __LINE__, #condition); \
        return (code); \
    } \
} while (0)

static struct pros_dml_manifest make_manifest(const char *id)
{
    struct pros_dml_manifest manifest = {0};

    manifest.struct_size = (uint32_t)sizeof(manifest);
    manifest.abi_version = PROS_DML_ABI_VERSION;
    (void)snprintf(manifest.id, sizeof(manifest.id), "%s", id);
    (void)snprintf(manifest.entry_point, sizeof(manifest.entry_point),
                   "%s", "bin/start");
    return manifest;
}

int main(void)
{
    struct pros_dml_manager manager;
    struct pros_dml_manifest manifest;
    char plan[PROS_DML_MAX_DESKTOPS][PROS_DML_ID_MAX];
    char unchanged[PROS_DML_MAX_DESKTOPS][PROS_DML_ID_MAX];
    uint32_t count = 99u;

    CHECK(pros_dml_init(&manager, 0u) == PROS_DML_OK, 1);

    manifest = make_manifest("base");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 2);

    manifest = make_manifest("graphics");
    manifest.dependency_count = 1u;
    (void)snprintf(manifest.dependencies[0],
                   sizeof(manifest.dependencies[0]), "%s", "base");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 3);

    manifest = make_manifest("session");
    manifest.dependency_count = 1u;
    (void)snprintf(manifest.dependencies[0],
                   sizeof(manifest.dependencies[0]), "%s", "graphics");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 4);

    manifest = make_manifest("xfce");
    manifest.dependency_count = 2u;
    (void)snprintf(manifest.dependencies[0],
                   sizeof(manifest.dependencies[0]), "%s", "session");
    (void)snprintf(manifest.dependencies[1],
                   sizeof(manifest.dependencies[1]), "%s", "graphics");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 5);

    memset(plan, 0, sizeof(plan));
    CHECK(pros_dml_plan(&manager, "xfce", plan,
                        PROS_DML_MAX_DESKTOPS, &count) == PROS_DML_OK, 6);
    CHECK(count == 4u, 7);
    CHECK(strcmp(plan[0], "base") == 0, 8);
    CHECK(strcmp(plan[1], "graphics") == 0, 9);
    CHECK(strcmp(plan[2], "session") == 0, 10);
    CHECK(strcmp(plan[3], "xfce") == 0, 11);

    /* Shared dependencies are emitted exactly once. */
    CHECK(pros_dml_plan(&manager, "graphics", plan,
                        PROS_DML_MAX_DESKTOPS, &count) == PROS_DML_OK, 12);
    CHECK(count == 2u, 13);
    CHECK(strcmp(plan[0], "base") == 0 &&
          strcmp(plan[1], "graphics") == 0, 14);

    memset(unchanged, 0x5a, sizeof(unchanged));
    (void)memcpy(plan, unchanged, sizeof(plan));
    count = 77u;
    CHECK(pros_dml_plan(&manager, "xfce", plan, 2u, &count) ==
          PROS_DML_ENOSPC, 15);
    CHECK(count == 0u, 16);
    CHECK(memcmp(plan, unchanged, sizeof(plan)) == 0, 17);

    count = 77u;
    CHECK(pros_dml_plan(&manager, "missing", plan,
                        PROS_DML_MAX_DESKTOPS, &count) ==
          PROS_DML_ENOENT, 18);
    CHECK(count == 0u, 19);
    CHECK(pros_dml_plan(&manager, "xfce", plan,
                        PROS_DML_MAX_DESKTOPS, 0) ==
          PROS_DML_EINVAL, 20);

    CHECK(pros_dml_init(&manager, 0u) == PROS_DML_OK, 21);
    manifest = make_manifest("cycle-a");
    manifest.dependency_count = 1u;
    (void)snprintf(manifest.dependencies[0],
                   sizeof(manifest.dependencies[0]), "%s", "cycle-b");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 22);
    manifest = make_manifest("cycle-b");
    manifest.dependency_count = 1u;
    (void)snprintf(manifest.dependencies[0],
                   sizeof(manifest.dependencies[0]), "%s", "cycle-a");
    CHECK(pros_dml_register(&manager, &manifest) == PROS_DML_OK, 23);
    count = 77u;
    CHECK(pros_dml_plan(&manager, "cycle-a", plan,
                        PROS_DML_MAX_DESKTOPS, &count) ==
          PROS_DML_ELOOP, 24);
    CHECK(count == 0u, 25);

    (void)puts("desktop dependency plan tests passed");
    return 0;
}
