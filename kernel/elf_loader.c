#include "elf_loader.h"
#include "address_space.h"
#include "init_manifest.h"
#include "thread.h"
#include "memory.h"
#include "heap.h"
#include "paging.h"
#include <string.h>

#define ELFCLASS64 2u
#define ELFDATA2LSB 1u
#define EV_CURRENT 1u
#define ELFOSABI_SYSV 0u
#define EM_X86_64 62u
#define ET_EXEC 2u
#define PT_LOAD 1u
#define PT_DYNAMIC 2u
#define PT_INTERP 3u
#define PT_TLS 7u
#define PF_X 1u
#define PF_W 2u
#define PF_R 4u
#define ELF_PAGE 4096ULL
#define ELF_USER_MAX 0x0000800000000000ULL
#define ELF_TEST_CODE_VA PROSENJIT_USER_CODE_VA
#define ELF_MAX_PHNUM 128u
#define ELF_MAX_IMAGE 0x02000000ULL
#define ELF_MAX_ALIGN 0x10000000ULL
#define ELF_MAX_SEGMENT_MEMORY (16ULL * 1024ULL * 1024ULL)
#define ELF_MAX_MAPPED_PAGES 4096ULL
#define ELF_MAX_VIRTUAL_SPAN (64ULL * 1024ULL * 1024ULL)
#define ELF_MAX_ARG_ENV_BYTES 2048ULL
#define ELF_MAX_ARG_STRING_BYTES 1024ULL

struct elf64_ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} __attribute__((packed));

static int range_ok(uint64_t start, uint64_t length, uint64_t limit,
                    uint64_t *end_out)
{
    if (length > limit || start > limit - length)
        return 0;
    if (end_out) *end_out = start + length;
    return 1;
}

static int canonical_user(uint64_t va)
{
    return va < ELF_USER_MAX;
}

static int phdr_table_ok(const struct elf64_ehdr *eh, uint64_t size)
{
    uint64_t bytes;
    if (eh->phnum == 0 || eh->phnum > ELF_MAX_PHNUM ||
        eh->phentsize != sizeof(struct elf64_phdr))
        return 0;
    bytes = (uint64_t)eh->phnum * sizeof(struct elf64_phdr);
    return eh->phoff <= size && bytes <= size - eh->phoff;
}

static int validate_load_segments(const uint8_t *image, uint64_t size,
                                  uint64_t *entry_out,
                                  uint64_t *image_start,
                                  uint64_t *image_end)
{
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)image;
    uint64_t start = UINT64_MAX, end = 0;
    int entry_exec = 0;
    uint32_t loads = 0;
    uint64_t total_pages = 0u;

    if (!phdr_table_ok(eh, size))
        return PROS_ELF_EBOUNDS;

    for (uint16_t i = 0; i < eh->phnum; ++i) {
        const struct elf64_phdr *ph =
            (const struct elf64_phdr *)(image + eh->phoff +
                                        (uint64_t)i * sizeof(*ph));
        uint64_t seg_end, page_start, page_end;

        if (ph->type == PT_DYNAMIC || ph->type == PT_INTERP ||
            ph->type == PT_TLS)
            return PROS_ELF_ENOTSUP;
        if (ph->type != PT_LOAD)
            continue;
        ++loads;

        if (ph->filesz > ph->memsz ||
            ph->offset > size || ph->filesz > size - ph->offset)
            return PROS_ELF_EBOUNDS;
        if (ph->memsz == 0)
            return PROS_ELF_EFORMAT;
        if (ph->memsz > ELF_MAX_SEGMENT_MEMORY)
            return PROS_ELF_EBOUNDS;
        if (ph->vaddr < PROSENJIT_USER_CODE_VA ||
            ph->vaddr > ELF_USER_MAX ||
            !range_ok(ph->vaddr, ph->memsz, ELF_USER_MAX, &seg_end) ||
            ph->vaddr + ph->memsz == 0)
            return PROS_ELF_EBOUNDS;
        if ((ph->flags & ~(PF_R | PF_W | PF_X)) != 0 ||
            (ph->flags & (PF_W | PF_X)) == (PF_W | PF_X))
            return PROS_ELF_EPERM;
        if (ph->align != 0 && (ph->align & (ph->align - 1)) != 0)
            return PROS_ELF_EFORMAT;
        if (ph->align > ELF_MAX_ALIGN)
            return PROS_ELF_EFORMAT;
        /* ELF requires every PT_LOAD p_vaddr/p_offset pair to be
         * congruent modulo the page size, even when p_align is 0 or 1.
         * A stronger p_align constraint is checked separately below. */
        if ((ph->vaddr & (ELF_PAGE - 1ULL)) !=
            (ph->offset & (ELF_PAGE - 1ULL)))
            return PROS_ELF_EFORMAT;
        if (ph->align > 1 &&
            ((ph->vaddr & (ph->align - 1)) !=
             (ph->offset & (ph->align - 1))))
            return PROS_ELF_EFORMAT;
        /* Keep both the one-page initial stack and its unmapped guard page
         * outside every PT_LOAD segment. */
        if (ph->vaddr < PROSENJIT_USER_STACK_TOP &&
            seg_end > PROSENJIT_USER_STACK_GUARD_VA)
            return PROS_ELF_ECONFLICT;

        page_start = ph->vaddr & ~(ELF_PAGE - 1);
        if (seg_end > UINT64_MAX - (ELF_PAGE - 1))
            return PROS_ELF_EOVERFLOW;
        page_end = (seg_end + ELF_PAGE - 1) & ~(ELF_PAGE - 1);
        if (page_end > ELF_USER_MAX)
            return PROS_ELF_EBOUNDS;
        /* Loadable virtual ranges must not overlap. Overlap would make
         * page permissions ambiguous and could cause one segment to overwrite
         * another during loading. */
        for (uint16_t j = 0; j < i; ++j) {
            const struct elf64_phdr *prev =
                (const struct elf64_phdr *)(image + eh->phoff +
                                            (uint64_t)j * sizeof(*prev));
            uint64_t prev_end;
            if (prev->type != PT_LOAD)
                continue;
            if (!range_ok(prev->vaddr, prev->memsz, ELF_USER_MAX, &prev_end))
                return PROS_ELF_EBOUNDS;
            if (ph->vaddr < prev_end && prev->vaddr < seg_end)
                return PROS_ELF_ECONFLICT;
            uint64_t prev_page_start = prev->vaddr & ~(ELF_PAGE - 1ULL);
            if (prev_end > UINT64_MAX - (ELF_PAGE - 1ULL))
                return PROS_ELF_EOVERFLOW;
            uint64_t prev_page_end =
                (prev_end + ELF_PAGE - 1ULL) & ~(ELF_PAGE - 1ULL);
            if (page_start < prev_page_end && prev_page_start < page_end)
                return PROS_ELF_ECONFLICT;
        }

        uint64_t segment_pages = (page_end - page_start) / ELF_PAGE;
        if (segment_pages == 0u ||
            segment_pages > (ELF_MAX_MAPPED_PAGES - 1u) - total_pages)
            return PROS_ELF_EBOUNDS;
        total_pages += segment_pages;

        if (eh->entry >= ph->vaddr && eh->entry < seg_end &&
            (ph->flags & PF_X))
            entry_exec = 1;
        if (page_start < start) start = page_start;
        if (page_end > end) end = page_end;
    }

    if (loads == 0 || !entry_exec)
        return PROS_ELF_EFORMAT;
    if (end <= start || end - start > ELF_MAX_VIRTUAL_SPAN ||
        total_pages > ELF_MAX_MAPPED_PAGES)
        return PROS_ELF_EBOUNDS;
    if (!canonical_user(eh->entry) || eh->entry < PROSENJIT_USER_CODE_VA)
        return PROS_ELF_EBOUNDS;
    if (entry_out) *entry_out = eh->entry;
    if (image_start) *image_start = start;
    if (image_end) *image_end = end;
    return PROS_ELF_OK;
}

