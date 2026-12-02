#include "acpi.h"
#include "acpiosxf.h"
#include "acpi_root.h"
#include "acpi_boot.h"
#include "heap.h"
#include "paging.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

/*
 * ProsenjitOS ACPICA OSL foundation.
 *
 * This is intentionally a single-threaded, table-discovery OSL. Unsupported
 * hardware/AML/interrupt/worker services return AE_SUPPORT. Do not initialize
 * the namespace or execute AML until those services have real implementations.
 */

static void acpi_osl_flush(char *buffer, size_t *used)
{
    if (*used == 0u) return;
    buffer[*used] = '\0';
    pros_serial_write(buffer);
    *used = 0u;
}

static void acpi_osl_putc(char *buffer, size_t *used, char value)
{
    if (*used >= 250u)
        acpi_osl_flush(buffer, used);
    buffer[(*used)++] = value;
}

static void acpi_osl_puts(char *buffer, size_t *used, const char *value,
                          unsigned width, int left)
{
    size_t length = 0u;
    if (!value) value = "(null)";
    while (value[length] != '\0') ++length;
    if (!left && width > length)
        for (size_t i = length; i < width; ++i)
            acpi_osl_putc(buffer, used, ' ');
    for (size_t i = 0u; i < length; ++i)
        acpi_osl_putc(buffer, used, value[i]);
    if (left && width > length)
        for (size_t i = length; i < width; ++i)
            acpi_osl_putc(buffer, used, ' ');
}

static void acpi_osl_number(char *buffer, size_t *used, uint64_t value,
                            unsigned base, unsigned width, int zero_pad,
                            int left, int upper, int negative, int prefix)
{
    char digits[32];
    size_t count = 0u;
    const char *alphabet = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        digits[count++] = alphabet[value % base];
        value /= base;
    } while (value != 0u && count < sizeof(digits));

    unsigned extra = (unsigned)count + (negative ? 1u : 0u) +
                     (prefix ? 2u : 0u);
    unsigned padding = width > extra ? width - extra : 0u;
    if (!left && !zero_pad)
        while (padding-- != 0u) acpi_osl_putc(buffer, used, ' ');
    if (negative) acpi_osl_putc(buffer, used, '-');
    if (prefix) {
        acpi_osl_putc(buffer, used, '0');
        acpi_osl_putc(buffer, used, upper ? 'X' : 'x');
    }
    if (!left && zero_pad)
        while (padding-- != 0u) acpi_osl_putc(buffer, used, '0');
    while (count != 0u)
        acpi_osl_putc(buffer, used, digits[--count]);
    if (left)
        while (padding-- != 0u) acpi_osl_putc(buffer, used, ' ');
}

void AcpiOsVprintf(const char *format, va_list args)
{
    char buffer[256];
    size_t used = 0u;
    if (!format) return;

    while (*format) {
        unsigned width = 0u;
        int zero_pad = 0, left = 0;
        unsigned length = 0u;
        char spec;

        if (*format != '%') {
            acpi_osl_putc(buffer, &used, *format++);
            continue;
        }
        ++format;
        if (*format == '%') {
            acpi_osl_putc(buffer, &used, '%');
            ++format;
            continue;
        }
        while (*format == '0' || *format == '-') {
            if (*format == '0') zero_pad = 1;
            if (*format == '-') left = 1;
            ++format;
        }
        while (*format >= '0' && *format <= '9') {
            if (width < 128u) {
                width = width * 10u + (unsigned)(*format - '0');
                if (width > 128u) width = 128u;
            }
            ++format;
        }
        if (*format == 'z') {
            length = 3u;
            ++format;
        } else if (*format == 'l') {
            length = 1u;
            ++format;
            if (*format == 'l') {
                length = 2u;
                ++format;
            }
        }
        spec = *format ? *format++ : '\0';

        switch (spec) {
        case 's':
            acpi_osl_puts(buffer, &used, va_arg(args, const char *), width, left);
            break;
        case 'c':
            acpi_osl_putc(buffer, &used, (char)va_arg(args, int));
            break;
        case 'd':
        case 'i': {
            int64_t signed_value;
            if (length == 2u) signed_value = va_arg(args, long long);
            else if (length == 1u) signed_value = va_arg(args, long);
            else if (length == 3u) signed_value = va_arg(args, intptr_t);
            else signed_value = va_arg(args, int);
            uint64_t magnitude = signed_value < 0
                ? 0u - (uint64_t)signed_value : (uint64_t)signed_value;
            acpi_osl_number(buffer, &used, magnitude, 10u, width,
                           zero_pad, left, 0, signed_value < 0, 0);
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            uint64_t value;
            if (length == 2u) value = va_arg(args, unsigned long long);
            else if (length == 1u) value = va_arg(args, unsigned long);
            else if (length == 3u) value = va_arg(args, size_t);
            else value = va_arg(args, unsigned int);
            unsigned base = spec == 'u' ? 10u : 16u;
            acpi_osl_number(buffer, &used, value, base, width, zero_pad,
                           left, spec == 'X', 0, 0);
            break;
        }
        case 'p': {
            uint64_t value = (uint64_t)(uintptr_t)va_arg(args, void *);
            acpi_osl_number(buffer, &used, value, 16u,
                           width ? width : 2u * (unsigned)sizeof(void *),
                           1, 0, 0, 0, 1);
            break;
        }
        case '\0':
            --format;
            break;
        default:
            acpi_osl_putc(buffer, &used, '%');
            if (spec) acpi_osl_putc(buffer, &used, spec);
            break;
        }
    }
    acpi_osl_flush(buffer, &used);
}

