#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_module_registry.h"

static void put16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void put32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static int fail(const char *s) { fprintf(stderr,"windows_module_registry_test: %s\n",s); return 1; }

static void build_forwarder_test_image(
    uint8_t image[0x2000], struct pros_win_pe_image *metadata,
    const char *module_name, const char *forwarder)
{
    memset(image, 0, 0x2000u);
    memset(metadata, 0, sizeof(*metadata));
    metadata->image_size = 0x2000u;
    metadata->section_count = 1u;
    metadata->sections[0].virtual_address = 0x1000u;
    metadata->sections[0].virtual_size = 0x1000u;
    metadata->sections[0].characteristics = 0x60000020u;
    metadata->export_rva = 0x1000u;
    metadata->export_size = 0x200u;
    put32(image + 0x1000u + 12u, 0x1050u);
    put32(image + 0x1000u + 16u, 10u);
    put32(image + 0x1000u + 20u, 1u);
    put32(image + 0x1000u + 24u, 1u);
    put32(image + 0x1000u + 28u, 0x1080u);
    put32(image + 0x1000u + 32u, 0x1090u);
    put32(image + 0x1000u + 36u, 0x10A0u);
    memcpy(image + 0x1050u, module_name, strlen(module_name) + 1u);
    memcpy(image + 0x1060u, "TestExport", 11u);
    put32(image + 0x1080u, forwarder ? 0x10B0u : 0x1200u);
    put32(image + 0x1090u, 0x1060u);
    put16(image + 0x10A0u, 0u);
    if (forwarder)
        memcpy(image + 0x10B0u, forwarder, strlen(forwarder) + 1u);
}