static int segment_page_flags(const struct elf64_phdr *ph, uint64_t va)
{
    uint64_t end;
    if (!range_ok(ph->vaddr, ph->memsz, ELF_USER_MAX, &end))
        return -1;
    if (va < (ph->vaddr & ~(ELF_PAGE - 1)) ||
        va >= ((end + ELF_PAGE - 1) & ~(ELF_PAGE - 1)))
        return -1;
    return (ph->flags & PF_W ? PROSENJIT_PAGE_WRITABLE : 0) |
           ((ph->flags & PF_X) ? 0 : PROSENJIT_PAGE_NX);
}

int pros_elf_validate(const uint8_t *image, uint64_t size)
{
    const struct elf64_ehdr *eh;
    if (!image || size < sizeof(struct elf64_ehdr) || size > ELF_MAX_IMAGE)
        return PROS_ELF_EBOUNDS;
    eh = (const struct elf64_ehdr *)image;
    if (eh->ident[0] != 0x7F || eh->ident[1] != 'E' ||
        eh->ident[2] != 'L' || eh->ident[3] != 'F' ||
        eh->ident[4] != ELFCLASS64 || eh->ident[5] != ELFDATA2LSB ||
        eh->ident[6] != EV_CURRENT ||
        (eh->ident[7] != ELFOSABI_SYSV && eh->ident[7] != 3) ||
        eh->type != ET_EXEC ||
        eh->machine != EM_X86_64 || eh->version != EV_CURRENT ||
        eh->ehsize != sizeof(struct elf64_ehdr))
        return PROS_ELF_EFORMAT;
    return validate_load_segments(image, size, 0, 0, 0);
}

static int pros_elf_load_unchecked(struct pros_process *process,
                                   const uint8_t *image, uint64_t size,
                                   struct pros_elf_load_result *result);
static int build_initial_stack(struct pros_process *process,
                               const char *const *argv, uint32_t argc,
                               const char *const *envp, uint32_t envc);

static int page_mapped(const struct pros_address_space *space, uint64_t va)
{
    return address_space_validate_user_range(space, va, ELF_PAGE, 0) == 0;
}

#if defined(PROSENJIT_TEST_BOOT)
static volatile uint32_t elf_test_fail_rollback_unmap;
static volatile uint32_t elf_test_page_alloc_armed;
static volatile uint32_t elf_test_page_alloc_countdown;

void pros_elf_test_fail_next_rollback_unmap(void)
{
    __atomic_store_n(&elf_test_fail_rollback_unmap, 1u, __ATOMIC_RELEASE);
}

void pros_elf_test_fail_page_alloc_after(uint32_t successful_allocations)
{
    __atomic_store_n(&elf_test_page_alloc_countdown, successful_allocations,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&elf_test_page_alloc_armed, 1u, __ATOMIC_RELEASE);
}
#endif

