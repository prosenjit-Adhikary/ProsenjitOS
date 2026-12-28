#include "memory.h"
#include "abi/boot.h"
#include "include/ticket_lock.h"

#define MULTIBOOT2_TAG_END 0u
#define MULTIBOOT2_TAG_MMAP 6u
#define MULTIBOOT2_MEMORY_AVAILABLE 1u

#define MAX_PAGES (PROSENJIT_PHYS_LIMIT / PROSENJIT_PAGE_SIZE)
#define BOOTSTRAP_PHYS_LIMIT (1ULL << 30)
#define BOOTSTRAP_MAX_PAGES (BOOTSTRAP_PHYS_LIMIT / PROSENJIT_PAGE_SIZE)
#define BITMAP_WORDS ((MAX_PAGES + 63ULL) / 64ULL)

struct multiboot_tag {
    uint32_t type;
    uint32_t size;
};

struct multiboot_tag_mmap {
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
};

struct multiboot_mmap_entry {
    uint64_t base_addr;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
};

extern char __kernel_start[];
extern char __kernel_end[];

static uint64_t page_bitmap[BITMAP_WORDS];
/* managed_bitmap distinguishes allocator-owned pages from permanently reserved pages. */
static uint64_t managed_bitmap[BITMAP_WORDS];
/* Only explicitly user-allocated pages may be mapped into CPL3. */
static uint64_t user_bitmap[BITMAP_WORDS];
static uint64_t total_pages;
static uint64_t free_pages;
static uint64_t failed_allocations;
/* High pages are tracked at boot but stay unavailable until the RAM direct map is live. */
static uint64_t allocation_limit = BOOTSTRAP_PHYS_LIMIT;
static uint64_t allocation_hint_page;
/*
 * PMM metadata is shared by all CPUs. Every runtime public PMM operation
 * serializes its metadata access with pmm_lock. Initialization remains
 * boot-only, before any AP is published online.
 *
 * The current paging implementation has no page-table mutation lock: paging
 * callers use these public PMM wrappers directly. Before adding a paging lock,
 * its nesting order and all allocation/rollback paths must be audited and
 * documented; do not assume a paging_lock -> pmm_lock order exists today.
 */
static struct pros_ticket_lock pmm_lock = PROS_TICKET_LOCK_INITIALIZER;

static inline void bitmap_set(uint64_t page) {
    page_bitmap[page >> 6] |= 1ULL << (page & 63ULL);
}

static inline void bitmap_clear(uint64_t page) {
    page_bitmap[page >> 6] &= ~(1ULL << (page & 63ULL));
}

static inline int bitmap_test(uint64_t page) {
    return (page_bitmap[page >> 6] & (1ULL << (page & 63ULL))) != 0;
}

static inline void managed_set(uint64_t page) {
    managed_bitmap[page >> 6] |= 1ULL << (page & 63ULL);
}

static inline void managed_clear(uint64_t page) {
    managed_bitmap[page >> 6] &= ~(1ULL << (page & 63ULL));
}

static inline int managed_test(uint64_t page) {
    return (managed_bitmap[page >> 6] & (1ULL << (page & 63ULL))) != 0;
}

/*
 * Keep the kernel freestanding: GCC may lower __builtin_popcountll() to
 * the external libgcc helper __popcountdi2 when the target lacks POPCNT.
 * The kernel is linked with -nostdlib and deliberately does not depend on
 * libgcc, so use a local implementation instead.
 */
