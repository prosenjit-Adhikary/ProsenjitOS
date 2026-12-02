#ifndef PROSENJIT_VA_REGISTRY_H
#define PROSENJIT_VA_REGISTRY_H

#include <stdint.h>

/*
 * Fixed kernel virtual-address ownership registry.
 *
 * The first implementation registers the existing heap, thread-stack and
 * PCI-MMIO windows plus the currently-unused module VA arena. It does not
 * yet grant mapping authority: paging map/unmap operations are migrated to
 * owner capabilities in the follow-up transaction layer.
 */
int va_registry_init(const uint64_t *kernel_pml4);
int va_registry_ready(void);

/* Owner-specific range checks; caller-supplied owner enums are deliberately
 * avoided so a caller cannot claim another subsystem's authority. */
int va_registry_heap_range_valid(uint64_t start, uint64_t length);
int va_registry_stack_range_valid(uint64_t start, uint64_t length);
int va_registry_mmio_range_valid(uint64_t start, uint64_t length);
int va_registry_module_range_valid(uint64_t start, uint64_t length);
int va_registry_firmware_range_valid(uint64_t start, uint64_t length);

/* Boot-time structural/layout regression, including synthetic root conflicts. */
int va_registry_selftest(void);

#endif