static uint64_t elf_allocate_user_page(void)
{
#if defined(PROSENJIT_TEST_BOOT)
    if (__atomic_load_n(&elf_test_page_alloc_armed, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t remaining = __atomic_load_n(&elf_test_page_alloc_countdown,
                                             __ATOMIC_ACQUIRE);
        for (;;) {
            if (remaining == 0u) {
                __atomic_store_n(&elf_test_page_alloc_armed, 0u,
                                 __ATOMIC_RELEASE);
                return 0u;
            }
            if (__atomic_compare_exchange_n(&elf_test_page_alloc_countdown,
                    &remaining, remaining - 1u, 0, __ATOMIC_ACQ_REL,
                    __ATOMIC_ACQUIRE))
                break;
        }
    }
#endif
    return physical_page_alloc_user();
}

static int rollback_user_pages(struct pros_process *process,
                                uint64_t start, uint64_t end)
{
    int failed = 0;
    for (uint64_t va = start; va < end; va += ELF_PAGE) {
        uint64_t physical = 0;
#if defined(PROSENJIT_TEST_BOOT)
        if (__atomic_exchange_n(&elf_test_fail_rollback_unmap, 0u,
                                __ATOMIC_ACQ_REL) != 0u) {
            failed = 1;
            continue;
        }
#endif
        if (address_space_unmap_user_page(&process->address_space, va,
                                          &physical) == 0) {
            physical_page_free(physical);
        } else {
            /*
             * A failed unmap may already have detached the leaf while its
             * TLB-shootdown record still owns quarantined frames/tables.
             * page_mapped()==false is therefore not proof of full rollback.
             */
            failed = 1;
        }
    }
    return failed ? -1 : 0;
}

static int rollback_or_error(struct pros_process *process,
                             uint64_t start, uint64_t end, int original_error)
{
    return rollback_user_pages(process, start, end) == 0
        ? original_error : PROS_ELF_EROLLBACK;
}


int pros_elf_unload(struct pros_process *process,
                    struct pros_elf_load_result *result)
{
    uint64_t image_pages = 0u;
    uint64_t physical = 0u;
    uint64_t flags = 0u;

    if (!process || !result || !process->address_space.root ||
        (process->state != PROS_PROCESS_NEW &&
         process->state != PROS_PROCESS_READY) ||
        process->reaping || thread_process_has_live(process) ||
        result->image_start < ELF_PAGE ||
        result->image_start >= result->image_end ||
        (result->image_start & (ELF_PAGE - 1u)) != 0u ||
        (result->image_end & (ELF_PAGE - 1u)) != 0u ||
        result->image_end > ELF_USER_MAX ||
        result->stack_top < PROSENJIT_USER_STACK_VA ||
        result->stack_top > PROSENJIT_USER_STACK_TOP ||
        (result->stack_top & 0xFULL) != 0u ||
        result->entry == 0u || process->user_entry != result->entry ||
        process->user_stack_top != result->stack_top ||
        result->mapped_pages < 2u ||
        address_space_can_destroy(&process->address_space) != 0)
        return PROS_ELF_EINVAL;

    /*
     * Race the one-shot publication and process-exit claims atomically. The
     * state transition closes both paths before the first page is unmapped.
     */
    for (uint64_t va = result->image_start; va < result->image_end;
         va += ELF_PAGE) {
        if (address_space_translate_user(&process->address_space, va,
                                         &physical, &flags) == 0) {
            if (!(flags & PROSENJIT_PAGE_USER) ||
                (physical & (ELF_PAGE - 1u)) != 0u)
                return PROS_ELF_EINVAL;
            ++image_pages;
        }
    }
    if (image_pages == 0u ||
        image_pages + 1u != result->mapped_pages ||
        address_space_translate_user(&process->address_space,
            PROSENJIT_USER_STACK_GUARD_VA, &physical, &flags) == 0 ||
        address_space_translate_user(&process->address_space,
            PROSENJIT_USER_STACK_VA, &physical, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_USER) ||
        !(flags & PROSENJIT_PAGE_WRITABLE) ||
        !(flags & PROSENJIT_PAGE_NX) ||
        (physical & (ELF_PAGE - 1u)) != 0u)
        return PROS_ELF_EINVAL;

    /* Claim the teardown only after all ownership checks have succeeded. */
    if (process_exec_unload_begin(process) != 0)
        return PROS_ELF_EINVAL;

    /* Validate the complete owned mapping set before the first unmap. */
    for (uint64_t va = result->image_start; va < result->image_end;
         va += ELF_PAGE) {
        if (address_space_translate_user(&process->address_space, va,
                                         &physical, &flags) == 0) {
            if (address_space_unmap_user_page(&process->address_space, va,
                                              &physical) != 0) {
                if (process_exec_unload_finish(process, 0) != 0)
                    (void)process_exec_poison(process);
                return PROS_ELF_EROLLBACK;
            }
            physical_page_free(physical);
        }
    }
    if (address_space_unmap_user_page(&process->address_space,
                                      PROSENJIT_USER_STACK_VA,
                                      &physical) != 0) {
        if (process_exec_unload_finish(process, 0) != 0)
            (void)process_exec_poison(process);
        return PROS_ELF_EROLLBACK;
    }
    physical_page_free(physical);

    process->user_entry = 0u;
    process->user_stack_top = 0u;
    if (process_exec_unload_finish(process, 1) != 0) {
        (void)process_exec_poison(process);
        return PROS_ELF_EROLLBACK;
    }
    *result = (struct pros_elf_load_result){0};
    return PROS_ELF_OK;
}

static void pros_elf_verified_snapshot_release(
    const uint8_t *snapshot, uint64_t length)
{
    if (!snapshot)
        return;
    uint8_t *owned = (uint8_t *)(uintptr_t)snapshot;
    volatile uint8_t *bytes = (volatile uint8_t *)owned;
    for (uint64_t i = 0u; i < length; ++i)
        bytes[i] = 0u;
    __asm__ volatile ("" : : "r"(owned) : "memory");
    kfree(owned);
}

int pros_elf_load_authorized_with_args(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    uint16_t expected_purpose,
    struct pros_init_authorization *authorization,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    struct pros_elf_load_result *result)
{
    const uint8_t *verified_image = 0;
    uint64_t verified_size = 0u;

    if (!process || !result || argc > 64u || envc > 64u ||
        (argc != 0u && !argv) || (envc != 0u && !envp) ||
        !pros_init_authorization_consume(
            authorization, process, image, size, expected_purpose,
            &verified_image, &verified_size))
        return PROS_ELF_EPERM;
    if (!verified_image || verified_size != size) {
        pros_elf_verified_snapshot_release(verified_image, verified_size);
        (void)object_release(&process->object);
        return PROS_ELF_EPERM;
    }

    /*
     * The token transfers an immutable kernel-owned verified snapshot. Map
     * only that snapshot; never return to the caller-owned staging buffer.
     * The consumed token also pins this exact process until loading returns.
     */
    if (process_exec_load_begin(process) != 0) {
        pros_elf_verified_snapshot_release(verified_image, verified_size);
        (void)object_release(&process->object);
        return PROS_ELF_EPERM;
    }

    *result = (struct pros_elf_load_result){0};
    int rc = pros_elf_load_unchecked(process, verified_image,
                                     verified_size, result);
    if (rc == PROS_ELF_OK)
        rc = build_initial_stack(process, argv, argc, envp, envc);

    if (rc != PROS_ELF_OK && rc != PROS_ELF_EROLLBACK &&
        result->image_start < result->image_end) {
        int rollback_failed =
            rollback_user_pages(process, result->image_start,
                                result->image_end) != 0;
        uint64_t stack_physical = 0u;
        if (address_space_unmap_user_page(&process->address_space,
                PROSENJIT_USER_STACK_VA, &stack_physical) == 0) {
            physical_page_free(stack_physical);
        } else {
            rollback_failed = 1;
        }
        if (rollback_failed)
            rc = PROS_ELF_EROLLBACK;
        else {
            process->user_entry = 0u;
            process->user_stack_top = 0u;
            *result = (struct pros_elf_load_result){0};
        }
    }

    if (rc == PROS_ELF_EROLLBACK) {
        if (process_exec_load_poison(process) != 0)
            rc = PROS_ELF_EPERM;
    } else if (process_exec_load_finish(process, rc == PROS_ELF_OK) != 0) {
        rc = PROS_ELF_EPERM;
    }
    pros_elf_verified_snapshot_release(verified_image, verified_size);
    (void)object_release(&process->object);
    return rc;
}

int pros_elf_load_authorized(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    uint16_t expected_purpose,
    struct pros_init_authorization *authorization,
    struct pros_elf_load_result *result)
{
    return pros_elf_load_authorized_with_args(process, image, size,
        expected_purpose, authorization, 0, 0u, 0, 0u, result);
}

int pros_elf_load_init_authorized(
    struct pros_process *process, const uint8_t *image, uint64_t size,
    struct pros_init_authorization *authorization,
    struct pros_elf_load_result *result)
{
    return pros_elf_load_authorized(process, image, size,
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE, authorization, result);
}

#if defined(PROSENJIT_TEST_BOOT)
int pros_elf_authorized_snapshot_selftest(struct pros_process *process)
{
    /* A PT_LOAD fixture is page-sized; keep it out of the small boot stack. */
    static uint8_t image[ELF_PAGE + 2u];
    memset(image, 0, sizeof(image));
    const uint64_t image_size = sizeof(image);
    struct elf64_ehdr *eh = (struct elf64_ehdr *)image;
    struct elf64_phdr *ph =
        (struct elf64_phdr *)(image + sizeof(*eh));
    struct pros_init_authorization authorization = {0};
    struct pros_elf_load_result loaded = {0};
    uint8_t *snapshot = 0;
    uint64_t physical = 0u, flags = 0u;
    static const char *const test_argv[] = {"native-test", "--safe"};
    static const char *const test_envp[] = {"MODE=test"};
    int rc;

    if (!process || process_state(process) != PROS_PROCESS_READY ||
        process_exec_state(process) != PROS_EXEC_EMPTY ||
        thread_process_has_live(process) != 0)
        return -1;

    eh->ident[0] = 0x7Fu;
    eh->ident[1] = 'E';
    eh->ident[2] = 'L';
    eh->ident[3] = 'F';
    eh->ident[4] = ELFCLASS64;
    eh->ident[5] = ELFDATA2LSB;
    eh->ident[6] = EV_CURRENT;
    eh->ident[7] = ELFOSABI_SYSV;
    eh->type = ET_EXEC;
    eh->machine = EM_X86_64;
    eh->version = EV_CURRENT;
    eh->entry = ELF_TEST_CODE_VA;
    eh->phoff = sizeof(*eh);
    eh->ehsize = sizeof(*eh);
    eh->phentsize = sizeof(*ph);
    eh->phnum = 1u;

    ph->type = PT_LOAD;
    ph->flags = PF_R | PF_X;
    ph->offset = ELF_PAGE;
    ph->vaddr = ELF_TEST_CODE_VA;
    ph->filesz = 2u;
    ph->memsz = ELF_PAGE;
    ph->align = ELF_PAGE;
    image[ELF_PAGE] = 0x90u;
    image[ELF_PAGE + 1u] = 0xC3u;

    if (pros_elf_validate(image, image_size) != PROS_ELF_OK)
        return -2;

    /* N-01/N-02: valid ELF or local trust metadata cannot bypass a token. */
    if (pros_elf_load_init_authorized(process, image, image_size,
            &authorization, &loaded) != PROS_ELF_EPERM ||
        process_exec_state(process) != PROS_EXEC_EMPTY ||
        process->user_entry != 0u)
        return -14;

    snapshot = (uint8_t *)kmalloc(image_size);
    if (!snapshot)
        return -3;
    for (uint64_t i = 0u; i < image_size; ++i)
        snapshot[i] = image[i];

    rc = pros_init_manifest_test_issue_snapshot(
        &authorization, process, image, snapshot, image_size);
    if (rc != 0) {
        pros_elf_verified_snapshot_release(snapshot, image_size);
        return -4;
    }

    /*
     * The source staging bytes are changed after token issue. Successful
     * authorized mapping must still contain the exact verified snapshot.
     */
    image[ELF_PAGE] = 0xCCu;
    image[ELF_PAGE + 1u] = 0xCCu;
    rc = pros_elf_load_authorized_with_args(
        process, image, image_size, PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
        &authorization, test_argv, 2u, test_envp, 1u, &loaded);
    if (rc != PROS_ELF_OK)
        return -5;
    /* N-10: the same authorization cannot be consumed a second time. */
    if (pros_elf_load_init_authorized(process, image, image_size,
            &authorization, &loaded) != PROS_ELF_EPERM)
        return -15;
    if (process_exec_state(process) != PROS_EXEC_AUTHORIZED ||
        address_space_translate_user(&process->address_space,
            ELF_TEST_CODE_VA, &physical, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_USER) ||
        (flags & (PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX)) != 0u ||
        ((const uint8_t *)(uintptr_t)physical)[0] != 0x90u ||
        ((const uint8_t *)(uintptr_t)physical)[1] != 0xC3u ||
        ((const uint8_t *)(uintptr_t)physical)[0] == image[ELF_PAGE])
        return -6;

    /* Production authorized loading must publish the complete argc/argv/envp ABI. */
    {
        uint64_t stack_physical = 0u, stack_flags = 0u;
        if (address_space_translate_user(&process->address_space,
                PROSENJIT_USER_STACK_VA, &stack_physical, &stack_flags) != 0 ||
            !(stack_flags & PROSENJIT_PAGE_WRITABLE) ||
            process->user_stack_top < PROSENJIT_USER_STACK_VA ||
            process->user_stack_top >= PROSENJIT_USER_STACK_TOP)
            return -19;
        uint64_t stack_offset =
            process->user_stack_top - PROSENJIT_USER_STACK_VA;
        const uint64_t *words =
            (const uint64_t *)(uintptr_t)(stack_physical + stack_offset);
        if (words[0] != 2u || words[3] != 0u || words[5] != 0u ||
            words[1] < PROSENJIT_USER_STACK_VA ||
            words[1] >= PROSENJIT_USER_STACK_TOP ||
            words[2] < PROSENJIT_USER_STACK_VA ||
            words[2] >= PROSENJIT_USER_STACK_TOP ||
            words[4] < PROSENJIT_USER_STACK_VA ||
            words[4] >= PROSENJIT_USER_STACK_TOP)
            return -20;
        const char *arg0 = (const char *)(uintptr_t)(
            stack_physical + words[1] - PROSENJIT_USER_STACK_VA);
        const char *arg1 = (const char *)(uintptr_t)(
            stack_physical + words[2] - PROSENJIT_USER_STACK_VA);
        const char *env0 = (const char *)(uintptr_t)(
            stack_physical + words[4] - PROSENJIT_USER_STACK_VA);
        if (arg0[0] != 'n' || arg0[1] != 'a' || arg0[2] != 't' ||
            arg0[3] != 'i' || arg0[4] != 'v' || arg0[5] != 'e' ||
            arg0[6] != '-' || arg0[7] != 't' || arg0[8] != 'e' ||
            arg0[9] != 's' || arg0[10] != 't' || arg0[11] != '\\0' ||
            arg1[0] != '-' || arg1[1] != '-' || arg1[2] != 's' ||
            arg1[3] != 'a' || arg1[4] != 'f' || arg1[5] != 'e' ||
            arg1[6] != '\\0' ||
            env0[0] != 'M' || env0[1] != 'O' || env0[2] != 'D' ||
            env0[3] != 'E' || env0[4] != '=' || env0[5] != 't' ||
            env0[6] != 'e' || env0[7] != 's' || env0[8] != 't' ||
            env0[9] != '\\0')
            return -21;
    }

    /*
     * N-16: a first-user-thread construction failure after the one-shot claim
     * consumes AUTHORIZED; a later retry must not publish another thread.
     */
    struct pros_thread failed_user_thread = {0};
    if (thread_init_user(&failed_user_thread, process, 0u) == 0 ||
        process_exec_state(process) != PROS_EXEC_SPENT)
        return -17;
    struct pros_thread retry_user_thread = {0};
    if (thread_init_user(&retry_user_thread, process, 0xE1F7u) == 0 ||
        process_exec_state(process) != PROS_EXEC_SPENT)
        return -18;

    rc = pros_elf_unload(process, &loaded);
    if (rc != PROS_ELF_OK ||
        process_exec_state(process) != PROS_EXEC_EMPTY ||
        process->user_entry != 0u || process->user_stack_top != 0u ||
        address_space_translate_user(&process->address_space,
            ELF_TEST_CODE_VA, &physical, &flags) == 0 ||
        address_space_translate_user(&process->address_space,
            PROSENJIT_USER_STACK_VA, &physical, &flags) == 0)
        return -7;

    /*
     * N-17 end-to-end: inject rollback-unmap failure through the authorized
     * loader. It must poison the registered child, reject a second load, and
     * retain the still-owned image mapping until the parent reaps the child.
     */
    {
        struct pros_process poison_child;
        struct pros_init_authorization poison_auth = {0};
        struct pros_elf_load_result poison_result = {0};
        uint8_t *poison_snapshot = 0;
        uint64_t poison_stack = 0u, poison_physical = 0u, poison_flags = 0u;
        int32_t poison_exit = -1;
        static const uint64_t poison_pid = 0xE1F6u;

        if (process_create(process, &poison_child, poison_pid,
                           PROS_SECURITY_LIMITED) != 0)
            return -8;
        poison_stack = physical_page_alloc_user();
        if (!poison_stack ||
            address_space_map_user_page_owned(&poison_child.address_space,
                PROSENJIT_USER_STACK_VA, poison_stack,
                PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
            if (poison_stack)
                physical_page_free(poison_stack);
            (void)process_exit(&poison_child, -8);
            (void)process_wait(process, poison_pid, &poison_exit);
            return -9;
        }
        image[ELF_PAGE] = 0x90u;
        image[ELF_PAGE + 1u] = 0xC3u;
        poison_snapshot = (uint8_t *)kmalloc(image_size);
        if (!poison_snapshot) {
            (void)process_exit(&poison_child, -9);
            (void)process_wait(process, poison_pid, &poison_exit);
            return -10;
        }
        for (uint64_t i = 0u; i < image_size; ++i)
            poison_snapshot[i] = image[i];
        if (pros_init_manifest_test_issue_snapshot(
                &poison_auth, &poison_child, image, poison_snapshot,
                image_size) != 0) {
            pros_elf_verified_snapshot_release(poison_snapshot, image_size);
            (void)process_exit(&poison_child, -10);
            (void)process_wait(process, poison_pid, &poison_exit);
            return -11;
        }
        pros_elf_test_fail_next_rollback_unmap();
        rc = pros_elf_load_init_authorized(&poison_child, image, image_size,
                                           &poison_auth, &poison_result);
        if (rc != PROS_ELF_EROLLBACK ||
            process_exec_state(&poison_child) != PROS_EXEC_POISONED ||
            process_exec_load_begin(&poison_child) == 0 ||
            process_thread_attach_begin(&poison_child) == 0 ||
            address_space_translate_user(&poison_child.address_space,
                ELF_TEST_CODE_VA, &poison_physical, &poison_flags) != 0 ||
            !(poison_flags & PROSENJIT_PAGE_USER)) {
            __atomic_store_n(&poison_child.exec_state, PROS_EXEC_EMPTY,
                             __ATOMIC_RELEASE);
            (void)process_exit(&poison_child, -11);
            (void)process_wait(process, poison_pid, &poison_exit);
            return -12;
        }
        /* Test-only reset permits ordinary reap; production POISONED is terminal. */
        __atomic_store_n(&poison_child.exec_state, PROS_EXEC_EMPTY,
                         __ATOMIC_RELEASE);
        if (process_exit(&poison_child, 0) != 0 ||
            process_wait(process, poison_pid, &poison_exit) != 0 ||
            poison_exit != 0)
            return -13;
    }

    return 0;
}
#endif

#if defined(PROSENJIT_TEST_BOOT)
int pros_elf_selftest(void)
{
    uint8_t image[ELF_PAGE + 16u] = {0};
    struct elf64_ehdr *eh = (struct elf64_ehdr *)image;
    struct elf64_phdr *ph = (struct elf64_phdr *)(image + sizeof(*eh));
    const uint64_t data_off = ELF_PAGE;

    eh->ident[0] = 0x7F; eh->ident[1] = 'E'; eh->ident[2] = 'L'; eh->ident[3] = 'F';
    eh->ident[4] = ELFCLASS64; eh->ident[5] = ELFDATA2LSB; eh->ident[6] = EV_CURRENT;
    eh->ident[7] = ELFOSABI_SYSV;
    eh->type = ET_EXEC; eh->machine = EM_X86_64; eh->version = EV_CURRENT;
    eh->entry = ELF_TEST_CODE_VA; eh->phoff = sizeof(*eh); eh->ehsize = sizeof(*eh);
    eh->phentsize = sizeof(*ph); eh->phnum = 1;
    ph[0].type = PT_LOAD; ph[0].flags = PF_R | PF_X; ph[0].offset = data_off;
    ph[0].vaddr = ELF_TEST_CODE_VA; ph[0].filesz = 4; ph[0].memsz = 0x1000;
    ph[0].align = ELF_PAGE;

    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_OK) return -1;

    /* Segment memory and aggregate mapped-page ceilings are hard limits. */
    ph[0].memsz = ELF_MAX_SEGMENT_MEMORY + 1u;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EBOUNDS)
        return -101;
    ph[0].memsz = ELF_MAX_SEGMENT_MEMORY;
    /* Place this limit probe after the fixed initial stack. Starting at the
     * normal code VA would hit the stack guard first and test the wrong rule. */
    ph[0].vaddr = PROSENJIT_USER_STACK_TOP;
    eh->entry = ph[0].vaddr;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EBOUNDS)
        return -104; /* image pages plus the initial stack must fit the total cap */
    ph[0].vaddr = ELF_TEST_CODE_VA;
    eh->entry = ELF_TEST_CODE_VA;
    ph[0].memsz = ELF_PAGE;
    ph[0].vaddr = PROSENJIT_USER_STACK_GUARD_VA;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_ECONFLICT)
        return -102;
    ph[0].vaddr = ELF_TEST_CODE_VA;

    /* A sparse image cannot reserve an unbounded virtual address span. */
    eh->phnum = 2u;
    ph[1] = ph[0];
    ph[1].vaddr = ELF_TEST_CODE_VA + ELF_MAX_VIRTUAL_SPAN + ELF_PAGE;
    ph[1].offset = data_off;
    ph[1].filesz = 0u;
    ph[1].memsz = ELF_PAGE;
    ph[1].align = 0u;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EBOUNDS)
        return -103;
    eh->phnum = 1u;
    ph[0].vaddr = ELF_TEST_CODE_VA;
    ph[0].filesz = 4u;
    ph[0].memsz = ELF_PAGE;
    ph[0].align = ELF_PAGE;

    /* PT_LOAD page-congruence regression: p_align=1 does not waive the
     * mandatory p_vaddr/p_offset congruence modulo page size. */
    ph[0].align = 1;
    ph[0].offset = data_off + 1;
    if (pros_elf_validate(image, data_off + 5) != PROS_ELF_EFORMAT) return -15;
    ph[0].offset = data_off;
    ph[0].align = ELF_PAGE;
    eh->type = 3u;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EFORMAT) return -2;
    eh->type = ET_EXEC;
    if (pros_elf_validate(image, sizeof(*eh) - 1) != PROS_ELF_EBOUNDS) return -2;

    image[0] = 0;
    if (pros_elf_validate(image, data_off + 4) == PROS_ELF_OK) return -3;
    image[0] = 0x7F;

    ph[0].flags = PF_R | PF_W | PF_X;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EPERM) return -4;
    ph[0].flags = PF_R | PF_X;

    ph[0].type = PT_DYNAMIC;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_ENOTSUP) return -5;
    ph[0].type = PT_LOAD;

    ph[0].vaddr = PROSENJIT_USER_STACK_VA;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_ECONFLICT) return -5;
    ph[0].vaddr = ELF_TEST_CODE_VA;

    ph[0].align = ELF_MAX_ALIGN + 1ULL;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_EFORMAT) return -6;
    ph[0].align = ELF_PAGE;

    eh->entry = ELF_TEST_CODE_VA + 0x1000ULL;
    if (pros_elf_validate(image, data_off + 4) == PROS_ELF_OK) return -7;
    eh->entry = ELF_TEST_CODE_VA;

    eh->phnum = 2;
    ph[1] = ph[0];
    /* Keep p_vaddr/p_offset page-congruent so this specifically exercises
     * overlapping load ranges rather than the earlier format check. */
    ph[1].vaddr = ELF_TEST_CODE_VA;
    ph[1].align = 0;
    if (pros_elf_validate(image, data_off + 4) != PROS_ELF_ECONFLICT) return -8;

    eh->phnum = 1;
    /* Isolate the zero-memsz case: filesz > memsz is a bounds error and
     * must be tested independently from the zero-memory format rejection. */
    ph[0].type = PT_LOAD;
    ph[0].flags = PF_R | PF_X;
    ph[0].offset = data_off;
    ph[0].vaddr = ELF_TEST_CODE_VA;
    ph[0].align = ELF_PAGE;
    eh->entry = ELF_TEST_CODE_VA;
    ph[0].filesz = 0;
    ph[0].memsz = 0;
    {
        int zero_memsz_rc = pros_elf_validate(image, data_off + 4);
        if (zero_memsz_rc != PROS_ELF_EFORMAT) return -100 + zero_memsz_rc;
    }
    ph[0].filesz = 4;
    ph[0].memsz = 0x1000;

    /* Rollback isolation regression: an existing mapping must survive a
     * rejected load that targets the same PT_LOAD page. */
    {
        struct pros_process process;
        struct pros_elf_load_result loaded;
        uint64_t existing = 0, translated = 0, flags = 0;

        /* process_init must safely construct poisoned, uninitialized storage. */
        memset(&process, 0xA5, sizeof(process));
        int rc = process_init(&process, 0xE1F2u, PROS_SECURITY_LIMITED);
        if (rc != 0) return -14;
        existing = physical_page_alloc_user();
        if (!existing ||
            address_space_map_user_page_owned(&process.address_space,
                                              ELF_TEST_CODE_VA, existing,
                                              PROSENJIT_PAGE_WRITABLE |
                                              PROSENJIT_PAGE_NX) != 0) {
            if (existing) physical_page_free(existing);
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -11;
        }
        ph[0].flags = PF_R | PF_X;
        ph[0].filesz = 2;
        ph[0].memsz = ELF_PAGE;
        ph[0].vaddr = ELF_TEST_CODE_VA;
        ph[0].align = ELF_PAGE;
        eh->entry = ELF_TEST_CODE_VA;
        image[data_off + 0] = 0x90;
        image[data_off + 1] = 0xC3;
        rc = pros_elf_load(&process, image, data_off + 2, &loaded);
        if (rc != PROS_ELF_ECONFLICT ||
            address_space_translate_user(&process.address_space,
                                         ELF_TEST_CODE_VA, &translated,
                                         &flags) != 0 ||
            translated != existing) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -12;
        }
        if (address_space_destroy(&process.address_space) != 0 ||
            object_release(&process.object) != 0)
            return -13;
    }