void AcpiOsPrintf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    AcpiOsVprintf(format, args);
    va_end(args);
}

ACPI_STATUS AcpiOsInitialize(void)
{
    return AE_OK;
}

ACPI_STATUS AcpiOsTerminate(void)
{
    return AE_OK;
}

ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void)
{
    uint64_t physical = 0u;
    size_t length = 0u;
    if (pros_acpi_get_boot_rsdp(&physical, &length) != PROS_ACPI_BOOT_OK)
        return (ACPI_PHYSICAL_ADDRESS)0;
    return (ACPI_PHYSICAL_ADDRESS)physical;
}

void *AcpiOsAllocate(ACPI_SIZE size)
{
    return kmalloc(size ? (uint64_t)size : 1u);
}

void *AcpiOsAllocateZeroed(ACPI_SIZE size)
{
    void *memory = AcpiOsAllocate(size);
    if (memory && size)
        memset(memory, 0, (size_t)size);
    return memory;
}

void AcpiOsFree(void *memory)
{
    if (memory) kfree(memory);
}

void *AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS where, ACPI_SIZE length)
{
    struct pros_acpi_phys_mapping mapping = {0};
    if (length == 0u ||
        pros_acpi_map_phys(pros_acpi_get_boot_memory_context(),
                           (uint64_t)where, (size_t)length, &mapping) != 0)
        return NULL;
    return (void *)(uintptr_t)mapping.bytes;
}

void AcpiOsUnmapMemory(void *logical_address, ACPI_SIZE size)
{
    if (logical_address && size)
        paging_unmap_firmware_ram_region((uint64_t)(uintptr_t)logical_address,
                                         (uint64_t)size);
}

ACPI_STATUS AcpiOsGetPhysicalAddress(void *logical_address,
                                     ACPI_PHYSICAL_ADDRESS *physical_address)
{
    uint64_t physical;
    if (!logical_address || !physical_address)
        return AE_BAD_PARAMETER;
    {
        uint64_t page_flags = 0u;
        if (paging_query_page((uint64_t)(uintptr_t)logical_address,
                              &page_flags) != 0 ||
            !(page_flags & PROSENJIT_PAGE_PRESENT))
            return AE_SUPPORT;
    }
    physical = paging_translate((uint64_t)(uintptr_t)logical_address);
    *physical_address = (ACPI_PHYSICAL_ADDRESS)physical;
    return AE_OK;
}

ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK *out_handle)
{
    if (!out_handle) return AE_BAD_PARAMETER;
    *out_handle = NULL;
    return AE_SUPPORT;
}

void AcpiOsDeleteLock(ACPI_SPINLOCK handle)
{
    (void)handle;
}

ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK handle)
{
    (void)handle;
    return (ACPI_CPU_FLAGS)0;
}

void AcpiOsReleaseLock(ACPI_SPINLOCK handle, ACPI_CPU_FLAGS flags)
{
    (void)handle;
    (void)flags;
}

