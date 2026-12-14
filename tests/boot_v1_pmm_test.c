#include "abi/boot.h"
#include "memory.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define HANDOFF_PHYS 0x200000ULL
#define MODULE_PHYS  0x300000ULL
#define RSDP_PHYS    0x350000ULL
#define PAGE         4096ULL
#define GIB          (1024ULL * 1024ULL * 1024ULL)
#define RAM_LIMIT    (64ULL * GIB)

static uint8_t block[512] __attribute__((aligned(8)));

static void put_map(struct pros_boot_v1_mmap_entry *m, unsigned i,
                    uint64_t base, uint64_t length, uint32_t type)
{
    m[i].base = base;
    m[i].length = length;
    m[i].type = type;
    m[i].attributes = 0u;
}

static int make_valid_view(struct pros_boot_v1_view *view)
{
    struct pros_boot_v1_header *h = (struct pros_boot_v1_header *)block;
    struct pros_boot_v1_mmap_entry *m =
        (struct pros_boot_v1_mmap_entry *)(block + 128u);
    struct pros_boot_v1_module_entry *mod =
        (struct pros_boot_v1_module_entry *)(block + 392u);

    memset(block, 0, sizeof(block));
    h->magic = PROSENJIT_BOOT_V1_MAGIC;
    h->version = PROSENJIT_BOOT_V1_VERSION;
    h->header_size = PROSENJIT_BOOT_V1_HEADER_SIZE;
    h->total_size = 416u;
    h->self_phys = HANDOFF_PHYS;
    h->mmap_offset = 128u;
    h->mmap_count = 11u;
    h->mmap_entry_size = sizeof(*m);
    h->modules_offset = 392u;
    h->modules_count = 1u;
    h->module_entry_size = sizeof(*mod);
    h->acpi_rsdp_phys = RSDP_PHYS;
    h->acpi_rsdp_size = 36u;

    put_map(m, 0u, 0x100000u, 0x100000u, PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 1u, HANDOFF_PHYS, PAGE, 2u);
    put_map(m, 2u, 0x201000u, 0x0ff000u, PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 3u, MODULE_PHYS, PAGE, 2u);
    put_map(m, 4u, 0x301000u, 0x04f000u, PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 5u, RSDP_PHYS, PAGE, 2u);
    put_map(m, 6u, 0x351000u, 0x0af000u, PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 7u, GIB, 2ULL * 1024ULL * 1024ULL,
            PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 8u, GIB + 2ULL * 1024ULL * 1024ULL,
            2ULL * 1024ULL * 1024ULL, 2u);
    put_map(m, 9u, GIB + 4ULL * 1024ULL * 1024ULL,
            4ULL * 1024ULL * 1024ULL, PROSENJIT_BOOT_MEMORY_USABLE);
    put_map(m, 10u, RAM_LIMIT - PAGE, PAGE,
            PROSENJIT_BOOT_MEMORY_USABLE);

    mod->start = MODULE_PHYS;
    mod->length = PAGE;
    mod->type = PROSENJIT_BOOT_MODULE_INITRAMFS;
    mod->flags = 0u;

    return pros_boot_v1_parse_with_limit(block, sizeof(block), HANDOFF_PHYS,
                                         1ULL << 36, view);
}

static int is_usable_page(uint64_t p)
{
    if (p >= 0x100000u && p < HANDOFF_PHYS) return 1;
    if (p >= 0x201000u && p < MODULE_PHYS) return 1;
    if (p >= 0x301000u && p < RSDP_PHYS) return 1;
    if (p >= 0x351000u && p < 0x400000u) return 1;
    if (p >= GIB && p < GIB + 2ULL * 1024ULL * 1024ULL) return 1;
    if (p >= GIB + 4ULL * 1024ULL * 1024ULL &&
        p < GIB + 8ULL * 1024ULL * 1024ULL) return 1;
    if (p == RAM_LIMIT - PAGE) return 1;
    return 0;
}

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

