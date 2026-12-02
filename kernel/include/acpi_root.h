#ifndef PROSENJIT_ACPI_ROOT_H
#define PROSENJIT_ACPI_ROOT_H

#include <stddef.h>
#include <stdint.h>

#define PROS_ACPI_ROOT_OK 0
#define PROS_ACPI_ROOT_EINVAL -1
#define PROS_ACPI_ROOT_ERANGE -2
#define PROS_ACPI_ROOT_EFORMAT -3
#define PROS_ACPI_ROOT_ECHECKSUM -4
#define PROS_ACPI_ROOT_ENOTFOUND -5
#define PROS_ACPI_ROOT_ENOSPC -6

#define PROS_ACPI_ROOT_HEADER_SIZE 36u
#define PROS_ACPI_ROOT_MAX_LENGTH (1024u * 1024u)
#define PROS_ACPI_ROOT_MAX_ENTRIES 4096u

/* A mapping is valid until its matching unmap callback. token==0 may represent
 * an already identity-mapped low-memory range; nonzero tokens are mapper-owned. */
struct pros_acpi_phys_mapping {
    const uint8_t *bytes;
    uint64_t token;
};

/* Map only after validating the complete requested interval. On failure the
 * mapping must be left empty. Unmap must tolerate an empty/identity mapping. */
typedef int (*pros_acpi_phys_map)(void *context, uint64_t physical,
                                  size_t length,
                                  struct pros_acpi_phys_mapping *mapping);
typedef void (*pros_acpi_phys_unmap)(void *context,
                                     struct pros_acpi_phys_mapping *mapping,
                                     size_t length);

struct pros_acpi_root_result {
    uint64_t root_table_phys;
    uint64_t madt_phys;
    uint32_t root_table_length;
    uint32_t madt_length;
    uint8_t used_xsdt;
};

/* RSDP bytes must already have been copied into trusted kernel memory.
 * The selected RSDT/XSDT and MADT are validated through the reader callback.
 * Output is unchanged unless the complete discovery succeeds. */
/* Shared boot-map context and bounded map/unmap callbacks for the ACPI OSL. */
void *pros_acpi_get_boot_memory_context(void);
int pros_acpi_map_phys(void *context, uint64_t physical, size_t length,
                       struct pros_acpi_phys_mapping *mapping);
void pros_acpi_unmap_phys(void *context,
                          struct pros_acpi_phys_mapping *mapping,
                          size_t length);

int pros_acpi_find_madt(const void *rsdp, size_t rsdp_bytes,
                        pros_acpi_phys_map map, pros_acpi_phys_unmap unmap,
                        void *reader_context,
                        struct pros_acpi_root_result *out);

#endif
