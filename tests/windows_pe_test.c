#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "abi/windows_pe.h"

static uint64_t get64(const uint8_t *p)
{
    uint64_t value = 0u;
    for (uint32_t i = 0u; i < 8u; ++i)
        value |= (uint64_t)p[i] << (i * 8u);
    return value;
}

static int fail(const char *message)
{
    fprintf(stderr, "windows_pe_test: %s\n", message);
    return 1;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4u, (uint32_t)(value >> 32));
}

static void make_pe(uint8_t *file, size_t size)
{
    const uint32_t pe = 0x80u;
    const uint32_t opt = pe + 24u;
    const uint32_t sec = opt + 240u;
    memset(file, 0, size);
    file[0] = 'M'; file[1] = 'Z';
    put32(file + 0x3Cu, pe);
    file[pe] = 'P'; file[pe + 1u] = 'E';
    put16(file + pe + 4u, PROS_WIN_PE_MACHINE_AMD64);
    put16(file + pe + 6u, 1u);
    put16(file + pe + 20u, 240u);
    put16(file + opt, PROS_WIN_PE_OPTIONAL_MAGIC_PE32_PLUS);
    put32(file + opt + 16u, 0x1000u);
    put64(file + opt + 24u, 0x0000000140000000ULL);
    put32(file + opt + 32u, 0x1000u);
    put32(file + opt + 36u, 0x200u);
    put32(file + opt + 56u, 0x2000u);
    put32(file + opt + 60u, 0x400u);
    put16(file + opt + 68u, 3u);
    put32(file + opt + 108u, 16u);
    memcpy(file + sec, ".text", 5u);
    put32(file + sec + 8u, 0x100u);
    put32(file + sec + 12u, 0x1000u);
    put32(file + sec + 16u, 0x200u);
    put32(file + sec + 20u, 0x400u);
    put32(file + sec + 36u, 0x60000020u);
}


static int test_import_resolver(void *context, const char *module_name,
                                const char *symbol_name, uint16_t hint,
                                uint16_t ordinal, uint64_t *address_out)
{
    uint32_t *calls = (uint32_t *)context;
    if (!module_name || !address_out ||
        strcmp(module_name, "KERNEL32.dll") != 0)
        return -1;
    ++*calls;
    if (symbol_name && strcmp(symbol_name, "GetTickCount") == 0 &&
        hint == 0u) {
        *address_out = 0x0000008000001000ULL;
        return 0;
    }
    if (!symbol_name && ordinal == 7u) {
        *address_out = 0x0000008000002000ULL;
        return 0;
    }
    if (!symbol_name && ordinal == 0u) {
        *address_out = 0x0000008000003000ULL;
        return 0;
    }
    return -1;
}

static int test_import_kernel_address_resolver(
    void *context, const char *module_name, const char *symbol_name,
    uint16_t hint, uint16_t ordinal, uint64_t *address_out)
{
    (void)context; (void)module_name; (void)symbol_name;
    (void)hint; (void)ordinal;
    *address_out = 0xFFFF800000001000ULL;
    return 0;
}