#if defined(PROSENJIT_TEST_BOOT)
    /*
     * N-14 regression: fail the stack-page allocation after the PT_LOAD page
     * is mapped. A successful rollback must return ENOMEM and leave no image
     * mapping behind.
     */
    {
        struct pros_process process;
        struct pros_elf_load_result loaded = {0};
        uint64_t translated = 0u, flags = 0u;
        int rc = process_init(&process, 0xE1F4u, PROS_SECURITY_LIMITED);
        if (rc != 0)
            return -20;
        pros_elf_test_fail_page_alloc_after(1u);
        rc = pros_elf_load(&process, image, data_off + 2u, &loaded);
        if (rc != PROS_ELF_ENOMEM ||
            address_space_translate_user(&process.address_space,
                ELF_TEST_CODE_VA, &translated, &flags) == 0 ||
            process.user_entry != 0u || process.user_stack_top != 0u) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -21;
        }
        if (address_space_destroy(&process.address_space) != 0 ||
            object_release(&process.object) != 0)
            return -22;
    }
#endif

#if defined(PROSENJIT_TEST_BOOT)
    /*
     * N-17 regression: force the first rollback unmap to fail after a PT_LOAD
     * page has been mapped. The loader must report incomplete rollback and
     * leave the still-owned mapping intact for terminal process quarantine.
     */
    {
        struct pros_process process;
        struct pros_elf_load_result loaded = {0};
        uint64_t stack_page = 0u, translated = 0u, flags = 0u;
        int rc = process_init(&process, 0xE1F3u, PROS_SECURITY_LIMITED);
        if (rc != 0)
            return -16;
        stack_page = physical_page_alloc_user();
        if (!stack_page ||
            address_space_map_user_page_owned(&process.address_space,
                PROSENJIT_USER_STACK_VA, stack_page,
                PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
            if (stack_page)
                physical_page_free(stack_page);
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -17;
        }
        pros_elf_test_fail_next_rollback_unmap();
        rc = pros_elf_load(&process, image, data_off + 2u, &loaded);
        if (rc != PROS_ELF_EROLLBACK ||
            address_space_translate_user(&process.address_space,
                ELF_TEST_CODE_VA, &translated, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_USER) ||
            process.user_entry != 0u || process.user_stack_top != 0u) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -18;
        }
        if (address_space_destroy(&process.address_space) != 0 ||
            object_release(&process.object) != 0)
            return -19;
    }
