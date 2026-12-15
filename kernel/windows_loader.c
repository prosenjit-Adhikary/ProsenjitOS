#include "windows_loader.h"
#include "memory.h"
#include "paging.h"
#include "address_space.h"

#define WIN_PAGE_SIZE PROSENJIT_PAGE_SIZE
#define WIN_USER_MIN  0x0000008000000000ULL
#define WIN_USER_MAX  0x0000800000000000ULL
#define WIN_IMAGE_WINDOW_BASE 0x0000008100000000ULL
#define WIN_IMAGE_WINDOW_STRIDE 0x0000000010000000ULL
#define WIN_IMAGE_WINDOW_SLOTS 16u
#define WIN_SCN_MEM_EXECUTE 0x20000000u
#define WIN_SCN_MEM_WRITE   0x80000000u

static int win_align_image_size(uint64_t size, uint64_t *aligned)
{
    if (!aligned || size == 0u || size > UINT64_MAX - (WIN_PAGE_SIZE - 1u))
        return -1;
    *aligned = (size + WIN_PAGE_SIZE - 1u) & ~(WIN_PAGE_SIZE - 1u);
    return 0;
}

static int win_page_needed(const struct pros_win_pe_image *pe, uint64_t rva)
{
    /* Own the complete image span, including zero-filled inter-section gaps,
     * so another loader stage cannot claim an address inside this image. */
    return pe && rva < pe->image_size;
}

static int win_page_flags(const struct pros_win_pe_image *pe, uint64_t rva,
                          uint64_t *flags_out)
{
    uint64_t flags = PROSENJIT_PAGE_NX;
    for (uint16_t i = 0u; i < pe->section_count; ++i) {
        const struct pros_win_pe_section *s = &pe->sections[i];
        uint64_t extent = s->virtual_size > s->raw_size
                              ? s->virtual_size : s->raw_size;
        uint64_t end = (uint64_t)s->virtual_address + extent;
        if (rva >= end || s->virtual_address >= rva + WIN_PAGE_SIZE)
            continue;
        if (s->characteristics & WIN_SCN_MEM_WRITE)
            flags = PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX;
        else if (s->characteristics & WIN_SCN_MEM_EXECUTE)
            flags = 0u;
    }
    *flags_out = flags;
    return 0;
}

static int win_candidate_free(struct pros_process *process,
                              const struct pros_win_pe_image *pe,
                              uint64_t base, uint64_t aligned_size)
{
    if (base < WIN_USER_MIN || base >= WIN_USER_MAX ||
        (base & (WIN_PAGE_SIZE - 1u)) != 0u ||
        (base % pe->section_alignment) != 0u ||
        base > WIN_USER_MAX - aligned_size)
        return 0;
    for (uint64_t rva = 0u; rva < aligned_size; rva += WIN_PAGE_SIZE) {
        uint64_t physical = 0u, flags = 0u;
        if (!win_page_needed(pe, rva))
            continue;
        if (address_space_translate_user(&process->address_space,
                                         base + rva, &physical, &flags) == 0)
            return 0;
    }
    return 1;
}

static int win_choose_base(struct pros_process *process,
                           const struct pros_win_pe_image *pe,
                           uint64_t aligned_size, uint64_t *base_out)
{
    uint64_t preferred = pe->preferred_image_base;
    if (win_candidate_free(process, pe, preferred, aligned_size)) {
        *base_out = preferred;
        return 0;
    }
    if (pe->relocation_rva == 0u || pe->relocation_size == 0u)
        return -1;

    uint32_t first = (uint32_t)(process->pid % WIN_IMAGE_WINDOW_SLOTS);
    for (uint32_t n = 0u; n < WIN_IMAGE_WINDOW_SLOTS; ++n) {
        uint32_t slot = (first + n) % WIN_IMAGE_WINDOW_SLOTS;
        uint64_t candidate = WIN_IMAGE_WINDOW_BASE +
                             (uint64_t)slot * WIN_IMAGE_WINDOW_STRIDE;
        if (win_candidate_free(process, pe, candidate, aligned_size)) {
            *base_out = candidate;
            return 0;
        }
    }
    return -1;
}

static int win_unmap_partial(struct pros_process *process,
                             const struct pros_win_pe_image *pe,
                             uint64_t base, uint64_t mapped_until)
{
    int failed = 0;
    for (uint64_t rva = 0u; rva < mapped_until; rva += WIN_PAGE_SIZE) {
        uint64_t physical = 0u;
        if (!win_page_needed(pe, rva))
            continue;
        if (address_space_unmap_user_page(&process->address_space,
                                          base + rva, &physical) != 0) {
            failed = 1;
            continue;
        }
        physical_page_free(physical);
    }
    return failed ? -1 : 0;
}