ACPI_STATUS AcpiOsCreateSemaphore(UINT32 max_units, UINT32 initial_units,
                                  ACPI_SEMAPHORE *out_handle)
{
    (void)max_units;
    (void)initial_units;
    if (!out_handle) return AE_BAD_PARAMETER;
    *out_handle = NULL;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE handle)
{
    (void)handle;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE handle, UINT32 units,
                                UINT16 timeout)
{
    (void)handle;
    (void)units;
    (void)timeout;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE handle, UINT32 units)
{
    (void)handle;
    (void)units;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsCreateCache(char *name, UINT16 object_size,
                              UINT16 max_depth, ACPI_CACHE_T **return_cache)
{
    (void)name;
    (void)object_size;
    (void)max_depth;
    if (!return_cache) return AE_BAD_PARAMETER;
    *return_cache = NULL;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsDeleteCache(ACPI_CACHE_T *cache)
{
    (void)cache;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsPurgeCache(ACPI_CACHE_T *cache)
{
    (void)cache;
    return AE_SUPPORT;
}

void *AcpiOsAcquireObject(ACPI_CACHE_T *cache)
{
    (void)cache;
    return NULL;
}

ACPI_STATUS AcpiOsReleaseObject(ACPI_CACHE_T *cache, void *object)
{
    (void)cache;
    (void)object;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsInstallInterruptHandler(UINT32 interrupt_number,
                                          ACPI_OSD_HANDLER service_routine,
                                          void *context)
{
    (void)interrupt_number;
    (void)service_routine;
    (void)context;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 interrupt_number,
                                         ACPI_OSD_HANDLER service_routine)
{
    (void)interrupt_number;
    (void)service_routine;
    return AE_SUPPORT;
}

ACPI_THREAD_ID AcpiOsGetThreadId(void)
{
    return (ACPI_THREAD_ID)1u;
}

ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE type,
                          ACPI_OSD_EXEC_CALLBACK function, void *context)
{
    (void)type;
    (void)function;
    (void)context;
    return AE_SUPPORT;
}

void AcpiOsWaitEventsComplete(void)
{
}

void AcpiOsSleep(UINT64 milliseconds)
{
    if (timer_frequency_hz() == 0u) return;
    uint64_t start = timer_uptime_ms();
    while (timer_uptime_ms() - start < milliseconds)
        __asm__ volatile ("pause");
}

void AcpiOsStall(UINT32 microseconds)
{
    /* No calibrated sub-millisecond clock exists yet. Hardware/AML services
     * that require a real stall remain disabled and return AE_SUPPORT. */
    (void)microseconds;
}

ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS address, UINT32 *value,
                           UINT32 width)
{
    (void)address;
    (void)width;
    if (value) *value = 0u;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS address, UINT32 value,
                            UINT32 width)
{
    (void)address;
    (void)value;
    (void)width;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS address, UINT64 *value,
                             UINT32 width)
{
    (void)address;
    (void)width;
    if (value) *value = 0u;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS address, UINT64 value,
                              UINT32 width)
{
    (void)address;
    (void)value;
    (void)width;
    return AE_SUPPORT;
}

static ACPI_STATUS acpi_osl_pci_read32(const ACPI_PCI_ID *id,
                                       UINT32 offset, UINT32 *value)
{
    int rc;
    if (!id || !value) return AE_BAD_PARAMETER;
    if (id->Segment != 0u || id->Bus > 0xFFu ||
        id->Device > 31u || id->Function > 7u ||
        offset > 0xFCu || (offset & 3u) != 0u)
        return AE_SUPPORT;
    rc = pci_config_read32((uint8_t)id->Bus, (uint8_t)id->Device,
                           (uint8_t)id->Function, (uint8_t)offset, value);
    if (rc == PROS_PCI_OK) return AE_OK;
    if (rc == PROS_PCI_EUNSUPPORTED) return AE_SUPPORT;
    return AE_ERROR;
}

ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID *pci_id, UINT32 reg,
                                       UINT64 *value, UINT32 width)
{
    UINT32 raw, raw_high;
    ACPI_STATUS status;
    if (!pci_id || !value) return AE_BAD_PARAMETER;
    if (reg >= 0x100u) return AE_SUPPORT;

    if (width == 8u || width == 16u) {
        UINT32 bytes = width / 8u;
        UINT32 aligned = reg & ~3u;
        UINT32 shift = (reg & 3u) * 8u;
        if ((reg & 3u) + bytes > 4u || reg + bytes > 0x100u)
            return AE_BAD_PARAMETER;
        status = acpi_osl_pci_read32(pci_id, aligned, &raw);
        if (status != AE_OK) return status;
        *value = ((UINT64)raw >> shift) &
                 (width == 8u ? 0xFFu : 0xFFFFu);
        return AE_OK;
    }
    if (width == 32u) {
        if ((reg & 3u) != 0u) return AE_BAD_PARAMETER;
        status = acpi_osl_pci_read32(pci_id, reg, &raw);
        if (status != AE_OK) return status;
        *value = raw;
        return AE_OK;
    }
    if (width == 64u) {
        if ((reg & 3u) != 0u || reg > 0xF8u)
            return AE_BAD_PARAMETER;
        status = acpi_osl_pci_read32(pci_id, reg, &raw);
        if (status != AE_OK) return status;
        status = acpi_osl_pci_read32(pci_id, reg + 4u, &raw_high);
        if (status != AE_OK) return status;
        *value = (UINT64)raw | ((UINT64)raw_high << 32);
        return AE_OK;
    }
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID *pci_id, UINT32 reg,
                                        UINT64 value, UINT32 width)
{
    (void)reg;
    (void)value;
    (void)width;
    return pci_id ? AE_SUPPORT : AE_BAD_PARAMETER;
}

static BOOLEAN acpi_osl_check_memory_range(void *pointer,
                                           ACPI_SIZE length,
                                           BOOLEAN require_writable)
{
    uint64_t start, end, page;
    if (!pointer || length == 0u) return FALSE;
    start = (uint64_t)(uintptr_t)pointer;
    if ((uint64_t)length > UINT64_MAX - start) return FALSE;
    end = start + (uint64_t)length;
    page = start & ~0xFFFULL;
    while (page < end) {
        uint64_t flags = 0u;
        if (paging_query_page(page, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_PRESENT) ||
            (require_writable && !(flags & PROSENJIT_PAGE_WRITABLE)))
            return FALSE;
        if (page > UINT64_MAX - 0x1000u) return FALSE;
        page += 0x1000u;
    }
    return TRUE;
}

BOOLEAN AcpiOsReadable(void *pointer, ACPI_SIZE length)
{
    return acpi_osl_check_memory_range(pointer, length, FALSE);
}

BOOLEAN AcpiOsWritable(void *pointer, ACPI_SIZE length)
{
    return acpi_osl_check_memory_range(pointer, length, TRUE);
}

UINT64 AcpiOsGetTimer(void)
{
    uint64_t milliseconds = timer_uptime_ms();
    if (milliseconds > UINT64_MAX / 10000u)
        return UINT64_MAX;
    return milliseconds * 10000u;
}

ACPI_STATUS AcpiOsSignal(UINT32 function, void *info)
{
    (void)function;
    (void)info;
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsEnterSleep(UINT8 sleep_state, UINT32 rega_value,
                             UINT32 regb_value)
{
    (void)sleep_state;
    (void)rega_value;
    (void)regb_value;
    return AE_SUPPORT;
}

void AcpiOsRedirectOutput(void *destination)
{
    (void)destination;
}

ACPI_STATUS AcpiOsGetLine(char *buffer, UINT32 buffer_length,
                          UINT32 *bytes_read)
{
    if (bytes_read) *bytes_read = 0u;
    if (buffer && buffer_length) buffer[0] = '\0';
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsInitializeDebugger(void)
{
    return AE_SUPPORT;
}

void AcpiOsTerminateDebugger(void)
{
}

ACPI_STATUS AcpiOsWaitCommandReady(void)
{
    return AE_SUPPORT;
}

ACPI_STATUS AcpiOsNotifyCommandComplete(void)
{
    return AE_SUPPORT;
}

void AcpiOsTracePoint(ACPI_TRACE_EVENT_TYPE type, BOOLEAN begin,
                      UINT8 *aml, char *pathname)
{
    (void)type;
    (void)begin;
    (void)aml;
    (void)pathname;
}

ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES *init_value,
                                     ACPI_STRING *new_value)
{
    (void)init_value;
    if (new_value) *new_value = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER *existing_table,
                                ACPI_TABLE_HEADER **new_table)
{
    (void)existing_table;
    if (new_table) *new_table = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER *existing_table,
                                        ACPI_PHYSICAL_ADDRESS *new_address,
                                        UINT32 *new_table_length)
{
    (void)existing_table;
    if (new_address) *new_address = 0u;
    if (new_table_length) *new_table_length = 0u;
    return AE_OK;
}

ACPI_STATUS AcpiOsGetTableByName(char *signature, UINT32 instance,
                                 ACPI_TABLE_HEADER **table,
                                 ACPI_PHYSICAL_ADDRESS *address)
{
    (void)signature;
    (void)instance;
    if (table) *table = NULL;
    if (address) *address = 0u;
    return AE_NOT_FOUND;
}

ACPI_STATUS AcpiOsGetTableByIndex(UINT32 index, ACPI_TABLE_HEADER **table,
                                  UINT32 *instance,
                                  ACPI_PHYSICAL_ADDRESS *address)
{
    (void)index;
    if (table) *table = NULL;
    if (instance) *instance = 0u;
    if (address) *address = 0u;
    return AE_NOT_FOUND;
}

ACPI_STATUS AcpiOsGetTableByAddress(ACPI_PHYSICAL_ADDRESS address,
                                    ACPI_TABLE_HEADER **table)
{
    (void)address;
    if (table) *table = NULL;
    return AE_NOT_FOUND;
}

void *AcpiOsOpenDirectory(char *pathname, char *wildcard_spec,
                          char requested_file_type)
{
    (void)pathname;
    (void)wildcard_spec;
    (void)requested_file_type;
    return NULL;
}

char *AcpiOsGetNextFilename(void *dir_handle)
{
    (void)dir_handle;
    return NULL;
}

void AcpiOsCloseDirectory(void *dir_handle)
{
    (void)dir_handle;
}

int pros_acpi_osl_selftest(void)
{
    uint64_t physical = 0u;
    size_t length = 0u;
    UINT32 port_value = 0u;
    void *zeroed;
    UINT64 first_timer, second_timer;

    if (pros_acpi_get_boot_rsdp(&physical, &length) != PROS_ACPI_BOOT_OK)
        return 1; /* No firmware RSDP: optional ACPI path is not active. */
    if (AcpiOsInitialize() != AE_OK) return -1;
    if (AcpiOsGetRootPointer() != (ACPI_PHYSICAL_ADDRESS)physical)
        return -1;

    void *root = AcpiOsMapMemory((ACPI_PHYSICAL_ADDRESS)physical,
                                 (ACPI_SIZE)length);
    if (!root) return -2;
    /*
     * This is the trusted kernel-owned RSDP copy, not a firmware-window
     * alias. Its kernel data page is writable; AcpiOsWritable must report
     * the actual PTE permission rather than assume every ACPI buffer is RO.
     */
    if (!AcpiOsReadable(root, (ACPI_SIZE)length)) return -3;
    if (!AcpiOsWritable(root, (ACPI_SIZE)length)) return -4;
    if (memcmp(root, "RSD PTR ", 8u) != 0) return -5;
    {
        ACPI_PHYSICAL_ADDRESS mapped_physical = 0u;
        if (AcpiOsGetPhysicalAddress(root, &mapped_physical) != AE_OK ||
            mapped_physical != (ACPI_PHYSICAL_ADDRESS)physical)
            return -6;
    }
    AcpiOsUnmapMemory(root, (ACPI_SIZE)length);

    zeroed = AcpiOsAllocateZeroed(32u);
    if (!zeroed || !AcpiOsReadable(zeroed, 32u) ||
        !AcpiOsWritable(zeroed, 32u)) {
        if (zeroed) AcpiOsFree(zeroed);
        return -4;
    }
    for (size_t i = 0u; i < 32u; ++i) {
        if (((uint8_t *)zeroed)[i] != 0u) {
            AcpiOsFree(zeroed);
            return -11;
        }
    }
    AcpiOsFree(zeroed);

    first_timer = AcpiOsGetTimer();
    second_timer = AcpiOsGetTimer();
    if (second_timer < first_timer) return -9;
    if (AcpiOsReadPort(0u, &port_value, 8u) != AE_SUPPORT ||
        AcpiOsWriteMemory(0u, 0u, 8u) != AE_SUPPORT ||
        AcpiOsExecute(OSL_GPE_HANDLER, NULL, NULL) != AE_SUPPORT)
        return -10;
    {
        ACPI_PCI_ID pci_id = {0};
        UINT64 pci_value = 0u;
        pci_id.Segment = 1u;
        if (AcpiOsReadPciConfiguration(&pci_id, 0u, &pci_value, 32u)
            != AE_SUPPORT)
            return -8;
    }
    if (AcpiOsTerminate() != AE_OK) return -12;
    return 0;
}