static inline uint64_t bitmap_popcount64(uint64_t value) {
    value = value - ((value >> 1) & 0x5555555555555555ULL);
    value = (value & 0x3333333333333333ULL) +
            ((value >> 2) & 0x3333333333333333ULL);
    value = (value + (value >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (value * 0x0101010101010101ULL) >> 56;
}

static inline uint64_t bitmap_ctz64(uint64_t value) {
    uint64_t count = 0;
    while ((value & 1ULL) == 0) {
        value >>= 1;
        ++count;
    }
    return count;
}

static void reserve_range(uint64_t base, uint64_t length) {
    if (length == 0 || base >= PROSENJIT_PHYS_LIMIT) return;

    uint64_t end = base + length;
    if (end < base || end > PROSENJIT_PHYS_LIMIT) end = PROSENJIT_PHYS_LIMIT;

    uint64_t first = base / PROSENJIT_PAGE_SIZE;
    uint64_t last = (end + PROSENJIT_PAGE_SIZE - 1ULL) / PROSENJIT_PAGE_SIZE;
    if (last > MAX_PAGES) last = MAX_PAGES;

    for (uint64_t page = first; page < last; ++page) {
        if (managed_test(page)) {
            managed_clear(page);
            if (bitmap_test(page)) {
                bitmap_clear(page);
                if (free_pages != 0) --free_pages;
            }
        }
    }
}

static int mark_available(uint64_t base, uint64_t length) {
    if (length == 0u || base >= PROSENJIT_PHYS_LIMIT) return 0;

    uint64_t end = base + length;
    if (end < base) return -1;
    if (end > PROSENJIT_PHYS_LIMIT) end = PROSENJIT_PHYS_LIMIT;

    uint64_t first = (base + PROSENJIT_PAGE_SIZE - 1ULL) / PROSENJIT_PAGE_SIZE;
    uint64_t last = end / PROSENJIT_PAGE_SIZE;
    if (last > MAX_PAGES) last = MAX_PAGES;

    for (uint64_t page = first; page < last; ++page) {
        if (!managed_test(page)) managed_set(page);
        if (!bitmap_test(page)) {
            bitmap_set(page);
            ++free_pages;
        }
    }
    return 0;
}

/* Boot-only: finish all allocator map construction before AP publication. */
int physical_memory_init(uint64_t multiboot_info_address) {
    for (uint64_t i = 0; i < BITMAP_WORDS; ++i) {
        page_bitmap[i] = 0;
        managed_bitmap[i] = 0;
        user_bitmap[i] = 0;
    }
    total_pages = 0;
    free_pages = 0;
    failed_allocations = 0;
    allocation_limit = BOOTSTRAP_PHYS_LIMIT;
    allocation_hint_page = 0u;

    if (multiboot_info_address == 0) return -1;

    uint32_t total_size = *(const uint32_t *)(uintptr_t)multiboot_info_address;
    if (total_size < 16u || total_size > (16u * 1024u * 1024u)) return -2;
    if (multiboot_info_address > UINT64_MAX - (uint64_t)total_size)
        return -2;

    uint64_t current = multiboot_info_address + 8ULL;
    uint64_t end = multiboot_info_address + (uint64_t)total_size;

    while (current <= end && end - current >= 8ULL) {
        const struct multiboot_tag *tag = (const struct multiboot_tag *)(uintptr_t)current;
        if (tag->type == MULTIBOOT2_TAG_END) break;
        if (tag->size < 8u || current + tag->size > end) return -3;

        if (tag->type == MULTIBOOT2_TAG_MMAP) {
            const struct multiboot_tag_mmap *mmap =
                (const struct multiboot_tag_mmap *)tag;
            if (mmap->size < 16u || mmap->entry_size < 24u) return -4;

            uint64_t entries_start = current + 16ULL;
            uint64_t entries_end = current + mmap->size;

            for (uint64_t p = entries_start;
                 p <= entries_end &&
                 entries_end - p >= mmap->entry_size;
                 p += mmap->entry_size) {
                const struct multiboot_mmap_entry *entry =
                    (const struct multiboot_mmap_entry *)(uintptr_t)p;
                if (entry->type == MULTIBOOT2_MEMORY_AVAILABLE &&
                    mark_available(entry->base_addr, entry->length) != 0)
                    return -5;
            }
        }

        uint64_t next = current + (uint64_t)tag->size;
        if (next > UINT64_MAX - 7ULL)
            return -3;
        current = (next + 7ULL) & ~7ULL;
    }

    /*
     * Reserved-wins normalization for the legacy Multiboot2 adapter:
     * first admit type-1 RAM, then subtract every non-usable/unknown range.
     * This second pass makes descriptor order irrelevant and ensures the
     * direct-map bitmap cannot expose a firmware hole as ordinary RAM.
     */
    current = multiboot_info_address + 8ULL;
    while (current <= end && end - current >= 8ULL) {
        const struct multiboot_tag *tag =
            (const struct multiboot_tag *)(uintptr_t)current;
        if (tag->type == MULTIBOOT2_TAG_END) break;
        if (tag->size < 8u || current + tag->size > end) return -3;
        if (tag->type == MULTIBOOT2_TAG_MMAP) {
            const struct multiboot_tag_mmap *mmap =
                (const struct multiboot_tag_mmap *)tag;
            if (mmap->size < 16u || mmap->entry_size < 24u) return -4;
            uint64_t entries_start = current + 16ULL;
            uint64_t entries_end = current + mmap->size;
            for (uint64_t p = entries_start;
                 p <= entries_end && entries_end - p >= mmap->entry_size;
                 p += mmap->entry_size) {
                const struct multiboot_mmap_entry *entry =
                    (const struct multiboot_mmap_entry *)(uintptr_t)p;
                if (entry->type != MULTIBOOT2_MEMORY_AVAILABLE)
                    reserve_range(entry->base_addr, entry->length);
            }
        }
        uint64_t next = current + (uint64_t)tag->size;
        if (next > UINT64_MAX - 7ULL) return -3;
        current = (next + 7ULL) & ~7ULL;
    }

    /*
     * Keep low memory and all boot/kernel storage unavailable to the allocator.
     * PMM records usable RAM through 64 GiB, but the bootstrap page tables
     * expose only the first 1 GiB. Allocation stays in that window until the
     * post-paging high-memory gate is opened.
     */
    reserve_range(0, 0x100000ULL);
    reserve_range((uint64_t)(uintptr_t)__kernel_start,
                  (uint64_t)((uintptr_t)__kernel_end - (uintptr_t)__kernel_start));

    /* The Multiboot information structure must remain readable by the kernel. */
    reserve_range(multiboot_info_address, total_size);

    /* Report the number of pages currently managed after reservations. */
    total_pages = 0;
    for (uint64_t word = 0; word < BITMAP_WORDS; ++word)
        total_pages += bitmap_popcount64(managed_bitmap[word]);
    return free_pages != 0 ? 0 : -5;
}

/*
 * Initialize the allocator from a fully validated Boot Protocol v1 view.
 * The v1 parser guarantees sorted, non-overlapping descriptors and verifies
 * ownership of the handoff, modules, and copied ACPI RSDP. PMM metadata tracks
 * usable pages through 64 GiB, while allocation remains capped to the 1-GiB
 * bootstrap window until paging installs the RAM-only direct map.
 */
/* Boot-only: finish all allocator map construction before AP publication. */
int physical_memory_init_from_boot_v1(const struct pros_boot_v1_view *view,
                                      uint64_t handoff_physical_address) {
    if (!view || !view->header || !view->mmap ||
        view->header->mmap_count == 0u ||
        view->header->mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        view->header->modules_count > PROSENJIT_BOOT_V1_MAX_MODULES ||
        (view->header->modules_count != 0u && !view->modules) ||
        handoff_physical_address != view->header->self_phys ||
        view->header->total_size < PROSENJIT_BOOT_V1_HEADER_SIZE ||
        handoff_physical_address > UINT64_MAX - view->header->total_size)
        return -1;

    /* Validate the complete borrowed view before mutating allocator state. */
    uint64_t previous_end = 0u;
    for (uint32_t i = 0u; i < view->header->mmap_count; ++i) {
        uint64_t end = view->mmap[i].base + view->mmap[i].length;
        if (!view->mmap[i].length || end < view->mmap[i].base ||
            view->mmap[i].attributes != 0u ||
            (i != 0u && view->mmap[i].base < previous_end))
            return -2;
        previous_end = end;
    }
    for (uint32_t i = 0u; i < view->header->modules_count; ++i) {
        uint64_t end = view->modules[i].start + view->modules[i].length;
        if (!view->modules[i].start || !view->modules[i].length ||
            end < view->modules[i].start)
            return -3;
    }

    for (uint64_t i = 0u; i < BITMAP_WORDS; ++i) {
        page_bitmap[i] = 0u;
        managed_bitmap[i] = 0u;
        user_bitmap[i] = 0u;
    }
    total_pages = 0u;
    free_pages = 0u;
    failed_allocations = 0u;
    allocation_limit = BOOTSTRAP_PHYS_LIMIT;
    allocation_hint_page = 0u;

    /* Only explicitly usable records enter the allocator. Every other type,
     * unknown type, and every gap remains unavailable by construction. */
    for (uint32_t i = 0u; i < view->header->mmap_count; ++i) {
        if (view->mmap[i].type == PROSENJIT_BOOT_MEMORY_USABLE &&
            mark_available(view->mmap[i].base, view->mmap[i].length) != 0)
            return -4;
    }

    reserve_range(0u, 0x100000u);
    reserve_range((uint64_t)(uintptr_t)__kernel_start,
                  (uint64_t)((uintptr_t)__kernel_end -
                             (uintptr_t)__kernel_start));
    reserve_range(handoff_physical_address, view->header->total_size);

    for (uint32_t i = 0u; i < view->header->modules_count; ++i)
        reserve_range(view->modules[i].start, view->modules[i].length);
    if (view->header->acpi_rsdp_size != 0u)
        reserve_range(view->header->acpi_rsdp_phys,
                      view->header->acpi_rsdp_size);
    if (view->header->framebuffer_size != 0u)
        reserve_range(view->header->framebuffer_phys,
                      view->header->framebuffer_size);

    for (uint64_t word = 0u; word < BITMAP_WORDS; ++word)
        total_pages += bitmap_popcount64(managed_bitmap[word]);
    return free_pages != 0u ? 0 : -5;
}

/* Call only after paging has installed and verified the complete RAM direct map. */
static int physical_memory_enable_high_allocations_impl(void) {
    if (allocation_limit != BOOTSTRAP_PHYS_LIMIT)
        return -1;
    allocation_limit = PROSENJIT_PHYS_LIMIT;
    uint64_t high_free_pages = 0u;
    uint64_t first_high_word = BOOTSTRAP_MAX_PAGES / 64ULL;
    for (uint64_t word = first_high_word; word < BITMAP_WORDS; ++word)
        high_free_pages += bitmap_popcount64(page_bitmap[word]);
    allocation_hint_page = high_free_pages != 0u ? BOOTSTRAP_MAX_PAGES : 0u;
    return 0;
}

static uint64_t physical_page_alloc_impl(void) {
    uint64_t page_limit = allocation_limit / PROSENJIT_PAGE_SIZE;
    uint64_t word_count = (page_limit + 63ULL) / 64ULL;
    uint64_t start_word = allocation_hint_page >> 6;
    uint64_t start_bit = allocation_hint_page & 63ULL;

    /* Search from the hint to the end, then wrap once to the beginning. */
    for (uint64_t pass = 0u; pass < 2u; ++pass) {
        uint64_t first = pass == 0u ? start_word : 0u;
        uint64_t last = pass == 0u ? word_count : start_word + 1u;
        for (uint64_t word = first; word < last; ++word) {
            uint64_t bits = page_bitmap[word];
            if (pass == 0u && word == start_word && start_bit != 0u)
                bits &= (~0ULL << start_bit);
            if (pass == 1u && word == start_word) {
                if (start_bit == 0u) bits = 0u;
                else bits &= ((1ULL << start_bit) - 1ULL);
            }
            if (bits == 0u) continue;
            uint64_t page = (word << 6) + bitmap_ctz64(bits);
            if (page >= page_limit || page >= MAX_PAGES) continue;
            bitmap_clear(page);
            --free_pages;
            allocation_hint_page = page + 1u;
            if (allocation_hint_page >= page_limit) allocation_hint_page = 0u;
            return page * PROSENJIT_PAGE_SIZE;
        }
    }
    ++failed_allocations;
    return 0u;
}

static uint64_t physical_page_alloc_contiguous_bounded(
    uint64_t page_count, uint64_t alignment_pages, uint64_t exclusive_limit) {
    if (exclusive_limit > allocation_limit) exclusive_limit = allocation_limit;
    uint64_t allocation_pages = exclusive_limit / PROSENJIT_PAGE_SIZE;
    if (page_count == 0u || page_count > allocation_pages ||
        alignment_pages == 0u || alignment_pages > allocation_pages ||
        (alignment_pages & (alignment_pages - 1u)) != 0u) {
        ++failed_allocations;
        return 0u;
    }
    if (page_count > free_pages) {
        ++failed_allocations;
        return 0u;
    }
    for (uint64_t start = 0u; start <= allocation_pages - page_count;) {
        uint64_t remainder = start & (alignment_pages - 1u);
        if (remainder != 0u) {
            uint64_t adjustment = alignment_pages - remainder;
            if (start > allocation_pages - adjustment) break;
            start += adjustment;
            continue;
        }
        uint64_t offset = 0u;
        while (offset < page_count) {
            uint64_t page = start + offset;
            if (!managed_test(page) || !bitmap_test(page)) break;
            ++offset;
        }
        if (offset == page_count) {
            for (uint64_t i = 0u; i < page_count; ++i) {
                uint64_t page = start + i;
                bitmap_clear(page);
                user_bitmap[page >> 6] &= ~(1ULL << (page & 63ULL));
            }
            free_pages -= page_count;
            return start * PROSENJIT_PAGE_SIZE;
        }
        start += offset + 1u;
    }
    ++failed_allocations;
    return 0u;
}

static uint64_t physical_page_alloc_contiguous_impl(uint64_t page_count,
                                                     uint64_t alignment_pages) {
    return physical_page_alloc_contiguous_bounded(
        page_count, alignment_pages, allocation_limit);
}

static uint64_t physical_page_alloc_contiguous_below_impl(uint64_t page_count,
                                                           uint64_t alignment_pages,
                                                           uint64_t exclusive_limit) {
    if (exclusive_limit == 0u ||
        (exclusive_limit & (PROSENJIT_PAGE_SIZE - 1u)) != 0u) {
        ++failed_allocations;
        return 0u;
    }
    return physical_page_alloc_contiguous_bounded(
        page_count, alignment_pages, exclusive_limit);
}

static int physical_page_free_contiguous_impl(uint64_t physical_address,
                                               uint64_t page_count) {
    if (page_count == 0u ||
        (physical_address & (PROSENJIT_PAGE_SIZE - 1u)) != 0u)
        return -1;

    uint64_t first = physical_address / PROSENJIT_PAGE_SIZE;
    if (first >= MAX_PAGES || page_count > MAX_PAGES - first)
        return -1;

    /* Validate the complete range before mutating any allocator state. */
    for (uint64_t i = 0u; i < page_count; ++i) {
        uint64_t page = first + i;
        if (!managed_test(page) || bitmap_test(page))
            return -1;
    }

    for (uint64_t i = 0u; i < page_count; ++i) {
        uint64_t page = first + i;
        user_bitmap[page >> 6] &= ~(1ULL << (page & 63ULL));
        bitmap_set(page);
        if (page < allocation_hint_page &&
            (allocation_limit == BOOTSTRAP_PHYS_LIMIT ||
             page >= BOOTSTRAP_MAX_PAGES))
            allocation_hint_page = page;
    }
    free_pages += page_count;
    return 0;
}

static uint64_t physical_page_alloc_user_impl(void) {
    uint64_t physical = physical_page_alloc_impl();
    if (!physical) return 0;
    uint64_t page = physical / PROSENJIT_PAGE_SIZE;
    user_bitmap[page >> 6] |= 1ULL << (page & 63ULL);
    return physical;
}

static int physical_page_is_allocated_impl(uint64_t physical_address) {
    if ((physical_address & (PROSENJIT_PAGE_SIZE - 1ULL)) != 0)
        return 0;
    uint64_t page = physical_address / PROSENJIT_PAGE_SIZE;
    if (page >= MAX_PAGES || !managed_test(page))
        return 0;
    return !bitmap_test(page);
}

static int physical_page_is_user_mappable_impl(uint64_t physical_address) {
    if ((physical_address & (PROSENJIT_PAGE_SIZE - 1ULL)) != 0)
        return 0;
    uint64_t page = physical_address / PROSENJIT_PAGE_SIZE;
    if (page >= MAX_PAGES || !managed_test(page) || bitmap_test(page))
        return 0;
    return (user_bitmap[page >> 6] & (1ULL << (page & 63ULL))) != 0;
}

static void physical_page_free_impl(uint64_t physical_address) {
    if ((physical_address & (PROSENJIT_PAGE_SIZE - 1ULL)) != 0) return;

    uint64_t page = physical_address / PROSENJIT_PAGE_SIZE;
    if (page >= MAX_PAGES || !managed_test(page) || bitmap_test(page)) return;

    user_bitmap[page >> 6] &= ~(1ULL << (page & 63ULL));
    bitmap_set(page);
    if (page < allocation_hint_page &&
        (allocation_limit == BOOTSTRAP_PHYS_LIMIT ||
         page >= BOOTSTRAP_MAX_PAGES))
        allocation_hint_page = page;
    ++free_pages;
}

static int physical_memory_extent_managed_pages_impl(uint64_t physical_base,
                                                      uint64_t length,
                                                      uint64_t *managed_count) {
    if (!managed_count || length == 0u ||
        (physical_base & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        (length & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        physical_base >= PROSENJIT_PHYS_LIMIT ||
        length > PROSENJIT_PHYS_LIMIT - physical_base)
        return -1;

    uint64_t first_page = physical_base / PROSENJIT_PAGE_SIZE;
    uint64_t page_count = length / PROSENJIT_PAGE_SIZE;
    uint64_t end_page = first_page + page_count;
    uint64_t first_word = first_page >> 6;
    uint64_t last_word = (end_page - 1u) >> 6;
    uint64_t count = 0u;

    for (uint64_t word = first_word; word <= last_word; ++word) {
        uint64_t low_bit = word == first_word ? (first_page & 63u) : 0u;
        uint64_t high_bit = word == last_word
                                ? (((end_page - 1u) & 63u) + 1u)
                                : 64u;
        uint64_t mask = ~0ULL << low_bit;
        if (high_bit < 64u)
            mask &= (1ULL << high_bit) - 1u;
        count += bitmap_popcount64(managed_bitmap[word] & mask);
    }
    *managed_count = count;
    return 0;
}

static int physical_page_is_managed_impl(uint64_t physical_address) {
    if ((physical_address & (PROSENJIT_PAGE_SIZE - 1ULL)) != 0u)
        return 0;
    uint64_t page = physical_address / PROSENJIT_PAGE_SIZE;
    return page < MAX_PAGES && managed_test(page);
}

static uint64_t physical_memory_total_pages_impl(void) {
    return total_pages;
}

static uint64_t physical_memory_free_pages_impl(void) {
    return free_pages;
}

static uint64_t physical_memory_failed_allocations_impl(void) {
    return failed_allocations;
}


static int physical_memory_selftest_impl(void);


/*
 * Public PMM entry points serialize allocator metadata across CPUs and
 * restore the caller's exact local IF state. Impl helpers are used only while
 * pmm_lock is already held; never call a public wrapper from a locked helper.
 */
int physical_memory_enable_high_allocations(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int rc = physical_memory_enable_high_allocations_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return rc;
}

uint64_t physical_page_alloc(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_page_alloc_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

uint64_t physical_page_alloc_contiguous(uint64_t page_count,
                                        uint64_t alignment_pages)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result =
        physical_page_alloc_contiguous_impl(page_count, alignment_pages);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

uint64_t physical_page_alloc_contiguous_below(uint64_t page_count,
                                              uint64_t alignment_pages,
                                              uint64_t exclusive_limit)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_page_alloc_contiguous_below_impl(
        page_count, alignment_pages, exclusive_limit);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_page_free_contiguous(uint64_t physical_address,
                                  uint64_t page_count)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_page_free_contiguous_impl(physical_address,
                                                    page_count);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

uint64_t physical_page_alloc_user(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_page_alloc_user_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_page_is_allocated(uint64_t physical_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_page_is_allocated_impl(physical_address);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_page_is_managed(uint64_t physical_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_page_is_managed_impl(physical_address);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_memory_extent_managed_pages(uint64_t physical_base,
                                         uint64_t length,
                                         uint64_t *managed_count)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_memory_extent_managed_pages_impl(
        physical_base, length, managed_count);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_page_is_user_mappable(uint64_t physical_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_page_is_user_mappable_impl(physical_address);
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

void physical_page_free(uint64_t physical_address)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    physical_page_free_impl(physical_address);
    pros_ticket_lock_release(&pmm_lock, irq);
}

uint64_t physical_memory_total_pages(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_memory_total_pages_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

uint64_t physical_memory_free_pages(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_memory_free_pages_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

uint64_t physical_memory_failed_allocations(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    uint64_t result = physical_memory_failed_allocations_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

int physical_memory_selftest(void)
{
    uint64_t irq = pros_ticket_lock_acquire(&pmm_lock);
    int result = physical_memory_selftest_impl();
    pros_ticket_lock_release(&pmm_lock, irq);
    return result;
}

static int physical_memory_selftest_impl(void) {
    uint64_t before = free_pages;
    uint64_t a = physical_page_alloc_impl();
    uint64_t b = physical_page_alloc_impl();
    if (!a || !b || a == b || free_pages != before - 2ULL)
        return -1;

    physical_page_free_impl(a);
    if (free_pages != before - 1ULL)
        return -2;

    /* User classification is explicit and is cleared on free. */
    uint64_t user = physical_page_alloc_user_impl();
    if (!user || !physical_page_is_user_mappable_impl(user) ||
        !physical_page_is_allocated_impl(user)) {
        if (user) physical_page_free_impl(user);
        return -3;
    }
    physical_page_free_impl(user);
    if (physical_page_is_user_mappable_impl(user) ||
        physical_page_is_allocated_impl(user))
        return -3;

    /* DMA-style allocations require contiguous, physically aligned pages. */
    uint64_t dma_before = free_pages;
    uint64_t dma = physical_page_alloc_contiguous_impl(3u, 4u);
    if (!dma || ((dma / PROSENJIT_PAGE_SIZE) & 3u) != 0u ||
        free_pages != dma_before - 3u ||
        !physical_page_is_allocated_impl(dma) ||
        !physical_page_is_allocated_impl(dma + PROSENJIT_PAGE_SIZE) ||
        !physical_page_is_allocated_impl(dma + 2u * PROSENJIT_PAGE_SIZE))
        return -6;
    if (physical_page_free_contiguous_impl(dma, 3u) != 0 ||
        free_pages != dma_before ||
        physical_page_is_allocated_impl(dma))
        return -7;
    if (physical_page_alloc_contiguous_impl(0u, 1u) != 0u ||
        physical_page_alloc_contiguous_impl(1u, 3u) != 0u ||
        physical_page_free_contiguous_impl(dma + 1u, 2u) == 0)
        return -8;

    /* Double-free must not inflate the free-page count. */
    physical_page_free_impl(a);
    if (free_pages != before - 1ULL)
        return -3;

    physical_page_free_impl(b);
    if (free_pages != before)
        return -4;

    /* Page zero is permanently reserved by physical_memory_init(). */
    physical_page_free_impl(0);
    if (free_pages != before || managed_test(0))
        return -5;

    return 0;
}
