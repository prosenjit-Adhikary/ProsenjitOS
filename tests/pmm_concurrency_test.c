#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/boot.h"
#include "memory.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "pmm_concurrency_test:%d: %s\n", \
                __LINE__, #condition); \
        return 1; \
    } \
} while (0)

#define WORKER_COUNT 8u
#define ITERATIONS 1200u
#define BATCH_PAGES 12u
#define TEST_PAGE_LIMIT (PROSENJIT_BOOTSTRAP_PHYS_LIMIT / PROSENJIT_PAGE_SIZE)
#define ACTIVE_WORDS ((TEST_PAGE_LIMIT + 63u) / 64u)
#define USER_ALLOCATION_CAPACITY (WORKER_COUNT * ((ITERATIONS / 19u) + 2u))

__asm__(
    ".globl __kernel_start\n"
    ".set __kernel_start, 0x00100000\n"
    ".globl __kernel_end\n"
    ".set __kernel_end, 0x00180000\n");

static _Atomic uint64_t active_pages[ACTIVE_WORDS];
static _Atomic uint32_t failures;
static _Atomic uint32_t invalid_claims;
static _Atomic uint32_t duplicate_claims;
static _Atomic uint32_t invalid_releases;
static _Atomic uint32_t allocation_failures;
static _Atomic uint32_t metadata_failures;
static _Atomic uint32_t user_failures;
static _Atomic uint32_t start_gate;
static _Atomic uint32_t freed_user_page_count;
static uint64_t freed_user_pages[USER_ALLOCATION_CAPACITY];

struct worker_args {
    uint32_t id;
};