int main(void)
{
    uint8_t image[0x2000] = {0};
    uint8_t target_image[0x2000] = {0};
    struct pros_win_pe_image metadata = {0};
    struct pros_win_pe_image target_metadata = {0};
    struct pros_win_pe_image malformed_metadata = {0};
    struct pros_win_module_registry registry;
    const struct pros_win_module *module = 0;
    uint64_t address = 0u;
    uint8_t chain_images[9][0x2000];
    struct pros_win_pe_image chain_metadata[9];
    char chain_names[9][PROS_WIN_MODULE_NAME_MAX];
    char chain_forwarders[8][PROS_WIN_MODULE_NAME_MAX + 16u];
    struct pros_win_module_registry chain_registry;

    metadata.image_size = sizeof(image);
    metadata.section_count = 1u;
    metadata.sections[0].virtual_address = 0x1000u;
    metadata.sections[0].virtual_size = 0x1000u;
    metadata.sections[0].characteristics = 0x60000020u;
    metadata.export_rva = 0x1000u;
    metadata.export_size = 0x100u;
    /* IMAGE_EXPORT_DIRECTORY */
    put32(image+0x1000u+12u,0x1050u);
    put32(image+0x1000u+16u,10u);
    put32(image+0x1000u+20u,1u);
    put32(image+0x1000u+24u,1u);
    put32(image+0x1000u+28u,0x1080u);
    put32(image+0x1000u+32u,0x1090u);
    put32(image+0x1000u+36u,0x10A0u);
    memcpy(image+0x1050u,"sample.dll",11u);
    memcpy(image+0x1060u,"TestExport",11u);
    put32(image+0x1080u,0x1200u);
    put32(image+0x1090u,0x1060u);
    put16(image+0x10A0u,0u);

    target_metadata = metadata;
    put32(target_image+0x1000u+12u,0x1050u);
    put32(target_image+0x1000u+16u,10u);
    put32(target_image+0x1000u+20u,1u);
    put32(target_image+0x1000u+24u,1u);
    put32(target_image+0x1000u+28u,0x1080u);
    put32(target_image+0x1000u+32u,0x1090u);
    put32(target_image+0x1000u+36u,0x10A0u);
    memcpy(target_image+0x1050u,"other.dll",10u);
    memcpy(target_image+0x1060u,"Forwarded",10u);
    put32(target_image+0x1080u,0x1200u);
    put32(target_image+0x1090u,0x1060u);
    put16(target_image+0x10A0u,0u);

    pros_win_module_registry_init(&registry);
    metadata.section_count = PROS_WIN_PE_MAX_SECTIONS + 1u;
    if (pros_win_module_registry_add(&registry,"invalid.dll",
            0x0000008100000000ULL,image,sizeof(image),&metadata) !=
            PROS_WIN_MODULE_EINVAL || registry.count != 0u)
        return fail("out-of-range PE section count accepted");
    metadata.section_count = 1u;
    malformed_metadata = metadata;
    malformed_metadata.export_rva = 0u;
    if (pros_win_module_registry_add(&registry,"bad-export-directory.dll",
            0x0000008200000000ULL,image,sizeof(image),
            &malformed_metadata) != PROS_WIN_MODULE_EINVAL)
        return fail("mismatched export RVA/size metadata accepted");
    malformed_metadata = metadata;
    malformed_metadata.export_size = 0u;
    if (pros_win_module_registry_add(&registry,"bad-export-size.dll",
            0x0000008200000000ULL,image,sizeof(image),
            &malformed_metadata) != PROS_WIN_MODULE_EINVAL)
        return fail("zero-sized export directory metadata accepted");
    if (pros_win_module_registry_add(&registry,"sample.dll",
            0x0000008100000000ULL,image,sizeof(image),&metadata) != PROS_WIN_MODULE_OK)
        return fail("valid module registration rejected");
    if (registry.count != 1u ||
        pros_win_module_registry_lookup(&registry,"SAMPLE.DLL",&module) !=
            PROS_WIN_MODULE_OK || !module)
        return fail("case-insensitive module lookup failed");

    /* Public operations must reject caller-corrupted registry accounting. */
    registry.count = 0u;
    module = (const struct pros_win_module *)(uintptr_t)1u;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL || module != 0 ||
        pros_win_module_registry_remove(&registry, "sample.dll") !=
            PROS_WIN_MODULE_EINVAL ||
        pros_win_module_registry_add(&registry, "other.dll",
            0x0000008200000000ULL, image, sizeof(image), &metadata) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("registry count corruption was not rejected");
    registry.count = 1u;

    registry.modules[0].active = 2u;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("invalid active flag was not rejected");
    registry.modules[0].active = 1u;

    registry.modules[0].reserved[0] = 1u;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("nonzero active-slot reserved byte was not rejected");
    registry.modules[0].reserved[0] = 0u;

    registry.modules[0].metadata.image_size--;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("mismatched registered PE image size was not rejected");
    registry.modules[0].metadata.image_size++;
    registry.modules[0].metadata.export_size = 0u;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("corrupted export directory metadata was not rejected");
    registry.modules[0].metadata.export_size = metadata.export_size;

    registry.modules[1].name[0] = 'x';
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("dirty inactive registry slot was not rejected");
    registry.modules[1].name[0] = '\0';

    registry.reserved = 1u;
    if (pros_win_module_registry_lookup(&registry, "sample.dll", &module) !=
            PROS_WIN_MODULE_EINVAL)
        return fail("nonzero registry reserved field was not rejected");
    registry.reserved = 0u;
    if (pros_win_module_registry_resolve(&registry,"Sample.DLL",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008100001200ULL)
        return fail("named export did not resolve to bounded user VA");
    if (pros_win_module_registry_resolve(&registry,"sample.dll",0,10u,
            &address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008100001200ULL)
        return fail("ordinal export did not resolve");
    if (pros_win_module_registry_add(&registry,"SAMPLE.dll",
            0x0000008200000000ULL,image,sizeof(image),&metadata) !=
            PROS_WIN_MODULE_ECONFLICT)
        return fail("case-folded duplicate module accepted");
    if (pros_win_module_registry_add(&registry,"other.dll",
            0x0000008100001000ULL,image,sizeof(image),&metadata) !=
            PROS_WIN_MODULE_ECONFLICT)
        return fail("overlapping module image accepted");
    if (pros_win_module_registry_import_resolver(&registry,"sample.dll",
            "TestExport",0u,0u,&address) != 0)
        return fail("PE import resolver adapter failed");

    /* Public export ordinal zero is valid when IMAGE_EXPORT_DIRECTORY.Base=0. */
    put32(target_image+0x1000u+16u,0u);
    if (pros_win_module_registry_add(&registry,"ordinal-zero.dll",
            0x0000008300000000ULL,target_image,sizeof(target_image),
            &target_metadata) != PROS_WIN_MODULE_OK)
        return fail("zero-based ordinal module registration failed");
    if (pros_win_module_registry_resolve_ordinal(&registry,"ordinal-zero.dll",
            0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008300001200ULL)
        return fail("public export ordinal zero did not resolve");
    if (pros_win_module_registry_import_resolver(&registry,"ordinal-zero.dll",
            0,0u,0u,&address) != 0 ||
        address != 0x0000008300001200ULL)
        return fail("PE ordinal-zero import was not resolved");
    if (pros_win_module_registry_remove(&registry,"ordinal-zero.dll") !=
            PROS_WIN_MODULE_OK)
        return fail("zero-based ordinal module removal failed");
    put32(target_image+0x1000u+16u,10u);
    address = 0xDEADBEEFCAFEBABEULL;
    if (pros_win_module_registry_import_resolver(0,"sample.dll",
            "TestExport",0u,0u,&address) == 0 || address != 0u)
        return fail("failed PE import resolver left a stale output address");
    address = 0xDEADBEEFCAFEBABEULL;
    if (pros_win_module_registry_import_resolver(&registry,"sample.dll",
            "TestExport",0u,10u,&address) == 0 || address != 0u)
        return fail("invalid PE import selector left a stale output address");

    if (pros_win_module_registry_add(&registry, "api-ms-win-core-synch-l1-2-0.dll",
            0x0000008200000000ULL, target_image, sizeof(target_image),
            &target_metadata) != PROS_WIN_MODULE_OK)
        return fail("dotted API-set contract registration rejected");

    /* Forwarders resolve by name and by ordinal, but never escape bounds. */
    put32(image+0x1080u,0x10B0u);
    memset(image+0x10B0u,0,64u);
    memcpy(image+0x10B0u,"api-ms-win-core-synch-l1-2-0.dll.Forwarded",
           sizeof("api-ms-win-core-synch-l1-2-0.dll.Forwarded"));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008200001200ULL)
        return fail("dotted API-set forwarder module was split incorrectly");
    if (pros_win_module_registry_remove(&registry,
            "api-ms-win-core-synch-l1-2-0.dll") != PROS_WIN_MODULE_OK)
        return fail("API-set contract module removal failed");
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_ENOTFOUND ||
        address != 0u)
        return fail("unregistered API-set contract did not fail closed");

    /* Restore the ordinary forwarder target for remaining cases. */
    if (pros_win_module_registry_add(&registry, "other.dll",
            0x0000008200000000ULL, target_image, sizeof(target_image),
            &target_metadata) != PROS_WIN_MODULE_OK)
        return fail("ordinary forwarder target module registration rejected");
    put32(image+0x1080u,0x10B0u);
    memcpy(image+0x10B0u,"other.DLL.Forwarded",20u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008200001200ULL)
        return fail("named forwarded export did not resolve");

    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.#10",10u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008200001200ULL)
        return fail("ordinal forwarded export did not resolve");

    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"missing.dll.Forwarded",22u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_ENOTFOUND ||
        address != 0u)
        return fail("missing forwarder target was not rejected");

    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"malformed-forwarder",20u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("malformed forwarder was not rejected");

    /* Reject empty module/symbol components and malformed ordinal syntax. */
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,".Forwarded",sizeof(".Forwarded"));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("empty forwarder module was accepted");
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.",sizeof("other.dll."));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("empty forwarded symbol was accepted");
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.#",sizeof("other.dll.#"));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("empty forwarded ordinal was accepted");
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.#12x",sizeof("other.dll.#12x"));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("non-decimal forwarded ordinal was accepted");

    /* A present target module with a missing export must fail closed. */
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.MissingExport",
           sizeof("other.dll.MissingExport"));
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_ENOTFOUND ||
        address != 0u)
        return fail("missing forwarded symbol did not fail closed");

    /* A module token without .dll receives the documented suffix. */
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.Forwarded",16u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008200001200ULL)
        return fail("extensionless forwarder module was not normalized");

    /* Ordinal text must be decimal and fit in uint32_t. */
    memset(image+0x10B0u,0,32u);
    /* Ordinal zero exists only when the target export Base is zero. */
    put32(target_image+0x1000u+16u,0u);
    memcpy(image+0x10B0u,"other.dll.#0",13u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_OK ||
        address != 0x0000008200001200ULL)
        return fail("zero forwarded ordinal did not resolve");
    put32(target_image+0x1000u+16u,10u);


    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.#4294967296",22u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("overflowing forwarded ordinal was accepted");
    /* Forwarder strings must terminate inside the declared export directory. */
    uint32_t saved_export_size = registry.modules[0].metadata.export_size;
    registry.modules[0].metadata.export_size = 0xC0u;
    memset(image+0x10B0u, 'A', 0x10u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EBOUNDS ||
        address != 0u)
        return fail("unterminated forwarder at export boundary was accepted");
    registry.modules[0].metadata.export_size = saved_export_size;

    /* A two-module forwarding cycle must terminate deterministically. */
    memset(image+0x10B0u,0,32u);
    memcpy(image+0x10B0u,"other.dll.Forwarded",20u);
    put32(target_image+0x1080u,0x10B0u);
    memcpy(target_image+0x10B0u,"sample.dll.TestExport",22u);
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("forwarder cycle was not rejected");
    put32(target_image+0x1080u,0x1200u);

    /*
     * The resolver must stop at its documented forwarding depth even when
     * every individual PE export and target module is otherwise valid.
     */
    pros_win_module_registry_init(&chain_registry);
    for (uint32_t i = 0u; i < 9u; ++i) {
        snprintf(chain_names[i], sizeof(chain_names[i]), "chain%02u.dll", i);
        if (i < 8u) {
            snprintf(chain_forwarders[i], sizeof(chain_forwarders[i]),
                     "chain%02u.dll.TestExport", i + 1u);
            build_forwarder_test_image(chain_images[i], &chain_metadata[i],
                                       chain_names[i], chain_forwarders[i]);
        } else {
            build_forwarder_test_image(chain_images[i], &chain_metadata[i],
                                       chain_names[i], 0);
        }
        if (pros_win_module_registry_add(&chain_registry, chain_names[i],
                0x0000008300000000ULL + (uint64_t)i * 0x3000u,
                chain_images[i], sizeof(chain_images[i]),
                &chain_metadata[i]) != PROS_WIN_MODULE_OK)
            return fail("bounded forwarder-chain module registration failed");
    }
    if (pros_win_module_registry_resolve(&chain_registry, "chain00.dll",
            "TestExport", 0u, &address) != PROS_WIN_MODULE_EUNSUPPORTED ||
        address != 0u)
        return fail("forwarder depth limit was not enforced");

    /* Data exports must not be returned as executable entry points. */
    put32(image+0x1080u,0x1200u);
    registry.modules[0].metadata.sections[0].characteristics = 0x40000040u;
    if (pros_win_module_registry_resolve(&registry,"sample.dll",
            "TestExport",0u,&address) != PROS_WIN_MODULE_EUNSUPPORTED)
        return fail("non-executable export was exposed as a function address");
    registry.modules[0].metadata.sections[0].characteristics = 0x60000020u;

    if (pros_win_module_registry_remove(&registry,"SAMPLE.DLL") !=
            PROS_WIN_MODULE_OK || registry.count != 1u ||
        pros_win_module_registry_remove(&registry,"other.dll") !=
            PROS_WIN_MODULE_OK || registry.count != 0u)
        return fail("module removal failed");
    if (pros_win_module_registry_lookup(&registry,"sample.dll",&module) !=
            PROS_WIN_MODULE_ENOTFOUND)
        return fail("removed module remained visible");
    return 0;
}