int main(void)
{
    uint8_t file[0x800];
    struct pros_win_pe_image image;
    make_pe(file, sizeof(file));
    if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK)
        return fail("valid AMD64 PE32+ image rejected");
    if (image.preferred_image_base != 0x0000000140000000ULL ||
        image.entry_rva != 0x1000u || image.image_size != 0x2000u ||
        image.section_count != 1u || image.sections[0].raw_offset != 0x400u ||
        image.subsystem != 3u)
        return fail("parsed PE metadata mismatch");

    /* Stage headers/sections into a zero-filled image and apply DIR64 while
     * rebasing away from the preferred base. */
    {
        uint8_t mapped[0x2000];
        const uint32_t opt = 0x80u + 24u;
        const uint32_t sec = opt + 240u;
        put32(file + sec + 8u, 0x300u); /* BSS extends beyond raw bytes. */
        put32(file + opt + 112u + 5u * 8u, 0x1100u);
        put32(file + opt + 112u + 5u * 8u + 4u, 12u);
        put32(file + 0x500u, 0x1000u);
        put32(file + 0x504u, 12u);
        put16(file + 0x508u, (uint16_t)((10u << 12) | 0x080u));
        put16(file + 0x50Au, 0u);
        put64(file + 0x480u, 0x0000000140004321ULL);
        if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK)
            return fail("PE with bounded relocation directory rejected");
        if (pros_win_pe_build_image(file, sizeof(file), mapped, sizeof(mapped),
                                    0x0000000140100000ULL) != PROS_WIN_PE_OK)
            return fail("PE image staging/relocation failed");
        if (mapped[0] != 'M' || mapped[1] != 'Z' ||
            get64(mapped + 0x1080u) != 0x0000000140104321ULL ||
            mapped[0x1200u] != 0u || mapped[0x12FFu] != 0u)
            return fail("PE headers, relocation, or zero-fill incorrect");
        memset(mapped, 0xA5, sizeof(mapped));
        if (pros_win_pe_build_image(file, sizeof(file), mapped, sizeof(mapped), 0u) != PROS_WIN_PE_EINVAL ||
            mapped[0] != 0xA5u)
            return fail("invalid load base modified staging destination");
    }
    make_pe(file, sizeof(file));
    if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK)
        return fail("base fixture restore failed");

    /* The parser records imports as unsupported runtime metadata; the
     * kernel loader must reject them until import/DLL resolution exists. */
    put32(file + 0x80u + 24u + 112u + 8u, 0x1000u);
    put32(file + 0x80u + 24u + 112u + 12u, 20u);
    if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK ||
        image.unsupported_directory_mask != (1u << 1))
        return fail("unsupported import directory was not marked");
    {
        uint8_t mapped[0x2000];
        const uint32_t opt = 0x80u + 24u;
        const uint32_t import_rva = 0x1100u;
        memset(mapped, 0, sizeof(mapped));
        put32(file + opt + 112u + 8u, import_rva);
        put32(file + opt + 112u + 12u, 40u);
        if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK)
            return fail("PE import metadata parse failed");
        put32(mapped + import_rva, 0x1300u);       /* OriginalFirstThunk */
        put32(mapped + import_rva + 12u, 0x1200u); /* DLL name */
        put32(mapped + import_rva + 16u, 0x1320u); /* FirstThunk */
        memcpy(mapped + 0x1200u, "KERNEL32.dll", 13u);
        put64(mapped + 0x1300u, 0x1400u);
        put64(mapped + 0x1308u, 0x8000000000000007ULL); /* ordinal import */
        put64(mapped + 0x1310u, 0u);
        put16(mapped + 0x1400u, 0u); /* Hint */
        memcpy(mapped + 0x1402u, "GetTickCount", 13u);
        if (pros_win_pe_import_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_OK)
            return fail("valid bounded PE import descriptors/thunks rejected");
        {
            uint32_t resolver_calls = 0u;
            if (pros_win_pe_import_bind(mapped, sizeof(mapped), &image,
                    test_import_resolver, &resolver_calls) != PROS_WIN_PE_OK ||
                resolver_calls != 2u ||
                get64(mapped + 0x1320u) != 0x0000008000001000ULL ||
                get64(mapped + 0x1328u) != 0x0000008000002000ULL)
                return fail("PE import resolver did not bind name and ordinal IAT entries");
            if (pros_win_pe_import_bind(mapped, sizeof(mapped), &image,
                    test_import_kernel_address_resolver, 0) !=
                    PROS_WIN_PE_ENOTFOUND ||
                get64(mapped + 0x1320u) != 0x0000008000001000ULL)
                return fail("PE import resolver accepted a kernel-space VA");
            /* IMAGE_ORDINAL_FLAG64 with a zero low word is a valid ordinal. */
            put64(mapped + 0x1308u, 0x8000000000000000ULL);
            if (pros_win_pe_import_bind(mapped, sizeof(mapped), &image,
                    test_import_resolver, &resolver_calls) != PROS_WIN_PE_OK ||
                resolver_calls != 4u ||
                get64(mapped + 0x1328u) != 0x0000008000003000ULL)
                return fail("PE import binder rejected ordinal zero");
            put64(mapped + 0x1308u, 0x8000000000000007ULL);
        }
        put64(mapped + 0x1308u, 0x8000000000010007ULL);
        if (pros_win_pe_import_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_EFORMAT)
            return fail("malformed ordinal import thunk accepted");
        put64(mapped + 0x1308u, 0x8000000000000007ULL);
        put64(mapped + 0x1308u, 0x1400u);
        memset(mapped + 0x1402u, 'X', sizeof(mapped) - 0x1402u);
        if (pros_win_pe_import_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_EBOUNDS)
            return fail("unterminated import-by-name string accepted");
        memset(mapped, 0, sizeof(mapped));
        put32(mapped + import_rva, 0x1300u);
        put32(mapped + import_rva + 12u, 0x1200u);
        put32(mapped + import_rva + 16u, 0x1320u);
        memcpy(mapped + 0x1200u, "KERNEL32.dll", 13u);
        put64(mapped + 0x1300u, 0u);
        if (pros_win_pe_import_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_OK)
            return fail("empty import thunk list rejected");
        {
            struct pros_win_pe_import_modules modules;
            if (pros_win_pe_import_collect_modules(mapped, sizeof(mapped),
                    &image, &modules) != PROS_WIN_PE_OK ||
                modules.count != 1u ||
                strcmp(modules.names[0], "KERNEL32.dll") != 0)
                return fail("PE import dependency collection failed");
            /* Expand the directory to hold two descriptors plus the
             * required all-zero terminator descriptor. */
            image.import_size = 60u;
            /* Two descriptors naming the same DLL with different ASCII case
             * produce one dependency, not duplicate module ownership. */
            memcpy(mapped + 0x1220u, "kernel32.DLL", 13u);
            put32(mapped + import_rva + 20u + 12u, 0x1220u);
            put32(mapped + import_rva + 20u + 16u, 0x1320u);
            if (pros_win_pe_import_collect_modules(mapped, sizeof(mapped),
                    &image, &modules) != PROS_WIN_PE_OK ||
                modules.count != 1u)
                return fail("duplicate PE DLL dependency was not collapsed");
            memcpy(mapped + 0x1220u, "../kernel32.dll", 16u);
            if (pros_win_pe_import_collect_modules(mapped, sizeof(mapped),
                    &image, &modules) != PROS_WIN_PE_EFORMAT ||
                modules.count != 0u)
                return fail("PE DLL dependency path traversal accepted");

            /* The process registry reserves one entry for the EXE, leaving
             * exactly 31 DLL slots. Exercise both the accepted boundary and
             * the first rejected dependency without relying on host files. */
            memset(mapped, 0, sizeof(mapped));
            for (uint32_t i = 0u; i < 32u; ++i) {
                uint8_t *descriptor = mapped + import_rva + i * 20u;
                uint32_t name_rva = 0x1400u + i * 16u;
                put32(descriptor, 0x1800u);
                put32(descriptor + 12u, name_rva);
                put32(descriptor + 16u, 0x1820u);
                mapped[name_rva] = 'm';
                mapped[name_rva + 1u] = (uint8_t)('0' + (i / 10u));
                mapped[name_rva + 2u] = (uint8_t)('0' + (i % 10u));
                memcpy(mapped + name_rva + 3u, ".dll", 5u);
            }
            /* A zero thunk terminates each descriptor's import list. */
            put64(mapped + 0x1800u, 0u);
            /* First, leave descriptor 31 as the required all-zero terminator. */
            memset(mapped + import_rva + 31u * 20u, 0, 20u);
            image.import_size = 32u * 20u;
            if (pros_win_pe_import_collect_modules(mapped, sizeof(mapped),
                    &image, &modules) != PROS_WIN_PE_OK ||
                modules.count != 31u)
                return fail("31-DLL process module capacity was not accepted");
            /* Restore descriptor 31 and append a second terminator. */
            put32(mapped + import_rva + 31u * 20u, 0x1800u);
            put32(mapped + import_rva + 31u * 20u + 12u,
                  0x1400u + 31u * 16u);
            put32(mapped + import_rva + 31u * 20u + 16u, 0x1820u);
            image.import_size = 33u * 20u;
            if (pros_win_pe_import_collect_modules(mapped, sizeof(mapped),
                    &image, &modules) != PROS_WIN_PE_ENOTSUP ||
                modules.count != 0u)
                return fail("32nd DLL exceeded process module capacity");
        }
        /* Restore the original two-descriptor extent for the malformed
         * missing-terminator regression immediately below. */
        image.import_size = 40u;
        memset(mapped + import_rva + 20u, 0, 20u);
        put32(mapped + import_rva + 20u + 12u, 0x1200u);
        put32(mapped + import_rva + 20u + 16u, 0x1320u);
        if (pros_win_pe_import_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_EFORMAT)
            return fail("unterminated import descriptor array accepted");
    }
    make_pe(file, sizeof(file));

    /* Export directory lookup validates all table ranges, ordinals and
     * forwarder strings before returning an RVA to a future module resolver. */
    {
        uint8_t mapped[0x2000];
        struct pros_win_pe_export_result export_result;
        const uint32_t opt = 0x80u + 24u;
        memset(mapped, 0, sizeof(mapped));
        put32(file + opt + 112u, 0x1000u);
        put32(file + opt + 116u, 0x100u);
        if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK ||
            image.export_rva != 0x1000u || image.export_size != 0x100u ||
            image.unsupported_directory_mask != 0u)
            return fail("bounded export directory was not accepted");
        put32(mapped + 0x1000u + 12u, 0x1050u);
        put32(mapped + 0x1000u + 16u, 1u);
        put32(mapped + 0x1000u + 20u, 2u);
        put32(mapped + 0x1000u + 24u, 2u);
        put32(mapped + 0x1000u + 28u, 0x1080u);
        put32(mapped + 0x1000u + 32u, 0x1090u);
        put32(mapped + 0x1000u + 36u, 0x10A0u);
        memcpy(mapped + 0x1050u, "sample.dll", 11u);
        memcpy(mapped + 0x1060u, "TestExport", 11u);
        memcpy(mapped + 0x1070u, "TestAlias", 10u);
        put32(mapped + 0x1080u, 0x1200u);
        put32(mapped + 0x1084u, 0x10B0u);
        put32(mapped + 0x1090u, 0x1060u);
        put32(mapped + 0x1094u, 0x1070u);
        put16(mapped + 0x10A0u, 0u);
        put16(mapped + 0x10A2u, 0u);
        memcpy(mapped + 0x10B0u, "KERNELBASE.Sleep", 17u);
        if (pros_win_pe_export_validate(mapped, sizeof(mapped), &image) !=
            PROS_WIN_PE_OK)
            return fail("valid PE export directory failed structural validation");
        if (pros_win_pe_export_lookup_name(mapped, sizeof(mapped), &image,
                "TestExport", &export_result) != PROS_WIN_PE_OK ||
            export_result.function_rva != 0x1200u ||
            export_result.ordinal != 1u || export_result.is_forwarder)
            return fail("PE export lookup by name returned wrong target");
        if (pros_win_pe_export_lookup_name(mapped, sizeof(mapped), &image,
                "testexport", &export_result) != PROS_WIN_PE_ENOTFOUND)
            return fail("PE export name lookup was not case-sensitive");
        if (pros_win_pe_export_lookup_name(mapped, sizeof(mapped), &image,
                "TestAlias", &export_result) != PROS_WIN_PE_OK ||
            export_result.function_rva != 0x1200u ||
            export_result.ordinal != 1u)
            return fail("multiple PE export names did not alias one ordinal");
        if (pros_win_pe_export_lookup_ordinal(mapped, sizeof(mapped), &image,
                2u, &export_result) != PROS_WIN_PE_OK ||
            export_result.function_rva != 0x10B0u ||
            export_result.ordinal != 2u || !export_result.is_forwarder ||
            export_result.forwarder_rva != 0x10B0u)
            return fail("PE forwarder export was not identified");
        if (pros_win_pe_export_lookup_ordinal(mapped, sizeof(mapped), &image,
                0u, &export_result) != PROS_WIN_PE_ENOTFOUND)
            return fail("PE export lookup accepted ordinal below Base");
        put16(mapped + 0x10A0u, 2u);
        if (pros_win_pe_export_validate(mapped, sizeof(mapped), &image) !=
                PROS_WIN_PE_EBOUNDS ||
            pros_win_pe_export_lookup_name(mapped, sizeof(mapped), &image,
                "TestExport", &export_result) != PROS_WIN_PE_EBOUNDS)
            return fail("PE export accepted an out-of-range ordinal index");
        put16(mapped + 0x10A0u, 0u);
        memset(mapped + 0x10B0u, 'X', 0x50u);
        if (pros_win_pe_export_lookup_ordinal(mapped, sizeof(mapped), &image,
                2u, &export_result) != PROS_WIN_PE_EBOUNDS)
            return fail("PE export accepted an unterminated forwarder string");
        make_pe(file, sizeof(file));
        if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_OK)
            return fail("PE fixture restore after export tests failed");
    }

    if (pros_win_pe_parse(file, 0x80u, &image) == PROS_WIN_PE_OK)
        return fail("truncated DOS/PE header accepted");

    put32(file + 0x3Cu, 0xFFFFFFF0u);
    if (pros_win_pe_parse(file, sizeof(file), &image) == PROS_WIN_PE_OK)
        return fail("overflowing e_lfanew accepted");
    make_pe(file, sizeof(file));

    put16(file + 0x80u + 4u, 0x014Cu);
    if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_ENOTSUP)
        return fail("non-AMD64 machine accepted");
    make_pe(file, sizeof(file));

    put16(file + 0x80u + 24u, 0x010Bu);
    if (pros_win_pe_parse(file, sizeof(file), &image) != PROS_WIN_PE_ENOTSUP)
        return fail("PE32 image accepted by x64 parser");
    make_pe(file, sizeof(file));

    put32(file + 0x80u + 24u + 240u + 36u, 0xE0000020u);
    if (pros_win_pe_parse(file, sizeof(file), &image) !=
        PROS_WIN_PE_ECONFLICT)
        return fail("writable executable section accepted");
    make_pe(file, sizeof(file));

    put32(file + 0x80u + 24u + 56u, 0x1800u);
    if (pros_win_pe_parse(file, sizeof(file), &image) == PROS_WIN_PE_OK)
        return fail("misaligned SizeOfImage accepted");
    make_pe(file, sizeof(file));

    put32(file + 0x80u + 24u + 16u, 0x1800u);
    if (pros_win_pe_parse(file, sizeof(file), &image) == PROS_WIN_PE_OK)
        return fail("entry point outside executable section accepted");
    make_pe(file, sizeof(file));

    put32(file + 0x80u + 24u + 112u + 8u, 0x1FF0u);
    put32(file + 0x80u + 24u + 112u + 12u, 0x40u);
    if (pros_win_pe_parse(file, sizeof(file), &image) == PROS_WIN_PE_OK)
        return fail("import directory outside SizeOfImage accepted");
    make_pe(file, sizeof(file));

    put16(file + 0x80u + 6u, 2u);
    const uint32_t second = 0x80u + 24u + 240u + 40u;
    memcpy(file + second, ".data", 5u);
    put32(file + second + 8u, 0x100u);
    put32(file + second + 12u, 0x2000u);
    put32(file + second + 16u, 0x200u);
    put32(file + second + 20u, 0x400u);
    put32(file + second + 36u, 0xC0000040u);
    put32(file + 0x80u + 24u + 56u, 0x3000u);
    if (pros_win_pe_parse(file, sizeof(file), &image) !=
        PROS_WIN_PE_ECONFLICT)
        return fail("overlapping section raw ranges accepted");
    put32(file + second + 12u, 0x1000u);
    put32(file + second + 20u, 0x600u);
    put32(file + 0x80u + 24u + 56u, 0x2000u);
    if (pros_win_pe_parse(file, sizeof(file), &image) !=
        PROS_WIN_PE_ECONFLICT)
        return fail("overlapping section virtual pages accepted");

    puts("Windows x64 PE32+ parser tests passed.");
    return 0;
}