#endif

    /* Positive mapping test: verify PT_LOAD bytes, zero-filled BSS, stack
     * construction, entry publication, and owned-page teardown. */
    {
        struct pros_process process;
        struct pros_elf_load_result loaded;
        const char *argv[] = {"elf-selftest", "ok"};
        const char *envp[] = {"PFS=1"};
        uint64_t physical = 0, flags = 0;
        int rc = process_init(&process, 0xE1F1u, PROS_SECURITY_LIMITED);
        if (rc != 0) return -10;
        image[data_off + 0] = 0x90;
        image[data_off + 1] = 0xC3;
        ph[0].flags = PF_R | PF_X;
        ph[0].filesz = 2;
        ph[0].memsz = ELF_PAGE;
        ph[0].vaddr = ELF_TEST_CODE_VA;
        ph[0].align = ELF_PAGE;
        eh->entry = ELF_TEST_CODE_VA;
        rc = pros_elf_load_with_args(&process, image, data_off + 2,
                                     argv, 2u, envp, 1u, &loaded);
        if (rc != PROS_ELF_OK) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -11;
        }
        if (loaded.entry != ELF_TEST_CODE_VA ||
            loaded.mapped_pages < 2u ||
            process.user_entry != ELF_TEST_CODE_VA ||
            process.user_stack_top != loaded.stack_top ||
            address_space_translate_user(&process.address_space,
                                         ELF_TEST_CODE_VA, &physical,
                                         &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_USER) ||
            (flags & PROSENJIT_PAGE_WRITABLE) ||
            (flags & PROSENJIT_PAGE_NX) ||
            ((uint8_t *)(uintptr_t)physical)[0] != 0x90 ||
            ((uint8_t *)(uintptr_t)physical)[1] != 0xC3 ||
            ((uint8_t *)(uintptr_t)physical)[2] != 0 ||
            address_space_translate_user(&process.address_space,
                                         PROSENJIT_USER_STACK_VA,
                                         &physical, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_WRITABLE) ||
            !(flags & PROSENJIT_PAGE_NX) ||
            process.user_stack_top < PROSENJIT_USER_STACK_VA ||
            process.user_stack_top > PROSENJIT_USER_STACK_TOP ||
            ((uint64_t *)(uintptr_t)(physical & ~(ELF_PAGE - 1ULL)))[
                (process.user_stack_top - PROSENJIT_USER_STACK_VA) / sizeof(uint64_t)] != 2u) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -12;
        }
        if (address_space_destroy(&process.address_space) != 0 ||
            object_release(&process.object) != 0)
            return -13;
    }

    /*
     * Oversized argv strings must be rejected before stack writes and the
     * just-mapped image/stack must be completely rolled back.
     */
    {
        struct pros_process process;
        struct pros_elf_load_result loaded = {0};
        static char oversized_arg[ELF_MAX_ARG_STRING_BYTES + 2u];
        const char *argv[] = {oversized_arg};
        uint64_t physical = 0u, flags = 0u;
        for (uint32_t i = 0u; i < sizeof(oversized_arg); ++i)
            oversized_arg[i] = 'A';
        oversized_arg[sizeof(oversized_arg) - 1u] = '\0';
        if (process_init(&process, 0xE1F5u, PROS_SECURITY_LIMITED) != 0)
            return -23;
        int rc = pros_elf_load_with_args(&process, image, data_off + 2u,
                                         argv, 1u, 0, 0u, &loaded);
        if (rc != PROS_ELF_EBOUNDS ||
            address_space_translate_user(&process.address_space,
                ELF_TEST_CODE_VA, &physical, &flags) == 0 ||
            address_space_translate_user(&process.address_space,
                PROSENJIT_USER_STACK_VA, &physical, &flags) == 0 ||
            address_space_translate_user(&process.address_space,
                PROSENJIT_USER_STACK_GUARD_VA, &physical, &flags) == 0 ||
            process.user_entry != 0u || process.user_stack_top != 0u ||
            loaded.mapped_pages != 0u) {
            (void)address_space_destroy(&process.address_space);
            (void)object_release(&process.object);
            return -24;
        }
        if (address_space_destroy(&process.address_space) != 0 ||
            object_release(&process.object) != 0)
            return -25;
    }

    return PROS_ELF_OK;
}
#endif

