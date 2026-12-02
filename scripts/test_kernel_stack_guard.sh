#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THREAD_H="$ROOT/kernel/include/thread.h"
THREAD_C="$ROOT/kernel/thread.c"
KERNEL_C="$ROOT/kernel/kernel.c"

grep -Fq 'uint64_t kernel_stack_pages[4];' "$THREAD_H"
grep -Fq 'uint32_t kernel_stack_slot;' "$THREAD_H"
grep -Fq '#define PROS_THREAD_STACK_ARENA_BASE 0xFFFF800800000000ULL' "$THREAD_C"
grep -Fq '#define PROS_THREAD_STACK_SLOT_PAGES 6ULL' "$THREAD_C"
grep -Fq '#define PROS_THREAD_STACK_PAGE_COUNT 4u' "$THREAD_C"
grep -Fq 'ensure_table(kernel_pml4, 256u, PROSENJIT_PAGE_WRITABLE)' "$ROOT/kernel/paging.c"
grep -Fq 'ensure_table(kernel_high_pdpt, 32u, PROSENJIT_PAGE_WRITABLE)' "$ROOT/kernel/paging.c"
grep -Fq 'paging_map_stack_page(stack_base +' "$THREAD_C"
grep -Fq 'paging_test_map_page(va, physical' "$THREAD_C"
grep -Fq 'paging_test_unmap_page(va, physical)' "$THREAD_C"
grep -Fq 'paging_test_unmap_pages_expected_and_free(' "$ROOT/kernel/kernel.c"
grep -Fq 'paging_stack_unmap_pages_expected_and_free(' "$ROOT/kernel/kernel.c"
grep -Fq 'paging_stack_unmap_pages_expected_and_free(' "$ROOT/kernel/process.c"
grep -Fq 'paging_stack_unmap_pages_expected(' "$THREAD_C"
grep -Fq 'paging_heap_free_unmapped_pages(mapped_end' "$ROOT/kernel/heap.c"
grep -Fq 'paging_stack_unmap_pages_expected_and_free(' "$THREAD_C"
grep -Fq 'paging_map_heap_page(mapped_end' "$ROOT/kernel/heap.c"
grep -Fq 'paging_heap_unmap_pages_expected_and_free(' "$ROOT/kernel/heap.c"
grep -Fq 'struct paging_mmio_handle' "$ROOT/kernel/include/paging.h"
grep -Fq 'record->generation != handle->generation' "$ROOT/kernel/paging.c"
grep -Fq 'paging_unmap_mmio_region(&mapped->mapping)' "$ROOT/kernel/pci.c"
grep -Fq 'paging_unmap_mmio_region(struct paging_mmio_handle *handle)' "$ROOT/kernel/paging.c"
! grep -Fq 'paging_unmap_mmio_region(uint64_t virtual_address' "$ROOT/kernel/include/paging.h"
! grep -Eq 'paging_map_page\(' "$ROOT/kernel/include/paging.h"
! grep -Eq 'paging_unmap_page\(' "$ROOT/kernel/include/paging.h"
grep -Fq 'PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX' "$THREAD_C"
grep -Fq 'paging_query_physical_checked(slot_base, &guard_physical)' "$THREAD_C"
grep -Fq 'paging_query_physical_checked(slot_base + 5u * PROSENJIT_PAGE_SIZE' "$THREAD_C"
grep -Fq 'thread_kernel_stack_valid(thread)' "$THREAD_C"
grep -Fq 'thread_kernel_stack_release(thread)' "$THREAD_C"
grep -Fq 'paging_stack_unmap_pages_expected_and_free(' "$THREAD_C"
grep -Fq 'physical_page_free_batch_preflight(' "$ROOT/kernel/memory.c"
grep -Fq 'paging_unmap_pages_expected_and_free_unowned(' "$ROOT/kernel/paging.c"
if grep -Fq 'paging_unmap_pages_expected(virtual_pages, thread->kernel_stack_pages' "$THREAD_C" ||
   grep -Fq 'physical_page_free_batch(thread->kernel_stack_pages' "$THREAD_C"; then
    echo "thread stack teardown must use the combined unmap/free transaction" >&2
    exit 1