static void fail_test(_Atomic uint32_t *reason)
{
    atomic_fetch_add_explicit(&failures, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(reason, 1u, memory_order_relaxed);
}

static int claim_page(uint64_t physical)
{
    uint64_t page = physical / PROSENJIT_PAGE_SIZE;
    if (physical == 0u || (physical & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        page >= TEST_PAGE_LIMIT) {
        fail_test(&invalid_claims);
        return 0;
    }

    const uint64_t mask = 1ULL << (page & 63u);
    const uint64_t old = atomic_fetch_or_explicit(
        &active_pages[page >> 6], mask, memory_order_acq_rel);
    if ((old & mask) != 0u) {
        fail_test(&duplicate_claims);
        return 0;
    }
    return 1;
}

static void release_page_claim(uint64_t physical)
{
    uint64_t page = physical / PROSENJIT_PAGE_SIZE;
    if (physical == 0u || page >= TEST_PAGE_LIMIT) {
        fail_test(&invalid_releases);
        return;
    }
    const uint64_t mask = 1ULL << (page & 63u);
    const uint64_t old = atomic_fetch_and_explicit(
        &active_pages[page >> 6], ~mask, memory_order_acq_rel);
    if ((old & mask) == 0u)
        fail_test(&invalid_releases);
}

static void *allocator_worker(void *opaque)
{
    const struct worker_args *args = (const struct worker_args *)opaque;
    uint64_t held[BATCH_PAGES];

    while (atomic_load_explicit(&start_gate, memory_order_acquire) == 0u)
        sched_yield();

    for (uint32_t round = 0u; round < ITERATIONS; ++round) {
        uint32_t count = 0u;

        for (; count < BATCH_PAGES; ++count) {
            uint64_t page = physical_page_alloc();
            if (page == 0u) {
                fail_test(&allocation_failures);
                break;
            }
            held[count] = page;
            (void)claim_page(page);

            if (!physical_page_is_managed(page) ||
                !physical_page_is_allocated(page))
                fail_test(&metadata_failures);
        }

        if (((round + args->id) & 7u) == 0u)
            sched_yield();

        while (count != 0u) {
            uint64_t page = held[--count];
            release_page_claim(page);
            physical_page_free(page);
        }

        if ((round % 19u) == (args->id % 19u)) {
            uint64_t user_page = physical_page_alloc_user();
            if (user_page == 0u) {
                fail_test(&allocation_failures);
            } else {
                (void)claim_page(user_page);
                const int user_mappable_before =
                    physical_page_is_user_mappable(user_page);
                const int allocated_before =
                    physical_page_is_allocated(user_page);
                if (!user_mappable_before || !allocated_before) {
                    if (atomic_fetch_add_explicit(
                            &user_failures, 1u, memory_order_relaxed) == 0u)
                        fprintf(stderr,
                                "PMM user pre-free mismatch: cpu=%u round=%u "
                                "page=0x%llx mappable=%d allocated=%d\\n",
                                args->id, round,
                                (unsigned long long)user_page,
                                user_mappable_before, allocated_before);
                    atomic_fetch_add_explicit(
                        &failures, 1u, memory_order_relaxed);
                }
                release_page_claim(user_page);
                physical_page_free(user_page);

                /*
                 * Do not query after free while another worker may legitimately
                 * allocate the same page. Verify the final state after joins.
                 */
                const uint32_t released_index = atomic_fetch_add_explicit(
                    &freed_user_page_count, 1u, memory_order_relaxed);
                if (released_index >= USER_ALLOCATION_CAPACITY) {
                    fail_test(&user_failures);
                } else {
                    freed_user_pages[released_index] = user_page;
                }
            }
        }
    }

    return NULL;
}

int main(void)
{
    struct pros_boot_v1_header header;
    struct pros_boot_v1_mmap_entry mmap_entry;
    struct pros_boot_v1_view view;
    pthread_t workers[WORKER_COUNT];
    struct worker_args args[WORKER_COUNT];

    memset(&header, 0, sizeof(header));
    memset(&mmap_entry, 0, sizeof(mmap_entry));
    memset(&view, 0, sizeof(view));

    header.self_phys = 0x80000u;
    header.total_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
    header.mmap_count = 1u;
    mmap_entry.base = 0x100000u;
    mmap_entry.length = 0x10000000u;
    mmap_entry.type = PROSENJIT_BOOT_MEMORY_USABLE;
    view.header = &header;
    view.mmap = &mmap_entry;

    CHECK(physical_memory_init_from_boot_v1(&view, header.self_phys) == 0);
    CHECK(physical_memory_total_pages() != 0u);
    CHECK(physical_page_is_managed(0u) == 0);

    uint64_t managed = 0u;
    CHECK(physical_memory_extent_managed_pages(
              0x100000u, 0x400000u, &managed) == 0);
    CHECK(managed != 0u);

    const uint64_t free_before = physical_memory_free_pages();
    atomic_store_explicit(&failures, 0u, memory_order_relaxed);
    atomic_store_explicit(&start_gate, 0u, memory_order_relaxed);

    for (uint32_t i = 0u; i < WORKER_COUNT; ++i) {
        args[i].id = i;
        CHECK(pthread_create(&workers[i], NULL, allocator_worker,
                             &args[i]) == 0);
    }

    atomic_store_explicit(&start_gate, 1u, memory_order_release);
    for (uint32_t i = 0u; i < WORKER_COUNT; ++i)
        CHECK(pthread_join(workers[i], NULL) == 0);

    const uint32_t released_users =
        atomic_load_explicit(&freed_user_page_count, memory_order_acquire);
    CHECK(released_users <= USER_ALLOCATION_CAPACITY);
    for (uint32_t i = 0u; i < released_users; ++i) {
        const int mappable =
            physical_page_is_user_mappable(freed_user_pages[i]);
        const int allocated =
            physical_page_is_allocated(freed_user_pages[i]);
        if (mappable || allocated) {
            fprintf(stderr,
                    "PMM user final-free mismatch: index=%u page=0x%llx "
                    "mappable=%d allocated=%d\\n",
                    i, (unsigned long long)freed_user_pages[i],
                    mappable, allocated);
            fail_test(&user_failures);
        }
    }
    const uint32_t failure_count =
        atomic_load_explicit(&failures, memory_order_relaxed);
    if (failure_count != 0u) {
        fprintf(stderr,
                "PMM stress failures: invalid_claims=%u duplicate_claims=%u "
                "invalid_releases=%u allocation_failures=%u "
                "metadata_failures=%u user_failures=%u\n",
                atomic_load_explicit(&invalid_claims, memory_order_relaxed),
                atomic_load_explicit(&duplicate_claims, memory_order_relaxed),
                atomic_load_explicit(&invalid_releases, memory_order_relaxed),
                atomic_load_explicit(&allocation_failures, memory_order_relaxed),
                atomic_load_explicit(&metadata_failures, memory_order_relaxed),
                atomic_load_explicit(&user_failures, memory_order_relaxed));
    }
    CHECK(failure_count == 0u);
    CHECK(physical_memory_free_pages() == free_before);
    for (uint32_t i = 0u; i < ACTIVE_WORDS; ++i)
        CHECK(atomic_load_explicit(&active_pages[i],
                                   memory_order_relaxed) == 0u);

    /* Contiguous and bounded allocation paths share the same PMM lock. */
    uint64_t contiguous = physical_page_alloc_contiguous(4u, 8u);
    CHECK(contiguous != 0u);
    CHECK(((contiguous / PROSENJIT_PAGE_SIZE) & 7u) == 0u);
    for (uint32_t i = 0u; i < 4u; ++i)
        CHECK(physical_page_is_allocated(
                  contiguous + (uint64_t)i * PROSENJIT_PAGE_SIZE) == 1);
    CHECK(physical_page_free_contiguous(contiguous, 4u) == 0);

    contiguous = physical_page_alloc_contiguous_below(
        4u, 4u, 128ULL * 1024ULL * 1024ULL);
    CHECK(contiguous != 0u);
    CHECK(contiguous + 4u * PROSENJIT_PAGE_SIZE <=
          128ULL * 1024ULL * 1024ULL);
    CHECK(physical_page_free_contiguous(contiguous, 4u) == 0);

    const uint64_t failures_before_selftest =
        physical_memory_failed_allocations();
    CHECK(failures_before_selftest == 0u);
    CHECK(physical_memory_selftest() == 0);
    CHECK(physical_memory_free_pages() == free_before);
    /*
     * The invariant self-test intentionally performs two invalid contiguous
     * allocation requests and expects both to fail closed.
     */
    CHECK(physical_memory_failed_allocations() ==
          failures_before_selftest + 2u);

    puts("PMM concurrent allocator tests passed (8 threads, duplicate-allocation guard, user and contiguous paths).");
    return 0;
}