static int build_initial_stack(struct pros_process *process,
                                  const char *const *argv, uint32_t argc,
                                  const char *const *envp, uint32_t envc) {
    if (!process || argc > 64u || envc > 64u ||
        (argc && !argv) || (envc && !envp))
        return PROS_ELF_EINVAL;

    uint64_t physical = 0, flags = 0;
    if (address_space_translate_user(&process->address_space,
                                     PROSENJIT_USER_STACK_VA,
                                     &physical, &flags) != 0 ||
        !(flags & PROSENJIT_PAGE_WRITABLE))
        return PROS_ELF_EINVAL;

    uint8_t *page = (uint8_t *)(uintptr_t)(physical & ~(ELF_PAGE - 1ULL));
    uint64_t argv_ptrs[64];
    uint64_t env_ptrs[64];
    uint64_t string_bytes = 0;

    /* Preflight every string before modifying the stack page. */
    for (uint32_t pass = 0; pass < 2u; ++pass) {
        const char *const *list = pass == 0u ? argv : envp;
        uint32_t count = pass == 0u ? argc : envc;
        for (uint32_t i = 0; i < count; ++i) {
            const char *str = list[i];
            if (!str) return PROS_ELF_EINVAL;
            uint64_t len = 0;
            while (len <= ELF_MAX_ARG_STRING_BYTES && str[len] != '\0') ++len;
            if (len > ELF_MAX_ARG_STRING_BYTES) return PROS_ELF_EBOUNDS;
            if (len == UINT64_MAX || string_bytes > UINT64_MAX - (len + 1u))
                return PROS_ELF_EOVERFLOW;
            string_bytes += len + 1u;
            if (string_bytes > ELF_MAX_ARG_ENV_BYTES)
                return PROS_ELF_EBOUNDS;
        }
    }

    /* Validate the pointer-vector footprint independently so the stack
     * construction cannot rely on an arithmetic-only capacity check. */
    if (argc > 64u || envc > 64u ||
        (uint64_t)argc + (uint64_t)envc > 128u)
        return PROS_ELF_EINVAL;

    uint64_t pointer_words = (uint64_t)argc + (uint64_t)envc + 3u;
    if (pointer_words > UINT64_MAX / sizeof(uint64_t))
        return PROS_ELF_EOVERFLOW;
    uint64_t pointer_bytes = pointer_words * sizeof(uint64_t);
    uint64_t stack_capacity = PROSENJIT_USER_STACK_TOP - PROSENJIT_USER_STACK_VA;

    /* Account for both required data and worst-case 16-byte alignment padding. */
    if (string_bytes > UINT64_MAX - pointer_bytes ||
        string_bytes + pointer_bytes > UINT64_MAX - 15u ||
        string_bytes + pointer_bytes + 15u > stack_capacity)
        return PROS_ELF_EOVERFLOW;

    uint64_t sp = PROSENJIT_USER_STACK_TOP - string_bytes;
    for (uint32_t pass = 0; pass < 2u; ++pass) {
        const char *const *list = pass == 0u ? argv : envp;
        uint32_t count = pass == 0u ? argc : envc;
        uint64_t *out = pass == 0u ? argv_ptrs : env_ptrs;
        for (uint32_t i = count; i > 0u; --i) {
            const char *str = list[i - 1u];
            uint64_t len = 0;
            while (len <= ELF_MAX_ARG_STRING_BYTES && str[len] != '\0') ++len;
            sp -= len + 1u;
            uint64_t off = sp - PROSENJIT_USER_STACK_VA;
            for (uint64_t j = 0; j <= len; ++j)
                page[off + j] = (uint8_t)str[j];
            out[i - 1u] = sp;
        }
    }

    /* Place the pointer block below the strings and align the final
     * initial stack pointer down to 16 bytes. */
    if (pointer_bytes > sp - PROSENJIT_USER_STACK_VA)
        return PROS_ELF_EBOUNDS;
    sp -= pointer_bytes;
    sp &= ~0xFULL;
    if (sp < PROSENJIT_USER_STACK_VA)
        return PROS_ELF_EBOUNDS;

    uint64_t *stack = (uint64_t *)(page + (sp - PROSENJIT_USER_STACK_VA));
    *stack++ = argc;
    for (uint32_t i = 0; i < argc; ++i) *stack++ = argv_ptrs[i];
    *stack++ = 0;
    for (uint32_t i = 0; i < envc; ++i) *stack++ = env_ptrs[i];
    *stack++ = 0;

    /* Keep an ABI-safe 16-byte aligned initial stack pointer. */
    if ((sp & 0xFULL) != 0)
        return PROS_ELF_EBOUNDS;
    process->user_stack_top = sp;
    return PROS_ELF_OK;
}