int pros_windows_pe_load_image(struct pros_process *process,
                               const uint8_t *file, uint64_t file_size,
                               struct pros_win_load_result *result)
{
    struct pros_win_pe_image pe;
    uint64_t aligned_size = 0u, load_base = 0u, mapped = 0u;
    uint64_t rollback_limit = 0u, staging_physical = 0u;
    uint8_t *staging;
    int rc;

    if (!process || !file || !result ||
        process->state != PROS_PROCESS_NEW ||
        !process->address_space.root ||
        process->windows_image_backing_physical != 0u ||
        process->windows_image_backing_pages != 0u)
        return PROS_WIN_LOADER_EINVAL;
    result->image_base = 0u;
    result->entry = 0u;
    result->image_size = 0u;
    result->mapped_pages = 0u;

    rc = pros_win_pe_parse(file, file_size, &pe);
    if (rc != PROS_WIN_PE_OK)
        return rc == PROS_WIN_PE_ENOTSUP ? PROS_WIN_LOADER_EUNSUPPORTED
                                         : PROS_WIN_LOADER_EFORMAT;

    /* Imports, TLS callbacks, unwind tables and other unimplemented runtime
     * directories must not reach the first user instruction. */
    if (pe.unsupported_directory_mask != 0u)
        return PROS_WIN_LOADER_EUNSUPPORTED;

    /* The PE image size and section starts are page-granular. Headers may be
     * smaller than a page; their containing page remains read-only and NX. */
    if ((pe.image_size & (WIN_PAGE_SIZE - 1u)) != 0u)
        return PROS_WIN_LOADER_EUNSUPPORTED;
    for (uint16_t i = 0u; i < pe.section_count; ++i)
        if ((pe.sections[i].virtual_address & (WIN_PAGE_SIZE - 1u)) != 0u)
            return PROS_WIN_LOADER_EUNSUPPORTED;

    if (win_align_image_size(pe.image_size, &aligned_size) != 0 ||
        win_choose_base(process, &pe, aligned_size, &load_base) != 0)
        return PROS_WIN_LOADER_ECONFLICT;

    staging_physical = physical_page_alloc_contiguous(
        aligned_size / WIN_PAGE_SIZE, 1u);
    if (!staging_physical)
        return PROS_WIN_LOADER_ENOMEM;
    staging = (uint8_t *)(uintptr_t)staging_physical;
    for (uint64_t i = 0u; i < aligned_size; ++i)
        staging[i] = 0u;

    rc = pros_win_pe_build_image(file, file_size, staging, aligned_size,
                                 load_base);
    if (rc != PROS_WIN_PE_OK ||
        (pe.export_rva != 0u &&
         pros_win_pe_export_validate(staging, pe.image_size, &pe) !=
             PROS_WIN_PE_OK)) {
        (void)physical_page_free_contiguous(staging_physical,
                                             aligned_size / WIN_PAGE_SIZE);
        return PROS_WIN_LOADER_EFORMAT;
    }

    for (uint64_t rva = 0u; rva < aligned_size; rva += WIN_PAGE_SIZE) {
        uint64_t physical, flags;
        rollback_limit = rva;
        if (!win_page_needed(&pe, rva))
            continue;
        if (win_page_flags(&pe, rva, &flags) != 0) {
            rc = PROS_WIN_LOADER_EFORMAT;
            goto rollback;
        }
        physical = physical_page_alloc_user();
        if (!physical) {
            rc = PROS_WIN_LOADER_ENOMEM;
            goto rollback;
        }
        for (uint64_t n = 0u; n < WIN_PAGE_SIZE; ++n)
            ((uint8_t *)(uintptr_t)physical)[n] = staging[rva + n];

        if (address_space_map_user_page_owned_fresh(&process->address_space,
                                              load_base + rva, physical,
                                              flags) != 0) {
            physical_page_free(physical);
            rc = PROS_WIN_LOADER_EMAP;
            goto rollback;
        }
        ++mapped;
    }

    /* Transfer the staged image to process ownership. It remains a stable
     * kernel-side PE shadow for later export and forwarder resolution. */
    process->windows_image_backing_physical = staging_physical;
    process->windows_image_backing_pages = aligned_size / WIN_PAGE_SIZE;
    process->windows_image_metadata = pe;
    staging_physical = 0u;
    result->image_base = load_base;
    result->entry = load_base + pe.entry_rva;
    result->image_size = pe.image_size;
    result->mapped_pages = mapped;
    process->user_entry = result->entry;
    return PROS_WIN_LOADER_OK;

rollback:
    if (win_unmap_partial(process, &pe, load_base, rollback_limit) != 0)
        rc = PROS_WIN_LOADER_EMAP;
    if (staging_physical != 0u)
        (void)physical_page_free_contiguous(staging_physical,
                                             aligned_size / WIN_PAGE_SIZE);
    return rc;
}