fi
grep -Fq 'thread_registry_validate()' "$THREAD_C"
grep -Fq 'if (thread_runq_validate() != 0) return -1;' "$THREAD_C"
grep -Fq 'if (thread_runq_validate() != 0) return 0;' "$THREAD_C"
grep -Fq 'Do not let a corrupt/cyclic run queue trap the interrupt scheduler.' "$THREAD_C"
grep -Fq 'A forward-link cycle must be rejected without entering an unbounded probe.' "$THREAD_C"
grep -Fq 'thread_address_space_disjoint_preflight(' "$THREAD_C"
grep -Fq 'thread_address_space_disjoint_preflight(' "$THREAD_H"
grep -Fq 'thread_address_space_disjoint_preflight(&process->address_space)' "$ROOT/kernel/process.c"
grep -Fq 'thread_address_space_disjoint_preflight(&child->address_space)' "$ROOT/kernel/process.c"
grep -Fq 'struct pros_owned_page *stack_alias' "$THREAD_C"
grep -Fq 'invalid_owned_link_rejected' "$THREAD_C"
grep -Fq 'address_space_owned_pages_preflight(space)' "$ROOT/kernel/address_space.c"
grep -Fq 'heap_is_live_allocation' "$ROOT/kernel/heap.c"
grep -Fq 'thread_address_space_disjoint_preflight(&alias_space) != 0' "$THREAD_C"
grep -Fq 'thread_stack_quarantined_slots' "$THREAD_C"
# Thread/heap/paging critical sections share the nested UP IRQ guard.
IRQ_GUARD_C="$ROOT/kernel/irq_guard.c"
IRQ_GUARD_H="$ROOT/kernel/include/irq_guard.h"
VA_REGISTRY_C="$ROOT/kernel/va_registry.c"
VA_REGISTRY_H="$ROOT/kernel/include/va_registry.h"
PAGING_H="$ROOT/kernel/include/paging.h"
BUILD_SH="$ROOT/scripts/build.sh"
grep -Fq 'int va_registry_init(const uint64_t *kernel_pml4);' "$VA_REGISTRY_H"
grep -Fq 'int va_registry_selftest(void);' "$VA_REGISTRY_H"
grep -Fq 'VA_HEAP_START 0xFFFF800000100000ULL' "$VA_REGISTRY_C"
grep -Fq 'VA_STACK_START 0xFFFF800800000000ULL' "$VA_REGISTRY_C"
grep -Fq 'va_pml4_index(VA_STACK_START) != 256u' "$VA_REGISTRY_C"
grep -Fq 'VA_MODULE_PML4_FIRST 257u' "$VA_REGISTRY_C"
grep -Fq 'VA_MODULE_PML4_LIMIT 384u' "$VA_REGISTRY_C"
grep -Fq 'VA_FIRMWARE_START 0xFFFFD00000000000ULL' "$VA_REGISTRY_C"
grep -Fq 'va_registry_firmware_range_valid(base, rounded)' "$ROOT/kernel/paging.c"
grep -Fq 'struct paging_firmware_ram_handle' "$PAGING_H"
grep -Fq 'record->generation != handle->generation' "$ROOT/kernel/paging.c"
grep -Fq 'PAGING_MAP_FIRMWARE_RAM' "$ROOT/kernel/paging.c"
grep -Fq 'int firmware_ram_test_rc = paging_firmware_ram_selftest();' "$KERNEL_C"

grep -Fq 'paging_range_is_unmapped(VA_MMIO_START, VA_MMIO_END)' "$VA_REGISTRY_C"
grep -Fq 'int paging_range_is_unmapped(uint64_t start, uint64_t end);' "$PAGING_H"
grep -Fq 'paging_range_is_unmapped(MMIO_VIRTUAL_BASE' "$ROOT/kernel/paging.c"
grep -Fq 'va_registry_selftest() != 0' "$KERNEL_C"
grep -Fq 'va_registry_init(paging_kernel_root()) != 0' "$KERNEL_C"
grep -Fq 'kernel/va_registry.c' "$BUILD_SH"
grep -Fq 'obj/va_registry.o' "$BUILD_SH"
awk '
    /paging_selftest\(\)/ { paging = NR }
    /va_registry_init\(paging_kernel_root\(\)\)/ { registry = NR }
    /heap_init\(\)/ { heap = NR }
    END { if (!paging || !registry || !heap || paging >= registry || registry >= heap) exit 1 }
' "$KERNEL_C"
grep -Fq '#include "irq_guard.h"' "$THREAD_C"
grep -Fq 'uint64_t irq_token = irq_guard_enter();' "$THREAD_C"
grep -Fq 'irq_guard_leave(irq_token);' "$THREAD_C"
grep -Fq 'if (token == 0u || token != irq_guard_depth)' "$IRQ_GUARD_C"
grep -Fq 'irq_guard_depth == UINT32_MAX' "$IRQ_GUARD_C"
grep -Fq 'int irq_guard_selftest(void);' "$IRQ_GUARD_H"
grep -Fq 'irq_guard_selftest() != 0' "$KERNEL_C"
if grep -Eq 'thread_irq_save|thread_irq_restore' "$THREAD_C"; then
    echo "thread-local IRQ save/restore bypasses the shared guard" >&2
    exit 1
fi
grep -Fq 'thread->user_interrupt_frame_storage = *user_frame;' "$THREAD_C"
awk '
    /thread->user_interrupt_frame_storage = \*user_frame;/ { frame = NR }
    /thread_registry = thread;/ { publish = NR }
    END { if (!frame || !publish || frame >= publish) exit 1 }
' "$THREAD_C"
if grep -Fq 'kmalloc(PROS_THREAD_KERNEL_STACK_SIZE)' "$THREAD_C"; then
    echo "thread kernel stacks must not use the general heap" >&2
    exit 1
fi
grep -Fq 'ProsenjitOS: kernel thread stack guard-page mapping passed' "$KERNEL_C"
echo "ProsenjitOS: guarded thread-stack source invariants passed"