#if defined(PROSENJIT_TEST_BOOT)
int pros_elf_load_with_args(struct pros_process *process,
                             const uint8_t *image,
                             uint64_t size,
                             const char *const *argv,
                             uint32_t argc,
                             const char *const *envp,
                             uint32_t envc,
                             struct pros_elf_load_result *result) {
    if (argc > 64u || envc > 64u || (argc && !argv) || (envc && !envp))
        return PROS_ELF_EINVAL;
    int rc = pros_elf_load_unchecked(process, image, size, result);
    if (rc != PROS_ELF_OK) return rc;
    rc = build_initial_stack(process, argv, argc, envp, envc);
    if (rc != PROS_ELF_OK) {
        int rollback_failed =
            rollback_user_pages(process, result->image_start,
                                result->image_end) != 0;
        uint64_t physical = 0;
        if (address_space_unmap_user_page(&process->address_space,
                                          PROSENJIT_USER_STACK_VA,
                                          &physical) == 0) {
            physical_page_free(physical);
        } else {
            /* Detached-but-unacknowledged pages remain owned by pending TLB
             * cleanup; never report a complete rollback in that state. */
            rollback_failed = 1;
        }
        if (rollback_failed)
            return PROS_ELF_EROLLBACK;
        process->user_entry = 0;
        process->user_stack_top = 0;
        result->mapped_pages = 0;
        return rc;
    }
    result->stack_top = process->user_stack_top;
    return PROS_ELF_OK;
}
#endif