struct mb2_mmap_entry_test {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
} __attribute__((packed));

struct mb2_mmap_tag_test {
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
    struct mb2_mmap_entry_test entries[2];
} __attribute__((packed));

struct mb2_end_tag_test {
    uint32_t type;
    uint32_t size;
} __attribute__((packed));

static uint8_t legacy_mbi[80] __attribute__((aligned(8)));

static int test_legacy_reserved_wins(void)
{
    memset(legacy_mbi, 0, sizeof(legacy_mbi));
    uint32_t total_size = sizeof(legacy_mbi);
    memcpy(legacy_mbi, &total_size, sizeof(total_size));

    struct mb2_mmap_tag_test *tag =
        (struct mb2_mmap_tag_test *)(legacy_mbi + 8u);
    tag->type = 6u;
    tag->size = sizeof(*tag);
    tag->entry_size = sizeof(struct mb2_mmap_entry_test);
    tag->entry_version = 0u;
    /* Deliberately publish the reserved record before the usable record. */
    tag->entries[0].base = GIB + 2ULL * 1024ULL * 1024ULL;
    tag->entries[0].length = 1024ULL * 1024ULL;
    tag->entries[0].type = 2u;
    tag->entries[1].base = GIB;
    tag->entries[1].length = 4ULL * 1024ULL * 1024ULL;
    tag->entries[1].type = 1u;

    struct mb2_end_tag_test *end =
        (struct mb2_end_tag_test *)(legacy_mbi + 8u + sizeof(*tag));
    end->type = 0u;
    end->size = sizeof(*end);

    CHECK(physical_memory_init((uint64_t)(uintptr_t)legacy_mbi) == 0);
    CHECK(physical_page_is_managed(GIB));
    CHECK(physical_page_is_managed(GIB + 2ULL * 1024ULL * 1024ULL - PAGE));
    CHECK(!physical_page_is_managed(GIB + 2ULL * 1024ULL * 1024ULL));
    CHECK(!physical_page_is_managed(GIB + 3ULL * 1024ULL * 1024ULL - PAGE));
    CHECK(physical_page_is_managed(GIB + 3ULL * 1024ULL * 1024ULL));

    /* An overflowing usable interval must fail closed, not expose the tail. */
    tag->entries[1].length = UINT64_MAX;
    CHECK(physical_memory_init((uint64_t)(uintptr_t)legacy_mbi) != 0);
    CHECK(!physical_page_is_managed(GIB));
    return 0;
}