static int pros_elf_load_unchecked(struct pros_process *process,
                                   const uint8_t *image, uint64_t size,
                                   struct pros_elf_load_result *result)
{
    const struct elf64_ehdr *eh;
    uint64_t start, end, entry;
    uint64_t mapped = 0;

    if (!process || !image || !result ||
        process->state == PROS_PROCESS_DEAD ||
        process->state == PROS_PROCESS_ZOMBIE)
        return PROS_ELF_EINVAL;
    {
        int validation_rc = pros_elf_validate(image, size);
        if (validation_rc != PROS_ELF_OK)
            return validation_rc;
    }

    eh = (const struct elf64_ehdr *)image;
    {
        int validation_rc =
            validate_load_segments(image, size, &entry, &start, &end);
        if (validation_rc != PROS_ELF_OK)
            return validation_rc;
    }

    /* Preflight all pages that this image would actually map. This makes
     * rollback ownership-safe: after this point, every conflicting page has
     * already been rejected and every mapped page belongs to this load. */
    for (uint64_t va = start; va < end; va += ELF_PAGE) {
        int flags = -1;
        for (uint16_t i = 0; i < eh->phnum; ++i) {
            const struct elf64_phdr *ph =
                (const struct elf64_phdr *)(image + eh->phoff +
                                            (uint64_t)i * sizeof(*ph));
            if (ph->type != PT_LOAD) continue;
            int f = segment_page_flags(ph, va);
            if (f < 0) continue;
            if (flags < 0) flags = f;
            else if (flags != f)
                return PROS_ELF_ECONFLICT;
        }
        if (flags >= 0 && page_mapped(&process->address_space, va))
            return PROS_ELF_ECONFLICT;
    }

    for (uint64_t va = start; va < end; va += ELF_PAGE) {
        int flags = -1;
        for (uint16_t i = 0; i < eh->phnum; ++i) {
            const struct elf64_phdr *ph =
                (const struct elf64_phdr *)(image + eh->phoff +
                                            (uint64_t)i * sizeof(*ph));
            if (ph->type != PT_LOAD) continue;
            int f = segment_page_flags(ph, va);
            if (f < 0) continue;
            if (flags < 0) flags = f;
            else if (flags != f) {
                return rollback_or_error(process, start, end, PROS_ELF_ECONFLICT);
            }
        }
        if (flags < 0) continue;
        uint64_t physical = elf_allocate_user_page();
        if (!physical) {
            return rollback_or_error(process, start, end, PROS_ELF_ENOMEM);
        }
        for (uint64_t off = 0; off < ELF_PAGE; ++off)
            ((uint8_t *)(uintptr_t)physical)[off] = 0;

        if (address_space_map_user_page_owned(&process->address_space, va,
                                              physical, (uint64_t)flags) != 0) {
            physical_page_free(physical);
            return rollback_or_error(process, start, end, PROS_ELF_EINVAL);
        }
        ++mapped;

        for (uint16_t i = 0; i < eh->phnum; ++i) {
            const struct elf64_phdr *ph =
                (const struct elf64_phdr *)(image + eh->phoff +
                                            (uint64_t)i * sizeof(*ph));
            if (ph->type != PT_LOAD) continue;
            uint64_t seg_end = 0, page_end = 0;
            if (!range_ok(ph->vaddr, ph->memsz, ELF_USER_MAX, &seg_end) ||
                seg_end > UINT64_MAX - (ELF_PAGE - 1ULL)) {
                return rollback_or_error(process, start, end, PROS_ELF_EOVERFLOW);
            }
            page_end = (seg_end + ELF_PAGE - 1ULL) & ~(ELF_PAGE - 1ULL);
            uint64_t page_base = ph->vaddr & ~(ELF_PAGE - 1ULL);
            if (va < page_base || va >= page_end)
                continue;
            uint64_t src_delta = (va > ph->vaddr) ? va - ph->vaddr : 0;
            uint64_t dst_delta = (ph->vaddr > va) ? ph->vaddr - va : 0;
            if (dst_delta >= ELF_PAGE)
                continue;
            uint64_t copy_len = 0;
            if (src_delta < ph->filesz)
                copy_len = ph->filesz - src_delta;
            if (copy_len > ELF_PAGE - dst_delta)
                copy_len = ELF_PAGE - dst_delta;
            if (copy_len != 0) {
                if (ph->offset > UINT64_MAX - src_delta) {
                    return rollback_or_error(process, start, end, PROS_ELF_EOVERFLOW);
                }
                uint64_t file_off = ph->offset + src_delta;
                if (file_off > size || copy_len > size - file_off) {
                    return rollback_or_error(process, start, end, PROS_ELF_EBOUNDS);
                }
                for (uint64_t j = 0; j < copy_len; ++j)
                    ((uint8_t *)(uintptr_t)physical)[dst_delta + j] =
                        image[file_off + j];
            }
        }
    }

    /*
     * Reserve a dedicated initial user stack page.  The stack is deliberately
     * outside the ELF image range so segment permissions cannot accidentally
     * make it executable.  A later userspace startup layer may grow/replace
     * this page after constructing argv/env; the loader itself never trusts
     * caller-supplied stack addresses.
     */
    if (page_mapped(&process->address_space, PROSENJIT_USER_STACK_GUARD_VA) ||
        page_mapped(&process->address_space, PROSENJIT_USER_STACK_VA)) {
        return rollback_or_error(process, start, end, PROS_ELF_ECONFLICT);
    }
    {
        uint64_t stack_page = elf_allocate_user_page();
        if (!stack_page) {
            return rollback_or_error(process, start, end, PROS_ELF_ENOMEM);
        }
        for (uint64_t off = 0; off < ELF_PAGE; ++off)
            ((uint8_t *)(uintptr_t)stack_page)[off] = 0;
        if (address_space_map_user_page_owned(&process->address_space,
                                              PROSENJIT_USER_STACK_VA,
                                              stack_page,
                                              PROSENJIT_PAGE_WRITABLE |
                                              PROSENJIT_PAGE_NX) != 0) {
            physical_page_free(stack_page);
            return rollback_or_error(process, start, end, PROS_ELF_EINVAL);
        }
        ++mapped;
    }

    process->user_entry = entry;
    process->user_stack_top = PROSENJIT_USER_STACK_TOP;
    result->entry = entry;
    result->image_start = start;
    result->image_end = end;
    result->stack_top = PROSENJIT_USER_STACK_TOP;
    result->mapped_pages = mapped;
    return PROS_ELF_OK;
}

#if defined(PROSENJIT_TEST_BOOT)
int pros_elf_load(struct pros_process *process, const uint8_t *image,
                  uint64_t size, struct pros_elf_load_result *result)
{
    return pros_elf_load_unchecked(process, image, size, result);
}
#endif