int main(void)
{
    struct pros_boot_v1_view view;
    CHECK(make_valid_view(&view) == 0);
    CHECK(physical_memory_init_from_boot_v1(&view, HANDOFF_PHYS) == 0);
    CHECK(physical_memory_total_pages() != 0u);

    /* A malformed borrowed view must be rejected before allocator state is
     * reset. Keep free pages outstanding so an accidental reset is visible. */
    uint64_t before_invalid = physical_memory_free_pages();
    ((struct pros_boot_v1_mmap_entry *)(block + 128u))[2].base =
        ((struct pros_boot_v1_mmap_entry *)(block + 128u))[1].base;
    CHECK(physical_memory_init_from_boot_v1(&view, HANDOFF_PHYS) != 0);
    CHECK(physical_memory_free_pages() == before_invalid);

    /* Restore the valid handoff and reinitialize for exhaustive allocation. */
    CHECK(make_valid_view(&view) == 0);
    CHECK(physical_memory_init_from_boot_v1(&view, HANDOFF_PHYS) == 0);

    uint64_t dma_low = physical_page_alloc_contiguous_below(3u, 4u, GIB);
    CHECK(dma_low != 0u && dma_low < GIB &&
          dma_low + 3u * PAGE <= GIB);
    CHECK(physical_page_free_contiguous(dma_low, 3u) == 0);

    uint64_t allocated = 0u;
    for (;;) {
        uint64_t p = physical_page_alloc();
        if (p == 0u) break;
        CHECK((p & (PAGE - 1u)) == 0u);
        CHECK(is_usable_page(p));
        CHECK(p != HANDOFF_PHYS);
        CHECK(p != MODULE_PHYS);
        CHECK(p != RSDP_PHYS);
        ++allocated;
    }
    CHECK(allocated < physical_memory_total_pages());
    CHECK(physical_memory_free_pages() ==
          physical_memory_total_pages() - allocated);
    /* High RAM is tracked but cannot be allocated before direct-map activation. */
    CHECK(physical_page_alloc() == 0u);
    CHECK(physical_page_is_managed(GIB));
    uint64_t extent_pages = 0u;
    CHECK(physical_memory_extent_managed_pages(
              GIB, 2ULL * 1024ULL * 1024ULL, &extent_pages) == 0);
    CHECK(extent_pages == 512u);
    CHECK(physical_memory_extent_managed_pages(
              GIB + 2ULL * 1024ULL * 1024ULL,
              2ULL * 1024ULL * 1024ULL, &extent_pages) == 0);
    CHECK(extent_pages == 0u);
    CHECK(physical_memory_extent_managed_pages(
              RAM_LIMIT - 2ULL * 1024ULL * 1024ULL,
              2ULL * 1024ULL * 1024ULL, &extent_pages) == 0);
    CHECK(extent_pages == 1u);
    CHECK(physical_memory_extent_managed_pages(
              RAM_LIMIT - PAGE, 2ULL * PAGE, &extent_pages) != 0);
    CHECK(!physical_page_is_managed(GIB + 2ULL * 1024ULL * 1024ULL));
    CHECK(physical_page_is_managed(GIB + 4ULL * 1024ULL * 1024ULL));
    CHECK(!physical_page_is_managed(GIB + 8ULL * 1024ULL * 1024ULL));
    CHECK(physical_page_is_managed(RAM_LIMIT - PAGE));
    CHECK(physical_memory_enable_high_allocations() == 0);
    /* DMA remains below 1 GiB even when all available pages are high RAM. */
    CHECK(physical_page_alloc_contiguous_below(1u, 1u, GIB) == 0u);
    uint64_t user_high = physical_page_alloc_user();
    CHECK(user_high == GIB);
    CHECK(physical_page_is_user_mappable(user_high));
    physical_page_free(user_high);
    uint64_t user_run = physical_page_alloc_user_contiguous(2u, 2u);
    CHECK(user_run == GIB && (user_run & (2u * PAGE - 1u)) == 0u);
    CHECK(physical_page_is_user_mappable(user_run));
    CHECK(physical_page_is_user_mappable(user_run + PAGE));
    CHECK(physical_page_free_contiguous(user_run, 2u) == 0);
    uint64_t high = physical_page_alloc();
    CHECK(high == GIB);
    CHECK(is_usable_page(high));
    physical_page_free(high);

    /* Contiguous allocation, fragmentation, reuse and full exhaustion. */
    uint64_t run = physical_page_alloc_contiguous(4u, 1u);
    CHECK(run == GIB);
    uint64_t fragment_a = physical_page_alloc();
    uint64_t fragment_b = physical_page_alloc();
    CHECK(fragment_a == GIB + 4u * PAGE);
    CHECK(fragment_b == GIB + 5u * PAGE);
    physical_page_free(fragment_a);
    CHECK(physical_page_alloc() == fragment_a);
    while (physical_page_alloc() != 0u) { }
    CHECK(physical_memory_free_pages() == 0u);
    CHECK(physical_page_free_contiguous(run, 4u) == 0);
    CHECK(physical_memory_free_pages() == 4u);
    CHECK(physical_page_alloc_contiguous(4u, 1u) == run);
    CHECK(physical_page_free_contiguous(run, 4u) == 0);
    CHECK(physical_memory_free_pages() == 4u);

    CHECK(test_legacy_reserved_wins() == 0);
    puts("Boot Protocol v1/Multiboot2 64-GiB PMM reservation tests passed.");
    return 0;
}
