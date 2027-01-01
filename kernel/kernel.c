#include "prosenjit.h"
#include "memory.h"
#include "paging.h"
#include "heap.h"
#include "health.h"
#include "crash_record.h"
#include "log.h"
#include "address_space.h"
#include "elf_loader.h"
#include "init.h"
#include "init_trust_store.h"
#include "service_manager.h"
#include "usercopy.h"
#include "object.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "input.h"
#include "grub_boot_adapter.h"
#include "initramfs.h"
#include "acpi_boot.h"
#include "acpi_root.h"
#include "acpi_memory.h"
#include "acpi_madt.h"
#include "apic.h"
#include "apic_msr_probe.h"
#include "cpu_features.h"
#include "cpu_topology.h"
#include "cpu_runtime.h"
#include "cpu_local.h"
#include "smp_ipi.h"
#include "cpu_arch.h"
#include "ap_cpu_prepare.h"
#include "ap_startup.h"
#include "ap_trampoline_page.h"
#include "segment_state.h"
#include "kernel_cpu.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "pci.h"
#include "usb_msc.h"
#include "usb_dma.h"
#include "dma.h"
#include "usb_xhci.h"
#include "usb_xhci_ring.h"
#include "usb_desc.h"
#include "usb_hid.h"
#include "driver.h"
#include "driver_class.h"
#include "driver_bundle.h"
#include "driver_compat.h"
#include "network.h"
#include "netdev.h"
#include "netproto.h"
#include "device_broker.h"
#include "display.h"
#include "framebuffer.h"
#include "ata_pio.h"
#include "partition.h"
#include "storage.h"
#include "fatfs_disk.h"
#include "fatfs_provider.h"
#include "vfs.h"
#include "prosenjitfs.h"
#include "vfs_provider.h"
#include "syscall.h"
#include "security_hardening.h"
#include "../include/abi/syscall.h"
#include "../include/abi/boot.h"

#define MULTIBOOT2_BOOT_MAGIC 0x36D76289u
#define PROSENJIT_NATIVE_BOOT_MAGIC 0x534F5250u
#define VGA_ADDRESS 0xB8000u
#define VGA_COLUMNS 80u
#define VGA_ROWS 25u
#define IDT_ENTRIES 256u
#define PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES 1000000u
#define USER_DATA_VA PROSENJIT_USER_TEST_VA
#define KERNEL_SMP_RUNTIME_STRESS_ROUNDS 4u

static volatile uint16_t *const VGA = (uint16_t *)VGA_ADDRESS;

static struct pros_interrupt_frame scheduler_init_frame;
static struct pros_interrupt_frame scheduler_worker_frame;

static volatile uint64_t scheduler_test_init_progress;
static volatile uint64_t scheduler_test_worker_progress;
static volatile uint64_t health_exception_count;
static volatile uint64_t health_nmi_count;
static volatile uint64_t health_page_fault_count;
static volatile uint64_t health_recovered_page_fault_count;
static volatile uint64_t health_last_exception_vector;
static volatile uint64_t health_last_exception_rip;
static volatile uint64_t health_previous_crash_sequence;
static volatile uint64_t health_previous_crash_rip;
static volatile uint8_t health_previous_crash_pending;
/* First fatal exception owns the serial diagnostic stream; AP faults must
 * not interleave their frames or hide the original failing CPU. */
static volatile uint32_t exception_dispatch_active;
static volatile uint64_t *kernel_user_handoff_probe_counter;
static volatile uint8_t *kernel_user_handoff_worker_marker;

/* Static storage keeps SMP teardown fixtures alive until every AP drops its
 * current-thread, TSS RSP0 and deferred stack-release ownership. */
#define KERNEL_SMP_TEARDOWN_TEST_PID 0x534D5001ULL
#define KERNEL_SMP_TEARDOWN_TEST_TID_BASE 0x534D5100ULL
#define KERNEL_SMP_TEARDOWN_PROGRESS_MIN 256u
#define KERNEL_SMP_TEARDOWN_ACK_HOLD_SPINS 100000000u
#ifdef PROSENJIT_TEST_BOOT
static struct pros_process kernel_smp_teardown_process;
static struct pros_thread kernel_smp_teardown_threads[PROS_CPU_TOPOLOGY_MAX_CPUS];
static volatile uint64_t kernel_smp_teardown_progress[PROS_CPU_TOPOLOGY_MAX_CPUS];

#define KERNEL_EXEC_RACE_TEST_PID_BASE 0x534D5200ULL
#define KERNEL_EXEC_RACE_TEST_TID_BASE 0x534D5300ULL
#define KERNEL_EXEC_RACE_TEST_SPINS 100000000u
#define KERNEL_EXEC_RACE_MODE_IDLE 0u
#define KERNEL_EXEC_RACE_MODE_USER_WINS_UNLOAD 1u
#define KERNEL_EXEC_RACE_MODE_UNLOAD_WINS 2u
#define KERNEL_EXEC_RACE_MODE_USER_WINS_EXIT 3u
#define KERNEL_EXEC_RACE_MODE_EXIT_WINS 4u

static struct pros_process kernel_exec_race_processes[4];
static struct pros_thread kernel_exec_race_user_threads[4];
static struct pros_thread kernel_exec_race_worker;
static volatile uint32_t kernel_exec_race_request_sequence;
static volatile uint32_t kernel_exec_race_completed_sequence;
static volatile uint32_t kernel_exec_race_worker_online;
static volatile uint32_t kernel_exec_race_worker_stop;
static volatile uint32_t kernel_exec_race_pause_user_claim;
static volatile uint32_t kernel_exec_race_user_claim_paused;
static volatile uint32_t kernel_exec_race_release_user_claim;
static volatile uint32_t kernel_exec_race_error;
static volatile int32_t kernel_exec_race_worker_result;
static uint32_t kernel_exec_race_mode;
static struct pros_process *kernel_exec_race_target_process;
static struct pros_thread *kernel_exec_race_target_thread;
static uint64_t kernel_exec_race_target_tid;
#endif

/* Exact fault sites for the narrowly-scoped IA32_APIC_BASE helpers. */
extern char pros_apic_rdmsr_fault_site[];
extern char pros_apic_rdmsr_fault_fixup[];
extern char pros_apic_wrmsr_fault_site[];
extern char pros_apic_wrmsr_fault_fixup[];
extern int pros_apic_rdmsr_safe(uint32_t msr, uint64_t *value);
extern int pros_apic_wrmsr_safe(uint32_t msr, uint64_t value);

/* PCI bus_data pointers retained by the driver model must outlive this scope. */
static struct pros_pci_device pci_inventory[PROS_PCI_MAX_DEVICES];
/* Native root disk and ATA I/O state outlive the published root mount. */
static struct pros_ata_pio native_root_ata;
/* Published after boot-protocol validation; used by the post-bootstrap SMP handoff. */
static uint8_t native_storage_boot;
/* The first signed native process and its thread outlive kernel_main's stack. */
#ifndef PROSENJIT_TEST_BOOT
static struct pros_process native_init_process;
static struct pros_thread native_init_thread;
static struct pros_elf_load_result native_init_result;
#endif

/* xHCI controller and DMA owners must outlive every published hardware address. */
#define PROS_XHCI_MAX_ATTACHED 8u
static struct pros_xhci_controller xhci_attached_controllers[PROS_XHCI_MAX_ATTACHED];
static struct pros_xhci_dma_resources xhci_attached_dma[PROS_XHCI_MAX_ATTACHED];
static uint32_t xhci_attached_count;
static struct pros_storage_volume xhci_storage_volumes[PROS_STORAGE_MAX_VOLUMES];
static struct pros_vfs_mount xhci_storage_mounts[PROS_STORAGE_MAX_VOLUMES];



#define BOOT_ACPI_EARLY_PHYS_LIMIT (1ULL << 30)
static uint8_t boot_acpi_rsdp[PROS_ACPI_MB2_MAX_RSDP_SIZE] __attribute__((aligned(16)));
static size_t boot_acpi_rsdp_size;
static struct pros_acpi_root_result boot_acpi_topology;
static struct pros_acpi_memory_map boot_acpi_memory_map;
static struct pros_acpi_madt_info boot_acpi_madt;

/*
 * Native Boot Protocol v1 lives in a reserved low-memory allocation (0x6000
 * in the current stage-2 handoff). paging_init() intentionally removes that
 * identity mapping. Keep only the bounded metadata needed by later ACPI
 * discovery in kernel-owned BSS before the final page tables are installed.
 */
static struct pros_boot_v1_header boot_acpi_snapshot_header;
static struct pros_boot_v1_mmap_entry
    boot_acpi_snapshot_mmap[PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES];
static struct pros_boot_v1_module_entry
    boot_acpi_snapshot_modules[PROSENJIT_BOOT_V1_MAX_MODULES];
static struct pros_boot_v1_view boot_acpi_snapshot_view;
/* EDD3 bytes are borrowed from the low-memory handoff; retain an owned copy before paging drops that identity map. */
static struct pros_boot_v1_bios_edd_path_locator boot_edd3_locator_snapshot;
static uint8_t boot_acpi_snapshot_valid;
static struct pros_cpu_features boot_cpu_features;
static uint8_t boot_cpu_physical_bits;
static uint64_t boot_ap_startup_generation;
/* Persistent read-only LAPIC mapping; software delivery remains disabled. */
static struct pros_apic_lapic_probe boot_lapic_probe;

/* BSP-only live CPU-local state. APs remain discovered but offline. */
static struct pros_cpu_topology boot_cpu_topology_state;
static struct pros_cpu_runtime boot_cpu_runtime_state;
static struct pros_cpu_local_registry boot_cpu_local_registry
    __attribute__((aligned(64)));
static struct pros_cpu_arch_state boot_cpu_arch_states[
    PROS_CPU_TOPOLOGY_MAX_CPUS] __attribute__((aligned(64)));
/* BSP-reserved private entry resources for APs; no AP is started here. */
static uint8_t boot_ap_idt_images[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_AP_CPU_IDT_BYTES] __attribute__((aligned(PROS_AP_CPU_IDT_BYTES)));
static uint8_t boot_ap_bootstrap_stacks[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_AP_CPU_BOOTSTRAP_STACK_BYTES] __attribute__((aligned(16)));
static uint8_t boot_ap_ist1_stacks[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_AP_CPU_IST_STACK_BYTES] __attribute__((aligned(16)));
static uint8_t boot_ap_ist2_stacks[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_AP_CPU_IST_STACK_BYTES] __attribute__((aligned(16)));
static uint8_t boot_ap_ist3_stacks[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_AP_CPU_IST_STACK_BYTES] __attribute__((aligned(16)));
static struct pros_cpu_local *boot_cpu_current_local_record;
extern char stack_top[];
extern char ist1_stack_top[];
extern char ist2_stack_top[];
extern char ist3_stack_top[];

#define BOOT_ELF_IMAGE_CAP 65536u
#if defined(PROSENJIT_TEST_BOOT)
static uint8_t boot_user_elf[BOOT_ELF_IMAGE_CAP] __attribute__((aligned(16)));
#endif
static uint8_t grub_boot_v1_storage[PROS_GRUB_BOOT_V1_STORAGE_SIZE]
    __attribute__((aligned(8)));
static struct pros_initramfs boot_initramfs;
extern char __kernel_start[];
extern char __kernel_end[];
extern char __kernel_text_end[];

struct boot_elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed));
struct boot_elf_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} __attribute__((packed));

static void scheduler_test_init_entry(void) {
    for (;;) {
        ++scheduler_test_init_progress;
        __asm__ volatile ("pause");
    }
}

static void scheduler_test_worker_entry(void) {
    for (;;) {
        ++scheduler_test_worker_progress;
        __asm__ volatile ("pause");
    }
}
static inline void io_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}
static inline uint8_t io_in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}
#define COM1_PORT 0x3F8u

static uint16_t vga_entry(char c, uint8_t color) {
    return ((uint16_t)color << 8) | (uint8_t)c;
}
static void vga_clear(void) {
    for (uint32_t i = 0; i < VGA_COLUMNS * VGA_ROWS; ++i) VGA[i] = vga_entry(' ', 0x07);
}
static void vga_write(const char *text, uint8_t color) {
    uint32_t i = 0;
    while (text[i] != '\0' && i < VGA_COLUMNS * VGA_ROWS) {
        VGA[i] = vga_entry(text[i], color);
        ++i;
    }
}
static void serial_init(void) {
    io_out8(COM1_PORT + 1u, 0x00); io_out8(COM1_PORT + 3u, 0x80);
    io_out8(COM1_PORT + 0u, 0x03); io_out8(COM1_PORT + 1u, 0x00);
    io_out8(COM1_PORT + 3u, 0x03); io_out8(COM1_PORT + 2u, 0xC7);
    io_out8(COM1_PORT + 4u, 0x03);
}
static int serial_ready(void) { return (io_in8(COM1_PORT + 5u) & 0x20u) != 0; }
static volatile uint32_t serial_line_lock;

static void serial_putc_raw(char c) {
    while (!serial_ready()) __asm__ volatile ("pause");
    io_out8(COM1_PORT, (uint8_t)c);
}

/* Serialize legacy character writes against atomic AP milestone records. */
static void serial_putc(char c) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_exchange_n(&serial_line_lock, 1u, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("pause" ::: "memory");
    serial_putc_raw(c);
    __atomic_store_n(&serial_line_lock, 0u, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}
static void serial_write(const char *text) {
    for (uint32_t i = 0; text[i] != '\0'; ++i) {
        if (text[i] == '\n') serial_putc('\r');
        serial_putc(text[i]);
    }
}
static void serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    serial_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4) serial_putc(hex[(value >> shift) & 0xFu]);
}

/*
 * Emit a complete prefix/value/suffix record without allowing AP log writers
 * to splice bytes into the CPU identifier. Call only from ordinary kernel
 * context (never an NMI handler). Local IRQs are disabled while waiting so
 * an interrupt on the owning CPU cannot recursively deadlock on this lock.
 */
static void serial_write_hex64_line(const char *prefix, uint64_t value,
                                    const char *suffix) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_exchange_n(&serial_line_lock, 1u, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("pause" ::: "memory");

    for (uint32_t i = 0u; prefix[i] != '\0'; ++i) {
        if (prefix[i] == '\n') serial_putc_raw('\r');
        serial_putc_raw(prefix[i]);
    }
    static const char hex[] = "0123456789ABCDEF";
    serial_putc_raw('0');
    serial_putc_raw('x');
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_putc_raw(hex[(value >> shift) & 0xFu]);
    for (uint32_t i = 0u; suffix[i] != '\0'; ++i) {
        if (suffix[i] == '\n') serial_putc_raw('\r');
        serial_putc_raw(suffix[i]);
    }

    __atomic_store_n(&serial_line_lock, 0u, __ATOMIC_RELEASE);
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");
}

#define BOOT_ACPI_READER_MAX_MAPPINGS PROS_ACPI_ROOT_MAX_READER_MAPPINGS

struct boot_acpi_reader_mapping {
    uint64_t physical;
    uint64_t length;
    uint64_t virtual_address;
};

struct boot_acpi_reader_context {
    uint32_t mapping_count;
    uint32_t request_count;
    uint64_t last_physical;
    uint64_t last_length;
    struct boot_acpi_reader_mapping mappings[BOOT_ACPI_READER_MAX_MAPPINGS];
};

static int acpi_snapshot_boot_view(
    const struct pros_boot_v1_view *source)
{
    boot_acpi_snapshot_valid = 0u;
    if (!source || !source->header || !source->mmap ||
        source->header->mmap_count == 0u ||
        source->header->mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        source->header->modules_count > PROSENJIT_BOOT_V1_MAX_MODULES ||
        (source->header->modules_count != 0u && !source->modules))
        return -1;

    boot_acpi_snapshot_header = *source->header;
    for (uint32_t i = 0u; i < source->header->mmap_count; ++i)
        boot_acpi_snapshot_mmap[i] = source->mmap[i];
    for (uint32_t i = 0u; i < source->header->modules_count; ++i)
        boot_acpi_snapshot_modules[i] = source->modules[i];

    boot_acpi_snapshot_view.header = &boot_acpi_snapshot_header;
    boot_acpi_snapshot_view.mmap = boot_acpi_snapshot_mmap;
    boot_acpi_snapshot_view.modules =
        source->header->modules_count != 0u
            ? boot_acpi_snapshot_modules : 0;
    /* ACPI admission never consumes the opaque boot-device payload. */
    boot_acpi_snapshot_view.boot_device = 0;
    boot_acpi_snapshot_valid = 1u;
    return 0;
}

static int acpi_phys_reader(void *context, uint64_t physical,
                            size_t length, const uint8_t **mapped)
{
    struct boot_acpi_reader_context *reader =
        (struct boot_acpi_reader_context *)context;
    if (!reader || !mapped || length == 0u)
        return -1;
    ++reader->request_count;
    reader->last_physical = physical;
    reader->last_length = (uint64_t)length;

    /* Only firmware-described usable, ACPI reclaim, or ACPI NVS pages
       are eligible. Generic E820 reserved ranges fail closed. */
    if (!pros_acpi_memory_range_allowed(&boot_acpi_memory_map,
                                        physical, (uint64_t)length)) {
        serial_write("ProsenjitOS: ACPI table range is outside usable/ACPI RAM; phys=");
        serial_hex64(physical);
        serial_write("; length=");
        serial_hex64((uint64_t)length);
        serial_write("\n");
        return -1;
    }

    for (uint32_t i = 0u; i < reader->mapping_count; ++i) {
        const struct boot_acpi_reader_mapping *entry = &reader->mappings[i];
        if (physical >= entry->physical) {
            uint64_t offset = physical - entry->physical;
            if (offset <= entry->length &&
                (uint64_t)length <= entry->length - offset) {
                *mapped = (const uint8_t *)(uintptr_t)
                    (entry->virtual_address + offset);
                return 0;
            }
        }
    }

    if (reader->mapping_count >= BOOT_ACPI_READER_MAX_MAPPINGS) {
        serial_write("ProsenjitOS: ACPI reader mapping budget exhausted; phys=");
        serial_hex64(physical);
        serial_write("; length=");
        serial_hex64((uint64_t)length);
        serial_write("\n");
        return -1;
    }

    uint64_t virtual_address = 0u;
    if (paging_map_ram_region(physical, (uint64_t)length,
                              &virtual_address) != 0) {
        serial_write("ProsenjitOS: ACPI firmware RAM mapping failed; phys=");
        serial_hex64(physical);
        serial_write("; length=");
        serial_hex64((uint64_t)length);
        serial_write("\n");
        return -1;
    }

    struct boot_acpi_reader_mapping *entry =
        &reader->mappings[reader->mapping_count++];
    entry->physical = physical;
    entry->length = (uint64_t)length;
    entry->virtual_address = virtual_address;
    *mapped = (const uint8_t *)(uintptr_t)virtual_address;
    return 0;
}

static void acpi_release_reader_mappings(
    struct boot_acpi_reader_context *reader)
{
    if (!reader)
        return;
    while (reader->mapping_count != 0u) {
        struct boot_acpi_reader_mapping *entry =
            &reader->mappings[--reader->mapping_count];
        paging_unmap_ram_region(entry->virtual_address, entry->length);
        entry->physical = 0u;
        entry->length = 0u;
        entry->virtual_address = 0u;
    }
}

static void acpi_capture_boot_rsdp(uint32_t boot_magic, uint32_t boot_info,
                                   const struct pros_boot_v1_view *boot_view)
{
    boot_acpi_rsdp_size = 0u;

    if (boot_magic == MULTIBOOT2_BOOT_MAGIC) {
        size_t copied = 0u;
        int rc;
        if (boot_info == 0u || (uint64_t)boot_info >=
                               BOOT_ACPI_EARLY_PHYS_LIMIT) {
            serial_write("ProsenjitOS: ACPI RSDP unavailable: Multiboot2 info outside early map\n");
            return;
        }
        rc = pros_acpi_rsdp_from_multiboot2(
            (const void *)(uintptr_t)boot_info,
            (size_t)(BOOT_ACPI_EARLY_PHYS_LIMIT - (uint64_t)boot_info),
            boot_acpi_rsdp, sizeof(boot_acpi_rsdp), &copied);
        if (rc != PROS_ACPI_MB2_OK) {
            serial_write("ProsenjitOS: Multiboot2 ACPI RSDP tag not available/valid rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            return;
        }
        boot_acpi_rsdp_size = copied;
        serial_write("ProsenjitOS: Multiboot2 ACPI RSDP copied and validated; bytes=");
        serial_hex64(copied);
        serial_write("\n");
        return;
    }

    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC && boot_view &&
        boot_view->header->acpi_rsdp_phys != 0u) {
        uint64_t physical = boot_view->header->acpi_rsdp_phys;
        uint32_t length = boot_view->header->acpi_rsdp_size;
        if (physical >= BOOT_ACPI_EARLY_PHYS_LIMIT ||
            length > BOOT_ACPI_EARLY_PHYS_LIMIT - physical ||
            length > sizeof(boot_acpi_rsdp) ||
            pros_boot_v1_validate_rsdp((const void *)(uintptr_t)physical,
                                       length) != 0) {
            serial_write("ProsenjitOS: native ACPI RSDP is outside early map or invalid\n");
            return;
        }
        for (uint32_t i = 0u; i < length; ++i)
            boot_acpi_rsdp[i] = ((const uint8_t *)(uintptr_t)physical)[i];
        boot_acpi_rsdp_size = length;
        serial_write("ProsenjitOS: native Boot Protocol ACPI RSDP copied and validated; bytes=");
        serial_hex64(length);
        serial_write("\n");
    }
}

static uint64_t boot_acpi_rsdp_root_phys(void)
{
    uint64_t root = 0u;
    if (boot_acpi_rsdp_size >= 36u && boot_acpi_rsdp[15] >= 2u) {
        for (uint32_t i = 0u; i < 8u; ++i)
            root |= (uint64_t)boot_acpi_rsdp[24u + i] << (i * 8u);
    }
    if (root == 0u && boot_acpi_rsdp_size >= 20u) {
        for (uint32_t i = 0u; i < 4u; ++i)
            root |= (uint64_t)boot_acpi_rsdp[16u + i] << (i * 8u);
    }
    return root;
}

static void acpi_discover_boot_topology(
    const struct pros_boot_v1_view *boot_view)
{
    static struct boot_acpi_reader_context reader;
    int rc;

    acpi_release_reader_mappings(&reader);
    reader.request_count = 0u;
    reader.last_physical = 0u;
    reader.last_length = 0u;
    rc = pros_acpi_memory_map_from_boot_v1(boot_view,
                                            &boot_acpi_memory_map);
    if (rc != PROS_ACPI_MEMORY_OK) {
        serial_write("ProsenjitOS: ACPI memory-map admission failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return;
    }
    if (boot_acpi_rsdp_size == 0u) {
        serial_write("ProsenjitOS: ACPI topology discovery skipped: no boot RSDP\n");
        return;
    }
    rc = pros_acpi_find_madt(boot_acpi_rsdp, boot_acpi_rsdp_size,
                             acpi_phys_reader, &reader,
                             &boot_acpi_topology);
    if (rc != PROS_ACPI_ROOT_OK) {
        uint64_t root_phys = boot_acpi_rsdp_root_phys();
        acpi_release_reader_mappings(&reader);
        serial_write("ProsenjitOS: ACPI RSDT/XSDT MADT discovery failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; root phys=");
        serial_hex64(root_phys);
        serial_write("; RSDP revision=");
        serial_hex64(boot_acpi_rsdp_size > 15u ? boot_acpi_rsdp[15] : 0u);
        serial_write("; reader requests=");
        serial_hex64(reader.request_count);
        serial_write("; last phys=");
        serial_hex64(reader.last_physical);
        serial_write("; last length=");
        serial_hex64(reader.last_length);
        serial_write("\n");
        return;
    }
    serial_write("ProsenjitOS: ACPI MADT discovered; physical address=");
    serial_hex64(boot_acpi_topology.madt_phys);
    serial_write("; bytes=");
    serial_hex64(boot_acpi_topology.madt_length);
    serial_write("; root=");
    serial_write(boot_acpi_topology.used_xsdt ? "XSDT" : "RSDT");
    serial_write("\n");

    /* Decode MADT through the same bounded firmware mapping before any
     * APIC/MMIO operation. This does not enable LAPIC/IOAPIC delivery. */
    {
        const uint8_t *madt_bytes = 0;
        rc = acpi_phys_reader(&reader, boot_acpi_topology.madt_phys,
                              boot_acpi_topology.madt_length, &madt_bytes);
        if (rc == 0)
            rc = pros_acpi_madt_parse(madt_bytes,
                                      boot_acpi_topology.madt_length,
                                      &boot_acpi_madt);
        acpi_release_reader_mappings(&reader);
        if (rc != PROS_ACPI_MADT_OK) {
            serial_write("ProsenjitOS: ACPI MADT parse failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            return;
        }
    }
    serial_write("ProsenjitOS: ACPI MADT parsed; CPUs=");
    serial_hex64(boot_acpi_madt.cpu_count);
    serial_write("; IOAPICs=");
    serial_hex64(boot_acpi_madt.ioapic_count);
    serial_write("; interrupt overrides=");
    serial_hex64(boot_acpi_madt.iso_count);
    serial_write("\n");
}


static struct pros_cpu_hybrid_info kernel_cpu_read_hybrid_info(void)
{
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    uint32_t max_basic_leaf = 0u, vendor_ebx = 0u, vendor_edx = 0u;
    uint32_t vendor_ecx = 0u, leaf7_edx = 0u, leaf1a_eax = 0u;
    struct pros_cpu_hybrid_info info = {0u, 0u, 0u, 0u};

    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(0u), "c"(0u) : "memory");
    max_basic_leaf = eax;
    vendor_ebx = ebx;
    vendor_edx = edx;
    vendor_ecx = ecx;
    if (max_basic_leaf >= 7u) {
        eax = 7u; ecx = 0u;
        __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                          : : "memory");
        leaf7_edx = edx;
    }
    if (max_basic_leaf >= 0x1Au) {
        eax = 0x1Au; ecx = 0u;
        __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                          : : "memory");
        leaf1a_eax = eax;
    }
    if (pros_cpu_hybrid_info_decode(max_basic_leaf,
                                    vendor_ebx, vendor_edx, vendor_ecx,
                                    leaf7_edx, leaf1a_eax, &info) != 0)
        return (struct pros_cpu_hybrid_info){0u, 0u, 0u, 0u};
    return info;
}

static uint32_t kernel_current_xapic_id(void)
{
    uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ volatile ("cpuid"
                      : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      :
                      : "memory");
    return (ebx >> 24) & 0xFFu;
}

static int kernel_cpu_prepare_ap_arch(void);

/*
 * Build immutable BSP/AP topology and the validated CPU-local registry.
 * Firmware topology is used only when the BSP xAPIC identity is provable.
 * Otherwise, fail closed to a one-CPU topology; no AP is guessed or started.
 */
static int kernel_cpu_bootstrap_local(void)
{
    const uint32_t bsp_apic_id = boot_cpu_features.has_apic
        ? kernel_current_xapic_id() : 0u;
    int topology_rc = PROS_CPU_TOPOLOGY_ENOBSP;

    if (boot_cpu_features.has_apic && boot_acpi_madt.cpu_count != 0u)
        topology_rc = pros_cpu_topology_build(
            &boot_acpi_madt, bsp_apic_id, 0u, &boot_cpu_topology_state);

    if (topology_rc != PROS_CPU_TOPOLOGY_OK) {
        serial_write("ProsenjitOS: CPU topology using BSP-only fallback; MADT rc=");
        serial_hex64((uint64_t)(int64_t)topology_rc);
        serial_write("\n");
        if (pros_cpu_topology_build_bsp(
                bsp_apic_id, &boot_cpu_topology_state) !=
            PROS_CPU_TOPOLOGY_OK)
            return -1;
    }

    if (pros_cpu_runtime_init(&boot_cpu_runtime_state,
                              &boot_cpu_topology_state) !=
            PROS_CPU_RUNTIME_OK ||
        pros_cpu_local_init(&boot_cpu_local_registry,
                            &boot_cpu_topology_state) !=
            PROS_CPU_LOCAL_OK)
        return -2;

    boot_cpu_current_local_record = pros_cpu_local_by_id(
        &boot_cpu_local_registry, boot_cpu_topology_state.bsp_index);
    if (!boot_cpu_current_local_record ||
        boot_cpu_current_local_record->self !=
            (uint64_t)(uintptr_t)boot_cpu_current_local_record ||
        boot_cpu_current_local_record->online != 1u)
        return -3;

    {
        const struct pros_cpu_hybrid_info hybrid = kernel_cpu_read_hybrid_info();
        boot_cpu_current_local_record->hybrid_part = hybrid.is_hybrid;
        boot_cpu_current_local_record->core_type_valid = hybrid.core_type_valid;
        boot_cpu_current_local_record->core_type = hybrid.core_type;
        boot_cpu_current_local_record->native_model_id = hybrid.native_model_id;
        serial_write("ProsenjitOS: BSP hybrid/core-type/model = ");
        serial_hex64(hybrid.is_hybrid); serial_write("/");
        serial_hex64(hybrid.core_type_valid); serial_write("/");
        serial_hex64(hybrid.core_type); serial_write("/");
        serial_hex64(hybrid.native_model_id); serial_write("\n");
    }

    boot_cpu_current_local_record->kernel_stack_top =
        (uint64_t)(uintptr_t)stack_top;
    boot_cpu_current_local_record->bootstrap_stack_top =
        (uint64_t)(uintptr_t)stack_top;
    boot_cpu_current_local_record->ist1_stack_top =
        (uint64_t)(uintptr_t)ist1_stack_top;
    boot_cpu_current_local_record->ist2_stack_top =
        (uint64_t)(uintptr_t)ist2_stack_top;
    boot_cpu_current_local_record->ist3_stack_top =
        (uint64_t)(uintptr_t)ist3_stack_top;
    {
        struct {
            uint16_t limit;
            uint64_t base;
        } __attribute__((packed)) active_idtr;
        __asm__ volatile ("sidt %0" : "=m"(active_idtr));
        if (active_idtr.limit == 0u || active_idtr.base < 0x00100000u ||
            active_idtr.base >= 0x40000000u)
            return -6;
        boot_cpu_current_local_record->idt_base = active_idtr.base;
        boot_cpu_current_local_record->idt_limit = active_idtr.limit;
    }

    if (pros_cpu_arch_prepare(
            &boot_cpu_arch_states[boot_cpu_topology_state.bsp_index],
            boot_cpu_current_local_record,
            (uint64_t)(uintptr_t)stack_top,
            (uint64_t)(uintptr_t)ist1_stack_top,
            (uint64_t)(uintptr_t)ist2_stack_top,
            (uint64_t)(uintptr_t)ist3_stack_top) != PROS_CPU_ARCH_OK ||
        pros_cpu_arch_validate(
            &boot_cpu_arch_states[boot_cpu_topology_state.bsp_index],
            boot_cpu_current_local_record) != PROS_CPU_ARCH_OK)
        return -4;

    if (kernel_cpu_prepare_ap_arch() != PROS_AP_CPU_PREPARE_OK)
        return -7;

    if (pros_cpu_local_validate(&boot_cpu_local_registry) !=
            PROS_CPU_LOCAL_OK ||
        pros_cpu_runtime_online_count(&boot_cpu_runtime_state) != 1u)
        return -5;

    serial_write("ProsenjitOS: BSP CPU-local registry and GDT/TSS descriptor preparation passed; APs remain offline\n");
    return 0;
}

struct pros_cpu_local *kernel_cpu_current_local_candidate(void)
{
    uint32_t id_register;
    struct pros_cpu_local *cpu = 0;

    if (boot_cpu_features.has_apic) {
        uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ volatile ("cpuid"
                          : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                          :
                          : "memory");
        if ((edx & (1u << 9)) == 0u)
            return 0;
        id_register = ebx & 0xFF000000u;
    } else {
        /* The no-APIC boot path is deliberately a one-CPU BSP fallback. */
        if (boot_cpu_topology_state.count != 1u ||
            boot_cpu_topology_state.bsp_index != 0u)
            return 0;
        id_register =
            boot_cpu_topology_state.cpus[0].apic_id << 24;
    }

    if (pros_cpu_local_find_candidate_xapic(
            &boot_cpu_local_registry, id_register, &cpu) !=
            PROS_CPU_LOCAL_OK ||
        !cpu || cpu->logical_id >= boot_cpu_topology_state.count)
        return 0;

    /*
     * The kernel currently admits only xAPIC topology. Cross-check the
     * immutable firmware topology against the CPU-local identity before
     * allowing early AP code to install GS_BASE or private descriptors.
     */
    const struct pros_cpu_topology_entry *topology =
        &boot_cpu_topology_state.cpus[cpu->logical_id];
    if (topology->x2apic != 0u ||
        topology->apic_id != cpu->apic_id ||
        topology->processor_uid != cpu->processor_uid ||
        topology->is_bsp != cpu->is_bsp ||
        cpu->self != (uint64_t)(uintptr_t)cpu)
        return 0;

    return cpu;
}

struct pros_cpu_local *kernel_cpu_current_local(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local_candidate();
    uint32_t low, high;
    uint64_t gs_base;

    if (!cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
        return 0;

    /* Kernel entry paths establish kernel GS with SWAPGS before C dispatch.
     * Reject user-GS windows or a stale/sibling CPU-local base. */
    __asm__ volatile ("rdmsr"
                      : "=a"(low), "=d"(high)
                      : "c"(0xC0000101u)
                      : "memory");
    gs_base = ((uint64_t)high << 32) | low;
    if (gs_base != cpu->self ||
        cpu->self != (uint64_t)(uintptr_t)cpu)
        return 0;
    return cpu;
}

struct pros_cpu_local_registry *kernel_cpu_local_registry(void)
{
    return kernel_cpu_current_local() ? &boot_cpu_local_registry : 0;
}

const struct pros_apic_lapic_probe *kernel_cpu_lapic_probe(void)
{
    if (boot_lapic_probe.physical_address == 0u ||
        boot_lapic_probe.virtual_address == 0u)
        return 0;
    return &boot_lapic_probe;
}

extern int cpu_set_kernel_stack(uint64_t stack_top);

void kernel_cpu_set_current_process(struct pros_process *process)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu) {
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    }
    __atomic_store_n(&cpu->current_process,
                     (uint64_t)(uintptr_t)process, __ATOMIC_RELEASE);
}

uint64_t kernel_cpu_current_kernel_stack_top(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    struct pros_cpu_arch_state *arch;
    uint64_t top;

    if (!cpu)
        return 0u;
    arch = pros_cpu_arch_state_for_cpu(
        cpu, boot_cpu_arch_states, boot_cpu_topology_state.count);
    if (!arch)
        return 0u;
    top = __atomic_load_n(&cpu->kernel_stack_top, __ATOMIC_ACQUIRE);
    return top != 0u && top == arch->tss.rsp0 ? top : 0u;
}

int kernel_cpu_set_kernel_stack(uint64_t stack_top)
{
    struct pros_cpu_local *cpu;
    struct pros_cpu_arch_state *arch;
    uint64_t old_top, flags;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    cpu = kernel_cpu_current_local();
    if (!cpu || stack_top == 0u) {
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" : : : "memory");
        return -1;
    }
    old_top = cpu->kernel_stack_top;
    arch = pros_cpu_arch_state_for_cpu(
        cpu, boot_cpu_arch_states, boot_cpu_topology_state.count);
    if (!arch || pros_cpu_arch_set_rsp0(arch, cpu, stack_top) !=
                     PROS_CPU_ARCH_OK) {
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" : : : "memory");
        return -1;
    }
    /*
     * cpu_set_kernel_stack() writes the legacy boot TSS, which is loaded
     * only by the BSP. APs run with the per-CPU TSS addressed by their
     * private GDT; pros_cpu_arch_set_rsp0() above already updates that live
     * TSS object. An AP must never overwrite the BSP's shared boot TSS.
     */
    if (cpu->is_bsp && cpu_set_kernel_stack(stack_top) != 0) {
        (void)pros_cpu_arch_set_rsp0(arch, cpu, old_top);
        if (flags & (1ULL << 9))
            __asm__ volatile ("sti" : : : "memory");
        return -1;
    }
    if (flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");
    return 0;
}

static void native_storage_fail(const char *stage, int rc)
{
    serial_write("ProsenjitOS: ERROR native storage test ");
    serial_write(stage);
    serial_write(" rc=");
    serial_hex64((uint64_t)(int64_t)rc);
    serial_write("\n");
    for (;;) __asm__ volatile ("cli; hlt");
}

struct idt_gate {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

static struct idt_gate idt[IDT_ENTRIES] __attribute__((aligned(4096)));
extern void idt_load(const struct idt_pointer *ptr);
extern void isr128(void);
extern void isr32(void);
extern void isr33(void);
extern void enter_user_mode(uint64_t entry, uint64_t stack_top, uint64_t initial_handle);
extern void cpu_load_tss(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern void thread_start_trampoline(void);
extern void user_test_entry(void);
extern char user_preempt_worker_entry[];
extern char user_smp_ipc_sender_entry[];

struct gdtr_snapshot {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));
extern void pros_cpu_arch_load_private(const struct gdtr_snapshot *gdtr,
                                       uint16_t tss_selector);
extern const uint8_t _binary_ap_trampoline_bin_start[];
extern const uint8_t _binary_ap_trampoline_bin_end[];
extern void pros_ap_long_mode_transition(void);

void debug_tss_descriptor(void) {
    struct gdtr_snapshot gdtr;
    __asm__ volatile ("sgdt %0" : "=m"(gdtr));
    serial_write("ProsenjitOS: GDTR base = ");
    serial_hex64(gdtr.base);
    serial_write("\n");
    serial_write("ProsenjitOS: GDTR limit = ");
    serial_hex64(gdtr.limit);
    serial_write("\n");
    volatile uint64_t *gdt = (volatile uint64_t *)(uintptr_t)gdtr.base;
    serial_write("ProsenjitOS: TSS descriptor low = ");
    serial_hex64(gdt[5]);
    serial_write("\n");
    serial_write("ProsenjitOS: TSS descriptor high = ");
    serial_hex64(gdt[6]);
    serial_write("\n");
}
extern void user_mode_exit_trampoline(void);
extern char __user_text_start[];
extern char __user_text_end[];
extern char __kernel_text_start[];
extern char __kernel_rodata_start[];
#define ISR(n) extern void isr##n(void);
ISR(0) ISR(1) ISR(2) ISR(3) ISR(4) ISR(5) ISR(6) ISR(7)
ISR(8) ISR(9) ISR(10) ISR(11) ISR(12) ISR(13) ISR(14) ISR(15)
ISR(16) ISR(17) ISR(18) ISR(19) ISR(20) ISR(21) ISR(22) ISR(23)
ISR(24) ISR(25) ISR(26) ISR(27) ISR(28) ISR(29) ISR(30) ISR(31)
extern void isr64(void); /* LAPIC local timer (0x40). */
extern void isr66(void); /* LAPIC TLB shootdown IPI (0x42). */
extern void isr67(void); /* LAPIC reschedule IPI (0x43). */

static void idt_set_gate(uint32_t n, void (*handler)(void), uint8_t ist) {
    uint64_t addr = (uint64_t)handler;
    idt[n].offset_low = (uint16_t)addr;
    idt[n].selector = 0x08;
    idt[n].ist = ist & 0x07u;
    idt[n].type_attr = 0x8E;
    idt[n].offset_mid = (uint16_t)(addr >> 16);
    idt[n].offset_high = (uint32_t)(addr >> 32);
    idt[n].zero = 0;
}
void idt_init(void) {
    static void (*const handlers[IDT_ENTRIES])(void) = {
        isr0,isr1,isr2,isr3,isr4,isr5,isr6,isr7,isr8,isr9,isr10,isr11,isr12,isr13,isr14,isr15,
        isr16,isr17,isr18,isr19,isr20,isr21,isr22,isr23,isr24,isr25,isr26,isr27,isr28,isr29,isr30,isr31
    };
    for (uint32_t i = 0; i < IDT_ENTRIES; ++i) idt[i].type_attr = 0;
    for (uint32_t i = 0; i < 32; ++i) idt_set_gate(i, handlers[i], 0);
    idt_set_gate(2, handlers[2], 1); /* dedicated NMI stack */
    idt_set_gate(8, handlers[8], 2); /* dedicated double-fault stack */
    /*
     * Keep #GP/#PF on the normal CPL0 stack while debugging the user entry
     * path. If delivery itself fails, #DF will still have its dedicated IST.
     */
    idt_set_gate(13, handlers[13], 0);
    /* Page faults use their own IST stack so a damaged task/bootstrap stack
     * cannot recursively destroy the first fault report. */
    idt_set_gate(14, handlers[14], 3);
    idt_set_gate(32, isr32, 0);
    idt_set_gate(33, isr33, 0);
    idt_set_gate(64, isr64, 0); /* per-CPU LAPIC timer. */
    /* Reserved SMP IPIs share the paranoid-SWAPGS common interrupt entry. */
    idt_set_gate(66, isr66, 0);
    idt_set_gate(67, isr67, 0);
    /* CPL3 syscall entry uses the scheduler-published per-thread RSP0.
     * Keep IST=0 so each syscall frame lives on its owning thread's kernel
     * stack rather than the shared IST1 stack. */
    idt_set_gate(128, isr128, 0);
    idt[128].type_attr = 0xEE;
    struct idt_pointer ptr = { (uint16_t)(sizeof(idt) - 1u), (uint64_t)idt };
    struct idt_pointer active;
    idt_load(&ptr);
    __asm__ volatile ("sidt %0" : "=m"(active));
    if (active.limit != ptr.limit || active.base != ptr.base) {
        serial_write("ProsenjitOS: ERROR IDTR load mismatch expected limit/base=");
        serial_hex64(ptr.limit);
        serial_write("/");
        serial_hex64(ptr.base);
        serial_write(" actual=");
        serial_hex64(active.limit);
        serial_write("/");
        serial_hex64(active.base);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
}
/* Copy the active BSP IDT and prepare independent AP stacks/GDT/TSS. */
_Static_assert(sizeof(struct idt_gate) * IDT_ENTRIES == PROS_AP_CPU_IDT_BYTES,
               "AP private IDT must match the 4-KiB x86 IDT image");

static int kernel_cpu_prepare_ap_arch(void)
{
    uint32_t prepared = 0u;
    for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
        struct pros_ap_cpu_arch_resources resources;
        int rc;
        if (i == boot_cpu_topology_state.bsp_index)
            continue;

        resources.idt_source = idt;
        resources.idt_source_bytes = sizeof(idt);
        resources.idt_image = boot_ap_idt_images[i];
        resources.idt_image_bytes = sizeof(boot_ap_idt_images[i]);
        resources.bootstrap_stack = boot_ap_bootstrap_stacks[i];
        resources.ist1_stack = boot_ap_ist1_stacks[i];
        resources.ist2_stack = boot_ap_ist2_stacks[i];
        resources.ist3_stack = boot_ap_ist3_stacks[i];

        rc = pros_ap_cpu_prepare_arch(&boot_cpu_runtime_state,
                                      &boot_cpu_local_registry,
                                      boot_cpu_arch_states, i, &resources);
        if (rc != PROS_AP_CPU_PREPARE_OK)
            return rc;
        ++prepared;
    }

    serial_write("ProsenjitOS: AP private IDT/GDT/TSS and bootstrap/IST stack preparation validated; candidates=");
    serial_hex64(prepared);
    serial_write("; APs remain offline and unscheduled\n");
    return PROS_AP_CPU_PREPARE_OK;
}


static __attribute__((noreturn)) void kernel_ap_entry_halt(void)
{
    for (;;)
        __asm__ volatile ("cli; hlt" ::: "memory");
}

static __attribute__((noreturn)) void kernel_ap_entry_fail(
    struct pros_ap_startup_mailbox *mailbox)
{
    if (mailbox)
        (void)pros_ap_startup_fail(mailbox, &boot_cpu_runtime_state);
    kernel_ap_entry_halt();
}

/*
 * AP-local LAPIC timer dispatch. The diagnostic one-shot tick is accepted
 * before ONLINE publication; periodic ticks become scheduler-preemption
 * opportunities only after the BSP has admitted this CPU.
 */
void kernel_lapic_timer_dispatch(void)
{
    /* AP timer runs before online publication; candidate lookup validates LAPIC identity without scheduler admission. */
    struct pros_cpu_local *cpu = kernel_cpu_current_local_candidate();
    const struct pros_apic_lapic_probe *probe = kernel_cpu_lapic_probe();

    if (!cpu || !probe || !probe->virtual_address)
        kernel_ap_entry_halt();

    {
        uint32_t sequence = __atomic_fetch_add(
            &cpu->timer_stats_sequence, 1u, __ATOMIC_ACQ_REL);
        if ((sequence & 1u) != 0u)
            kernel_ap_entry_halt();

        pros_apic_lapic_eoi(
            (volatile uint32_t *)(uintptr_t)probe->virtual_address);
        __atomic_fetch_add(&cpu->timer_local_tick_count, 1u,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&cpu->lapic_timer_eoi_count, 1u,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&cpu->timer_stats_sequence, 1u, __ATOMIC_RELEASE);
    }

    if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) == 0u)
        __atomic_store_n(&cpu->ap_timer_test_state, 1u, __ATOMIC_RELEASE);
}

int kernel_lapic_timer_should_preempt(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    uint64_t ticks;
    uint64_t last;

    if (!cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        return 0;

    ticks = __atomic_load_n(&cpu->timer_local_tick_count, __ATOMIC_ACQUIRE);
    last = __atomic_load_n(&cpu->timer_last_preempt_tick, __ATOMIC_ACQUIRE);
    if (ticks <= last || ticks - last < 10u)
        return 0;

    /*
     * Publish the preemption marker in the same per-CPU sequence domain as
     * tick/EOI. The timer ISR has IF clear, so this CPU is the sole writer;
     * remote diagnostics either see the old marker or this complete update.
     */
    {
        uint32_t sequence = __atomic_fetch_add(
            &cpu->timer_stats_sequence, 1u, __ATOMIC_ACQ_REL);
        if ((sequence & 1u) != 0u)
            kernel_ap_entry_halt();
        __atomic_store_n(&cpu->timer_last_preempt_tick, ticks,
                         __ATOMIC_RELAXED);
        __atomic_fetch_add(&cpu->timer_stats_sequence, 1u, __ATOMIC_RELEASE);
    }
    return 1;
}


/* Prove this AP has a local timer/EOI path before the READY handshake. */
static int kernel_ap_lapic_timer_selftest(
    struct pros_cpu_local *cpu, volatile uint32_t *registers,
    uint8_t max_lvt_entry)
{
    uint8_t delivered = 0u;

    if (!cpu ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE) != 0u)
        return -1;

    if (pros_apic_lapic_timer_start(registers, max_lvt_entry, 250000u) !=
        PROS_APIC_OK)
        return -1;

    __asm__ volatile ("sti" ::: "memory");
    for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
        if (__atomic_load_n(&cpu->ap_timer_test_state,
                            __ATOMIC_ACQUIRE) == 1u) {
            delivered = 1u;
            break;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    __asm__ volatile ("cli" ::: "memory");

    if (!delivered ||
        __atomic_load_n(&cpu->timer_local_tick_count, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&cpu->ap_timer_test_state, 2u, __ATOMIC_RELEASE);
        pros_apic_lapic_disable_delivery(registers, max_lvt_entry);
        return -1;
    }

    pros_apic_lapic_disable_delivery(registers, max_lvt_entry);
    return 0;
}

/* The AP parks on its own bootstrap stack until the BSP release-publishes
 * ONLINE. It never reads the shared startup mailbox after READY. */
static __attribute__((noreturn, noinline, used))
void kernel_ap_idle_wait_loop(struct pros_cpu_local *cpu)
{
    if (!cpu)
        kernel_ap_entry_halt();
    while (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 0u)
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u)
        kernel_ap_entry_halt();
    for (;;)
        __asm__ volatile ("sti; hlt" ::: "memory");
}

/*
 * Complete the AP READY edge on the final private bootstrap stack after
 * validating the C-entry one-shot/periodic timer and EOI proof. The next
 * timer/EOI on this stack is checked by BSP admission after ONLINE publication.
 * Until mailbox READY, the BSP keeps the shared startup page reserved and
 * the runtime state remains STARTING.
 */
static __attribute__((noreturn, noinline, used))
void kernel_ap_ready_idle_entry(
    struct pros_cpu_local *cpu,
    struct pros_ap_startup_mailbox *mailbox)
{
    if (!cpu || !mailbox)
        kernel_ap_entry_fail(mailbox);

    /*
     * The C-entry has already observed a one-shot timer/EOI and a periodic
     * timer/EOI before handing off to this final private bootstrap stack.
     * Do not wait for a second pre-READY periodic tick here: the BSP has its
     * own bounded READY deadline. A further timer/EOI on this stack is
     * verified by the BSP after ONLINE publication in
     * kernel_ap_admit_ready_cpus().
     */
    if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE) != 1u ||
        __atomic_load_n(&cpu->timer_local_tick_count, __ATOMIC_ACQUIRE) < 2u ||
        __atomic_load_n(&cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE) < 2u)
        kernel_ap_entry_fail(mailbox);

    serial_write_hex64_line("ProsenjitOS: AP final bootstrap stack entered; CPU=", cpu->logical_id, "\n");

    /* Publish READY from the final stack only after the C-entry timer tests. */
    if (pros_cpu_runtime_mark_ready(
            &boot_cpu_runtime_state, cpu->logical_id, cpu->apic_id) !=
        PROS_CPU_RUNTIME_OK) {
        serial_write("ProsenjitOS: AP runtime READY publication rejected; state=");
        serial_hex64(pros_cpu_runtime_state(
            &boot_cpu_runtime_state, cpu->logical_id));
        serial_write("\n");
        kernel_ap_entry_fail(mailbox);
    }
    serial_write_hex64_line("ProsenjitOS: AP runtime READY published; CPU=", cpu->logical_id, "\n");

    if (pros_ap_startup_mailbox_transition(
            mailbox, PROS_AP_STARTUP_STATE_ENTERED,
            PROS_AP_STARTUP_STATE_READY) != PROS_AP_STARTUP_OK) {
        serial_write("ProsenjitOS: AP mailbox READY publication rejected; CPU=");
        serial_hex64(cpu->logical_id);
        serial_write("\n");
        kernel_ap_entry_halt();
    }
    serial_write_hex64_line("ProsenjitOS: AP mailbox READY published; CPU=", cpu->logical_id, "\n");

    kernel_ap_idle_wait_loop(cpu);
}

static __attribute__((noreturn, noinline))
void kernel_ap_idle_on_bootstrap_stack(
    struct pros_cpu_local *cpu,
    struct pros_ap_startup_mailbox *mailbox)
{
    uint64_t top;

    if (!cpu || !mailbox)
        kernel_ap_entry_fail(mailbox);
    top = __atomic_load_n(&cpu->bootstrap_stack_top, __ATOMIC_ACQUIRE);
    /*
     * ProsenjitOS is currently linked at 1 MiB and uses the validated low
     * identity map for kernel/AP stacks. The AP preparation and CPU-architecture
     * validators enforce this same [1 MiB, 1 GiB) range; do not require a
     * higher-half address here or the AP will halt before publishing READY.
     */
    if (!pros_ap_cpu_bootstrap_stack_top_valid(top) ||
        __atomic_load_n(&cpu->kernel_stack_top, __ATOMIC_ACQUIRE) != top) {
        serial_write("ProsenjitOS: AP bootstrap stack rejected; top=");
        serial_hex64(top);
        serial_write("\n");
        kernel_ap_entry_halt();
    }

    serial_write_hex64_line("ProsenjitOS: AP bootstrap stack validated; top=", top, "\n");

    __asm__ volatile (
        "movq %2, %%rsi\n"
        "movq %1, %%rdi\n"
        "movq %0, %%rsp\n"
        "andq $-16, %%rsp\n"
        "call kernel_ap_ready_idle_entry\n"
        "ud2\n"
        :
        : "r"(top), "r"(cpu), "r"(mailbox)
        : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10",
          "r11", "cc", "memory");
    __builtin_unreachable();
}

static uint32_t boot_ap_ready_count;

/*
 * Called only by the validated real-mode SIPI trampoline after its 32-bit
 * bridge has enabled the BSP page tables and jumped into the linked RX text
 * transition stub. ABI: RDI=mailbox, RSI=observed xAPIC ID, RDX=logical ID.
 *
 * READY proves private descriptors and kernel GS are installed and
 * the local APIC's periodic timer/EOI path is running. The AP remains offline
 * (online=0) on its bootstrap stack; ipi_ready permits local interrupt entry,
 * but scheduler admission stays closed until the BSP's later all-AP preflight
 * and lifecycle publication pass.
 */
__attribute__((noreturn))
void pros_ap_kernel_entry(struct pros_ap_startup_mailbox *mailbox,
                          uint32_t observed_apic_id,
                          uint32_t logical_id)
{
    const uintptr_t mailbox_address = (uintptr_t)mailbox;
    const uint64_t trampoline_page =
        (uint64_t)mailbox_address & ~(uint64_t)(PROS_AP_STARTUP_PAGE_BYTES - 1u);
    const uint64_t mailbox_physical = (uint64_t)mailbox_address;
    const uint64_t expected_entry =
        (uint64_t)(uintptr_t)pros_ap_kernel_entry;
    struct pros_cpu_local *cpu;
    struct pros_cpu_arch_state *arch;
    struct pros_apic_base_info apic_base;
    struct pros_apic_lapic_info apic_info;
    struct gdtr_snapshot gdtr, active_gdtr;
    struct idt_pointer idtr, active_idtr;
    uint16_t active_tss = 0u;
    uint64_t current_cr3 = 0u;
    uint64_t gs_base = 0u, fs_base = 0u, kernel_gs_base = 0u;
    uint64_t raw_apic_base = 0u;
    uint64_t periodic_ticks_before = 0u;
    uint64_t periodic_eoi_before = 0u;
    uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
    uint8_t periodic_timer_delivered = 0u;
    uint32_t ext_max = 0x80000000u;
    uint32_t ap_physical_bits = 0u;
    volatile uint32_t *lapic_registers;
    int rc;

    /* The trampoline contract permits only mailbox-at-page+0xC00 in low RAM. */
    if (!mailbox || (mailbox_address & 63u) != 0u ||
        (mailbox_address & 0xFFFu) != PROS_AP_STARTUP_MAILBOX_OFFSET ||
        mailbox_address < 0x18000u + PROS_AP_STARTUP_MAILBOX_OFFSET ||
        mailbox_address > 0xA0000u - PROS_AP_STARTUP_MAILBOX_BYTES ||
        trampoline_page < 0x18000u ||
        trampoline_page >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        logical_id >= boot_cpu_topology_state.count ||
        logical_id >= boot_cpu_local_registry.count ||
        logical_id == boot_cpu_topology_state.bsp_index)
        kernel_ap_entry_halt();

    rc = pros_ap_startup_mailbox_validate(
        mailbox, mailbox_physical, trampoline_page,
        &boot_cpu_runtime_state, &boot_cpu_local_registry,
        boot_cpu_arch_states, expected_entry);
    if (rc != PROS_AP_STARTUP_OK ||
        mailbox->logical_id != logical_id ||
        mailbox->target_apic_id != observed_apic_id ||
        mailbox->generation == 0u)
        kernel_ap_entry_fail(mailbox);

    /* CPUID identity is independently checked again in 64-bit C. */
    __asm__ volatile ("cpuid"
                      : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      :
                      : "memory");
    if ((edx & ((1u << 5) | (1u << 9))) != ((1u << 5) | (1u << 9)) ||
        ((ebx >> 24) & 0xFFu) != observed_apic_id)
        kernel_ap_entry_fail(mailbox);

    eax = ext_max;
    __asm__ volatile ("cpuid"
                      : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      :
                      : "memory");
    ext_max = eax;
    if (ext_max < 0x80000008u)
        kernel_ap_entry_fail(mailbox);
    eax = 0x80000008u;
    ecx = 0u;
    __asm__ volatile ("cpuid"
                      : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                      :
                      : "memory");
    ap_physical_bits = (uint32_t)(eax & 0xFFu);
    if (ap_physical_bits != (uint32_t)boot_cpu_physical_bits)
        kernel_ap_entry_fail(mailbox);

    cpu = kernel_cpu_current_local_candidate();
    if (!cpu || cpu->logical_id != logical_id ||
        cpu->apic_id != observed_apic_id ||
        cpu->processor_uid !=
            boot_cpu_topology_state.cpus[logical_id].processor_uid ||
        cpu->is_bsp != 0u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u)
        kernel_ap_entry_fail(mailbox);

    {
        const struct pros_cpu_hybrid_info hybrid = kernel_cpu_read_hybrid_info();
        cpu->hybrid_part = hybrid.is_hybrid;
        cpu->core_type_valid = hybrid.core_type_valid;
        cpu->core_type = hybrid.core_type;
        cpu->native_model_id = hybrid.native_model_id;
    }

    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3) : : "memory");
    if (current_cr3 != mailbox->cr3)
        kernel_ap_entry_fail(mailbox);

    arch = pros_cpu_arch_state_for_cpu(
        cpu, boot_cpu_arch_states, boot_cpu_topology_state.count);
    if (!arch || pros_cpu_arch_validate(arch, cpu) != PROS_CPU_ARCH_OK)
        kernel_ap_entry_fail(mailbox);

    if (pros_ap_startup_mailbox_transition(
            mailbox, PROS_AP_STARTUP_STATE_PREPARED,
            PROS_AP_STARTUP_STATE_ENTERED) != PROS_AP_STARTUP_OK)
        kernel_ap_entry_fail(mailbox);

    /* Load this CPU's private GDT/TSS, then its copied private IDT. */
    gdtr.limit = cpu->gdt_limit;
    gdtr.base = cpu->gdt_base;
    idtr.limit = cpu->idt_limit;
    idtr.base = cpu->idt_base;
    pros_cpu_arch_load_private(&gdtr, cpu->tss_selector);
    idt_load(&idtr);

    __asm__ volatile ("sgdt %0" : "=m"(active_gdtr) : : "memory");
    __asm__ volatile ("sidt %0" : "=m"(active_idtr) : : "memory");
    __asm__ volatile ("str %0" : "=r"(active_tss) : : "memory");
    if (active_gdtr.limit != gdtr.limit ||
        active_gdtr.base != gdtr.base ||
        active_idtr.limit != idtr.limit ||
        active_idtr.base != idtr.base ||
        active_tss != cpu->tss_selector ||
        pros_cpu_arch_validate(arch, cpu) != PROS_CPU_ARCH_OK)
        kernel_ap_entry_fail(mailbox);

    /* Only after the private IDT exists do we publish the kernel GS identity. */
    if (pros_segment_state_init_cpu(cpu) != PROS_SEGMENT_STATE_OK)
        kernel_ap_entry_fail(mailbox);
    pros_segment_state_read_bases(&gs_base, &fs_base, &kernel_gs_base);
    if (gs_base != cpu->self || fs_base != 0u || kernel_gs_base != 0u)
        kernel_ap_entry_fail(mailbox);

    /* APIC_BASE is per-CPU. Reject x2APIC, a BSP-marked register or a
     * different physical LAPIC window before touching local APIC registers. */
    if (pros_apic_read_base_msr(1u, 1u, &raw_apic_base) != PROS_APIC_OK ||
        pros_apic_decode_base_msr(raw_apic_base, 1u, 1u,
                                  boot_cpu_physical_bits,
                                  &apic_base) != PROS_APIC_OK ||
        !apic_base.globally_enabled || apic_base.x2apic_enabled ||
        apic_base.is_bsp ||
        apic_base.physical_base != boot_lapic_probe.physical_address ||
        boot_lapic_probe.virtual_address == 0u)
        kernel_ap_entry_fail(mailbox);

    lapic_registers =
        (volatile uint32_t *)(uintptr_t)boot_lapic_probe.virtual_address;
    if (pros_apic_decode_lapic_registers(
            lapic_registers[0x020u / 4u],
            lapic_registers[0x030u / 4u], &apic_info) != PROS_APIC_OK ||
        apic_info.apic_id != observed_apic_id ||
        apic_info.apic_id != cpu->apic_id ||
        apic_info.version != boot_lapic_probe.info.version ||
        apic_info.max_lvt_entry < 5u ||
        pros_apic_lapic_initialize(
            lapic_registers, apic_info.max_lvt_entry,
            PROS_APIC_VECTOR_SPURIOUS, PROS_APIC_VECTOR_ERROR) !=
                PROS_APIC_OK ||
        (lapic_registers[0x0F0u / 4u] & (1u << 8)) != 0u)
        kernel_ap_entry_fail(mailbox);

    if (kernel_ap_lapic_timer_selftest(
            cpu, lapic_registers, apic_info.max_lvt_entry) != 0 ||
        (lapic_registers[0x0F0u / 4u] & (1u << 8)) != 0u ||
        __atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE) != 1u)
        kernel_ap_entry_fail(mailbox);

    /*
     * Switch from the verified one-shot diagnostic to the periodic local
     * timer while IF is still clear. IPI readiness is published only after
     * the AP's private IDT, local EOI path and periodic timer are operational.
     */
    if (pros_apic_lapic_timer_start_periodic(
            lapic_registers, apic_info.max_lvt_entry, 250000u) !=
                PROS_APIC_OK ||
        (lapic_registers[0x0F0u / 4u] & (1u << 8)) == 0u ||
        (lapic_registers[0x320u / 4u] & (1u << 16)) != 0u ||
        (lapic_registers[0x320u / 4u] & (1u << 17)) == 0u)
        kernel_ap_entry_fail(mailbox);
    /*
     * Verify a real periodic local-timer delivery while still in the AP C-entry.
     * Register readback alone does not prove that the AP can take the interrupt,
     * enter its private IDT, execute the handler and retire EOI. Keep ONLINE=0
     * and wait with IF=1; scheduler admission remains closed throughout.
     */
    periodic_ticks_before = __atomic_load_n(
        &cpu->timer_local_tick_count, __ATOMIC_ACQUIRE);
    periodic_eoi_before = __atomic_load_n(
        &cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&cpu->ipi_ready, 1u, __ATOMIC_RELEASE);
    __asm__ volatile ("sti" ::: "memory");
    for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
        if (__atomic_load_n(&cpu->timer_local_tick_count,
                            __ATOMIC_ACQUIRE) > periodic_ticks_before &&
            __atomic_load_n(&cpu->lapic_timer_eoi_count,
                            __ATOMIC_ACQUIRE) > periodic_eoi_before) {
            periodic_timer_delivered = 1u;
            break;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    __asm__ volatile ("cli" ::: "memory");
    if (!periodic_timer_delivered ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u) {
        __atomic_store_n(&cpu->ap_timer_test_state, 2u, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu->ipi_ready, 0u, __ATOMIC_RELEASE);
        pros_apic_lapic_disable_delivery(lapic_registers,
                                         apic_info.max_lvt_entry);
        kernel_ap_entry_fail(mailbox);
    }

    /*
     * The one-shot and first periodic timer/EOI checks have passed in C-entry.
     * Switch to the final bootstrap stack; READY is published there without
     * a second pre-READY timer wait. The BSP verifies a subsequent timer/EOI
     * after ONLINE publication.
     */
    kernel_ap_idle_on_bootstrap_stack(cpu, mailbox);
}

static int kernel_ap_startup_send_init(void *context,
                                      uint32_t destination_apic_id,
                                      uint8_t asserted)
{
    const struct pros_apic_lapic_probe *probe =
        (const struct pros_apic_lapic_probe *)context;
    if (probe != &boot_lapic_probe ||
        destination_apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT ||
        asserted > 1u)
        return -1;
    return pros_apic_send_ipi(
        probe, (uint8_t)destination_apic_id, PROS_APIC_IPI_INIT,
        0u, asserted, 1u) == PROS_APIC_OK ? 0 : -1;
}

static int kernel_ap_startup_send_sipi(void *context,
                                      uint32_t destination_apic_id,
                                      uint8_t startup_vector)
{
    const struct pros_apic_lapic_probe *probe =
        (const struct pros_apic_lapic_probe *)context;
    if (probe != &boot_lapic_probe ||
        destination_apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT ||
        startup_vector == 0u)
        return -1;
    return pros_apic_send_ipi(
        probe, (uint8_t)destination_apic_id, PROS_APIC_IPI_STARTUP,
        startup_vector, 1u, 0u) == PROS_APIC_OK ? 0 : -1;
}

static uint8_t kernel_ap_startup_inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0"
                      : "=a"(value)
                      : "Nd"(port)
                      : "memory");
    return value;
}

static void kernel_ap_startup_outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1"
                      :
                      : "a"(value), "Nd"(port)
                      : "memory");
}

/*
 * INIT/SIPI and READY delays use the PC-compatible 1.193182-MHz PIT channel 2,
 * independent of the channel-0 heartbeat. The BSP enters with IF=0; this
 * callback briefly enables interrupts and HLTs between OUT2 samples so the
 * AP vCPU can run while the BSP waits. PIT IRQ0 wakes the BSP at 100 Hz. The
 * callback always returns with IF=0 and restores speaker control on all paths.
 * Refuse to disturb an active speaker data gate.
 */
static int kernel_ap_startup_wait_us(void *context, uint32_t microseconds)
{
    uint16_t count = pros_ap_startup_pit_count(microseconds);
    uint64_t flags;
    uint8_t speaker_state;
    (void)context;

    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    if (count == 0u || (flags & (1ULL << 9)) != 0u)
        return -1;

    speaker_state = kernel_ap_startup_inb(0x61u);
    if ((speaker_state & 0x02u) != 0u)
        return -1;

    /* Gate channel 2, disable speaker data, then program mode 0 one-shot. */
    kernel_ap_startup_outb(
        0x61u, (uint8_t)((speaker_state & (uint8_t)~0x02u) | 0x01u));
    kernel_ap_startup_outb(0x43u, 0xB0u);
    kernel_ap_startup_outb(0x42u, (uint8_t)(count & 0xFFu));
    kernel_ap_startup_outb(0x42u, (uint8_t)(count >> 8));

    for (uint32_t wakeups = 0u; wakeups < 100000u; ++wakeups) {
        if ((kernel_ap_startup_inb(0x61u) & 0x20u) != 0u) {
            kernel_ap_startup_outb(0x61u, speaker_state);
            return 0;
        }
        /* IRQ0 is the periodic wake source; restore the coordinator's IF=0. */
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
    }

    kernel_ap_startup_outb(0x61u, speaker_state);
    return -1;
}

/*
 * The PMM deliberately reserves the first MiB, so the RAM direct map omits
 * the firmware-selected SIPI page. Install one supervisor-only identity
 * mapping for the 4-KiB trampoline/mailbox page; AP entry passes this low
 * linear address to C after loading the BSP CR3. Retain the alias for the boot
 * lifetime: low memory is permanently excluded from PMM, and tearing it down
 * would require remote TLB invalidation before APs are admitted.
 */
static int kernel_ap_trampoline_identity_map(uint64_t physical_page,
                                             uint8_t *created_out)
{
    uint64_t flags = 0u;
    uint64_t translated;

    if (!created_out || physical_page < 0x18000u ||
        physical_page >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        (physical_page & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u)
        return -1;
    *created_out = 0u;

    translated = paging_translate(physical_page);
    if (translated == 0u) {
        if (paging_map_page(physical_page, physical_page,
                            PROSENJIT_PAGE_WRITABLE |
                            PROSENJIT_PAGE_NX) != 0)
            return -1;
        *created_out = 1u;
        translated = paging_translate(physical_page);
    }
    if (translated != physical_page ||
        paging_query_page(physical_page, &flags) != 0 ||
        (flags & (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        (flags & PROSENJIT_PAGE_USER) != 0u) {
        if (*created_out) {
            paging_unmap_page(physical_page);
            *created_out = 0u;
        }
        return -1;
    }
    return 0;
}

static int kernel_ap_startup_all(void)
{
    uint64_t saved_flags;
    uint64_t trampoline_page = 0u;
    uint64_t cr3 = 0u;
    uint64_t kernel_length;
    uint64_t image_bytes;
    uint8_t trampoline_identity_created = 0u;
    uint32_t ready_count = 0u;
    struct pros_ap_startup_mailbox *mailbox;
    const uint8_t *image =
        _binary_ap_trampoline_bin_start;

    if (boot_cpu_topology_state.count <= 1u) {
        serial_write("ProsenjitOS: AP startup skipped; firmware topology has no discovered AP candidates\n");
        return 0;
    }
    if (!boot_acpi_snapshot_valid) {
        serial_write("ProsenjitOS: AP startup skipped; no validated Boot-v1 memory map\n");
        return 0;
    }
    if (boot_lapic_probe.physical_address == 0u ||
        boot_lapic_probe.virtual_address == 0u) {
        serial_write("ProsenjitOS: AP startup skipped; BSP LAPIC admission unavailable\n");
        return 0;
    }
    if (pros_ap_startup_pit_count(200u) == 0u ||
        pros_ap_startup_pit_count(10000u) == 0u) {
        serial_write("ProsenjitOS: AP startup skipped; PIT channel-2 timing contract is invalid\n");
        return 0;
    }

    image_bytes = (uint64_t)(uintptr_t)_binary_ap_trampoline_bin_end -
                  (uint64_t)(uintptr_t)_binary_ap_trampoline_bin_start;
    kernel_length = (uint64_t)(uintptr_t)__kernel_end -
                    (uint64_t)(uintptr_t)__kernel_start;
    if (image_bytes == 0u || image_bytes > PROS_AP_STARTUP_MAILBOX_OFFSET ||
        image_bytes > UINT32_MAX || kernel_length == 0u) {
        serial_write("ProsenjitOS: AP startup skipped; trampoline/kernel image bounds invalid\n");
        return 0;
    }

    /*
     * The BIOS Data Area is not guaranteed to remain identity-mapped after
     * paging is enabled. Never dereference 0x40E/0x413 here: cap the SIPI
     * search at 512 KiB (below the architectural EBDA floor), and let the
     * validated E820/Boot-v1 map plus explicit reservations select the page.
     */
    if (pros_ap_trampoline_page_select_boot_v1(
            &boot_acpi_snapshot_view,
            (uint64_t)(uintptr_t)__kernel_start, kernel_length,
            PROS_AP_CONSERVATIVE_EBDA_SEGMENT,
            PROS_AP_CONVENTIONAL_SCAN_CEILING_KB,
            &trampoline_page) != 0) {
        serial_write("ProsenjitOS: AP startup skipped; no firmware-usable SIPI page below 1 MiB\n");
        return 0;
    }
    if (kernel_ap_trampoline_identity_map(
            trampoline_page, &trampoline_identity_created) != 0) {
        serial_write("ProsenjitOS: AP startup skipped; SIPI page identity mapping unavailable\n");
        return 0;
    }

    if (pros_ap_startup_trampoline_page_prepare(
            (void *)(uintptr_t)trampoline_page, trampoline_page,
            image, (uint32_t)image_bytes,
            (uint64_t)(uintptr_t)pros_ap_long_mode_transition,
            (uint64_t)(uintptr_t)__kernel_text_start,
            (uint64_t)(uintptr_t)__kernel_text_end) != PROS_AP_STARTUP_OK) {
        if (trampoline_identity_created)
            paging_unmap_page(trampoline_page);
        serial_write("ProsenjitOS: AP startup skipped; SIPI trampoline page preparation failed\n");
        return 0;
    }

    mailbox = (struct pros_ap_startup_mailbox *)(uintptr_t)(
        trampoline_page + PROS_AP_STARTUP_MAILBOX_OFFSET);
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3) : : "memory");

    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(saved_flags) : : "memory");
    for (uint32_t logical_id = 0u;
         logical_id < boot_cpu_topology_state.count;
         ++logical_id) {
        int rc;
        struct pros_cpu_local *cpu;
        if (logical_id == boot_cpu_topology_state.bsp_index)
            continue;
        cpu = pros_cpu_local_candidate_by_id(&boot_cpu_local_registry, logical_id);
        if (!cpu || cpu->is_bsp != 0u ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u) {
            serial_write("ProsenjitOS: AP startup aborted; candidate record changed before INIT/SIPI\n");
            break;
        }

        boot_ap_startup_generation++;
        if (boot_ap_startup_generation == 0u)
            boot_ap_startup_generation = 1u;
        rc = pros_ap_startup_mailbox_prepare(
            mailbox,
            trampoline_page + PROS_AP_STARTUP_MAILBOX_OFFSET,
            trampoline_page, &boot_cpu_runtime_state,
            &boot_cpu_local_registry, boot_cpu_arch_states,
            logical_id, cr3,
            (uint64_t)(uintptr_t)pros_ap_kernel_entry,
            boot_ap_startup_generation);
        if (rc != PROS_AP_STARTUP_OK) {
            serial_write("ProsenjitOS: AP mailbox preparation failed for logical CPU ");
            serial_hex64(logical_id);
            serial_write("; rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            break;
        }

        rc = pros_ap_startup_start_validated(
            mailbox,
            trampoline_page + PROS_AP_STARTUP_MAILBOX_OFFSET,
            trampoline_page, &boot_cpu_runtime_state,
            &boot_cpu_local_registry, boot_cpu_arch_states,
            (uint64_t)(uintptr_t)pros_ap_kernel_entry,
            kernel_ap_startup_send_init, kernel_ap_startup_send_sipi,
            kernel_ap_startup_wait_us,
            (void *)&boot_lapic_probe,
            PROS_AP_STARTUP_KERNEL_READY_POLLS);
        struct pros_cpu_local_timer_stats timer_stats;
        int timer_stats_rc = pros_cpu_local_timer_stats_snapshot_retry(
            cpu, &timer_stats, PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES);
        if (rc != PROS_AP_STARTUP_OK ||
            pros_cpu_runtime_state(&boot_cpu_runtime_state, logical_id) !=
                PROS_CPU_READY ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE) != 1u ||
            timer_stats_rc != PROS_CPU_LOCAL_OK ||
            timer_stats.ticks == 0u ||
            timer_stats.eoi_count != timer_stats.ticks) {
            serial_write("ProsenjitOS: AP startup failed for logical CPU ");
            serial_hex64(logical_id);
            serial_write("; rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; runtime=");
            serial_hex64(pros_cpu_runtime_state(&boot_cpu_runtime_state,
                                                logical_id));
            serial_write("; mailbox=");
            serial_hex64(__atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE));
            serial_write("; online=");
            serial_hex64(__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE));
            serial_write("; ipi_ready=");
            serial_hex64(__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE));
            serial_write("; timer_test=");
            serial_hex64(__atomic_load_n(&cpu->ap_timer_test_state,
                                         __ATOMIC_ACQUIRE));
            if (timer_stats_rc == PROS_CPU_LOCAL_OK) {
                serial_write("; ticks=");
                serial_hex64(timer_stats.ticks);
                serial_write("; EOI=");
                serial_hex64(timer_stats.eoi_count);
            } else {
                serial_write("; timer-stats=unstable");
            }
            serial_write("\n");
            /* A non-READY attempt may still be consuming the shared page. */
            break;
        }

        serial_write("ProsenjitOS: AP-local LAPIC one-shot and periodic timer setup passed; CPU=");
        serial_hex64(logical_id);
        serial_write("; ticks=");
        serial_hex64(timer_stats.ticks);
        serial_write("; EOI=");
        serial_hex64(timer_stats.eoi_count);
        serial_write("\n");
        ++ready_count;
        /* The AP has published READY and no longer reads the shared mailbox. */
        {
            const struct pros_ap_startup_mailbox empty = {0};
            *mailbox = empty;
            __atomic_thread_fence(__ATOMIC_RELEASE);
        }
    }

    if (saved_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");

    if (ready_count == boot_cpu_topology_state.count - 1u) {
        serial_write("ProsenjitOS: AP C-entry verified and READY; online/scheduler admission withheld; READY=");
        serial_hex64(ready_count);
        serial_write(", ONLINE=");
        serial_hex64(pros_cpu_runtime_online_count(&boot_cpu_runtime_state));
        serial_write("\n");
    } else {
        serial_write("ProsenjitOS: AP startup coordinator stopped before all APs reached READY; READY=");
        serial_hex64(ready_count);
        serial_write(", expected=");
        serial_hex64(boot_cpu_topology_state.count - 1u);
        serial_write(", ONLINE=");
        serial_hex64(pros_cpu_runtime_online_count(&boot_cpu_runtime_state));
        serial_write("\n");
    }
    boot_ap_ready_count = ready_count;
    /* Keep the single SIPI page alias: APs may retain its translation, and
     * low memory is permanently reserved rather than returned to the PMM. */
    return (int)ready_count;
}

/*
 * The AP startup phase runs before heap/process/thread initialization. This
 * later handoff is called only after all BSP self-tests and the boot process
 * are ready. Per-CPU ownership, reaping pins, TSS stacks, and TLB shootdown
 * acknowledgement are established before ONLINE is release-published.
 */
static void kernel_ap_admission_report_failure(
    const char *stage, uint32_t logical_id,
    const struct pros_cpu_local *cpu)
{
    serial_write("ProsenjitOS: AP admission diagnostic; stage=");
    serial_write(stage);
    serial_write("; CPU=");
    serial_hex64(logical_id);
    serial_write("; runtime-online=");
    serial_hex64(pros_cpu_runtime_online_count(&boot_cpu_runtime_state));
    serial_write("; registry-address=");
    serial_hex64((uint64_t)(uintptr_t)&boot_cpu_local_registry);
    serial_write("; registry-alignment=");
    serial_hex64((uint64_t)((uintptr_t)&boot_cpu_local_registry & 63u));
    serial_write("; registry-count=");
    serial_hex64(boot_cpu_local_registry.count);
    serial_write("; registry-bsp-index=");
    serial_hex64(boot_cpu_local_registry.bsp_index);
    serial_write("; local-registry-identity=");
    serial_hex64((uint64_t)(int64_t)pros_cpu_local_validate_identity(
        &boot_cpu_local_registry));
    serial_write("; local-registry-state=");
    serial_hex64((uint64_t)(int64_t)pros_cpu_local_validate(
        &boot_cpu_local_registry));
    if (!cpu)
        return;

    serial_write("; runtime-state=");
    serial_hex64(pros_cpu_runtime_state(&boot_cpu_runtime_state, logical_id));
    serial_write("; online=");
    serial_hex64(__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE));
    serial_write("; ipi-ready=");
    serial_hex64(__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE));
    serial_write("; timer-test=");
    serial_hex64(__atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE));
    {
        struct pros_cpu_local_timer_stats timer_stats;
        if (pros_cpu_local_timer_stats_snapshot_retry(
                cpu, &timer_stats,
                PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES) == PROS_CPU_LOCAL_OK) {
            serial_write("; ticks=");
            serial_hex64(timer_stats.ticks);
            serial_write("; eoi=");
            serial_hex64(timer_stats.eoi_count);
            serial_write("; last-preempt=");
            serial_hex64(timer_stats.last_preempt_tick);
        } else {
            serial_write("; timer-stats=unstable");
        }
    }
    serial_write("; current-thread=");
    serial_hex64(__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE));
    serial_write("; current-process=");
    serial_hex64(__atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE));
    serial_write("; pending-acquire=");
    serial_hex64(__atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE));
    serial_write("; pending-release=");
    serial_hex64(__atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE));
    serial_write("\n");
}

#ifdef PROSENJIT_TEST_BOOT
/*
 * Exercise the production address-space reclamation path with a mapping that
 * is installed while only the BSP is resident, then removed after AP ONLINE.
 * The remote target must execute the real LAPIC TLB IPI, publish its matching
 * generation ACK, EOI the vector, and only then may the owned frame be freed.
 */
/*
 * Exercise the real fixed-vector reschedule IPI against every online AP,
 * including CPUs that are currently idle and have no runnable thread.
 * The receive handler must enter the per-CPU IDT path, issue exactly one EOI,
 * and retire the pending request before this coordinator accepts the result.
 */
static int kernel_smp_map_private_user_stack(
    struct pros_process *process, uint64_t virtual_address)
{
    uint64_t page;
    uint64_t translated = 0u;
    uint64_t flags = 0u;

    if (!process || virtual_address == 0u ||
        (virtual_address & (PROSENJIT_PAGE_SIZE - 1u)) != 0u)
        return -1;
    if (address_space_translate_user(
            &process->address_space, virtual_address,
            &translated, &flags) == 0)
        return -2;

    page = physical_page_alloc_user();
    if (page == 0u)
        return -3;
    for (uint32_t i = 0u; i < PROSENJIT_PAGE_SIZE; ++i)
        ((volatile uint8_t *)(uintptr_t)page)[i] = 0u;

    if (address_space_map_user_page_owned(
            &process->address_space, virtual_address, page,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(page);
        return -4;
    }
    if (address_space_translate_user(
            &process->address_space, virtual_address,
            &translated, &flags) != 0 ||
        translated != page ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX))
        return -5;

    return 0;
}

static int kernel_smp_prepare_user_worker_thread(
    struct pros_thread *thread, struct pros_process *process,
    uint64_t tid, uint64_t user_text_start, uint64_t user_text_end,
    uint64_t user_stack_top, uint64_t user_entry, uint64_t user_argument,
    uint64_t cpu_affinity_mask)
{
    struct pros_interrupt_frame *frame;

    if (!thread || !process || tid == 0u ||
        user_entry < user_text_start || user_entry >= user_text_end ||
        user_stack_top == 0u || (user_stack_top & 0xFULL) != 0u)
        return -1;
    if (thread_init(thread, process, tid,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0)
        return -2;

    frame = &thread->user_interrupt_frame_storage;
    for (uint32_t i = 0u;
         i < sizeof(*frame) / sizeof(uint64_t); ++i)
        ((uint64_t *)frame)[i] = 0u;
    frame->rip = PROSENJIT_USER_CODE_VA + (user_entry - user_text_start);
    frame->rdi = user_argument;
    thread->cpu_affinity_mask = cpu_affinity_mask;
    frame->cs = 0x1Bu;
    frame->rflags = 0x202u;
    frame->user_rsp = user_stack_top;
    frame->user_ss = 0x23u;
    if (frame->rip < PROSENJIT_USER_CODE_VA ||
        frame->rip >= PROSENJIT_USER_CODE_VA +
                      (user_text_end - user_text_start))
        return -3;

    thread->interrupt_frame = frame;
    thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (thread_set_state(thread, PROS_THREAD_READY) != 0)
        return -4;
    if (thread_enqueue(thread) != 0)
        return -5;
    return 0;
}


/* Runs on an AP in the disposable test process until the reschedule IPI
 * switches it away. The process address-space owner is therefore genuinely
 * resident on that AP while the BSP begins teardown. */
static void kernel_smp_teardown_worker_entry(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS) {
        for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
    }
    for (;;) {
        __atomic_fetch_add(&kernel_smp_teardown_progress[cpu->logical_id],
                           1u, __ATOMIC_RELAXED);
        __asm__ volatile ("pause" ::: "memory");
    }
}

/*
 * Runtime acceptance for cross-CPU process teardown:
 *  - one process-owned kernel worker is pinned to each admitted AP;
 *  - the BSP verifies each AP is actually executing in that process;
 *  - process_exit closes admission, sends reschedule IPIs and waits for
 *    every current_process, pending acquire/release and active RSP0 stack pin;
 *  - process_wait may reclaim the address space and worker stacks only after
 *    all APs have left the process.
 */
static int kernel_smp_runtime_process_teardown_verify(
    struct pros_process *parent, uint32_t expected_remote_targets)
{
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    uint32_t targets[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint32_t target_count = 0u;
    uint32_t prepared_count = 0u;
    int preparation_rc = 0;
    int exit_rc = -1;
    int wait_rc = -1;
    int32_t exit_code = -1;
    uint64_t irq_flags = 0u;

    if (!parent || !registry || registry->count < 2u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        expected_remote_targets == 0u ||
        expected_remote_targets >= registry->count)
        return -1;

    if (process_create(parent, &kernel_smp_teardown_process,
                       KERNEL_SMP_TEARDOWN_TEST_PID,
                       PROS_SECURITY_LIMITED) != 0)
        return -2;

    for (uint32_t i = 0u; i < PROS_CPU_TOPOLOGY_MAX_CPUS; ++i)
        __atomic_store_n(&kernel_smp_teardown_progress[i], 0u,
                         __ATOMIC_RELAXED);

    /* Prepare one separately-affined thread for every ONLINE AP. */
    for (uint32_t i = 0u; i < registry->count; ++i) {
        struct pros_cpu_local *cpu = &registry->cpus[i];
        if (cpu->is_bsp)
            continue;
        if (__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
            continue;
        if (__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            cpu->logical_id >= 64u) {
            preparation_rc = -3;
            break;
        }
        if (target_count >= expected_remote_targets) {
            preparation_rc = -4;
            break;
        }

        struct pros_thread *thread =
            &kernel_smp_teardown_threads[cpu->logical_id];
        uint64_t tid = KERNEL_SMP_TEARDOWN_TEST_TID_BASE + cpu->logical_id;
        if (thread_init(thread, &kernel_smp_teardown_process, tid,
                        (uint64_t)(uintptr_t)kernel_smp_teardown_worker_entry) != 0) {
            preparation_rc = -5;
            break;
        }
        /* Affinity is immutable after queue publication. */
        thread->cpu_affinity_mask = 1ULL << cpu->logical_id;
        if (thread_set_state(thread, PROS_THREAD_READY) != 0 ||
            thread_enqueue(thread) != 0) {
            preparation_rc = -6;
            break;
        }
        targets[target_count++] = cpu->logical_id;
        ++prepared_count;
    }

    if (preparation_rc == 0 && target_count != expected_remote_targets)
        preparation_rc = -7;

    if (preparation_rc == 0 &&
        pros_smp_ipi_kick_online_cpus() != PROS_SMP_IPI_OK)
        preparation_rc = -8;

    if (preparation_rc == 0) {
        uint8_t all_resident = 0u;
        for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
            all_resident = 1u;
            for (uint32_t n = 0u; n < target_count; ++n) {
                uint32_t logical_id = targets[n];
                struct pros_cpu_local *cpu = &registry->cpus[logical_id];
                struct pros_thread *thread =
                    &kernel_smp_teardown_threads[logical_id];
                uint64_t process_before = __atomic_load_n(
                    &cpu->current_process, __ATOMIC_ACQUIRE);
                uint64_t thread_before = __atomic_load_n(
                    &cpu->current_thread, __ATOMIC_ACQUIRE);
                uint64_t acquire_before = __atomic_load_n(
                    &cpu->pending_thread_acquire, __ATOMIC_ACQUIRE);
                uint64_t release_before = __atomic_load_n(
                    &cpu->pending_thread_release, __ATOMIC_ACQUIRE);
                uint64_t progress = __atomic_load_n(
                    &kernel_smp_teardown_progress[logical_id], __ATOMIC_ACQUIRE);
                uint64_t process_after = __atomic_load_n(
                    &cpu->current_process, __ATOMIC_ACQUIRE);
                uint64_t thread_after = __atomic_load_n(
                    &cpu->current_thread, __ATOMIC_ACQUIRE);
                uint64_t acquire_after = __atomic_load_n(
                    &cpu->pending_thread_acquire, __ATOMIC_ACQUIRE);
                uint64_t release_after = __atomic_load_n(
                    &cpu->pending_thread_release, __ATOMIC_ACQUIRE);

                if (process_before != (uint64_t)(uintptr_t)&kernel_smp_teardown_process ||
                    process_after != process_before ||
                    thread_before != (uint64_t)(uintptr_t)thread ||
                    thread_after != thread_before ||
                    acquire_before != 0u || acquire_after != 0u ||
                    release_before != 0u || release_after != 0u ||
                    __atomic_load_n(&thread->process, __ATOMIC_ACQUIRE) !=
                        &kernel_smp_teardown_process ||
                    thread_state(thread) != PROS_THREAD_RUNNING ||
                    progress < KERNEL_SMP_TEARDOWN_PROGRESS_MIN) {
                    all_resident = 0u;
                    break;
                }
            }
            if (all_resident)
                break;
            if ((spins & 0x3FFFu) == 0u)
                (void)pros_smp_ipi_kick_online_cpus();
            __asm__ volatile ("pause" ::: "memory");
        }
        if (!all_resident)
            preparation_rc = -9;
    }

    /* process_exit()/process_wait() require local IRQs masked. AP interrupts
     * remain enabled and continue servicing the remote reschedule requests. */
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) : : "memory");
    exit_rc = process_exit(&kernel_smp_teardown_process, 1337);
    if (exit_rc == 0) {
#if defined(PROSENJIT_TEST_BOOT)
        /*
         * N-17 late-ACK acceptance: the target AP performs INVLPG and LAPIC
         * EOI, then holds the same production IPI handler before ACK publish.
         * The BSP must time out and abandon that exact generation without
         * freeing its frame; after the late ACK, a second wait retires the
         * original ticket and only then reclaims the stack page.
         */
        const uint32_t held_cpu_id = targets[0];
        struct pros_cpu_local *held_cpu = &registry->cpus[held_cpu_id];
        uint64_t request_before = __atomic_load_n(
            &held_cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        uint64_t ack_before = __atomic_load_n(
            &held_cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
        uint64_t eoi_before = __atomic_load_n(
            &held_cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
        uint64_t invalidations_before = __atomic_load_n(
            &held_cpu->tlb_ipi_invalidation_count, __ATOMIC_ACQUIRE);
        int first_wait_rc = -1;
        int gate_entered = 0;
        int retained_ticket = 0;
        int gate_state_valid = 0;
        struct pros_thread *ticket_owner = 0;
        uint64_t held_generation = 0u;
        uint64_t held_virtual_address = 0u;
        uint64_t held_physical_page = 0u;

        if (pros_cpu_local_test_hold_next_tlb_ack(held_cpu_id) == 0) {
            first_wait_rc = process_wait(
                parent, KERNEL_SMP_TEARDOWN_TEST_PID, &exit_code);

            for (uint32_t spins = 0u;
                 spins < KERNEL_SMP_TEARDOWN_ACK_HOLD_SPINS; ++spins) {
                if (pros_cpu_local_test_tlb_ack_hold_entered() != 0u) {
                    gate_entered = 1;
                    break;
                }
                __asm__ volatile ("pause" ::: "memory");
            }

            for (uint32_t n = 0u; n < prepared_count; ++n) {
                struct pros_thread *thread =
                    &kernel_smp_teardown_threads[targets[n]];
                uint64_t bit = 1ULL << held_cpu_id;
                if (thread->kernel_stack_base &&
                    thread->kernel_stack_tlb_ticket.magic ==
                        PROS_TLB_SHOOTDOWN_TICKET_MAGIC &&
                    (thread->kernel_stack_tlb_ticket.pending_mask & bit) != 0u &&
                    thread->kernel_stack_unmapped_mask != 0u) {
                    ticket_owner = thread;
                    held_generation =
                        thread->kernel_stack_tlb_ticket.generation[held_cpu_id];
                    held_virtual_address =
                        thread->kernel_stack_tlb_ticket.virtual_address;
                    if (held_virtual_address >=
                            (uint64_t)(uintptr_t)thread->kernel_stack_base &&
                        held_virtual_address <
                            (uint64_t)(uintptr_t)thread->kernel_stack_base +
                                thread->kernel_stack_size &&
                        ((held_virtual_address -
                          (uint64_t)(uintptr_t)thread->kernel_stack_base) &
                         (PROSENJIT_PAGE_SIZE - 1u)) == 0u) {
                        uint64_t page_index =
                            (held_virtual_address -
                             (uint64_t)(uintptr_t)thread->kernel_stack_base) /
                            PROSENJIT_PAGE_SIZE;
                        if (page_index < 4u)
                            held_physical_page = thread->kernel_stack_pages[page_index];
                    }
                    retained_ticket = 1;
                    break;
                }
            }

            uint64_t request = __atomic_load_n(
                &held_cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
            uint64_t acknowledged = __atomic_load_n(
                &held_cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
            uint64_t abandoned = __atomic_load_n(
                &held_cpu->tlb_ipi_abandoned_generation, __ATOMIC_ACQUIRE);
            uint32_t busy = __atomic_load_n(
                &held_cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
            uint64_t eois = __atomic_load_n(
                &held_cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);

            gate_state_valid =
                first_wait_rc != 0 &&
                process_state(&kernel_smp_teardown_process) ==
                    PROS_PROCESS_ZOMBIE &&
                gate_entered && retained_ticket && ticket_owner != 0 &&
                held_generation != 0u && held_physical_page != 0u &&
                held_virtual_address != 0u &&
                request > request_before && request == held_generation &&
                acknowledged == ack_before && acknowledged != request &&
                abandoned == request && busy == 3u && eois > eoi_before &&
                paging_translate(held_virtual_address) == 0u &&
                physical_page_is_allocated(held_physical_page) != 0;

            /* Always release a held AP before taking any failure path. */
            pros_cpu_local_test_release_tlb_ack();
            if (gate_state_valid) {
                uint8_t late_ack_seen = 0u;
                for (uint32_t spins = 0u;
                     spins < KERNEL_SMP_TEARDOWN_ACK_HOLD_SPINS; ++spins) {
                    uint64_t ack = __atomic_load_n(
                        &held_cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
                    uint32_t state = __atomic_load_n(
                        &held_cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
                    uint64_t abandoned_now = __atomic_load_n(
                        &held_cpu->tlb_ipi_abandoned_generation,
                        __ATOMIC_ACQUIRE);
                    if (ack == held_generation && state == 2u &&
                        abandoned_now == held_generation) {
                        late_ack_seen = 1u;
                        break;
                    }
                    __asm__ volatile ("pause" ::: "memory");
                }
                gate_state_valid = late_ack_seen &&
                    __atomic_load_n(&held_cpu->tlb_ipi_invalidation_count,
                                    __ATOMIC_ACQUIRE) > invalidations_before &&
                    __atomic_load_n(&held_cpu->smp_ipi_eoi_count,
                                    __ATOMIC_ACQUIRE) > eoi_before &&
                    physical_page_is_allocated(held_physical_page) != 0;
            }
        }

        if (!gate_state_valid) {
            pros_cpu_local_test_release_tlb_ack();
            wait_rc = -20;
        } else {
            wait_rc = process_wait(
                parent, KERNEL_SMP_TEARDOWN_TEST_PID, &exit_code);
            if (wait_rc == 0 &&
                (ticket_owner->kernel_stack_base != 0 ||
                 ticket_owner->kernel_stack_tlb_ticket.magic != 0u ||
                 physical_page_is_allocated(held_physical_page) != 0))
                wait_rc = -21;
            if (wait_rc == 0) {
                serial_write("ProsenjitOS: SMP TLB stack-reap late-ACK timeout, EOI, frame quarantine and same-generation retry passed; CPU=");
                serial_hex64(held_cpu_id);
                serial_write("\n");
            }
        }
#else
        wait_rc = process_wait(parent, KERNEL_SMP_TEARDOWN_TEST_PID, &exit_code);
#endif
    }
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");

    if (exit_rc != 0 || wait_rc != 0 || exit_code != 1337 ||
        kernel_smp_teardown_process.address_space.root != (void *)0 ||
        __atomic_load_n(&kernel_smp_teardown_process.object.refcount,
                        __ATOMIC_ACQUIRE) != 0u)
        return -10;

    /* The final waiter may reclaim only after every AP stopped naming the
     * process threads and each old TSS RSP0/pending stack slot was retired. */
    for (uint32_t n = 0u; n < prepared_count; ++n) {
        uint32_t logical_id = targets[n];
        struct pros_cpu_local *cpu = &registry->cpus[logical_id];
        struct pros_thread *thread = &kernel_smp_teardown_threads[logical_id];
        if (__atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)&kernel_smp_teardown_process ||
            __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)thread ||
            thread->kernel_stack_base != 0 || thread->kernel_stack_size != 0u ||
            thread->registry_next != 0 ||
            __atomic_load_n(&thread->process, __ATOMIC_ACQUIRE) != 0)
            return -11;
    }
    if (preparation_rc != 0)
        return preparation_rc;

    serial_write("ProsenjitOS: SMP multi-CPU process/thread teardown and deferred stack reclamation passed; remote targets=");
    serial_hex64(prepared_count);
    serial_write("\n");
    return (int)prepared_count;
}

/*
 * Real SMP execution-trust race harness. A processless kernel worker is pinned
 * to an admitted AP. The BSP publishes one target at a time and synchronizes
 * at the exact production claim boundary; the hooks below never hold a
 * process/thread registry lock while waiting for the remote CPU.
 */
static uint32_t kernel_exec_race_submit_worker_request(void)
{
    uint32_t sequence =
        __atomic_load_n(&kernel_exec_race_request_sequence,
                        __ATOMIC_RELAXED) + 1u;
    if (sequence == 0u)
        return 0u;
    __atomic_store_n(&kernel_exec_race_worker_result, (-2147483647 - 1),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_request_sequence, sequence,
                     __ATOMIC_RELEASE);
    return sequence;
}

static int kernel_exec_race_wait_worker(uint32_t sequence)
{
    for (uint32_t spins = 0u; spins < KERNEL_EXEC_RACE_TEST_SPINS; ++spins) {
        if (__atomic_load_n(&kernel_exec_race_completed_sequence,
                            __ATOMIC_ACQUIRE) == sequence)
            return 0;
        __asm__ volatile ("pause" ::: "memory");
    }
    __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
    return -1;
}

static int kernel_exec_race_dispatch_worker(struct pros_process *process)
{
    uint32_t previous, sequence;
    if (!process || process != kernel_exec_race_target_process)
        return -1;
    previous = __atomic_load_n(&kernel_exec_race_request_sequence,
                               __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&kernel_exec_race_completed_sequence,
                        __ATOMIC_ACQUIRE) != previous)
        return -1;
    sequence = kernel_exec_race_submit_worker_request();
    if (sequence == 0u || kernel_exec_race_wait_worker(sequence) != 0)
        return -1;
    return 0;
}

void kernel_exec_race_after_user_claim(struct pros_process *process)
{
    uint32_t mode;
    if (!process || process != kernel_exec_race_target_process)
        return;
    mode = __atomic_load_n(&kernel_exec_race_mode, __ATOMIC_ACQUIRE);
    if ((mode != KERNEL_EXEC_RACE_MODE_USER_WINS_UNLOAD &&
         mode != KERNEL_EXEC_RACE_MODE_USER_WINS_EXIT) ||
        __atomic_load_n(&kernel_exec_race_pause_user_claim,
                        __ATOMIC_ACQUIRE) == 0u)
        return;
    __atomic_store_n(&kernel_exec_race_user_claim_paused, 1u,
                     __ATOMIC_RELEASE);
    for (uint32_t spins = 0u; spins < KERNEL_EXEC_RACE_TEST_SPINS; ++spins) {
        if (__atomic_load_n(&kernel_exec_race_release_user_claim,
                            __ATOMIC_ACQUIRE) != 0u)
            return;
        __asm__ volatile ("pause" ::: "memory");
    }
    __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&kernel_exec_race_release_user_claim, 1u,
                     __ATOMIC_RELEASE);
}

void kernel_exec_race_after_unload_claim(struct pros_process *process)
{
    if (process != kernel_exec_race_target_process ||
        __atomic_load_n(&kernel_exec_race_mode, __ATOMIC_ACQUIRE) !=
            KERNEL_EXEC_RACE_MODE_UNLOAD_WINS)
        return;
    if (kernel_exec_race_dispatch_worker(process) != 0)
        __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
}

void kernel_exec_race_after_exit_claim(struct pros_process *process)
{
    if (process != kernel_exec_race_target_process ||
        __atomic_load_n(&kernel_exec_race_mode, __ATOMIC_ACQUIRE) !=
            KERNEL_EXEC_RACE_MODE_EXIT_WINS)
        return;
    if (kernel_exec_race_dispatch_worker(process) != 0)
        __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
}

static void kernel_exec_race_worker_entry(void)
{
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu || cpu->is_bsp ||
        cpu->logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS) {
        __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&kernel_exec_race_worker_online, 1u, __ATOMIC_RELEASE);
    uint32_t handled = 0u;
    for (;;) {
        uint32_t request = __atomic_load_n(
            &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
        if (request != handled) {
            struct pros_process *process = kernel_exec_race_target_process;
            struct pros_thread *thread = kernel_exec_race_target_thread;
            uint64_t tid = kernel_exec_race_target_tid;
            int rc = (!process || !thread || tid == 0u)
                ? -1 : thread_init_user(thread, process, tid);
            __atomic_store_n(&kernel_exec_race_worker_result, rc,
                             __ATOMIC_RELEASE);
            handled = request;
            __atomic_store_n(&kernel_exec_race_completed_sequence, handled,
                             __ATOMIC_RELEASE);
            continue;
        }
        if (__atomic_load_n(&kernel_exec_race_worker_stop,
                            __ATOMIC_ACQUIRE) != 0u)
            return;
        __asm__ volatile ("pause" ::: "memory");
    }
}

static int kernel_exec_race_arm_target(
    struct pros_process *process, struct pros_thread *thread,
    uint64_t tid, uint32_t mode, int pause_after_claim)
{
    uint32_t requested = __atomic_load_n(
        &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
    uint32_t completed = __atomic_load_n(
        &kernel_exec_race_completed_sequence, __ATOMIC_ACQUIRE);
    if (!process || !thread || tid == 0u || requested != completed ||
        __atomic_load_n(&kernel_exec_race_error, __ATOMIC_ACQUIRE) != 0u)
        return -1;
    kernel_exec_race_target_process = process;
    kernel_exec_race_target_thread = thread;
    kernel_exec_race_target_tid = tid;
    __atomic_store_n(&kernel_exec_race_user_claim_paused, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_release_user_claim, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_pause_user_claim,
                     pause_after_claim ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&kernel_exec_race_mode, mode, __ATOMIC_RELEASE);
    return 0;
}

static int kernel_exec_race_request_user_init(int wait_for_claim,
                                               uint32_t *sequence_out)
{
    uint32_t sequence;
    if (!sequence_out)
        return -1;
    sequence = kernel_exec_race_submit_worker_request();
    if (sequence == 0u)
        return -1;
    *sequence_out = sequence;
    if (!wait_for_claim)
        return kernel_exec_race_wait_worker(sequence);
    for (uint32_t spins = 0u; spins < KERNEL_EXEC_RACE_TEST_SPINS; ++spins) {
        if (__atomic_load_n(&kernel_exec_race_user_claim_paused,
                            __ATOMIC_ACQUIRE) != 0u)
            return 0;
        __asm__ volatile ("pause" ::: "memory");
    }
    __atomic_store_n(&kernel_exec_race_error, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&kernel_exec_race_release_user_claim, 1u,
                     __ATOMIC_RELEASE);
    return -1;
}

static int kernel_exec_race_prepare_child(
    struct pros_process *parent, struct pros_process *child, uint64_t pid,
    const uint8_t *image, uint64_t image_size,
    struct pros_elf_load_result *loaded)
{
    if (!parent || !child || !image || !image_size || !loaded ||
        process_create(parent, child, pid, PROS_SECURITY_LIMITED) != 0)
        return -1;
    *loaded = (struct pros_elf_load_result){0};
    if (pros_elf_load(child, image, image_size, loaded) != PROS_ELF_OK ||
        process_exec_load_begin(child) != 0 ||
        process_exec_load_finish(child, 1) != 0 ||
        process_exec_state(child) != PROS_EXEC_AUTHORIZED ||
        !child->user_entry || !child->user_stack_top)
        return -2;
    return 0;
}

static int kernel_exec_race_reap_child(
    struct pros_process *parent, struct pros_process *child,
    uint64_t pid, int32_t exit_code)
{
    uint64_t irq_flags;
    int32_t observed = (-2147483647 - 1);
    int rc = 0;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) : : "memory");
    if (process_state(child) != PROS_PROCESS_ZOMBIE &&
        process_exit(child, exit_code) != 0)
        rc = -1;
    if (rc == 0 && process_wait(parent, pid, &observed) != 0)
        rc = -2;
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");
    if (rc != 0 || observed != exit_code)
        return -3;
    return 0;
}

static int kernel_smp_runtime_exec_trust_race_verify(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size)
{
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    struct pros_cpu_local *target_cpu = 0;
    uint32_t target_id = UINT32_MAX;
    if (!parent || !image || !image_size || !registry ||
        registry->count < 2u || registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return -1;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        struct pros_cpu_local *cpu = &registry->cpus[i];
        if (cpu->is_bsp ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            cpu->logical_id >= 64u)
            continue;
        target_cpu = cpu;
        target_id = cpu->logical_id;
        break;
    }
    if (!target_cpu || target_id >= 64u)
        return -2;

    __atomic_store_n(&kernel_exec_race_request_sequence, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_completed_sequence, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_worker_online, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_worker_stop, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_error, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&kernel_exec_race_mode, KERNEL_EXEC_RACE_MODE_IDLE,
                     __ATOMIC_RELAXED);
    if (kernel_exec_race_worker.kernel_stack_base ||
        kernel_exec_race_worker.registry_next ||
        thread_init_kernel(&kernel_exec_race_worker, 0x534D53FFu,
            (uint64_t)(uintptr_t)kernel_exec_race_worker_entry) != 0)
        return -3;
    kernel_exec_race_worker.cpu_affinity_mask = 1ULL << target_id;
    if (thread_set_state(&kernel_exec_race_worker, PROS_THREAD_READY) != 0 ||
        thread_enqueue_first(&kernel_exec_race_worker) != 0 ||
        pros_smp_ipi_kick_online_cpus() != PROS_SMP_IPI_OK)
        return -4;
    uint8_t worker_ready = 0u;
    for (uint32_t spins = 0u; spins < KERNEL_EXEC_RACE_TEST_SPINS; ++spins) {
        if (__atomic_load_n(&kernel_exec_race_worker_online,
                            __ATOMIC_ACQUIRE) == 1u &&
            __atomic_load_n(&target_cpu->current_thread, __ATOMIC_ACQUIRE) ==
                (uint64_t)(uintptr_t)&kernel_exec_race_worker) {
            worker_ready = 1u;
            break;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    if (!worker_ready)
        return -5;

    struct pros_process *child = &kernel_exec_race_processes[0];
    struct pros_thread *user_thread = &kernel_exec_race_user_threads[0];
    struct pros_elf_load_result loaded = {0};
    uint32_t sequence = 0u;
    uint32_t previous_sequence = 0u, dispatch_sequence = 0u;
    int rc = kernel_exec_race_prepare_child(
        parent, child, KERNEL_EXEC_RACE_TEST_PID_BASE + 1u,
        image, image_size, &loaded);
    if (rc != 0)
        return -10;
    if (kernel_exec_race_arm_target(
            child, user_thread, KERNEL_EXEC_RACE_TEST_TID_BASE + 1u,
            KERNEL_EXEC_RACE_MODE_USER_WINS_UNLOAD, 1) != 0 ||
        kernel_exec_race_request_user_init(1, &sequence) != 0)
        return -11;
    int unload_rc = pros_elf_unload(child, &loaded);
    if (unload_rc == PROS_ELF_OK ||
        process_exec_state(child) != PROS_EXEC_PUBLISHING ||
        process_state(child) != PROS_PROCESS_READY)
        return -12;
    __atomic_store_n(&kernel_exec_race_release_user_claim, 1u,
                     __ATOMIC_RELEASE);
    if (kernel_exec_race_wait_worker(sequence) != 0 ||
        __atomic_load_n(&kernel_exec_race_worker_result, __ATOMIC_ACQUIRE) != 0 ||
        process_exec_state(child) != PROS_EXEC_SPENT ||
        __atomic_load_n(&user_thread->process, __ATOMIC_ACQUIRE) != child ||
        thread_state(user_thread) != PROS_THREAD_NEW ||
        user_thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        thread_is_queued(user_thread))
        return -13;
    __atomic_store_n(&kernel_exec_race_mode, KERNEL_EXEC_RACE_MODE_IDLE,
                     __ATOMIC_RELEASE);
    if (kernel_exec_race_reap_child(parent, child,
            KERNEL_EXEC_RACE_TEST_PID_BASE + 1u, 201) != 0)
        return -14;
    if (user_thread->kernel_stack_base || user_thread->registry_next ||
        __atomic_load_n(&user_thread->process, __ATOMIC_ACQUIRE) != 0)
        return -15;

    child = &kernel_exec_race_processes[1];
    user_thread = &kernel_exec_race_user_threads[1];
    loaded = (struct pros_elf_load_result){0};
    rc = kernel_exec_race_prepare_child(
        parent, child, KERNEL_EXEC_RACE_TEST_PID_BASE + 2u,
        image, image_size, &loaded);
    if (rc != 0 ||
        kernel_exec_race_arm_target(
            child, user_thread, KERNEL_EXEC_RACE_TEST_TID_BASE + 2u,
            KERNEL_EXEC_RACE_MODE_USER_WINS_EXIT, 1) != 0 ||
        kernel_exec_race_request_user_init(1, &sequence) != 0)
        return -16;
    uint64_t irq_flags;
    int competing_exit_rc;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(irq_flags) : : "memory");
    competing_exit_rc = process_exit(child, 202);
    if (competing_exit_rc == 0 ||
        process_exec_state(child) != PROS_EXEC_PUBLISHING ||
        process_state(child) != PROS_PROCESS_READY ||
        __atomic_load_n(&child->reaping, __ATOMIC_ACQUIRE) !=
            PROS_PROCESS_REAP_IDLE) {
        if (irq_flags & (1ULL << 9))
            __asm__ volatile ("sti" : : : "memory");
        return -17;
    }
    __atomic_store_n(&kernel_exec_race_release_user_claim, 1u,
                     __ATOMIC_RELEASE);
    int user_init_rc = kernel_exec_race_wait_worker(sequence);
    if (irq_flags & (1ULL << 9))
        __asm__ volatile ("sti" : : : "memory");
    if (user_init_rc != 0 ||
        __atomic_load_n(&kernel_exec_race_worker_result, __ATOMIC_ACQUIRE) != 0 ||
        process_exec_state(child) != PROS_EXEC_SPENT ||
        __atomic_load_n(&user_thread->process, __ATOMIC_ACQUIRE) != child ||
        thread_state(user_thread) != PROS_THREAD_NEW)
        return -18;
    __atomic_store_n(&kernel_exec_race_mode, KERNEL_EXEC_RACE_MODE_IDLE,
                     __ATOMIC_RELEASE);
    if (kernel_exec_race_reap_child(parent, child,
            KERNEL_EXEC_RACE_TEST_PID_BASE + 2u, 202) != 0)
        return -19;

    child = &kernel_exec_race_processes[2];
    user_thread = &kernel_exec_race_user_threads[2];
    loaded = (struct pros_elf_load_result){0};
    rc = kernel_exec_race_prepare_child(
        parent, child, KERNEL_EXEC_RACE_TEST_PID_BASE + 3u,
        image, image_size, &loaded);
    if (rc != 0 ||
        kernel_exec_race_arm_target(
            child, user_thread, KERNEL_EXEC_RACE_TEST_TID_BASE + 3u,
            KERNEL_EXEC_RACE_MODE_UNLOAD_WINS, 0) != 0)
        return -20;
    previous_sequence = __atomic_load_n(
        &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
    unload_rc = pros_elf_unload(child, &loaded);
    dispatch_sequence = __atomic_load_n(
        &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
    if (unload_rc != PROS_ELF_OK ||
        dispatch_sequence != previous_sequence + 1u ||
        __atomic_load_n(&kernel_exec_race_completed_sequence,
                        __ATOMIC_ACQUIRE) != dispatch_sequence ||
        kernel_exec_race_wait_worker(dispatch_sequence) != 0 ||
        __atomic_load_n(&kernel_exec_race_worker_result, __ATOMIC_ACQUIRE) == 0 ||
        process_exec_state(child) != PROS_EXEC_EMPTY ||
        child->user_entry != 0u || child->user_stack_top != 0u ||
        user_thread->registry_next || user_thread->kernel_stack_base ||
        __atomic_load_n(&user_thread->process, __ATOMIC_ACQUIRE) != 0)
        return -21;
    __atomic_store_n(&kernel_exec_race_mode, KERNEL_EXEC_RACE_MODE_IDLE,
                     __ATOMIC_RELEASE);
    if (kernel_exec_race_reap_child(parent, child,
            KERNEL_EXEC_RACE_TEST_PID_BASE + 3u, 203) != 0)
        return -22;

    child = &kernel_exec_race_processes[3];
    user_thread = &kernel_exec_race_user_threads[3];
    loaded = (struct pros_elf_load_result){0};
    rc = kernel_exec_race_prepare_child(
        parent, child, KERNEL_EXEC_RACE_TEST_PID_BASE + 4u,
        image, image_size, &loaded);
    if (rc != 0 ||
        kernel_exec_race_arm_target(
            child, user_thread, KERNEL_EXEC_RACE_TEST_TID_BASE + 4u,
            KERNEL_EXEC_RACE_MODE_EXIT_WINS, 0) != 0)
        return -23;
    previous_sequence = __atomic_load_n(
        &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
    if (kernel_exec_race_reap_child(parent, child,
            KERNEL_EXEC_RACE_TEST_PID_BASE + 4u, 204) != 0)
        return -24;
    dispatch_sequence = __atomic_load_n(
        &kernel_exec_race_request_sequence, __ATOMIC_ACQUIRE);
    if (dispatch_sequence != previous_sequence + 1u ||
        __atomic_load_n(&kernel_exec_race_completed_sequence,
                        __ATOMIC_ACQUIRE) != dispatch_sequence ||
        kernel_exec_race_wait_worker(dispatch_sequence) != 0 ||
        __atomic_load_n(&kernel_exec_race_worker_result, __ATOMIC_ACQUIRE) == 0 ||
        user_thread->registry_next || user_thread->kernel_stack_base ||
        __atomic_load_n(&user_thread->process, __ATOMIC_ACQUIRE) != 0)
        return -24;

    __atomic_store_n(&kernel_exec_race_mode, KERNEL_EXEC_RACE_MODE_IDLE,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&kernel_exec_race_worker_stop, 1u, __ATOMIC_RELEASE);
    uint64_t worker_stack_top =
        (uint64_t)(uintptr_t)kernel_exec_race_worker.kernel_stack_base +
        kernel_exec_race_worker.kernel_stack_size;
    uint8_t worker_retired = 0u;
    for (uint32_t spins = 0u; spins < KERNEL_EXEC_RACE_TEST_SPINS; ++spins) {
        worker_retired =
            thread_state(&kernel_exec_race_worker) == PROS_THREAD_DEAD;
        for (uint32_t i = 0u; worker_retired && i < registry->count; ++i) {
            const struct pros_cpu_local *cpu = &registry->cpus[i];
            if (__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) ==
                    (uint64_t)(uintptr_t)&kernel_exec_race_worker ||
                __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) ==
                    (uint64_t)(uintptr_t)&kernel_exec_race_worker ||
                __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) ==
                    (uint64_t)(uintptr_t)&kernel_exec_race_worker ||
                __atomic_load_n(&cpu->kernel_stack_top, __ATOMIC_ACQUIRE) ==
                    worker_stack_top)
                worker_retired = 0u;
        }
        if (worker_retired)
            break;
        __asm__ volatile ("pause" ::: "memory");
    }
    if (!worker_retired) {
        serial_write("ProsenjitOS: ERROR N-18 AP worker retirement barrier timed out; state=");
        serial_hex64(thread_state(&kernel_exec_race_worker));
        serial_write("\\n");
        return -25;
    }
    if (thread_reap_kernel(&kernel_exec_race_worker) != 0) {
        serial_write("ProsenjitOS: ERROR N-18 AP worker kernel-stack reaper rejected a retired worker; base=");
        serial_hex64((uint64_t)(uintptr_t)kernel_exec_race_worker.kernel_stack_base);
        serial_write("; top=");
        serial_hex64(worker_stack_top);
        serial_write("\\n");
        return -26;
    }
    if (__atomic_load_n(&kernel_exec_race_error, __ATOMIC_ACQUIRE) != 0u)
        return -27;

    serial_write("ProsenjitOS: SMP execution-trust N-18b/c real multi-CPU winner-order race tests passed; worker CPU=");
    serial_hex64(target_id);
    serial_write("\n");
    return (int)target_id + 1;
}

static int kernel_smp_runtime_reschedule_ipi_verify(void)
{
    struct pros_cpu_local *coordinator = kernel_cpu_current_local();
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    uint64_t entries_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t eois_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint32_t coordinator_id;
    uint32_t remote_targets = 0u;
    int rc;

    if (!coordinator || !registry || registry->count < 2u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return -1;
    coordinator_id = coordinator->logical_id;
    if (coordinator_id >= registry->count)
        return -2;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        if (i == coordinator_id)
            continue;
        if (cpu->logical_id != i ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            cpu->apic_id >= 0xFFu)
            return -3;
        ++remote_targets;
    }
    if (remote_targets == 0u)
        return -4;

    /*
     * Serialize the probe rounds: each remote pending bit must be consumed
     * and its IPI/EOI accounting advanced before the next fanout begins.
     * This exercises the real interrupt path repeatedly without collapsing
     * several requests into the same idempotent pending bit.
     */
    for (uint32_t round = 0u;
         round < KERNEL_SMP_RUNTIME_STRESS_ROUNDS; ++round) {
        for (uint32_t i = 0u; i < registry->count; ++i) {
            const struct pros_cpu_local *cpu = &registry->cpus[i];
            if (i == coordinator_id)
                continue;
            entries_before[i] = __atomic_load_n(
                &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
            eois_before[i] = __atomic_load_n(
                &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
        }

        rc = pros_smp_ipi_kick_online_cpus();
        if (rc != PROS_SMP_IPI_OK)
            return -5;

        for (uint32_t i = 0u; i < registry->count; ++i) {
            const struct pros_cpu_local *cpu = &registry->cpus[i];
            uint8_t delivery_retired = 0u;
            if (i == coordinator_id)
                continue;

            for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
                uint64_t entries = __atomic_load_n(
                    &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
                uint64_t eois = __atomic_load_n(
                    &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
                uint32_t pending = __atomic_load_n(
                    &cpu->reschedule_pending, __ATOMIC_ACQUIRE);

                if (entries > entries_before[i] &&
                    eois > eois_before[i] && pending == 0u) {
                    delivery_retired = 1u;
                    break;
                }
                __asm__ volatile ("pause" ::: "memory");
            }
            if (!delivery_retired)
                return -6;
        }
    }

    serial_write("ProsenjitOS: SMP runtime reschedule IPI fanout + EOI passed; remote targets=");
    serial_hex64(remote_targets);
    serial_write("; rounds=");
    serial_hex64(KERNEL_SMP_RUNTIME_STRESS_ROUNDS);
    serial_write("\n");
    return (int)remote_targets;
}

static int kernel_smp_runtime_tlb_reclaim_prepare(
    struct pros_process *process, uint64_t virtual_address,
    uint64_t *physical_page_out)
{
    uint64_t page;
    uint64_t translated = 0u;
    uint64_t flags = 0u;

    if (!process || !physical_page_out ||
        virtual_address < PROSENJIT_USER_CODE_VA ||
        virtual_address >= 0x0000800000000000ULL ||
        (virtual_address & (PROSENJIT_PAGE_SIZE - 1u)) != 0u)
        return -1;
    *physical_page_out = 0u;

    page = physical_page_alloc_user();
    if (page == 0u)
        return -2;
    for (uint32_t i = 0u; i < PROSENJIT_PAGE_SIZE; ++i)
        ((volatile uint8_t *)(uintptr_t)page)[i] = 0u;

    if (address_space_map_user_page_owned(
            &process->address_space, virtual_address,
            page, PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        physical_page_free(page);
        return -3;
    }
    if (address_space_translate_user(
            &process->address_space, virtual_address,
            &translated, &flags) != 0 ||
        translated != page ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX)) {
        return -4;
    }

    *physical_page_out = page;
    serial_write("ProsenjitOS: SMP TLB reclaim probe mapping prepared; VA=");
    serial_hex64(virtual_address);
    serial_write("; page=");
    serial_hex64(page);
    serial_write("\n");
    return 0;
}

static int kernel_smp_runtime_tlb_reclaim_verify(
    struct pros_process *process, uint64_t virtual_address,
    uint64_t physical_page, uint32_t expected_remote_targets,
    uint32_t round)
{
    struct pros_cpu_local *coordinator = kernel_cpu_current_local();
    struct pros_cpu_local_registry *registry = kernel_cpu_local_registry();
    uint64_t invalidations_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t entries_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t eois_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t requests_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t active_mask;
    uint32_t coordinator_id;
    uint32_t remote_targets = 0u;
    uint64_t translated = 0u;
    uint64_t flags = 0u;
    int rc;

    if (!process || virtual_address < PROSENJIT_USER_CODE_VA ||
        virtual_address >= 0x0000800000000000ULL ||
        (virtual_address & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        physical_page == 0u || expected_remote_targets == 0u ||
        round >= KERNEL_SMP_RUNTIME_STRESS_ROUNDS ||
        !coordinator || !registry || registry->count == 0u ||
        registry->count > PROS_CPU_TOPOLOGY_MAX_CPUS)
        return -1;
    coordinator_id = coordinator->logical_id;
    if (coordinator_id >= registry->count || coordinator_id >= 64u)
        return -2;

    active_mask = __atomic_load_n(
        &process->address_space.active_cpu_mask, __ATOMIC_ACQUIRE);
    if ((active_mask & (1ULL << coordinator_id)) == 0u)
        return -3;

    /*
     * The immutable residency snapshot must contain at least one admitted AP.
     * Every remote member is validated as online/IPI-ready before unmap starts.
     */
    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        uint64_t bit = 1ULL << i;
        if ((active_mask & bit) == 0u)
            continue;
        if (cpu->logical_id != i ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u)
            return -4;
        if (i == coordinator_id)
            continue;
        if (__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            cpu->apic_id >= 0xFFu)
            return -5;

        invalidations_before[i] = __atomic_load_n(
            &cpu->tlb_ipi_invalidation_count, __ATOMIC_ACQUIRE);
        entries_before[i] = __atomic_load_n(
            &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
        eois_before[i] = __atomic_load_n(
            &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
        requests_before[i] = __atomic_load_n(
            &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        ++remote_targets;
    }
    if (remote_targets == 0u)
        return -6;
    if (remote_targets != expected_remote_targets)
        return -12;

    /* Verify this round's owned mapping before starting the remote barrier. */
    if (address_space_translate_user(
            &process->address_space, virtual_address,
            &translated, &flags) != 0 ||
        translated != physical_page ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX))
        return -13;

    /* NULL output asks the production reclaimer to free the owned data frame. */
    rc = address_space_unmap_user_page(
        &process->address_space, virtual_address, 0);
    if (rc != 0)
        return -7;

    if (address_space_translate_user(
            &process->address_space, virtual_address,
            &translated, &flags) == 0)
        return -8;
    if (__atomic_load_n(
            &process->address_space.pending_unmaps, __ATOMIC_ACQUIRE) !=
            (struct pros_tlb_pending_unmap *)0)
        return -9;
    if (physical_page_is_allocated(physical_page) != 0)
        return -10;

    for (uint32_t i = 0u; i < registry->count; ++i) {
        const struct pros_cpu_local *cpu = &registry->cpus[i];
        uint64_t bit = 1ULL << i;
        uint64_t request;
        uint64_t acknowledged;
        if (i == coordinator_id || (active_mask & bit) == 0u)
            continue;

        request = __atomic_load_n(
            &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        acknowledged = __atomic_load_n(
            &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
        {
            uint32_t busy = __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE);
            uint64_t invalidations = __atomic_load_n(
                &cpu->tlb_ipi_invalidation_count, __ATOMIC_ACQUIRE);
            uint64_t entries = __atomic_load_n(
                &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
            uint64_t eois = __atomic_load_n(
                &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
            if (request <= requests_before[i] || acknowledged != request ||
                busy != 0u || invalidations <= invalidations_before[i] ||
                entries <= entries_before[i] || eois <= eois_before[i]) {
                serial_write("ProsenjitOS: ERROR SMP TLB probe target state; CPU=");
                serial_hex64(i);
                serial_write("; request/before=");
                serial_hex64(request);
                serial_write("/");
                serial_hex64(requests_before[i]);
                serial_write("; ACK=");
                serial_hex64(acknowledged);
                serial_write("; busy=");
                serial_hex64(busy);
                serial_write("; invalidations/before=");
                serial_hex64(invalidations);
                serial_write("/");
                serial_hex64(invalidations_before[i]);
                serial_write("; entries/before=");
                serial_hex64(entries);
                serial_write("/");
                serial_hex64(entries_before[i]);
                serial_write("; EOIs/before=");
                serial_hex64(eois);
                serial_write("/");
                serial_hex64(eois_before[i]);
                serial_write("\n");
                return -11;
            }
        }
    }

    serial_write("ProsenjitOS: SMP runtime TLB shootdown + ACK + owned-page reclaim passed; remote targets=");
    serial_hex64(remote_targets);
    serial_write("; active mask=");
    serial_hex64(active_mask);
    serial_write("; round=");
    serial_hex64((uint64_t)round + 1u);
    serial_write("/");
    serial_hex64(KERNEL_SMP_RUNTIME_STRESS_ROUNDS);
    serial_write("\n");
    return (int)remote_targets;
}

#endif /* PROSENJIT_TEST_BOOT: embedded SMP acceptance helpers */

#ifndef PROSENJIT_TEST_BOOT
/* These no-op hooks keep the production-link check independent of test code. */
void kernel_exec_race_after_user_claim(struct pros_process *process)
{
    (void)process;
}
void kernel_exec_race_after_unload_claim(struct pros_process *process)
{
    (void)process;
}
void kernel_exec_race_after_exit_claim(struct pros_process *process)
{
    (void)process;
}
#endif

static int kernel_ap_admit_ready_cpus(uint32_t expected_process_threads)
{
    uint64_t saved_flags;
    uint64_t timer_ticks_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t timer_eoi_before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint32_t admitted = 0u;

    if (boot_ap_ready_count == 0u)
        return 0;
    if (expected_process_threads > boot_ap_ready_count ||
        boot_ap_ready_count + 1u != boot_cpu_topology_state.count
#ifdef PROSENJIT_TEST_BOOT
        || expected_process_threads == 0u
#else
        || (expected_process_threads == 0u &&
            (!native_storage_boot || thread_current() != 0 ||
             process_current() != 0 ||
             process_state(&native_init_process) != PROS_PROCESS_READY ||
             !thread_is_queued(&native_init_thread) ||
             thread_state(&native_init_thread) != PROS_THREAD_READY ||
             native_init_thread.owner_kind != PROS_THREAD_OWNER_PROCESS ||
             atomic_load_explicit(&native_init_thread.process,
                                  memory_order_acquire) != &native_init_process ||
             native_init_thread.interrupt_frame_kind !=
                 PROS_INTERRUPT_FRAME_USER ||
             native_init_thread.interrupt_frame !=
                 &native_init_thread.user_interrupt_frame_storage ||
             thread_runnable_count() != 1u))
#endif
        ) {
        kernel_ap_admission_report_failure("READY-count", UINT32_MAX, 0);
        return -10;
    }

    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(saved_flags) : : "memory");
    /*
     * Phase 1: validate the complete AP set before changing any lifecycle
     * state or online bit. A late bad candidate must not leave an earlier
     * AP schedulable.
     */
    for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
        struct pros_cpu_local *cpu;
        uint32_t state;
        if (i == boot_cpu_topology_state.bsp_index)
            continue;
        cpu = pros_cpu_local_candidate_by_id(&boot_cpu_local_registry, i);
        state = pros_cpu_runtime_state(&boot_cpu_runtime_state, i);
        struct pros_cpu_local_timer_stats timer_stats;
        int timer_stats_rc = cpu
            ? pros_cpu_local_timer_stats_snapshot_retry(
                cpu, &timer_stats, PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES)
            : PROS_CPU_LOCAL_EINVAL;
        if (!cpu || state != PROS_CPU_READY ||
            cpu->is_bsp != 0u ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            cpu->arch_state == 0u || cpu->idt_base == 0u ||
            cpu->idt_limit != 4095u ||
            cpu->gdt_base == 0u || cpu->tss_selector == 0u ||
            cpu->kernel_stack_top == 0u || cpu->bootstrap_stack_top == 0u ||
            __atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->pending_thread_release, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->pending_thread_acquire, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&cpu->ap_timer_test_state, __ATOMIC_ACQUIRE) != 1u ||
            timer_stats_rc != PROS_CPU_LOCAL_OK ||
            timer_stats.ticks == 0u ||
            timer_stats.eoi_count != timer_stats.ticks) {
            if (saved_flags & (1ULL << 9))
                __asm__ volatile ("sti" ::: "memory");
            kernel_ap_admission_report_failure("candidate-preflight", i, cpu);
            return -11;
        }
    }

    /*
     * Phase 2: advance every runtime record while all AP online bits remain
     * clear. Even an unexpected lifecycle-transition failure cannot expose
     * a partially admitted CPU set to the scheduler.
     */
    for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
        struct pros_cpu_local *cpu;
        if (i == boot_cpu_topology_state.bsp_index)
            continue;
        cpu = pros_cpu_local_candidate_by_id(&boot_cpu_local_registry, i);
        if (!cpu ||
            pros_cpu_runtime_mark_online(
                &boot_cpu_runtime_state, i, cpu->apic_id) !=
                PROS_CPU_RUNTIME_OK) {
            if (saved_flags & (1ULL << 9))
                __asm__ volatile ("sti" ::: "memory");
            kernel_ap_admission_report_failure("runtime-ONLINE-transition", i, cpu);
            return -12;
        }
    }

    /*
     * Phase 3: every runtime transition succeeded. Release-publish ONLINE
     * only now, then snapshot counters so the next tick/EOI is post-admission.
     */
    for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
        struct pros_cpu_local *cpu;
        if (i == boot_cpu_topology_state.bsp_index)
            continue;
        cpu = pros_cpu_local_candidate_by_id(&boot_cpu_local_registry, i);
        if (!cpu) {
            if (saved_flags & (1ULL << 9))
                __asm__ volatile ("sti" ::: "memory");
            kernel_ap_admission_report_failure("ONLINE-publication-lookup", i, 0);
            return -13;
        }
        {
            struct pros_cpu_local_timer_stats timer_stats;
            if (pros_cpu_local_timer_stats_snapshot_retry(
                    cpu, &timer_stats,
                    PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES) !=
                PROS_CPU_LOCAL_OK) {
                if (saved_flags & (1ULL << 9))
                    __asm__ volatile ("sti" ::: "memory");
                kernel_ap_admission_report_failure(
                    "pre-ONLINE-timer-snapshot", i, cpu);
                return -13;
            }
            timer_ticks_before[i] = timer_stats.ticks;
            timer_eoi_before[i] = timer_stats.eoi_count;
        }
        /* Do not publish ONLINE until the coherent baseline is available. */
        __atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE);
        ++admitted;
    }

    if (saved_flags & (1ULL << 9))
        __asm__ volatile ("sti" ::: "memory");

    /*
     * Do not report ONLINE success from the publication alone: prove that
     * every AP left its private bootstrap wait loop and serviced a new local
     * timer interrupt with a matching local EOI after admission.
     */
    for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
        struct pros_cpu_local *cpu;
        uint8_t timer_progress = 0u;
        if (i == boot_cpu_topology_state.bsp_index)
            continue;
        cpu = &boot_cpu_local_registry.cpus[i];
        for (uint32_t spins = 0u; spins < 100000000u; ++spins) {
            struct pros_cpu_local_timer_stats timer_stats;
            if (pros_cpu_local_timer_stats_snapshot(cpu, &timer_stats) ==
                    PROS_CPU_LOCAL_OK &&
                timer_stats.ticks > timer_ticks_before[i] &&
                timer_stats.eoi_count > timer_eoi_before[i] &&
                timer_stats.eoi_count == timer_stats.ticks) {
                timer_progress = 1u;
                break;
            }
            __asm__ volatile ("pause" ::: "memory");
        }
        if (!timer_progress ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u ||
            pros_cpu_runtime_state(&boot_cpu_runtime_state, i) !=
                PROS_CPU_ONLINE) {
            kernel_ap_admission_report_failure("post-ONLINE-timer/EOI", i, cpu);
            return -14;
        }

        {
            struct pros_cpu_local_timer_stats timer_stats;
            /*
             * Use the same bounded seqlock retry policy as AP startup and
             * pre-ONLINE validation. A transient odd sequence is not itself
             * a broken timer invariant; a persistent odd/changing sequence
             * still fails closed after the finite attempt budget.
             */
            int snapshot_rc = pros_cpu_local_timer_stats_snapshot_retry(
                cpu, &timer_stats, PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES);

            if (snapshot_rc != PROS_CPU_LOCAL_OK ||
                timer_stats.eoi_count != timer_stats.ticks) {
                serial_write("ProsenjitOS: AP final timer snapshot rejected; CPU=");
                serial_hex64(i);
                serial_write("; snapshot-rc=");
                serial_hex64((uint64_t)(int64_t)snapshot_rc);
                serial_write("\n");
                kernel_ap_admission_report_failure(
                    "ONLINE-timer-final-snapshot", i, cpu);
                return -15;
            }
            serial_write("ProsenjitOS: AP online/scheduler admission passed; CPU=");
            serial_hex64(i);
            serial_write("; local timer ticks=");
            serial_hex64(timer_stats.ticks);
            serial_write("; local EOI=");
            serial_hex64(timer_stats.eoi_count);
            serial_write("\n");
        }
    }

    /*
     * Require the fixture's expected APs to publish a registered,
     * process-owned thread with a saved CPL3 IRET frame. CPUs without a
     * process worker are valid only when fewer workers than APs were requested
     * and they remain on interruptible private bootstrap/idle stacks. Sample
     * each CPU-local pair twice and reject in-flight ownership transitions.
     */
    {
        uint8_t scheduler_snapshot_ready = 0u;
        uint32_t process_thread_count = 0u;
        uint32_t idle_cpu_count = 0u;
        uint32_t kernel_thread_count = 0u;

        for (uint32_t spins = 0u; spins < 1000000000u; ++spins) {
            uint32_t observed_process_threads = 0u;
            uint8_t snapshot_stable = 1u;

            for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
                struct pros_cpu_local *cpu;
                uint64_t thread_first, thread_second;
                uint64_t process_first, process_second;
                uint64_t pending_acquire, pending_release;

                if (i == boot_cpu_topology_state.bsp_index)
                    continue;
                cpu = &boot_cpu_local_registry.cpus[i];

                pending_acquire = __atomic_load_n(
                    &cpu->pending_thread_acquire, __ATOMIC_ACQUIRE);
                pending_release = __atomic_load_n(
                    &cpu->pending_thread_release, __ATOMIC_ACQUIRE);
                thread_first = __atomic_load_n(
                    &cpu->current_thread, __ATOMIC_ACQUIRE);
                process_first = __atomic_load_n(
                    &cpu->current_process, __ATOMIC_ACQUIRE);
                thread_second = __atomic_load_n(
                    &cpu->current_thread, __ATOMIC_ACQUIRE);
                process_second = __atomic_load_n(
                    &cpu->current_process, __ATOMIC_ACQUIRE);

                if (pending_acquire != 0u || pending_release != 0u ||
                    thread_first != thread_second ||
                    process_first != process_second ||
                    (thread_first == 0u && process_first != 0u)) {
                    snapshot_stable = 0u;
                    break;
                }
                if (thread_first != 0u && process_first != 0u) {
                    if (!thread_cpu_has_user_process_current(cpu)) {
                        snapshot_stable = 0u;
                        break;
                    }
                    ++observed_process_threads;
                }
            }

            if (snapshot_stable &&
                observed_process_threads >= expected_process_threads) {
                scheduler_snapshot_ready = 1u;
                break;
            }
            __asm__ volatile ("pause" ::: "memory");
        }

        if (!scheduler_snapshot_ready) {
            kernel_ap_admission_report_failure(
                "process-thread-scheduler-handoff", UINT32_MAX, 0);
            return -15;
        }

        for (uint32_t i = 0u; i < boot_cpu_topology_state.count; ++i) {
            struct pros_cpu_local *cpu;
            uint64_t thread_first, thread_second;
            uint64_t process_first, process_second;
            uint64_t pending_acquire, pending_release;

            if (i == boot_cpu_topology_state.bsp_index)
                continue;
            cpu = &boot_cpu_local_registry.cpus[i];

            pending_acquire = __atomic_load_n(
                &cpu->pending_thread_acquire, __ATOMIC_ACQUIRE);
            pending_release = __atomic_load_n(
                &cpu->pending_thread_release, __ATOMIC_ACQUIRE);
            thread_first = __atomic_load_n(
                &cpu->current_thread, __ATOMIC_ACQUIRE);
            process_first = __atomic_load_n(
                &cpu->current_process, __ATOMIC_ACQUIRE);
            thread_second = __atomic_load_n(
                &cpu->current_thread, __ATOMIC_ACQUIRE);
            process_second = __atomic_load_n(
                &cpu->current_process, __ATOMIC_ACQUIRE);

            if (pending_acquire != 0u || pending_release != 0u ||
                thread_first != thread_second ||
                process_first != process_second ||
                (thread_first == 0u && process_first != 0u)) {
                kernel_ap_admission_report_failure(
                    "scheduler-state-not-stable", i, cpu);
                return -17;
            }

            if (thread_first == 0u) {
                ++idle_cpu_count;
                serial_write("ProsenjitOS: AP idle scheduler admission passed; CPU=");
                serial_hex64(i);
                serial_write("\n");
                continue;
            }

            if (process_first != 0u) {
                if (!thread_cpu_has_user_process_current(cpu)) {
                    kernel_ap_admission_report_failure(
                        "AP-current-thread-not-validated-CPL3", i, cpu);
                    return -19;
                }
                ++process_thread_count;
                serial_write("ProsenjitOS: AP periodic timer scheduled a CPL3 process thread; CPU=");
            } else {
                ++kernel_thread_count;
                serial_write("ProsenjitOS: AP kernel-thread scheduler admission passed; CPU=");
            }
            serial_hex64(i);
            serial_write("; local ticks=");
            serial_hex64(__atomic_load_n(&cpu->timer_local_tick_count,
                                         __ATOMIC_ACQUIRE));
            serial_write("\n");
        }

        if (process_thread_count < expected_process_threads) {
            kernel_ap_admission_report_failure(
                "insufficient-process-threads-scheduled-on-APs",
                UINT32_MAX, 0);
            return -18;
        }

        serial_write("ProsenjitOS: AP scheduler admission states verified; process threads=");
        serial_hex64(process_thread_count);
        serial_write("; idle CPUs=");
        serial_hex64(idle_cpu_count);
        serial_write("; kernel threads=");
        serial_hex64(kernel_thread_count);
        serial_write("\n");
    }

    {
        uint32_t runtime_online =
            pros_cpu_runtime_online_count(&boot_cpu_runtime_state);
        int local_validation_rc = pros_cpu_local_validate_retry(
            &boot_cpu_local_registry,
            PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES);
        if (admitted != boot_ap_ready_count ||
            runtime_online != admitted + 1u ||
            local_validation_rc != PROS_CPU_LOCAL_OK) {
            serial_write("ProsenjitOS: AP final registry validation rejected; admitted=");
            serial_hex64(admitted);
            serial_write("; ready=");
            serial_hex64(boot_ap_ready_count);
            serial_write("; runtime-online=");
            serial_hex64(runtime_online);
            serial_write("; local-validation-rc=");
            serial_hex64((uint64_t)(int64_t)local_validation_rc);
            serial_write("\n");
            kernel_ap_admission_report_failure("final-registry-validation",
                                               UINT32_MAX, 0);
            return -16;
        }
    }

    serial_write("ProsenjitOS: AP periodic local timer runtime validation passed; ONLINE=");
    serial_hex64(pros_cpu_runtime_online_count(&boot_cpu_runtime_state));
    serial_write("\n");
    return (int)admitted;
}

#ifndef PROSENJIT_TEST_BOOT
/*
 * Called only after thread_finish_switch() has moved to the BSP bootstrap
 * stack and reclaimed the bootstrap/test process. The native init thread is
 * deliberately BSP-pinned, so every AP must be admitted as an idle scheduler
 * CPU; no ordinary test worker may remain runnable at this boundary.
 */
int kernel_native_init_admit_idle_aps(void)
{
    struct pros_cpu_local *boot_cpu = kernel_cpu_current_local();
    int admitted;

    if (!native_storage_boot || !boot_cpu || boot_cpu->logical_id >= 64u ||
        thread_current() != 0 || process_current() != 0 ||
        process_state(&native_init_process) != PROS_PROCESS_READY ||
        !thread_is_queued(&native_init_thread) ||
        thread_state(&native_init_thread) != PROS_THREAD_READY ||
        native_init_thread.owner_kind != PROS_THREAD_OWNER_PROCESS ||
        atomic_load_explicit(&native_init_thread.process,
                             memory_order_acquire) != &native_init_process ||
        native_init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        native_init_thread.interrupt_frame !=
            &native_init_thread.user_interrupt_frame_storage ||
        native_init_thread.cpu_affinity_mask !=
            (1ULL << boot_cpu->logical_id) ||
        thread_runnable_count() != 1u) {
        serial_write("ProsenjitOS: ERROR native-init idle-AP handoff preflight failed\n");
        return -1;
    }

    admitted = kernel_ap_admit_ready_cpus(0u);
    if (admitted < 0)
        return admitted;

    serial_write("ProsenjitOS: production native-init idle-AP admission passed; ONLINE=");
    serial_hex64((uint64_t)admitted);
    serial_write("; BSP-pinned /init remains the only runnable task\n");
    return admitted;
}
#endif

uint64_t kernel_exception_count(void) { return health_exception_count; }
uint64_t kernel_page_fault_count(void) { return health_page_fault_count; }
uint64_t kernel_recovered_page_fault_count(void) { return health_recovered_page_fault_count; }
uint64_t kernel_last_exception_vector(void) { return health_last_exception_vector; }
uint64_t kernel_last_exception_rip(void) { return health_last_exception_rip; }

/*
 * NMI dispatch is intentionally lock-free: it never allocates, logs to serial,
 * touches scheduler state, or enters the ordinary re-entrancy guarded
 * exception reporter. The assembly entry has already established kernel GS.
 */
void nmi_dispatch(uint64_t *frame)
{
    if (!frame || frame[0] != 2u)
        return;
    __atomic_fetch_add(&health_nmi_count, 1u, __ATOMIC_RELAXED);
    if (boot_cpu_features.has_msr)
        pros_segment_state_nmi_observe();
}

void exception_dispatch(uint64_t *frame) {
    /* Recover only #GP at the exact RDMSR/WRMSR instructions used by the
     * optional APIC-base helpers. All other general-protection faults retain
     * the normal fatal exception path. */
    if (frame && frame[0] == 13u) {
        if (frame[2] == (uint64_t)(uintptr_t)pros_apic_rdmsr_fault_site) {
            frame[2] = (uint64_t)(uintptr_t)pros_apic_rdmsr_fault_fixup;
            return;
        }
        if (frame[2] == (uint64_t)(uintptr_t)pros_apic_wrmsr_fault_site) {
            frame[2] = (uint64_t)(uintptr_t)pros_apic_wrmsr_fault_fixup;
            return;
        }
    }
    /*
     * One CPU owns fatal exception reporting. A second AP that faults while
     * the first is printing must stop silently; otherwise byte-wise serial
     * interleaving destroys the only trustworthy RIP/CR2 evidence.
     */
    {
        uint32_t expected = 0u;
        if (!__atomic_compare_exchange_n(&exception_dispatch_active,
                                        &expected, 1u, 0,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            __asm__ volatile ("cli");
            for (;;) __asm__ volatile ("hlt");
        }
    }
    ++health_exception_count;
    health_last_exception_vector = frame[0];
    health_last_exception_rip = frame[2];
    if (frame[0] == 14u) ++health_page_fault_count;
    uint64_t vector = frame[0];
    serial_write("ProsenjitOS: CPU exception vector ");
    serial_hex64(vector);
    serial_write("\n");
    serial_write("ProsenjitOS: exception error code = ");
    serial_hex64(frame[1]);
    serial_write("\n");
    serial_write("ProsenjitOS: exception RIP = ");
    serial_hex64(frame[2]);
    serial_write("\n");
    {
        uint32_t pfs_stage = 0u;
        int pfs_rc = 0;
        prosenjitfs_selftest_diag_get(&pfs_stage, &pfs_rc);
        serial_write("ProsenjitOS: ProsenjitFS diagnostic stage = ");
        serial_hex64(pfs_stage);
        serial_write(" rc = ");
        serial_hex64((uint64_t)(int64_t)pfs_rc);
        serial_write("\n");
    }
    uint64_t cr2;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    if (vector != 128 && !usercopy_fault_active()) {
        /*
         * Exception context is capture-only. Do not enter the block/ATA stack
         * here: device polling can consume a large bounded wait and storage
         * health logging can recurse back into the observability path.
         * Persistence must be performed only from a safe, non-fault context.
         */
        int crash_rc = pros_crash_record_capture(vector, frame[1],
                                                  frame[2], cr2,
                                                  timer_ticks());
        if (crash_rc != PROS_CRASH_RECORD_OK)
            (void)pros_health_record_recovery(PROS_CRASH_HEALTH_SOURCE,
                                              PROS_CRASH_HEALTH_CAPTURE_FAILED,
                                              (uint64_t)(uint32_t)(-crash_rc));
        (void)pros_health_record_exception(vector, frame[1], frame[2], cr2);
    }
    if (vector == 14 && usercopy_fault_active()) {
        ++health_recovered_page_fault_count;
        (void)pros_health_record_recovery(0x55504346u, 1u, frame[2]);
        uint64_t fixup_rip = usercopy_fault_rip();
        usercopy_fault_clear();
        frame[2] = fixup_rip;
        __atomic_store_n(&exception_dispatch_active, 0u, __ATOMIC_RELEASE);
        return;
    }
    serial_write("ProsenjitOS: CR2 = ");
    serial_hex64(cr2);
    serial_write("\n");
    if (vector == 128) {
        if (((volatile uint8_t *)(uintptr_t)USER_DATA_VA)[0] != 0x5A) {
            serial_write("ProsenjitOS: ERROR user-mode write verification failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: CPL3 syscall returned to kernel successfully\n");
        if (paging_switch_kernel() != 0) {
            serial_write("ProsenjitOS: ERROR kernel address-space restore failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        frame[2] = (uint64_t)(uintptr_t)user_mode_exit_trampoline;
        frame[3] = 0x08;
        /* exception_dispatch's frame is: vector,error,RIP,CS,RFLAGS,RSP,SS */
        frame[5] = (uint64_t)(uintptr_t)(frame + 7);
        frame[6] = 0x10;
        __atomic_store_n(&exception_dispatch_active, 0u, __ATOMIC_RELEASE);
        return;
    }
    vga_write("ProsenjitOS: CPU exception - system halted", 0x4F);
    for (;;) __asm__ volatile ("cli; hlt");
}

void user_mode_test_complete(void) {
    uint64_t user_handoffs = thread_user_user_handoff_count();
    uint64_t process_handoffs = kernel_user_handoff_probe_counter
        ? __atomic_load_n(kernel_user_handoff_probe_counter, __ATOMIC_ACQUIRE)
        : 0u;
    uint8_t worker_started = kernel_user_handoff_worker_marker
        ? __atomic_load_n(kernel_user_handoff_worker_marker, __ATOMIC_ACQUIRE)
        : 0u;
    if (user_handoffs < 2u || process_handoffs < 2u ||
        worker_started != 0xA5u) {
        serial_write("ProsenjitOS: ERROR CPL3 timer preemption incomplete; global handoffs=");
        serial_hex64(user_handoffs);
        serial_write("; process handoffs=");
        serial_hex64(process_handoffs);
        serial_write("; worker marker=");
        serial_hex64(worker_started);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 timer-driven user-to-user preemption passed; handoffs=");
    serial_hex64(user_handoffs);
    serial_write("; process handoffs=");
    serial_hex64(process_handoffs);
    serial_write("\n");
    if (pros_segment_state_validate_kernel_context() !=
            PROS_SEGMENT_STATE_OK ||
        pros_segment_state_user_entry_count() == 0u) {
        serial_write("ProsenjitOS: ERROR CPL3 exit did not restore kernel FS/GS state\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 exit restored kernel GS/FS state; user entry count = ");
    serial_hex64(pros_segment_state_user_entry_count());
    serial_write("\n");
    serial_write("ProsenjitOS: CPL3 user-mode and IPC syscall test passed\n");
    vga_write("ProsenjitOS: CPL3 user mode online", 0x0F);
    for (;;) __asm__ volatile ("cli; hlt");
}

static int xhci_usb_fatfs_persistence_test(struct pros_usb_msc *msc)
{
    static const char payload[] = "ProsenjitOS USB FAT32/exFAT persistence test";
    static const char path[] = "/xhci-storage-test.txt";
    struct pros_vfs_file file;
    uint32_t count = 0u, tested = 0u;
    uint8_t readback[sizeof(payload)];
    int rc;
    uint32_t failed_stage = 0u;
    if (!msc || !msc->initialized)
        return PROS_STORAGE_EINVAL;

    rc = pros_storage_discover(&msc->block, xhci_storage_volumes,
                               PROS_STORAGE_MAX_VOLUMES, &count);
    if (rc != PROS_STORAGE_OK || count == 0u)
        return rc == PROS_STORAGE_OK ? PROS_STORAGE_ENOTSUP : rc;

    /*
     * Exercise every partition accepted by the registered FAT32/exFAT
     * provider. A USB disk may contain both formats; stopping at the first
     * provider volume silently skipped the second filesystem.
     */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_storage_volume *volume = &xhci_storage_volumes[i];
        struct pros_vfs_mount *mount = &xhci_storage_mounts[i];
        uint32_t written = 0u, read_bytes = 0u;
        uint8_t mount_active = 0u, file_open = 0u;

        if (volume->filesystem != PROS_FS_PROVIDER)
            continue;

        serial_write("ProsenjitOS: USB FAT32/exFAT provider partition; start LBA = ");
        serial_hex64(volume->partition.first_lba);
        serial_write("; sectors = ");
        serial_hex64(volume->partition.sector_count);
        serial_write("\n");

        failed_stage = 1u; /* initial mount */
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;

        failed_stage = 2u; /* create/open for write */
        pros_fatfs_provider_reset_diagnostics();
        rc = vfs_kernel_file_open(mount, path,
            PROS_VFS_O_READ | PROS_VFS_O_WRITE | PROS_VFS_O_CREATE, &file);
        if (rc != PROS_VFS_OK) {
            uint32_t provider_site = 0u;
            int provider_result = 0;
            pros_fatfs_provider_get_diagnostics(&provider_site, &provider_result);
            serial_write("ProsenjitOS: USB file-open provider site = ");
            serial_hex64(provider_site);
            serial_write("; provider result = ");
            serial_hex64((uint64_t)(int64_t)provider_result);
            serial_write("; VFS rc = ");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            goto failed;
        }
        file_open = 1u;
        failed_stage = 3u; /* write payload */
        rc = vfs_file_write(&file, payload,
                            (uint32_t)(sizeof(payload) - 1u), &written);
        if (rc != PROS_VFS_OK || written != sizeof(payload) - 1u)
            goto failed;
        failed_stage = 4u; /* close write handle */
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;

        failed_stage = 5u; /* unmount after write */
        rc = pros_storage_unmount_volume(mount);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 0u;

        failed_stage = 6u; /* remount */
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;
        failed_stage = 7u; /* open for readback */
        rc = vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        failed_stage = 8u; /* readback */
        rc = vfs_file_read(&file, readback,
                           (uint32_t)(sizeof(payload) - 1u), &read_bytes);
        if (rc != PROS_VFS_OK || read_bytes != sizeof(payload) - 1u)
            goto failed;
        failed_stage = 9u; /* close readback handle */
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;
        failed_stage = 10u; /* compare readback */
        for (uint32_t j = 0u; j < sizeof(payload) - 1u; ++j)
            if (readback[j] != (uint8_t)payload[j])
                goto failed;

        failed_stage = 11u; /* final unmount */
        rc = pros_storage_unmount_volume(mount);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 0u;
        ++tested;
        serial_write("ProsenjitOS: USB filesystem write/flush/unmount/remount/readback passed; partition = ");
        serial_hex64(i);
        serial_write("\n");
        continue;

failed:
        serial_write("ProsenjitOS: USB persistence failure stage = ");
        serial_hex64(failed_stage);
        serial_write("; rc = ");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        if (file_open)
            (void)vfs_file_close(&file);
        if (mount_active)
            (void)pros_storage_unmount_volume(mount);
        return rc == PROS_VFS_OK ? PROS_STORAGE_EIO : rc;
    }

    serial_write("ProsenjitOS: USB FAT32/exFAT partitions tested = ");
    serial_hex64(tested);
    serial_write("\n");
    return tested != 0u ? PROS_STORAGE_OK : PROS_STORAGE_ENOTSUP;
}

static int apic_msr_fault_containment_selftest(void)
{
    uint64_t flags;
    uint64_t apic_base_before = 0u;
    uint64_t apic_base_after = 0u;
    int write_rc;
    int readback_rc;
    enum pros_apic_msr_probe_outcome outcome;

    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    if ((flags & (1ULL << 9)) != 0u)
        return -2;

    /*
     * CPUID.APIC=0 is rejected by the mandatory BSP feature gate before this
     * self-test is reachable. Keep this local guard fail-closed as well: do
     * not touch IA32_APIC_BASE when the architectural capability is absent.
     */
    if (!boot_cpu_features.has_apic) {
        if (pros_apic_msr_probe_classify(0, -1, -1, -1, 0u, 0u,
                                         &outcome) != 0 ||
            outcome != PROS_APIC_MSR_PROBE_UNAVAILABLE)
            return -3;
        serial_write("ProsenjitOS: IA32_APIC_BASE MSR unavailable because CPUID.APIC=0; BSP admission must fail closed\n");
        return -3;
    }

    if (pros_apic_rdmsr_safe(0x1Bu, &apic_base_before) != 0)
        return -4;

    /*
     * Use a defined MSR with a bit reserved above MAXAPICADDR. The exact-site
     * helper either recovers the architectural #GP (-1) or reports success
     * on emulators which ignore the reserved write. Both outcomes are safe
     * only when a second RDMSR proves that the original value is unchanged.
     */
    write_rc = pros_apic_wrmsr_safe(0x1Bu, 1ULL << 63);
    readback_rc = pros_apic_rdmsr_safe(0x1Bu, &apic_base_after);
    if (pros_apic_msr_probe_classify(1, 0, write_rc, readback_rc,
                                     apic_base_before, apic_base_after,
                                     &outcome) != 0) {
        serial_write("ProsenjitOS: ERROR reserved IA32_APIC_BASE write changed the register or read-back failed\n");
        return -5;
    }

    if (outcome == PROS_APIC_MSR_PROBE_FAULT_REJECTED) {
        serial_write("ProsenjitOS: reserved IA32_APIC_BASE write recovered exact #GP; read-back unchanged\n");
    } else if (outcome == PROS_APIC_MSR_PROBE_EMULATOR_IGNORED) {
        serial_write("ProsenjitOS: emulator ignored reserved IA32_APIC_BASE write; read-back unchanged\n");
    } else {
        return -6;
    }
    return 0;
}

static int ata_edd3_pci_read_config32(void *context, uint8_t bus,
                                          uint8_t slot, uint8_t function,
                                          uint8_t offset, uint32_t *value)
{
    (void)context;
    return pci_config_read32(bus, slot, function, offset, value);
}

void kernel_main(uint32_t boot_magic, uint32_t boot_info,
                 uint32_t max_extended_leaf, uint32_t leaf8_eax,
                 uint32_t leaf1_edx) {
    uint8_t physical_bits = 0u;
    uint64_t physical_limit = 0u;
    uint32_t original_boot_magic = boot_magic;
    uint32_t original_boot_info = boot_info;
    native_storage_boot =
        (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC ||
         boot_magic == PROSENJIT_BOOT_V1_MAGIC) ? 1u : 0u;

    serial_init();
    {
        uint32_t max_basic_leaf = 0u, leaf1_ecx = 0u, ext1_edx = 0u;
        uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u, missing;
        __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                          : "a"(0u), "c"(0u) : "memory");
        max_basic_leaf = eax;
        (void)ebx;
        if (max_basic_leaf >= 1u) {
            __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                              : "a"(1u), "c"(0u) : "memory");
            leaf1_ecx = ecx;
            if (edx != leaf1_edx) {
                serial_write("ProsenjitOS: ERROR BSP CPUID snapshot changed between entry and C\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            (void)ebx;
        } else if (leaf1_edx != 0u) {
            serial_write("ProsenjitOS: ERROR invalid BSP CPUID.01H snapshot\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (max_extended_leaf >= 0x80000001u) {
            __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                              : "a"(0x80000001u), "c"(0u) : "memory");
            ext1_edx = edx;
            (void)ebx;
        }
        if (pros_cpu_features_decode(max_basic_leaf, leaf1_ecx, leaf1_edx,
                                     max_extended_leaf, ext1_edx,
                                     &boot_cpu_features) != 0) {
            serial_write("ProsenjitOS: ERROR BSP CPUID feature decode failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: BSP CPUID MSR/PAE/APIC/LM/NX/x2APIC = ");
        serial_hex64(boot_cpu_features.has_msr); serial_write("/");
        serial_hex64(boot_cpu_features.has_pae); serial_write("/");
        serial_hex64(boot_cpu_features.has_apic); serial_write("/");
        serial_hex64(boot_cpu_features.has_long_mode); serial_write("/");
        serial_hex64(boot_cpu_features.has_nx); serial_write("/");
        serial_hex64(boot_cpu_features.has_x2apic); serial_write("\n");
        missing = pros_cpu_features_required_missing(&boot_cpu_features);
        if (missing != 0u) {
            serial_write("ProsenjitOS: ERROR BSP missing required x86-64/SMP features; mask=");
            serial_hex64(missing); serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (pros_boot_v1_decode_maxphyaddr(max_extended_leaf, leaf8_eax,
                                       leaf1_edx, &physical_bits,
                                       &physical_limit) != 0) {
        serial_write("ProsenjitOS: ERROR boot CPU MAXPHYADDR detection failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    boot_cpu_physical_bits = physical_bits;
    serial_write("ProsenjitOS: boot CPU MAXPHYADDR bits = ");
    serial_hex64(physical_bits);
    serial_write(", exclusive physical limit = ");
    serial_hex64(physical_limit);
    serial_write("\n");
    if (paging_set_physical_limit(physical_limit) != 0) {
        serial_write("ProsenjitOS: ERROR paging physical limit rejected\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: early kernel entry\n");
    serial_write("ProsenjitOS: boot magic = "); serial_hex64(boot_magic); serial_write("\n");
    vga_clear();
    struct pros_boot_v1_view boot_v1_view;
    const struct pros_boot_v1_bios_edd_path_locator *boot_edd3_locator = 0;
    uint32_t pci_count = 0u;
    if (boot_magic == MULTIBOOT2_BOOT_MAGIC) {
        uintptr_t adapter_storage = (uintptr_t)grub_boot_v1_storage;
        serial_write("ProsenjitOS: GRUB info phys = ");
        serial_hex64((uint64_t)boot_info);
        serial_write(" kernel start = ");
        serial_hex64((uint64_t)(uintptr_t)__kernel_start);
        serial_write(" kernel end = ");
        serial_hex64((uint64_t)(uintptr_t)__kernel_end);
        serial_write(" handoff storage = ");
        serial_hex64((uint64_t)adapter_storage);
        serial_write("\n");
        int grub_adapter_rc = -100;
        if (boot_info != 0u && adapter_storage <= UINT32_MAX) {
            grub_adapter_rc = pros_grub_boot_v1_build(
                (const void *)(uintptr_t)boot_info,
                PROSENJIT_BOOT_V1_MAX_SIZE,
                (uint64_t)boot_info,
                (uint64_t)(uintptr_t)__kernel_start,
                (uint64_t)(uintptr_t)__kernel_end,
                (uint64_t)adapter_storage,
                grub_boot_v1_storage, sizeof(grub_boot_v1_storage),
                physical_limit, &boot_v1_view);
        }
        if (grub_adapter_rc != 0) {
            serial_write("ProsenjitOS: ERROR GRUB Multiboot2 to Boot Protocol v1 translation rc=");
            serial_hex64((uint64_t)(int64_t)grub_adapter_rc);
            if (grub_adapter_rc <= -90 && grub_adapter_rc >= -94) {
                serial_write("; Multiboot2 mmap validation invariant=");
                serial_hex64((uint64_t)(int64_t)grub_adapter_rc);
            }
            if (grub_adapter_rc <= -101 && grub_adapter_rc >= -128) {
                const struct pros_boot_v1_header *failed_header =
                    (const struct pros_boot_v1_header *)grub_boot_v1_storage;
                serial_write("; Boot Protocol parser rc=");
                serial_hex64((uint64_t)(int64_t)(grub_adapter_rc + 100));
                serial_write("; total/mmap-offset/count/entry=");
                serial_hex64(failed_header->total_size); serial_write("/");
                serial_hex64(failed_header->mmap_offset); serial_write("/");
                serial_hex64(failed_header->mmap_count); serial_write("/");
                serial_hex64(failed_header->mmap_entry_size);
                serial_write("; modules-offset/count/entry=");
                serial_hex64(failed_header->modules_offset); serial_write("/");
                serial_hex64(failed_header->modules_count); serial_write("/");
                serial_hex64(failed_header->module_entry_size);
                serial_write("; framebuffer-phys/size/format=");
                serial_hex64(failed_header->framebuffer_phys); serial_write("/");
                serial_hex64(failed_header->framebuffer_size); serial_write("/");
                serial_hex64(failed_header->framebuffer_format);
            }
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        boot_info = (uint32_t)adapter_storage;
        boot_magic = PROSENJIT_BOOT_V1_MAGIC;
        serial_write("ProsenjitOS: GRUB Multiboot2 translated to Boot Protocol v1; modules = ");
        serial_hex64(boot_v1_view.header->modules_count);
        serial_write("\n");
    }
    if (boot_magic != PROSENJIT_NATIVE_BOOT_MAGIC &&
        boot_magic != PROSENJIT_BOOT_V1_MAGIC) {
        vga_write("ProsenjitOS: invalid boot handoff", 0x4F);
        serial_write("ProsenjitOS: ERROR invalid boot handoff\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC) {
        /* The bootstrap page tables identity-map only [0, 1 GiB). Prove the
         * fixed header is readable before inspecting its untrusted total_size;
         * the parser then validates the complete allocation before any view
         * pointer is published. */
        const uint64_t early_limit = 0x40000000ULL;
        if (boot_info == 0u ||
            (uint64_t)boot_info > early_limit - PROSENJIT_BOOT_V1_HEADER_SIZE ||
            pros_boot_v1_parse_with_limit(
                (const void *)(uintptr_t)boot_info,
                PROSENJIT_BOOT_V1_MAX_SIZE,
                (uint64_t)boot_info, physical_limit, &boot_v1_view) != 0) {
            serial_write("ProsenjitOS: ERROR invalid ProsenjitOS Boot Protocol v1 block\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: ProsenjitOS Boot Protocol v1 validated\n");
        if (boot_v1_view.header->boot_device_kind ==
            PROSENJIT_BOOT_DEVICE_BIOS_EDD_V1) {
            const struct pros_boot_v1_bios_edd_locator *locator = 0;
            if (pros_boot_v1_decode_bios_edd_locator(
                    boot_v1_view.boot_device,
                    boot_v1_view.header->boot_device_size, &locator) != 0) {
                serial_write("ProsenjitOS: ERROR invalid BIOS EDD locator\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            (void)locator;
            serial_write("ProsenjitOS: BIOS EDD boot-device hint validated (firmware-local only; not a block-device identity)\n");
        } else if (boot_v1_view.header->boot_device_kind ==
                   PROSENJIT_BOOT_DEVICE_BIOS_EDD_PATH_V1) {
            if (pros_boot_v1_decode_bios_edd_path_locator(
                    boot_v1_view.boot_device,
                    boot_v1_view.header->boot_device_size,
                    &boot_edd3_locator) != 0) {
                serial_write("ProsenjitOS: ERROR invalid BIOS EDD 3.0 path locator\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            /* The Boot Protocol view borrows its payload at 0x6000. paging_init()
             * removes that low-memory identity mapping, but native storage
             * resolves this locator later. Retain the fully validated bytes
             * in kernel-owned storage before the handoff mapping disappears. */
            boot_edd3_locator_snapshot = *boot_edd3_locator;
            boot_edd3_locator = &boot_edd3_locator_snapshot;
            serial_write("ProsenjitOS: BIOS EDD 3.0 path hint validated; live PCI match deferred\n");
        }
        acpi_capture_boot_rsdp(original_boot_magic, original_boot_info,
                               &boot_v1_view);
        if (!native_storage_boot) {
            const struct pros_boot_v1_module_entry *initramfs_module = 0;
            uint32_t initramfs_count = 0u;
            for (uint32_t i = 0u; i < boot_v1_view.header->modules_count; ++i) {
                const struct pros_boot_v1_module_entry *module =
                    &boot_v1_view.modules[i];
                if (module->type == PROSENJIT_BOOT_MODULE_INITRAMFS &&
                    module->flags == 0u) {
                    ++initramfs_count;
                    initramfs_module = module;
                }
            }
            if (initramfs_count != 1u || !initramfs_module) {
                serial_write("ProsenjitOS: ERROR GRUB handoff requires exactly one required initramfs module\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            serial_write("ProsenjitOS: GRUB initramfs module metadata accepted\n");

            /*
             * The bootstrap address space currently identity-maps only the
             * first GiB. Do not dereference a module outside that proven
             * window; a future high-memory mapper can lift this restriction.
             */
            if (!initramfs_module->start ||
                initramfs_module->start >= early_limit ||
                initramfs_module->length > early_limit - initramfs_module->start ||
                pros_initramfs_open(
                    (const void *)(uintptr_t)initramfs_module->start,
                    (size_t)initramfs_module->length,
                    &boot_initramfs) != PROS_INITRAMFS_OK) {
                serial_write("ProsenjitOS: ERROR GRUB initramfs newc archive validation failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }

            {
                static const char marker_text[] =
                    "ProsenjitOS GRUB initramfs module handoff test.\n";
                struct pros_initramfs_entry marker;
                uint8_t marker_valid = 1u;
                if (pros_initramfs_lookup(
                        &boot_initramfs,
                        "etc/prosenjitos-boot-handoff.txt",
                        &marker) != PROS_INITRAMFS_OK ||
                    marker.type != PROS_INITRAMFS_FILE ||
                    marker.size != sizeof(marker_text) - 1u) {
                    marker_valid = 0u;
                } else {
                    for (uint32_t i = 0u; i < sizeof(marker_text) - 1u; ++i)
                        if (marker.data[i] != (uint8_t)marker_text[i])
                            marker_valid = 0u;
                }
                if (!marker_valid) {
                    serial_write("ProsenjitOS: ERROR GRUB initramfs marker lookup failed\n");
                    for (;;) __asm__ volatile ("cli; hlt");
                }
            }
            serial_write("ProsenjitOS: GRUB initramfs CPIO newc archive validated; entries = ");
            serial_hex64(boot_initramfs.entry_count);
            serial_write("\n");
        }
    } else if (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC) {
        serial_write("ProsenjitOS: native bootloader handoff accepted\n");
    } else {
        serial_write("ProsenjitOS: Multiboot2/GRUB handoff accepted\n");
    }
    idt_init();
    __asm__ volatile ("cli");
    serial_write("ProsenjitOS: IDT loaded; attempting LTR\n");
    debug_tss_descriptor();
    cpu_load_tss();
    serial_write("ProsenjitOS: TSS loaded successfully\n");
    {
        uint64_t bootstrap_rsp0 = (uint64_t)(uintptr_t)stack_top;
        if (!bootstrap_rsp0 ||
            cpu_get_kernel_stack() != bootstrap_rsp0 ||
            cpu_set_kernel_stack(0) == 0 ||
            cpu_get_kernel_stack() != bootstrap_rsp0 ||
            cpu_set_kernel_stack(bootstrap_rsp0 + 1u) == 0 ||
            cpu_get_kernel_stack() != bootstrap_rsp0) {
            serial_write("ProsenjitOS: ERROR TSS RSP0 setter validation failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: TSS RSP0 setter validation passed\n");
    {
        int msr_test_rc = apic_msr_fault_containment_selftest();
        if (msr_test_rc != 0) {
            serial_write("ProsenjitOS: ERROR APIC MSR #GP fault-containment self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)msr_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: APIC MSR access/fault-containment self-test passed\n");
    if (timer_init(100) != 0) {
        serial_write("ProsenjitOS: ERROR PIT timer initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: PIT timer initialized at 100 Hz\n");
    if (pros_input_selftest() != PROS_INPUT_OK) {
        serial_write("ProsenjitOS: ERROR native input queue/decoder self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native input queue/Set-1 decoder self-test passed\n");
    pros_input_init();
    serial_write("ProsenjitOS: IDT loaded; exception and configured device IRQ routes armed\n");
    serial_write("ProsenjitOS: boot handoff address = "); serial_hex64(boot_info); serial_write("\n");
    serial_write("ProsenjitOS: x86-64 long mode active\n");
    int memory_init_status;
    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC) {
        memory_init_status = physical_memory_init_from_boot_v1(
            &boot_v1_view, (uint64_t)boot_info);
    } else {
        memory_init_status = physical_memory_init((uint64_t)boot_info);
    }
    if (memory_init_status != 0) {
        serial_write("ProsenjitOS: ERROR physical memory initialization failed\n");
        vga_write("ProsenjitOS: memory initialization failed", 0x4F);
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (acpi_snapshot_boot_view(&boot_v1_view) != 0) {
        serial_write("ProsenjitOS: ACPI Boot v1 metadata snapshot unavailable; discovery will be skipped\n");
    } else {
        serial_write("ProsenjitOS: ACPI Boot v1 mmap/module metadata copied to kernel-owned storage\n");
    }

    serial_write("ProsenjitOS: physical memory manager online\n");
    serial_write("ProsenjitOS: free pages = ");
    serial_hex64(physical_memory_free_pages());
    serial_write("\n");

    uint64_t test_page = physical_page_alloc();
    if (test_page == 0) {
        serial_write("ProsenjitOS: ERROR page allocation test failed\n");
        vga_write("ProsenjitOS: page allocation failed", 0x4F);
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: allocated test page = ");
    serial_hex64(test_page);
    serial_write("\n");
    physical_page_free(test_page);
    serial_write("ProsenjitOS: page allocation/free test passed\n");
    if (physical_memory_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR physical memory deep self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: physical memory deep invariant self-test passed\n");

    if (paging_init() != 0) {
        serial_write("ProsenjitOS: ERROR virtual memory initialization failed\n");
        vga_write("ProsenjitOS: paging initialization failed", 0x4F);
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * paging_init() uses PROSENJIT_KERNEL_TEST_VA as an internal smoke-test
     * mapping and deliberately unmaps/frees it before returning. Do not
     * translate that VA here: a zero result is the expected post-cleanup
     * state. The persistent paging contract is verified by paging_selftest().
     */
    serial_write("ProsenjitOS: paging active; init mapping cleanup verified\n");
    if (paging_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR paging deep self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: paging deep invariant self-test passed\n");

    /*
     * ACPI root/MADT tables may live in firmware-reserved memory. Their
     * validated RO/NX mappings use the final kernel page-table root, so
     * discovery must not run before paging_init() has published that root.
     * Physical-memory admission is already complete. Firmware-reserved
     * type-2 ranges are never admitted as ACPI table memory without explicit
     * producer provenance; only validated usable/reclaim/NVS pages are read.
     */
    if (boot_acpi_snapshot_valid) {
        acpi_discover_boot_topology(&boot_acpi_snapshot_view);
    } else {
        serial_write("ProsenjitOS: ACPI topology discovery skipped: no stable Boot v1 metadata snapshot\n");
    }


    {
        int cpu_bootstrap_rc = kernel_cpu_bootstrap_local();
        if (cpu_bootstrap_rc != 0) {
            serial_write("ProsenjitOS: ERROR BSP CPU-local bootstrap failed rc=");
            serial_hex64((uint64_t)(int64_t)cpu_bootstrap_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (!boot_cpu_features.has_msr ||
        pros_segment_state_init_cpu(boot_cpu_current_local_record) !=
            PROS_SEGMENT_STATE_OK) {
        serial_write("ProsenjitOS: ERROR GS_BASE/KERNEL_GS_BASE initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_segment_state_selftest(boot_cpu_current_local_record) !=
            PROS_SEGMENT_STATE_OK ||
        pros_segment_state_thread_switch_selftest() !=
            PROS_SEGMENT_STATE_OK ||
        pros_segment_state_validate_kernel_context() !=
            PROS_SEGMENT_STATE_OK) {
        serial_write("ProsenjitOS: ERROR SWAPGS/NMI/FS-GS transition self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: GS_BASE/KERNEL_GS_BASE, SWAPGS, NMI entry and FS/GS thread-state self-tests passed\n");

    /* Usercopy assembly stores fault state through GS; initialize only after
     * the BSP kernel GS_BASE has been installed and validated. */
    if (percpu_init() != 0) {
        serial_write("ProsenjitOS: ERROR per-CPU usercopy fault state initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: per-CPU usercopy fault state online\n");

    /*
     * Admit the firmware-programmed BSP xAPIC only as a read-only MMIO view.
     * Preserve IF exactly; no SVR enable, LVT write, EOI, ICR or AP startup is
     * performed. Any failed check keeps the established PIC/PIT path.
     */
    if (boot_cpu_features.has_msr && boot_cpu_features.has_apic) {
        uint64_t saved_flags;
        int lapic_rc;
        __asm__ volatile ("pushfq; popq %0; cli"
                          : "=r"(saved_flags) : : "memory");
        lapic_rc = pros_apic_probe_lapic(
            boot_cpu_features.has_msr, boot_cpu_features.has_apic,
            physical_bits, boot_cpu_current_local_record ?
                (uint8_t)boot_cpu_current_local_record->apic_id : 0xFFu,
            boot_acpi_madt.local_apic_address, &boot_lapic_probe);
        if (lapic_rc == PROS_APIC_OK) {
            serial_write("ProsenjitOS: read-only BSP LAPIC probe passed; APIC ID/version/max-LVT = ");
            serial_hex64(boot_lapic_probe.info.apic_id);
            serial_write("/");
            serial_hex64(boot_lapic_probe.info.version);
            serial_write("/");
            serial_hex64(boot_lapic_probe.info.max_lvt_entry);
            serial_write("\n");
        } else {
            serial_write("ProsenjitOS: LAPIC probe unavailable; retaining PIC/PIT scheduler clock, rc=");
            serial_hex64((uint64_t)(int64_t)lapic_rc);
            serial_write("\n");
        }
        if ((saved_flags & (1ULL << 9)) != 0u)
            __asm__ volatile ("sti" ::: "memory");
    } else {
        serial_write("ProsenjitOS: MSR/APIC capability unavailable; retaining PIC/PIT scheduler clock\n");
    }

    {
        int ap_startup_rc = kernel_ap_startup_all();
        if (ap_startup_rc < 0) {
            serial_write("ProsenjitOS: ERROR AP startup/READY validation failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }

    if (heap_init() != 0) {
        serial_write("ProsenjitOS: ERROR kernel heap initialization failed\n");
        vga_write("ProsenjitOS: heap initialization failed", 0x4F);
        for (;;) __asm__ volatile ("cli; hlt");
    }
    void *heap_test = kmalloc(128);
    if (!heap_test) {
        serial_write("ProsenjitOS: ERROR kernel heap allocation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ((volatile uint8_t *)heap_test)[0] = 0xA5;
    if (((volatile uint8_t *)heap_test)[0] != 0xA5) {
        serial_write("ProsenjitOS: ERROR kernel heap memory test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    kfree(heap_test);
    serial_write("ProsenjitOS: kernel heap allocation/free test passed\n");
    if (heap_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR kernel heap deep self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel heap deep invariant self-test passed\n");
    if (address_space_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR address-space deep self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: address-space deep isolation self-test passed\n");
    if (pros_log_selftest() != PROS_LOG_OK) {
        serial_write("ProsenjitOS: ERROR central logging self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_health_sample() != PROS_HEALTH_OK) {
        serial_write("ProsenjitOS: ERROR initial health sample failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_crash_record_selftest() != PROS_CRASH_RECORD_OK) {
        serial_write("ProsenjitOS: ERROR persistent crash record self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: persistent crash record self-test passed\n");
#if defined(PROSENJIT_TEST_BOOT)
    int elf_selftest_rc = pros_elf_selftest();
    if (elf_selftest_rc != PROS_ELF_OK) {
        serial_write("ProsenjitOS: ERROR ELF validation negative self-test rc = ");
        serial_hex64((uint64_t)(int64_t)elf_selftest_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: ELF validation negative self-test passed\n");
#endif
    if (pros_init_selftest() != PROS_INIT_OK) {
        serial_write("ProsenjitOS: ERROR /init filesystem-boundary self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: /init filesystem-boundary negative self-test passed\n");
#if defined(PROSENJIT_TEST_BOOT)
    if (pros_init_trust_store_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR immutable init trust-store self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: immutable init trust-store self-test passed\n");
#endif

    if (block_device_selftest() != PROS_BLOCK_OK) {
        serial_write("ProsenjitOS: ERROR block storage health self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (block_device_registry_selftest() != PROS_BLOCK_OK) {
        serial_write("ProsenjitOS: ERROR block-device registry self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: block storage and registry self-tests passed\n");
    if (pros_fatfs_disk_selftest() != PROS_BLOCK_OK) {
        serial_write("ProsenjitOS: ERROR FatFs block adapter self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: FatFs block adapter self-test passed\n");
    serial_write("ProsenjitOS: system health monitor initialized\n");
    (void)pros_log_emit(PROS_HEALTH_INFO, PROS_HEALTH_RECOVERY,
                        0x52454356u, PROS_HEALTH_RECOVERY_BOOT_BEGIN, timer_ticks());
    if (pros_health_watchdog_register(1u, 3000u) != PROS_HEALTH_OK) {
        serial_write("ProsenjitOS: ERROR kernel health watchdog registration failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    (void)pros_health_watchdog_kick(1u);

    struct pros_process init_process;
    if (process_manager_init() != 0 ||
        process_init(&init_process, 1, PROS_SECURITY_LIMITED) != 0 ||
        process_register(&init_process) != 0) {
        serial_write("ProsenjitOS: ERROR process manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * A registered NEW process reserves its PID but is intentionally hidden
     * from ordinary PID lookup until its first task is fully prepared.
     * Registration success is the kernel-owned publication check; do not
     * promote this bootstrap process to READY just to test public lookup.
     */
    if (process_lookup(1u) != 0) {
        serial_write("ProsenjitOS: ERROR staged init process became externally visible\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: init process VFS baseline; address=");
    serial_hex64((uint64_t)(uintptr_t)&init_process);
    serial_write(" root_mount=");
    serial_hex64((uint64_t)(uintptr_t)init_process.root_mount);
    serial_write(" root_vnode=");
    serial_hex64((uint64_t)(uintptr_t)init_process.root_vnode);
    serial_write(" cwd_vnode=");
    serial_hex64((uint64_t)(uintptr_t)init_process.cwd_vnode);
    serial_write("\n");
    struct pros_ipc_channel user_test_channel;
    struct pros_ipc_channel smp_ipc_test_channel;
    uint64_t user_test_handle;
    uint64_t smp_ipc_test_handle;
    if (ipc_channel_init(&user_test_channel) != PROSENJIT_IPC_OK ||
        process_grant_handle(&init_process, &user_test_channel.object,
                             PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
                             PROSENJIT_CAP_DUPLICATE | PROSENJIT_CAP_TRANSFER,
                             &user_test_handle) != 0) {
        serial_write("ProsenjitOS: ERROR initial IPC test handle grant failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (ipc_channel_init(&smp_ipc_test_channel) != PROSENJIT_IPC_OK ||
        process_grant_handle(&init_process, &smp_ipc_test_channel.object,
                             PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE,
                             &smp_ipc_test_handle) != 0) {
        serial_write("ProsenjitOS: ERROR SMP IPC runtime channel grant failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    syscall_smp_ipc_test_configure(&smp_ipc_test_channel);
    process_set_current(&init_process);
    if (syscall_selftest(&init_process) != 0) {
        serial_write("ProsenjitOS: ERROR syscall dispatcher runtime self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: syscall dispatcher ABI/policy self-test passed\n");
    if (process_state(&init_process) != PROS_PROCESS_NEW ||
        process_set_state(&init_process, PROS_PROCESS_RUNNING) != 0 ||
        process_state(&init_process) != PROS_PROCESS_RUNNING ||
        process_set_state(&init_process, PROS_PROCESS_NEW) != 0 ||
        process_state(&init_process) != PROS_PROCESS_NEW ||
        process_lookup(1u) != 0) {
        serial_write("ProsenjitOS: ERROR initial process lifecycle test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    struct pros_process child_process;
    if (process_create(&init_process, &child_process, 2,
                       PROS_SECURITY_LIMITED) != 0 ||
        child_process.parent_pid != init_process.pid ||
        process_state(&child_process) != PROS_PROCESS_READY ||
        process_set_state(&child_process, PROS_PROCESS_RUNNING) != 0 ||
        process_state(&child_process) != PROS_PROCESS_RUNNING) {
        serial_write("ProsenjitOS: ERROR child process lifecycle test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_exit(&child_process, 42) != 0 ||
        process_state(&child_process) != PROS_PROCESS_ZOMBIE) {
        serial_write("ProsenjitOS: ERROR process exit test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_process duplicate_pid_process;
    if (process_create(&init_process, &duplicate_pid_process, child_process.pid,
                       PROS_SECURITY_LIMITED) == 0) {
        serial_write("ProsenjitOS: ERROR duplicate live/zombie PID was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int32_t waited_exit = 0;
    if (process_wait(&init_process, child_process.pid, &waited_exit) != 0 ||
        waited_exit != 42 ||
        process_lookup(child_process.pid) != 0) {
        serial_write("ProsenjitOS: ERROR process wait/reap test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process lifecycle/parent/exit-wait test passed\n");
    /* Lifecycle regressions: zombie parent and current-process clearing. */
    struct pros_process lifecycle_parent;
    if (process_create(&init_process, &lifecycle_parent, 3,
                       PROS_SECURITY_LIMITED) != 0 ||
        process_unregister(&lifecycle_parent) != -1 ||
        process_exit(&lifecycle_parent, 7) != 0 ||
        process_wait(&lifecycle_parent, child_process.pid, &waited_exit) != -1) {
        serial_write("ProsenjitOS: ERROR process state validation regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(&lifecycle_parent);
    if (process_current() != 0) {
        serial_write("ProsenjitOS: ERROR zombie process became current\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != 0 ||
        waited_exit != 7 ||
        lifecycle_parent.address_space.root != 0 ||
        process_lookup(lifecycle_parent.pid) != 0) {
        serial_write("ProsenjitOS: ERROR zombie process reap validation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_unregister(&lifecycle_parent) != -1) {
        serial_write("ProsenjitOS: ERROR unreaped process unregister was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(&init_process);
    serial_write("ProsenjitOS: process state validation regression passed\n");

    struct pros_object lifecycle_object;
    uint64_t lifecycle_handle = PROSENJIT_HANDLE_INVALID;
    uint64_t lifecycle_free_before = physical_memory_free_pages();
    uint64_t lifecycle_user_page = physical_page_alloc_user();
    uint64_t lifecycle_mapped_physical = 0u;
    uint64_t lifecycle_mapped_flags = 0u;
    object_init(&lifecycle_object, PROS_OBJECT_FILE);
    if (!lifecycle_user_page ||
        process_create(&init_process, &lifecycle_parent, 6,
                       PROS_SECURITY_LIMITED) != 0 ||
        address_space_map_user_page_owned(&lifecycle_parent.address_space,
                                          PROSENJIT_USER_TEST_VA,
                                          lifecycle_user_page,
                                          PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
        address_space_translate_user(&lifecycle_parent.address_space,
                                     PROSENJIT_USER_TEST_VA,
                                     &lifecycle_mapped_physical,
                                     &lifecycle_mapped_flags) != 0 ||
        lifecycle_mapped_physical != lifecycle_user_page ||
        (lifecycle_user_page >= (1ULL << 30) &&
         paging_translate(lifecycle_user_page) != lifecycle_user_page) ||
        address_space_map_user_page_owned(&lifecycle_parent.address_space,
                                          PROSENJIT_USER_TEST_VA + PROSENJIT_PAGE_SIZE,
                                          lifecycle_user_page,
                                          PROSENJIT_PAGE_WRITABLE) == 0 ||
        process_grant_handle(&lifecycle_parent, &lifecycle_object,
                             PROSENJIT_CAP_READ, &lifecycle_handle) != 0 ||
        lifecycle_object.refcount != 2 ||
        process_exit(&lifecycle_parent, 13) != 0 ||
        process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != 0 ||
        waited_exit != 13 ||
        lifecycle_object.refcount != 1 ||
        lifecycle_parent.address_space.root != 0) {
        serial_write("ProsenjitOS: ERROR process resource cleanup regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (physical_memory_free_pages() != lifecycle_free_before) {
        serial_write("ProsenjitOS: ERROR address-space page-table cleanup regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (lifecycle_user_page >= (1ULL << 30))
        serial_write("ProsenjitOS: high-memory user-page allocation/mapping passed\n");
    serial_write("ProsenjitOS: process resource cleanup regression passed\n");

    /* Address-space switch/reap regression. */
    struct pros_process as_switch_child;
    if (process_create(&init_process, &as_switch_child, 7, PROS_SECURITY_LIMITED) != 0) {
        serial_write("ProsenjitOS: ERROR address-space switch child creation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(&as_switch_child);
    if (process_current() != &as_switch_child) {
        serial_write("ProsenjitOS: ERROR child address-space switch failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_exit(&as_switch_child, 17) != 0 || process_current() != 0) {
        serial_write("ProsenjitOS: ERROR child exit did not clear current address space\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(&init_process);
    if (process_current() != &init_process) {
        serial_write("ProsenjitOS: ERROR parent address-space restore failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_wait(&init_process, as_switch_child.pid, &waited_exit) != 0 ||
        waited_exit != 17 || as_switch_child.address_space.root != 0) {
        serial_write("ProsenjitOS: ERROR address-space switch/reap regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: address-space switch/reap regression passed\n");

    struct pros_process child_lifetime_parent;
    struct pros_process child_lifetime_child;
    if (process_create(&init_process, &child_lifetime_parent, 8, PROS_SECURITY_LIMITED) != 0 ||
        process_create(&child_lifetime_parent, &child_lifetime_child, 9, PROS_SECURITY_LIMITED) != 0 ||
        process_exit(&child_lifetime_parent, 1) == 0) {
        serial_write("ProsenjitOS: ERROR parent-with-live-child exit was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_exit(&child_lifetime_child, 2) != 0 ||
        process_wait(&child_lifetime_parent, child_lifetime_child.pid, &waited_exit) != 0 ||
        waited_exit != 2 || process_exit(&child_lifetime_parent, 1) != 0 ||
        process_wait(&init_process, child_lifetime_parent.pid, &waited_exit) != 0 ||
        waited_exit != 1) {
        serial_write("ProsenjitOS: ERROR parent/child lifetime ordering regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: parent/child lifetime ordering regression passed\n");

    /*
     * The bootstrap process owns the first kernel scheduler task. Construct
     * both thread objects while PID 1 is NEW/hidden, then publish PID 1 only
     * after its initial task exists and immediately before READY queue admission.
     * This preserves process_current() identity throughout the boot self-tests.
     */
    struct pros_process *scheduler_test_owner = &init_process;
    struct pros_thread init_thread;
    struct pros_thread worker_thread;
#if defined(PROSENJIT_TEST_BOOT)
    struct pros_thread worker_thread_2;
    struct pros_thread worker_thread_3;
    struct pros_thread worker_thread_4;
#endif
    int scheduler_manager_rc = thread_manager_init();
    if (scheduler_manager_rc != 0) {
        serial_write("ProsenjitOS: ERROR thread_manager_init rc=");
        serial_hex64((uint64_t)(int64_t)scheduler_manager_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int scheduler_selftest_rc = thread_kernel_selftest();
    if (scheduler_selftest_rc != 0) {
        serial_write("ProsenjitOS: ERROR thread_kernel_selftest rc=");
        serial_hex64((uint64_t)(int64_t)scheduler_selftest_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int init_thread_rc = thread_init(&init_thread, scheduler_test_owner, 1,
                    (uint64_t)(uintptr_t)scheduler_test_init_entry);
    if (init_thread_rc != 0) {
        serial_write("ProsenjitOS: ERROR init scheduler thread_init rc=");
        serial_hex64((uint64_t)(int64_t)init_thread_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int worker_thread_rc = thread_init(&worker_thread, scheduler_test_owner, 2,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry);
    if (worker_thread_rc != 0) {
        serial_write("ProsenjitOS: ERROR worker scheduler thread_init rc=");
        serial_hex64((uint64_t)(int64_t)worker_thread_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_state(&init_process) != PROS_PROCESS_NEW ||
        process_set_state(&init_process, PROS_PROCESS_READY) != 0 ||
        process_lookup(init_process.pid) != &init_process) {
        serial_write("ProsenjitOS: ERROR staged init publication after task preparation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_set_state(&init_thread, PROS_THREAD_READY) != 0 ||
        thread_set_state(&worker_thread, PROS_THREAD_READY) != 0) {
        serial_write("ProsenjitOS: ERROR thread scheduler task readiness failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_enqueue(&init_thread) != 0 ||
        thread_enqueue(&worker_thread) != 0 ||
        /* Regression: changing a queued thread to BLOCKED must not leave a
         * blocked entry linked into the runnable queue. */
        thread_set_state(&worker_thread, PROS_THREAD_BLOCKED) == 0 ||
        thread_state(&worker_thread) != PROS_THREAD_READY ||
        thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size ||
        thread_schedule() != 0 ||
        thread_current() != &worker_thread ||
        thread_state(&worker_thread) != PROS_THREAD_RUNNING ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
            worker_thread.kernel_stack_size ||
        thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR thread scheduler foundation test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel-owned thread ownership/queue/CR3 self-test passed\n");
    for (struct pros_thread *guard_thread = &init_thread;
         guard_thread; guard_thread = (guard_thread == &init_thread ? &worker_thread : 0)) {
        uint64_t stack_base = (uint64_t)(uintptr_t)guard_thread->kernel_stack_base;
        uint64_t slot_base = stack_base - PROSENJIT_PAGE_SIZE;
        uint64_t flags = 0u;
        int stack_pages_valid = 1;
        for (uint32_t page = 0; page < 4u; ++page) {
            if (paging_translate(stack_base + (uint64_t)page * PROSENJIT_PAGE_SIZE) !=
                guard_thread->kernel_stack_pages[page]) stack_pages_valid = 0;
        }
        if (!stack_pages_valid || paging_translate(slot_base) != 0u ||
            paging_translate(stack_base + guard_thread->kernel_stack_size) != 0u ||
            paging_query_page(stack_base, &flags) != 0 ||
            !(flags & PROSENJIT_PAGE_PRESENT) ||
            !(flags & PROSENJIT_PAGE_WRITABLE) ||
            !(flags & PROSENJIT_PAGE_NX) ||
            (flags & PROSENJIT_PAGE_USER) != 0u ||
            paging_translate(stack_base + guard_thread->kernel_stack_size -
                             PROSENJIT_PAGE_SIZE) != guard_thread->kernel_stack_pages[3]) {
            serial_write("ProsenjitOS: ERROR kernel stack guard-page mapping failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: kernel thread stack guard-page mapping passed\n");
    serial_write("ProsenjitOS: thread lifecycle/run-queue scheduler test passed\n");
    serial_write("ProsenjitOS: TSS RSP0 follows cooperative scheduler switches passed\n");

    /* Reinitializing an object already linked into the registry must fail
     * without changing its scheduler state or registry linkage. */
    if (thread_init(&init_thread, scheduler_test_owner, 99,
                    (uint64_t)(uintptr_t)scheduler_test_init_entry) == 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        thread_state(&worker_thread) != PROS_THREAD_READY) {
        serial_write("ProsenjitOS: ERROR registered-thread reinitialization regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: registered-thread reinitialization guard passed\n");

    /*
     * Regression: a process may become blocked or quarantined after one of
     * its threads has already entered the run queue. Stale queue entries
     * must become BLOCKED rather than DEAD. With no idle thread yet, the
     * cooperative scheduler must leave the current thread authoritative.
     */
    struct pros_process scheduler_blocked_owner;
    if (process_init(&scheduler_blocked_owner, 0xB101u,
                     PROS_SECURITY_LIMITED) != 0 ||
        thread_dequeue() != &worker_thread) {
        serial_write("ProsenjitOS: ERROR scheduler blocked-owner setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    worker_thread.process = &scheduler_blocked_owner;
    worker_thread.state = PROS_THREAD_READY;
    scheduler_blocked_owner.state = PROS_PROCESS_READY;
    if (thread_enqueue(&worker_thread) != 0) {
        serial_write("ProsenjitOS: ERROR scheduler blocked-process enqueue setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_blocked_owner.state = PROS_PROCESS_BLOCKED;
    if (thread_schedule() == 0 ||
        thread_current() != &init_thread ||
        thread_state(&worker_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR scheduler blocked-process regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* A quarantined READY owner must be treated as blocked, not dead. */
    worker_thread.state = PROS_THREAD_READY;
    scheduler_blocked_owner.state = PROS_PROCESS_READY;
    scheduler_blocked_owner.quarantined = 0u;
    if (thread_enqueue(&worker_thread) != 0) {
        serial_write("ProsenjitOS: ERROR scheduler quarantine enqueue setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_blocked_owner.quarantined = 1u;
    if (thread_schedule() == 0 ||
        thread_current() != &init_thread ||
        thread_state(&worker_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR scheduler quarantined-process regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    worker_thread.process = scheduler_test_owner;
    worker_thread.state = PROS_THREAD_READY;
    if (thread_enqueue(&worker_thread) != 0 ||
        thread_schedule() != 0 ||
        thread_current() != &worker_thread ||
        thread_state(&worker_thread) != PROS_THREAD_RUNNING ||
        address_space_destroy(&scheduler_blocked_owner.address_space) != 0 ||
        /* Restore the scheduler's expected init-thread context for the IPC
         * wait/wakeup regressions that follow this eligibility test. */
        thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR scheduler eligibility recovery regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: blocked/quarantined process scheduler regression passed\n");

    /* Process exit must terminate its threads and remove them from the run queue. */
    struct pros_process thread_lifecycle_process;
    struct pros_thread thread_lifecycle;
    if (process_create(&init_process, &thread_lifecycle_process, 10, PROS_SECURITY_LIMITED) != 0 ||
        thread_init(&thread_lifecycle, &thread_lifecycle_process, 10,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
        thread_set_state(&thread_lifecycle, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&thread_lifecycle) != 0 ||
        process_exit(&thread_lifecycle_process, 21) != 0 ||
        thread_state(&thread_lifecycle) != PROS_THREAD_DEAD ||
        thread_has_runnable() != 1) {
        serial_write("ProsenjitOS: ERROR process-thread teardown regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    {
        uint64_t saved_rsp0 = cpu_get_kernel_stack();
        uint64_t dead_stack_top =
            (uint64_t)(uintptr_t)thread_lifecycle.kernel_stack_base +
            thread_lifecycle.kernel_stack_size;
        if (!thread_lifecycle.kernel_stack_base ||
            kernel_cpu_set_kernel_stack(dead_stack_top) != 0 ||
            thread_reap_process(&thread_lifecycle_process) == 0 ||
            kernel_cpu_set_kernel_stack(saved_rsp0) != 0) {
            serial_write("ProsenjitOS: ERROR active TSS stack was not protected from reap\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (process_wait(&init_process, thread_lifecycle_process.pid, &waited_exit) != 0 ||
        waited_exit != 21 || thread_lifecycle_process.address_space.root != 0 ||
        thread_lifecycle.kernel_stack_base != 0 ||
        thread_lifecycle.kernel_stack_size != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process-thread stack reap regression passed\n");
    serial_write("ProsenjitOS: TSS active-stack reap guard passed\n");

    /*
     * Process teardown must unregister a blocked thread from its IPC channel
     * before the thread object and its kernel stack can be reaped.
     */
    {
        struct pros_process ipc_exit_process;
        struct pros_thread ipc_exit_thread;
        struct pros_ipc_channel ipc_exit_channel;
        if (process_create(&init_process, &ipc_exit_process, 12,
                           PROS_SECURITY_LIMITED) != 0 ||
            thread_init(&ipc_exit_thread, &ipc_exit_process, 12,
                        (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
            ipc_channel_init(&ipc_exit_channel) != PROSENJIT_IPC_OK ||
            thread_set_state(&ipc_exit_thread, PROS_THREAD_BLOCKED) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter process-exit setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.wait_channel = &ipc_exit_channel;
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
        if (object_retain(&ipc_exit_channel.object) != 0) {
            serial_write("ProsenjitOS: ERROR IPC exit waiter pin setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.blocked_object = &ipc_exit_channel.object;
        ipc_exit_channel.waiters[0] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 1u;

        if (process_exit(&ipc_exit_process, 22) != 0 ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_DEAD ||
            ipc_exit_channel.waiter_count != 0u ||
            ipc_exit_channel.waiters[0] != 0 ||
            ipc_exit_thread.wait_channel != 0 ||
            ipc_exit_thread.blocked_object != 0 ||
            ipc_exit_thread.blocked_syscall != 0) {
            serial_write("ProsenjitOS: ERROR process-exit IPC waiter cleanup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (process_wait(&init_process, ipc_exit_process.pid, &waited_exit) != 0 ||
            waited_exit != 22 ||
            ipc_exit_thread.kernel_stack_base != 0 ||
            ipc_exit_thread.registry_next != 0) {
            serial_write("ProsenjitOS: ERROR process-exit IPC waiter reap failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: process-exit IPC waiter cleanup regression passed\n");

    /*
     * IPC wait-queue regression: invalidate a stale frame, force an early
     * message arrival, then verify the interrupt scheduler retries the wake
     * only after publishing the fresh CPL3 syscall frame.
     */
    struct pros_ipc_channel ipc_wait_test;
    scheduler_init_frame.rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    scheduler_init_frame.rip = 0x1002;
    scheduler_init_frame.cs = 0x1B;
    scheduler_init_frame.rflags = 0x202;
    scheduler_init_frame.user_rsp = PROSENJIT_USER_STACK_TOP;
    scheduler_init_frame.user_ss = 0x23;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (ipc_channel_init(&ipc_wait_test) != PROSENJIT_IPC_OK ||
        thread_current() != &init_thread ||
        ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
        serial_write("ProsenjitOS: ERROR IPC wait-block regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* Neither a KERNEL tag nor a malformed USER tail may resume IPC. */
    init_thread.interrupt_frame = &scheduler_init_frame;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR kernel-frame IPC wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    scheduler_init_frame.user_ss = 0x08;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR malformed user-frame wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame.user_ss = 0x23;
    scheduler_init_frame.rflags = 0x3202;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR privileged user RFLAGS wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame.rflags = 0x202;

    /*
     * Model a sender winning after waiter registration but before the
     * scheduler has saved this syscall's frame. The stale frame is invalidated,
     * so the first wake must leave the waiter queued for the scheduler retry.
     */
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    const uint8_t wait_message[] = { 'W', 'A', 'K', 'E' };
    if (ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        init_thread.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        ipc_wait_test.waiter_count != 1 ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR early IPC wake was not deferred safely\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    struct pros_interrupt_frame *early_wake_switch =
        thread_schedule_interrupt(&scheduler_init_frame, PROS_INTERRUPT_FRAME_USER);
    if (!early_wake_switch ||
        thread_current() != &worker_thread ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.interrupt_frame != &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.interrupt_frame == &scheduler_init_frame ||
        scheduler_init_frame.rax != PROSENJIT_SYSCALL_INTERNAL_BLOCK ||
        scheduler_init_frame.rip != 0x1002 ||
        init_thread.interrupt_frame->rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.interrupt_frame->rip != 0x1000 ||
        init_thread.interrupt_frame->user_rsp != PROSENJIT_USER_STACK_TOP ||
        init_thread.interrupt_frame->user_ss != 0x23 ||
        ipc_wait_test.waiter_count != 0 ||
        init_thread.blocked_object != &ipc_wait_test.object ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 2u ||
        ipc_channel_count(&ipc_wait_test) != 1 ||
        thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup scheduler retry regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC wait-queue block/wakeup test passed\n");
    serial_write("ProsenjitOS: IPC early-wakeup stale-frame retry regression passed\n");

    /*
     * Regression: if a message is already queued when a receiver tries to
     * register as a waiter, the wait operation must report EALREADY without
     * blocking the thread or adding a stale waiter. syscall_dispatch() must
     * retry receive for this result rather than return a spurious error.
     */
    if (thread_current() != &init_thread ||
        ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EALREADY ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        ipc_wait_test.waiter_count != 0 ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR IPC queued-message waiter race regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC queued-message waiter race regression passed\n");

    /*
     * Cancellation removes only the channel registration. The scheduler still
     * owns the blocked thread transition, so an explicit wake must remain
     * possible and must clear the wait metadata exactly once.
     */
    uint8_t drained_message[sizeof(wait_message)];
    uint32_t drained_length = 0;
    if (ipc_channel_receive(&ipc_wait_test, drained_message,
                            sizeof(drained_message), &drained_length) != PROSENJIT_IPC_OK ||
        drained_length != sizeof(wait_message) ||
        init_thread.blocked_object != 0 ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        ipc_channel_count(&ipc_wait_test) != 0) {
        serial_write("ProsenjitOS: ERROR IPC cancellation test message drain failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.user_interrupt_frame_storage.rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    init_thread.user_interrupt_frame_storage.rip = 0x2002;
    init_thread.user_interrupt_frame_storage.cs = 0x1B;
    init_thread.user_interrupt_frame_storage.rflags = 0x202;
    init_thread.user_interrupt_frame_storage.user_rsp = PROSENJIT_USER_STACK_TOP;
    init_thread.user_interrupt_frame_storage.user_ss = 0x23;
    init_thread.interrupt_frame = &init_thread.user_interrupt_frame_storage;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    init_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        ipc_wait_test.waiter_count != 1 ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 2u ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        ipc_wait_test.waiter_count != 0 ||
        init_thread.blocked_object != 0 ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 1u ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EEMPTY) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation registration regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_wake(&init_thread) != 0 ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.user_interrupt_frame_storage.rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.user_interrupt_frame_storage.rip != 0x2000 ||
        thread_schedule() != 0 ||
        thread_current() != &worker_thread ||
        thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation wake recovery regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC waiter cancellation and wake recovery regression passed\n");

    /* Regression guard for interrupt-driven scheduler frame save/restore. */
    scheduler_init_frame.rax = 0x1111111111111111ULL;
    scheduler_init_frame.rip = 0xAAAAAAAAAAAAAAAAULL;
    scheduler_init_frame.cs = 0x08;
    scheduler_init_frame.rflags = 0x202;
    struct pros_interrupt_frame *first_switch =
        thread_schedule_interrupt(&scheduler_init_frame, PROS_INTERRUPT_FRAME_KERNEL);
    if (thread_current() != &worker_thread ||
        first_switch != worker_thread.interrupt_frame ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        first_switch->rip != (uint64_t)(uintptr_t)thread_start_trampoline ||
        worker_thread.interrupt_frame == &scheduler_init_frame ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
            worker_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR interrupt-frame first-switch regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    scheduler_worker_frame.rax = 0x2222222222222222ULL;
    scheduler_worker_frame.rip = 0xBBBBBBBBBBBBBBBBULL;
    scheduler_worker_frame.cs = 0x08;
    scheduler_worker_frame.rflags = 0x202;
    struct pros_interrupt_frame *second_switch =
        thread_schedule_interrupt(&scheduler_worker_frame, PROS_INTERRUPT_FRAME_KERNEL);
    if (thread_current() != &init_thread ||
        second_switch != &scheduler_init_frame ||
        init_thread.interrupt_frame != &scheduler_init_frame ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        scheduler_init_frame.rax != 0x1111111111111111ULL ||
        scheduler_init_frame.rip != 0xAAAAAAAAAAAAAAAAULL ||
        worker_thread.interrupt_frame != &scheduler_worker_frame ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR interrupt-frame save/restore regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: interrupt-frame scheduler save/restore test passed\n");
    serial_write("ProsenjitOS: TSS RSP0 follows interrupt-frame scheduler switches passed\n");

    /*
     * CPL3 IRET frames include user RSP/SS and must be copied out of the
     * transient entry stack into thread-owned storage before that stack is
     * reused. Exercise the complete 20-qword frame and the return selection.
     */
    struct pros_interrupt_frame scheduler_user_frame = {0};
    scheduler_user_frame.rax = 0x3333333333333333ULL;
    scheduler_user_frame.rip = 0x0000000000401234ULL;
    scheduler_user_frame.cs = 0x1B;
    scheduler_user_frame.rflags = 0x202;
    scheduler_user_frame.user_rsp = PROSENJIT_USER_STACK_TOP;
    scheduler_user_frame.user_ss = 0x23;
    struct pros_interrupt_frame *third_switch =
        thread_schedule_interrupt(&scheduler_user_frame,
                                  PROS_INTERRUPT_FRAME_USER);
    if (thread_current() != &worker_thread ||
        third_switch != worker_thread.interrupt_frame ||
        init_thread.interrupt_frame == &scheduler_user_frame ||
        init_thread.interrupt_frame != &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.interrupt_frame->rax != 0x3333333333333333ULL ||
        init_thread.interrupt_frame->rip != 0x0000000000401234ULL ||
        init_thread.interrupt_frame->user_rsp != PROSENJIT_USER_STACK_TOP ||
        init_thread.interrupt_frame->user_ss != 0x23) {
        serial_write("ProsenjitOS: ERROR CPL3 interrupt-frame copy regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_interrupt_frame *fourth_switch =
        thread_schedule_interrupt(&scheduler_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (thread_current() != &init_thread ||
        fourth_switch != init_thread.interrupt_frame ||
        fourth_switch != &init_thread.user_interrupt_frame_storage ||
        fourth_switch->cs != 0x1B ||
        fourth_switch->rip != 0x0000000000401234ULL ||
        fourth_switch->user_rsp != PROSENJIT_USER_STACK_TOP ||
        fourth_switch->user_ss != 0x23) {
        serial_write("ProsenjitOS: ERROR CPL3 interrupt-frame restore regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: stable CPL3 interrupt-frame save/restore tests passed\n");

    /* A failed CR3/address-space switch must not leave the still-executing
     * thread marked READY and linked in the run queue. Keep each call
     * separately bracketed so a boot hang identifies the exact operation. */
    {
        struct pros_process switch_failure_process;
        struct pros_thread switch_failure_thread;
        uint64_t *switch_failure_root = 0;
        int stage_rc;

        serial_write("ProsenjitOS: scheduler rollback diag 1 process_create begin\n");
        stage_rc = process_create(&init_process, &switch_failure_process, 11,
                                  PROS_SECURITY_LIMITED);
        serial_write("ProsenjitOS: scheduler rollback diag 1 process_create rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 2 thread_init begin\n");
        stage_rc = thread_init(&switch_failure_thread, &switch_failure_process, 11,
                               (uint64_t)(uintptr_t)scheduler_test_worker_entry);
        serial_write("ProsenjitOS: scheduler rollback diag 2 thread_init rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 3 thread_set_state begin\n");
        stage_rc = thread_set_state(&switch_failure_thread, PROS_THREAD_READY);
        serial_write("ProsenjitOS: scheduler rollback diag 3 thread_set_state rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 4 thread_enqueue begin\n");
        stage_rc = thread_enqueue(&switch_failure_thread);
        serial_write("ProsenjitOS: scheduler rollback diag 4 thread_enqueue rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 5 first thread_schedule begin\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 5 first thread_schedule rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0 || thread_current() != &worker_thread ||
            thread_state(&worker_thread) != PROS_THREAD_RUNNING) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        switch_failure_root = switch_failure_process.address_space.root;
        switch_failure_process.address_space.root = 0;
        serial_write("ProsenjitOS: scheduler rollback diag 6 failed-root second schedule begin\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 6 second thread_schedule rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc == 0 || thread_current() != &worker_thread ||
            thread_state(&worker_thread) != PROS_THREAD_RUNNING ||
            process_current() != scheduler_test_owner ||
            thread_state(&switch_failure_thread) != PROS_THREAD_READY ||
            cpu_get_kernel_stack() !=
                (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
                worker_thread.kernel_stack_size) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure rollback regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        switch_failure_process.address_space.root = switch_failure_root;
        serial_write("ProsenjitOS: scheduler rollback diag 7 process_exit begin\n");
        stage_rc = process_exit(&switch_failure_process, 22);
        serial_write("ProsenjitOS: scheduler rollback diag 7 process_exit rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure cleanup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 8 process_wait begin\n");
        stage_rc = process_wait(&init_process, switch_failure_process.pid, &waited_exit);
        serial_write("ProsenjitOS: scheduler rollback diag 8 process_wait rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0 || waited_exit != 22) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure cleanup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        serial_write("ProsenjitOS: scheduler rollback diag 9 final thread_schedule begin\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 9 final thread_schedule rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc != 0 || thread_current() != &init_thread ||
            thread_state(&init_thread) != PROS_THREAD_RUNNING ||
            cpu_get_kernel_stack() !=
                (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
                init_thread.kernel_stack_size) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure cleanup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: scheduler address-space failure rollback test passed\n");
    serial_write("ProsenjitOS: TSS RSP0 rollback after failed CR3 switch passed\n");
    serial_write("ProsenjitOS: initial limited process and capability context online\n");
    {
        int security_init_status = security_manager_init();
        if (security_init_status != 0) {
            serial_write("ProsenjitOS: ERROR security manager initialization failed, stage = ");
            serial_hex64((uint64_t)(int64_t)security_init_status);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        /*
         * Runtime security verification: the manager self-tests above validate
         * individual policy components; this boundary verifies that the live
         * boot process is still admissible and that kernel hardening remains
         * active after initialization.
         */
        if (!pros_security_hardening_ready() ||
            pros_security_hardening_check_process(&init_process) != 0 ||
            pros_security_hardening_violations() != 0) {
            serial_write("ProsenjitOS: ERROR live security runtime verification failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        {
            uint64_t text_flags = 0, rodata_flags = 0;
            uint64_t text_start = (uint64_t)(uintptr_t)__kernel_text_start;
            uint64_t rodata_start = (uint64_t)(uintptr_t)__kernel_rodata_start;
            if (paging_query_page(text_start, &text_flags) != 0 ||
                paging_query_page(rodata_start, &rodata_flags) != 0 ||
                (text_flags & PROSENJIT_PAGE_PRESENT) == 0 ||
                (text_flags & PROSENJIT_PAGE_WRITABLE) != 0 ||
                (text_flags & PROSENJIT_PAGE_USER) != 0 ||
                (text_flags & PROSENJIT_PAGE_NX) != 0 ||
                (rodata_flags & PROSENJIT_PAGE_PRESENT) == 0 ||
                (rodata_flags & PROSENJIT_PAGE_WRITABLE) != 0 ||
                (rodata_flags & PROSENJIT_PAGE_USER) != 0 ||
                (rodata_flags & PROSENJIT_PAGE_NX) == 0) {
                serial_write("ProsenjitOS: ERROR live kernel page-protection verification failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: security runtime verification passed (process policy + kernel W^X/NX)\n");
    }
    /* Storage-stack regression suite: partition discovery and filesystem
     * geometry/mount contracts must remain boot-testable before drivers depend
     * on them. */
    {
        int partition_test_rc = partition_selftest();
        if (partition_test_rc != PROS_PARTITION_OK) {
            serial_write("ProsenjitOS: ERROR partition discovery self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)partition_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: partition discovery self-test passed\n");
    if (pros_vfs_provider_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR VFS provider registry self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS provider registry boundary self-test passed\n");
    {
        int fatfs_test_rc = pros_fatfs_provider_selftest();
        if (fatfs_test_rc != PROS_VFS_OK) {
            serial_write("ProsenjitOS: ERROR FAT32/exFAT provider mount/I/O self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)fatfs_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: FAT32/exFAT provider mount/I/O/remount self-test passed\n");
    if (object_handle_table_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR kernel object/handle-table self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel object/handle-table self-test passed\n");
    {
        int process_test_rc = process_selftest();
        if (process_test_rc != 0) {
            serial_write("ProsenjitOS: ERROR process lifecycle self-test rc=");
            serial_hex64((uint64_t)(int64_t)process_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: process lifecycle self-test passed\n");
    /*
     * process_selftest() resets the process registry for isolated fixtures.
     * Restore the boot process immediately: native RootFS attachment and
     * subsequent kernel services require registry membership before CPL3.
     */
    {
        struct pros_process *registered = process_lookup(init_process.pid);
        if (registered != &init_process &&
            (registered || process_register(&init_process) != 0 ||
             process_lookup(init_process.pid) != &init_process)) {
            serial_write("ProsenjitOS: ERROR could not restore init process registry after lifecycle self-test\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (vfs_security_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR VFS permission/security self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS permission/security self-tests passed\n");
    if (vfs_file_64bit_selftest() != PROS_VFS_OK) {
        serial_write("ProsenjitOS: ERROR VFS 64-bit file I/O self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS 64-bit file I/O self-test passed\n");
    if (pros_storage_selftest() != PROS_STORAGE_OK) {
        serial_write("ProsenjitOS: ERROR storage volume discovery self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: storage volume discovery self-test passed\n");
    {
        int prosenjitfs_rc = prosenjitfs_selftest();
        if (prosenjitfs_rc != PROSENJITFS_OK) {
            uint32_t mkdir_stage = 0u, tx_stage = 0u, tx_count = 0u;
            uint32_t selftest_stage = 0u;
            uint32_t tx_count_before_clear = 0u, tx_count_after_clear = 0u;
            int mkdir_rc = PROSENJITFS_OK;
            int selftest_diag_rc = PROSENJITFS_OK;
            int tx_clear_rc = PROSENJITFS_OK;
            (void)prosenjitfs_mkdir_diag_get(&mkdir_stage, &mkdir_rc,
                                             &tx_stage, &tx_count);
            (void)prosenjitfs_tx_diag_get(&tx_stage, &tx_count,
                                          &tx_count_before_clear,
                                          &tx_count_after_clear,
                                          &tx_clear_rc);
            prosenjitfs_selftest_diag_get(&selftest_stage, &selftest_diag_rc);
            serial_write("ProsenjitOS: ERROR ProsenjitFS self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)prosenjitfs_rc);
            serial_write(" selftest_stage=");
            serial_hex64(selftest_stage);
            serial_write(" selftest_rc=");
            serial_hex64((uint64_t)(int64_t)selftest_diag_rc);
            serial_write(" mkdir_stage=");
            serial_hex64(mkdir_stage);
            serial_write(" mkdir_rc=");
            serial_hex64((uint64_t)(int64_t)mkdir_rc);
            serial_write(" tx_stage=");
            serial_hex64(tx_stage);
            serial_write(" tx_count=");
            serial_hex64(tx_count);
            serial_write(" tx_clear_rc=");
            serial_hex64((uint64_t)(int64_t)tx_clear_rc);
            serial_write(" tx_count_before_clear=");
            serial_hex64(tx_count_before_clear);
            serial_write(" tx_count_after_clear=");
            serial_hex64(tx_count_after_clear);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: ProsenjitFS format/mount/allocation/journal/recovery self-test passed\n");
    if (pci_scan(pci_inventory, PROS_PCI_MAX_DEVICES, &pci_count) != PROS_PCI_OK) {
        serial_write("ProsenjitOS: ERROR early PCI enumeration failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: early PCI inventory ready; devices = ");
    serial_hex64(pci_count);
    serial_write("\n");
    if (native_storage_boot) {
        uint16_t native_io_base = 0u;
        uint8_t native_drive = 0u;
        int native_rc;
#ifdef PROSENJIT_TEST_BOOT
        /* Destructive/read-write persistence diagnostics are QEMU-test only. */
        struct pros_partition native_partition;
        struct pros_partition_device native_partition_view;
        struct pros_prosenjitfs native_fs;
        struct pros_vfs_file native_file;
        uint32_t done = 0u;
        uint64_t translated_lba = 0u;
        uint32_t trace_count = 0u;
        uint8_t sector[512];
        static const uint8_t native_payload[] = {
            'N', 'A', 'T', 'I', 'V', 'E', '-', 'P', 'F', 'S', 0xA5u
        };
        uint8_t native_readback[sizeof(native_payload)];
#endif

        native_rc = pros_ata_pio_selftest();
        if (native_rc != PROS_ATA_OK)
            native_storage_fail("ATA PIO protocol self-test", native_rc);
        serial_write("ProsenjitOS: ATA PIO protocol and fault-injection self-tests passed\n");

        if (!boot_edd3_locator)
            native_storage_fail("EDD3 PCI/ATA boot-device identity unavailable",
                                PROS_ATA_ENOTSUP);
        native_rc = pros_ata_pio_resolve_edd3_legacy(
            boot_edd3_locator, pci_inventory, pci_count,
            ata_edd3_pci_read_config32, 0,
            &native_io_base, &native_drive);
        if (native_rc != PROS_ATA_OK)
            native_storage_fail("EDD3 PCI IDE controller match", native_rc);
        native_rc = pros_ata_pio_probe_legacy(&native_root_ata, native_io_base,
                                              native_drive);
        if (native_rc != PROS_ATA_OK)
            native_storage_fail("EDD3-matched ATA PIO device probe", native_rc);
        serial_write("ProsenjitOS: ATA PIO device probe passed\n");
#ifdef PROSENJIT_TEST_BOOT
        /*
         * Use the same MBR/GPT-aware native-filesystem selector as the
         * production root publisher. It probes every bounded partition,
         * rejects corrupt native signatures and refuses ambiguous roots.
         * Do not bind bootability to an MBR type byte or fixture geometry.
         */
        native_rc = pros_storage_select_native_root(&native_root_ata.block,
                                                    &native_partition);
        if (native_rc != PROS_STORAGE_OK)
            native_storage_fail("unique native ProsenjitFS partition discovery",
                                native_rc);
        native_rc = partition_device_init(&native_partition_view,
                                          &native_root_ata.block,
                                          &native_partition);
        if (native_rc != PROS_PARTITION_OK)
            native_storage_fail("ProsenjitFS partition bounds/setup", native_rc);
        if (prosenjitfs_probe(&native_partition_view.device) != PROSENJITFS_OK)
            native_storage_fail("ProsenjitFS root candidate superblock probe", -3);

        if (block_device_read(&native_partition_view.device, 0u, 1u,
                              sector) != PROS_BLOCK_OK ||
            partition_trace_find(&native_partition_view, 0u, 0u,
                                 &translated_lba, &trace_count) !=
                PROS_PARTITION_OK ||
            translated_lba != native_partition.first_lba ||
            block_device_read(&native_partition_view.device,
                              native_partition_view.device.sector_count,
                              1u, sector) != PROS_BLOCK_EINVAL) {
            native_storage_fail("partition LBA translation/bounds", -2);
        }
        serial_write("ProsenjitOS: native filesystem LBA boundary diagnostic passed\n");

        if (prosenjitfs_probe(&native_partition_view.device) != PROSENJITFS_OK)
            native_storage_fail("native ProsenjitFS superblock probe", -3);
        native_rc = prosenjitfs_mount(&native_fs,
                                      &native_partition_view.device, 0u);
        if (native_rc != PROSENJITFS_OK)
            native_storage_fail("native ProsenjitFS writable mount", native_rc);
        if (vfs_kernel_file_open(&native_fs.mount, "/native-persist.bin",
                          PROS_VFS_O_WRITE | PROS_VFS_O_CREATE,
                          &native_file) != PROS_VFS_OK) {
            (void)prosenjitfs_unmount(&native_fs);
            native_storage_fail("native persistence file create", -4);
        }
        native_rc = vfs_file_write(&native_file, native_payload,
                                   sizeof(native_payload), &done);
        if (native_rc != PROS_VFS_OK || done != sizeof(native_payload)) {
            uint32_t write_stage = 0u, write_line = 0u;
            uint32_t tx_stage = 0u, tx_count = 0u;
            uint32_t tx_before = 0u, tx_after = 0u;
            int write_diag_rc = 0, tx_clear_rc = 0;
            (void)prosenjitfs_file_write_diag_get(
                &write_stage, &write_diag_rc, &write_line);
            (void)prosenjitfs_tx_diag_get(
                &tx_stage, &tx_count, &tx_before, &tx_after, &tx_clear_rc);
            serial_write("ProsenjitOS: native ProsenjitFS write diagnostic; stage = ");
            serial_hex64(write_stage);
            serial_write("; raw rc = ");
            serial_hex64((uint64_t)(int64_t)write_diag_rc);
            serial_write("; source line = ");
            serial_hex64(write_line);
            serial_write("; tx stage = ");
            serial_hex64(tx_stage);
            serial_write("; tx count = ");
            serial_hex64(tx_count);
            serial_write("; tx clear rc = ");
            serial_hex64((uint64_t)(int64_t)tx_clear_rc);
            serial_write("\n");
            (void)vfs_file_close(&native_file);
            (void)prosenjitfs_unmount(&native_fs);
            native_storage_fail("native persistence file write", native_rc);
        }
        if (vfs_file_close(&native_file) != PROS_VFS_OK ||
            prosenjitfs_unmount(&native_fs) != PROSENJITFS_OK) {
            native_storage_fail("native filesystem flush/unmount", -5);
        }

        native_rc = prosenjitfs_mount(&native_fs,
                                      &native_partition_view.device, 1u);
        if (native_rc != PROSENJITFS_OK)
            native_storage_fail("native ProsenjitFS read-only remount", native_rc);
        if (vfs_kernel_file_open(&native_fs.mount, "/native-persist.bin",
                          PROS_VFS_O_READ, &native_file) != PROS_VFS_OK) {
            (void)prosenjitfs_unmount(&native_fs);
            native_storage_fail("native persistence file reopen", -6);
        }
        done = 0u;
        native_rc = vfs_file_read(&native_file, native_readback,
                                  sizeof(native_readback), &done);
        if (native_rc != PROS_VFS_OK || done != sizeof(native_payload)) {
            (void)vfs_file_close(&native_file);
            (void)prosenjitfs_unmount(&native_fs);
            native_storage_fail("native persistence file read", native_rc);
        }
        for (uint32_t i = 0u; i < sizeof(native_payload); ++i) {
            if (native_readback[i] != native_payload[i]) {
                (void)vfs_file_close(&native_file);
                (void)prosenjitfs_unmount(&native_fs);
                native_storage_fail("native persistence data mismatch", -7);
            }
        }
        if (vfs_file_close(&native_file) != PROS_VFS_OK ||
            prosenjitfs_unmount(&native_fs) != PROSENJITFS_OK) {
            native_storage_fail("native filesystem final unmount", -8);
        }
        serial_write("ProsenjitOS: ATA PIO -> partition table -> ProsenjitFS persistent mount test passed\n");
#endif /* PROSENJIT_TEST_BOOT */

        /*
         * Keep the exact firmware-identified disk alive for the production
         * root mount. The earlier diagnostic mount is deliberately unmounted;
         * this mount publishes the persistent ProsenjitFS root only after the
         * real-disk write/read/flush test has completed successfully.
         */
        if (block_device_register(&native_root_ata.block) != PROS_BLOCK_OK)
            native_storage_fail("native root block-device registration", -9);
        native_rc = pros_storage_mount_native_root(&native_root_ata.block);
        if (native_rc != PROS_STORAGE_OK)
            native_storage_fail("production ProsenjitFS root mount", native_rc);
        {
            int attach_rc;
            serial_write("ProsenjitOS: init VFS fields before root attach; process=");
            serial_hex64((uint64_t)(uintptr_t)&init_process);
            serial_write(" root_mount=");
            serial_hex64((uint64_t)(uintptr_t)init_process.root_mount);
            serial_write(" root_vnode=");
            serial_hex64((uint64_t)(uintptr_t)init_process.root_vnode);
            serial_write(" cwd_vnode=");
            serial_hex64((uint64_t)(uintptr_t)init_process.cwd_vnode);
            serial_write(" state=");
            serial_hex64((uint64_t)process_state(&init_process));
            serial_write("\n");
            attach_rc = process_attach_published_root(&init_process);
            if (attach_rc != 0) {
                serial_write("ProsenjitOS: process root attach exact rc=");
                serial_hex64((uint64_t)(int64_t)attach_rc);
                serial_write("\n");
                native_storage_fail("initial process root/cwd attachment", attach_rc);
            }
        }

        {
            struct pros_vfs_mount *process_mount = 0;
            struct pros_vfs_vnode *process_root = 0;
            struct pros_vfs_vnode *process_cwd = 0;
            struct pros_vfs_vnode *resolved = 0;
            int lookup_rc = process_vfs_context_acquire(
                &init_process, &process_mount, &process_root, &process_cwd);
            if (lookup_rc != 0 || !process_mount || !process_root ||
                !process_cwd) {
                if (process_cwd) (void)vfs_vnode_put(process_cwd);
                if (process_root) (void)vfs_vnode_put(process_root);
                native_storage_fail("initial process VFS context acquisition", -11);
            }
            /*
             * process_selftest() also clears the CPU-current process slot.
             * Process-scoped VFS authorization deliberately does not infer a
             * kernel identity, so publish init_process as current only for
             * this process-context lookup/chdir validation.
             */
            process_set_current(&init_process);
            if (process_current() != &init_process) {
                (void)vfs_vnode_put(process_cwd);
                (void)vfs_vnode_put(process_root);
                native_storage_fail("initial process current-context publication", -15);
            }
            lookup_rc = vfs_process_path_lookup(
                process_mount, process_root, process_cwd, "/", &resolved);
            if (lookup_rc != PROS_VFS_OK || resolved != process_root) {
                if (resolved) (void)vfs_vnode_put(resolved);
                (void)vfs_vnode_put(process_cwd);
                (void)vfs_vnode_put(process_root);
                native_storage_fail("process-root absolute path resolution", lookup_rc);
            }
            if (vfs_vnode_put(resolved) != PROS_VFS_OK) {
                (void)vfs_vnode_put(process_cwd);
                (void)vfs_vnode_put(process_root);
                native_storage_fail("process-root lookup reference release", -12);
            }
            resolved = 0;
            lookup_rc = vfs_process_path_lookup(
                process_mount, process_root, process_cwd, "../../", &resolved);
            if (lookup_rc != PROS_VFS_OK || resolved != process_root) {
                if (resolved) (void)vfs_vnode_put(resolved);
                (void)vfs_vnode_put(process_cwd);
                (void)vfs_vnode_put(process_root);
                native_storage_fail("process-root parent traversal clamp", lookup_rc);
            }
            if (vfs_vnode_put(resolved) != PROS_VFS_OK ||
                vfs_vnode_put(process_cwd) != PROS_VFS_OK ||
                vfs_vnode_put(process_root) != PROS_VFS_OK)
                native_storage_fail("process VFS context reference release", -13);
        }
        if (process_chdir(&init_process, "/") != 0)
            native_storage_fail("initial process root-bounded chdir", -14);
        process_set_current(0);
        if (process_current() != 0)
            native_storage_fail("initial process current-context release", -16);
        serial_write("ProsenjitOS: production ProsenjitFS root mounted; init root/cwd attached, bounded lookup and chdir passed\n");
    }

    /*
     * Validate package metadata, signed-admission boundaries, dependency and
     * version policy, offline bundle selection, and rollback before publishing
     * any live driver/device registry entries. These synthetic registries are
     * cleared again so no self-test package survives into runtime.
     */
    {
        int compat_test_rc = pros_driver_compat_selftest();
        if (compat_test_rc != PROS_DRIVER_OK) {
            serial_write("ProsenjitOS: ERROR driver compatibility package self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)compat_test_rc);
            serial_write("; stage=");
            serial_hex64(pros_driver_compat_selftest_last_stage());
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: driver compatibility package self-test passed\n");
    {
        int bundle_test_rc = pros_driver_bundle_selftest();
        if (bundle_test_rc != PROS_DRIVER_OK) {
            serial_write("ProsenjitOS: ERROR offline driver bundle self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)bundle_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: offline driver bundle admission/dependency/rollback self-test passed\n");
    if (pros_driver_bundle_init() != PROS_DRIVER_OK ||
        pros_driver_compat_init() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR synthetic driver package registry cleanup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: synthetic driver package registry cleanup passed\n");

    /* Driver-model foundation: discovery, matching, controlled binding and
     * lifecycle are verified independently before real bus drivers consume it. */
    if (pros_driver_manager_init() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR driver manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_driver_selftest() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR driver model self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_driver_hwid_selftest() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR hardware-ID capability catalogue self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: hardware-ID capability catalogue self-test passed\n");
    if (service_manager_selftest() != PROS_SERVICE_OK) {
        serial_write("ProsenjitOS: ERROR service manager self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: service manager dependency/lifecycle self-test passed\n");

    serial_write("ProsenjitOS: driver model registry/lifecycle self-test passed\n");
    (void)pros_log_emit(PROS_HEALTH_INFO, PROS_HEALTH_DRIVER,
                        0x44525648u, PROS_HEALTH_RECOVERY_DRIVER_READY, timer_ticks());
    (void)pros_health_watchdog_kick(1u);
    (void)pros_health_watchdog_poll();

    /* Device permission broker: grants are issued only after a device is bound. */
    if (pros_device_broker_selftest() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR device permission broker self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: device permission broker self-test passed\n");

    if (pros_display_selftest() != PROS_DRIVER_OK) {
        serial_write("ProsenjitOS: ERROR display-device binding self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: display-device binding self-test passed\n");

    {
        int keyboard_rc = pros_ps2_keyboard_driver_register();
        if (keyboard_rc == PROS_DRIVER_OK) {
            serial_write("ProsenjitOS: PS/2 keyboard input IRQ1 online; native INPUT driver bound\n");
        } else {
            serial_write("ProsenjitOS: PS/2 keyboard unavailable rc=");
            serial_hex64((uint64_t)(int64_t)keyboard_rc);
            serial_write("\n");
        }
    }

    if (boot_acpi_snapshot_valid &&
        boot_acpi_snapshot_header.framebuffer_format !=
            PROSENJIT_BOOT_FRAMEBUFFER_NONE) {
        int framebuffer_rc =
            pros_framebuffer_driver_init(&boot_acpi_snapshot_header);
        if (framebuffer_rc == PROS_DRIVER_OK) {
            serial_write("ProsenjitOS: boot framebuffer MMIO driver bound\n");
        } else {
            serial_write("ProsenjitOS: boot framebuffer unavailable rc=");
            serial_hex64((uint64_t)(int64_t)framebuffer_rc);
            serial_write("\n");
        }
    } else {
        serial_write("ProsenjitOS: no boot framebuffer supplied; text console remains active\n");
    }

    {
        int network_selftest_rc = pros_net_selftest();
        if (network_selftest_rc != PROS_NET_OK) {
            serial_write("ProsenjitOS: ERROR network protocol/socket self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)network_selftest_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: network protocol/socket self-test passed\n");

    if (pros_netdev_selftest() != PROS_NETDEV_OK) {
        serial_write("ProsenjitOS: ERROR network device lifecycle self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: network device lifecycle self-test passed\n");
    if (pros_arp_selftest() != PROS_NETPROTO_OK) {
        serial_write("ProsenjitOS: ERROR Ethernet/ARP protocol self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: Ethernet/ARP protocol self-test passed\n");
    if (pros_ipv4_selftest() != PROS_NETPROTO_OK) {
        serial_write("ProsenjitOS: ERROR IPv4 header/checksum self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPv4 header/checksum self-test passed\n");

    /*
     * PCI enumeration foundation: probe the standard PCI configuration
     * mechanism before entering CPL3. The scanner is deliberately read-only;
     * later driver work can build on this inventory without claiming device
     * ownership yet.
     */
    {
        int dma_selftest_rc = pros_dma_selftest();
        if (dma_selftest_rc != PROS_DMA_OK) {
            serial_write("ProsenjitOS: ERROR generic DMA self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)dma_selftest_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: generic DMA ownership/mask/sync self-test passed\n");

    if (pros_usb_dma_selftest() != PROS_USB_DMA_OK) {
        serial_write("ProsenjitOS: ERROR USB DMA buffer self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: USB DMA buffer self-test passed\n");

    {
        int usb_msc_selftest_rc = pros_usb_msc_selftest();
        if (usb_msc_selftest_rc != PROS_USB_MSC_OK) {
            serial_write("ProsenjitOS: ERROR USB Mass Storage BOT/SCSI self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)usb_msc_selftest_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: USB Mass Storage BOT/SCSI protocol self-test passed\n");

    if (pci_selftest() != PROS_PCI_OK) {
        serial_write("ProsenjitOS: ERROR PCI configuration self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pros_xhci_selftest() != PROS_USB_XHCI_OK) {
        serial_write("ProsenjitOS: ERROR xHCI capability self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: xHCI capability/register bounds self-test passed\n");
    if (pros_xhci_controller_owner_selftest() != PROS_USB_XHCI_OK) {
        serial_write("ProsenjitOS: ERROR xHCI controller owner/detach gate self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: xHCI controller owner/detach gate self-test passed\n");
    {
        int xhci_resource_rc = pros_xhci_dma_resources_selftest();
        if (xhci_resource_rc != PROS_USB_XHCI_OK) {
            serial_write("ProsenjitOS: ERROR xHCI persistent DMA resource self-test rc=");
            serial_hex64((uint64_t)(int64_t)xhci_resource_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: xHCI persistent DMA resource self-test passed\n");
    if (pros_xhci_program_dma_resources_selftest() != PROS_USB_XHCI_OK) {
        serial_write("ProsenjitOS: ERROR xHCI disabled DMA programming self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: xHCI disabled DMA programming self-test passed\n");
    {
        int ring_rc = pros_xhci_ring_selftest();
        if (ring_rc != PROS_XHCI_RING_OK) {
            serial_write("ProsenjitOS: ERROR xHCI TRB ring self-test rc = ");
            serial_hex64((uint64_t)(int64_t)ring_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: xHCI command/event ring self-test passed\n");
    {
        int usb_desc_rc = pros_usb_desc_selftest();
        if (usb_desc_rc != PROS_USB_DESC_OK) {
            serial_write("ProsenjitOS: ERROR USB descriptor self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)usb_desc_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: USB descriptor self-test passed\n");
    if (pros_usb_hid_selftest() != PROS_USB_HID_OK) {
        serial_write("ProsenjitOS: ERROR USB HID boot-report self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: USB HID boot keyboard/mouse decoder self-test passed\n");
    {
        serial_write("ProsenjitOS: PCI enumeration passed; devices = ");
        serial_hex64(pci_count);
        serial_write("\n");
        if (pci_count != 0u) {
            serial_write("ProsenjitOS: first PCI device BDF = ");
            serial_hex64(((uint64_t)pci_inventory[0].bus << 16) |
                         ((uint64_t)pci_inventory[0].slot << 8) |
                         pci_inventory[0].function);
            serial_write("\n");
        }

        /* Register the PCI inventory in the generic driver model.
         * Registration does not claim ownership; binding remains separate. */
        uint32_t registered_count = 0u;
        for (uint32_t i = 0u; i < pci_count; ++i) {
            uint32_t registered_id = 0u;
            int rc = pros_driver_register_pci_device(
                pci_inventory[i].bus, pci_inventory[i].slot,
                pci_inventory[i].function, pci_inventory[i].vendor_id,
                pci_inventory[i].device_id, pci_inventory[i].class_code,
                pci_inventory[i].subclass, pci_inventory[i].prog_if,
                &pci_inventory[i], "pci-device", &registered_id);
            if (rc == PROS_DRIVER_ENOSPC) {
                serial_write("ProsenjitOS: PCI driver-model registry full; remaining devices stay unregistered\n");
                break;
            }
            if (rc != PROS_DRIVER_OK || registered_id == 0u) {
                serial_write("ProsenjitOS: PCI device registration skipped; rc = ");
                serial_hex64((uint64_t)(int64_t)rc);
                serial_write("\n");
                continue;
            }
            ++registered_count;
        }
        serial_write("ProsenjitOS: PCI devices registered with driver model = ");
        serial_hex64(registered_count);
        serial_write("\n");

        /*
         * Exercise the real PCI -> xHCI BAR -> capability-register probe on
         * discovered xHCI controllers. This stage is deliberately read-only
         * with respect to controller ownership and DMA: pros_xhci_probe()
         * does not set PCI bus mastering, reset the controller, or start it.
         */
        uint32_t xhci_probe_count = 0u;
        uint32_t xhci_probe_failures = 0u;
        uint32_t xhci_reset_count = 0u;
        uint32_t xhci_lifecycle_failures = 0u;
        uint32_t xhci_dma_programmed = 0u;
        uint32_t xhci_dma_failures = 0u;
        for (uint32_t i = 0u; i < pci_count; ++i) {
            uint8_t controller_type = 0u;
            struct pros_xhci_controller controller = {0};
            int rc = pci_usb_controller_type(&pci_inventory[i],
                                             &controller_type);
            if (rc != PROS_PCI_OK || controller_type != PROS_PCI_USB_XHCI)
                continue;

            rc = pros_xhci_probe(&pci_inventory[i], &controller);
            if (rc != PROS_USB_XHCI_OK) {
                ++xhci_probe_failures;
                serial_write("ProsenjitOS: xHCI PCI controller probe failed; rc = ");
                serial_hex64((uint64_t)(int64_t)rc);
                serial_write("\n");
                continue;
            }

            ++xhci_probe_count;
            serial_write("ProsenjitOS: xHCI PCI controller probe passed; BDF = ");
            serial_hex64(((uint64_t)pci_inventory[i].bus << 16) |
                         ((uint64_t)pci_inventory[i].slot << 8) |
                         pci_inventory[i].function);
            serial_write("; version = ");
            serial_hex64(controller.capabilities.version);
            serial_write("; ports = ");
            serial_hex64(controller.capabilities.max_ports);
            serial_write("\n");

            /*
             * Advance through ownership -> SMI shutdown -> halt/reset, then
             * allocate and publish the complete DMA set while halted. The
             * persistent arrays above own both the BAR mapping and every DMA
             * allocation for the remainder of kernel lifetime.
             *
             * Bus mastering and USBCMD.RUN intentionally remain disabled:
             * this stage establishes a real controller-bound DMA lifetime,
             * but does not yet permit command execution or port enumeration.
             */
            rc = pros_xhci_claim_ownership(&controller, 1000000u);
            if (rc == PROS_USB_XHCI_OK)
                rc = pros_xhci_disable_legacy_smi(&controller);
            if (rc == PROS_USB_XHCI_OK)
                rc = pros_xhci_halt_reset(&controller, 1000000u);
            if (rc == PROS_USB_XHCI_OK) {
                ++xhci_reset_count;
                serial_write("ProsenjitOS: xHCI ownership/SMI/halt-reset passed; BDF = ");
                serial_hex64(((uint64_t)pci_inventory[i].bus << 16) |
                             ((uint64_t)pci_inventory[i].slot << 8) |
                             pci_inventory[i].function);
                serial_write("\n");
            } else {
                ++xhci_lifecycle_failures;
                serial_write("ProsenjitOS: xHCI ownership/SMI/halt-reset failed; rc = ");
                serial_hex64((uint64_t)(int64_t)rc);
                serial_write("\n");
                pros_xhci_detach(&controller);
                continue;
            }

            if (xhci_attached_count >= PROS_XHCI_MAX_ATTACHED) {
                ++xhci_dma_failures;
                serial_write("ProsenjitOS: xHCI persistent controller capacity reached\n");
                pros_xhci_detach(&controller);
                continue;
            }

            {
                uint32_t owner_index = xhci_attached_count;
                struct pros_xhci_dma_resources *resources =
                    &xhci_attached_dma[owner_index];
                rc = pros_xhci_dma_resources_alloc(&controller, resources);
                if (rc == PROS_USB_XHCI_OK)
                    rc = pros_xhci_program_dma_resources_disabled(
                        &controller, resources, 0u);
                if (rc == PROS_USB_XHCI_OK) {
                    rc = pros_xhci_noop_command(&controller, resources, 0u,
                                                1000000u, 10000000u);
                    if (rc == PROS_USB_XHCI_OK) {
                        serial_write("ProsenjitOS: xHCI polling No-op command completion passed\n");
                    uint8_t reset_connected_port = 0u;
                    uint8_t reset_port_id = 0u;
                    uint8_t reset_port_speed = 0u;
                    for (uint32_t port = 1u;
                         port <= controller.capabilities.max_ports; ++port) {
                        uint32_t port_status = 0u;
                        int port_rc = pros_xhci_port_reset(&controller,
                            (uint8_t)port, 1000000u, &port_status);
                        if (port_rc == PROS_USB_XHCI_OK) {
                            reset_connected_port = 1u;
                            reset_port_id = (uint8_t)port;
                            reset_port_speed = (uint8_t)((port_status >> 10) & 0x0Fu);
                            serial_write("ProsenjitOS: xHCI port reset passed; port = ");
                            serial_hex64(port);
                            serial_write("; PORTSC = ");
                            serial_hex64(port_status);
                            serial_write("\n");
                        } else if (port_rc != PROS_USB_XHCI_ENODEV &&
                                   port_rc != PROS_USB_XHCI_EUNSUPPORTED) {
                            serial_write("ProsenjitOS: xHCI port reset failed; port = ");
                            serial_hex64(port);
                            serial_write("; rc = ");
                            serial_hex64((uint64_t)(int64_t)port_rc);
                            serial_write("\n");
                        }
                    }
                    if (reset_connected_port) {
                        uint8_t slot_id = 0u;
                        int slot_rc = pros_xhci_enable_slot(&controller,
                            resources, 0u, 1000000u, &slot_id);
                        if (slot_rc == PROS_USB_XHCI_OK) {
                            serial_write("ProsenjitOS: xHCI Enable Slot command passed; slot = ");
                            serial_hex64(slot_id);
                            serial_write("\n");
                            int address_rc = pros_xhci_address_device(
                                &controller, resources, 0u, slot_id,
                                reset_port_id, reset_port_speed, 1000000u);
                            if (address_rc == PROS_USB_XHCI_OK) {
                                serial_write("ProsenjitOS: xHCI Address Device command passed; slot = ");
                                serial_hex64(slot_id);
                                serial_write("\n");
                                int descriptor_rc =
                                    pros_xhci_get_device_descriptor(
                                        &controller, resources, 0u, 1000000u);
                                if (descriptor_rc == PROS_USB_XHCI_OK) {
                                    serial_write("ProsenjitOS: xHCI full device descriptor passed; VID = ");
                                    serial_hex64(resources->device_slot.vendor_id);
                                    serial_write("; PID = ");
                                    serial_hex64(resources->device_slot.product_id);
                                    serial_write("; configurations = ");
                                    serial_hex64(resources->device_slot.num_configurations);
                                    serial_write("\n");
                                    int msc_config_rc =
                                        pros_xhci_configure_msc_interface(
                                            &controller, resources, 0u, 1000000u);
                                    if (msc_config_rc == PROS_USB_XHCI_OK) {
                                        serial_write("ProsenjitOS: xHCI MSC interface configured; interface = ");
                                        serial_hex64(resources->device_slot.msc_interface_number);
                                        serial_write("; bulk IN = ");
                                        serial_hex64(resources->device_slot.msc_endpoint_in);
                                        serial_write("; bulk OUT = ");
                                        serial_hex64(resources->device_slot.msc_endpoint_out);
                                        serial_write("\n");
                                        int bulk_config_rc =
                                            pros_xhci_configure_bulk_endpoints(
                                                &controller, resources, 0u, 1000000u);
                                        if (bulk_config_rc == PROS_USB_XHCI_OK) {
                                            serial_write("ProsenjitOS: xHCI bulk endpoint contexts configured; IN DCI = ");
                                            serial_hex64(resources->device_slot.bulk_in_dci);
                                            serial_write("; OUT DCI = ");
                                            serial_hex64(resources->device_slot.bulk_out_dci);
                                            serial_write("\n");
                                            int msc_init_rc = pros_xhci_init_mass_storage(
                                                &controller, resources, 0u, 1000000u);
                                            if (msc_init_rc == PROS_USB_XHCI_OK) {
                                                struct pros_block_device *usb_block =
                                                    pros_usb_msc_block_device(&resources->device_slot.msc);
                                                int registry_rc = block_device_register(usb_block);
                                                uint32_t registry_found = 0u;
                                                for (uint32_t registry_index = 0u;
                                                     registry_index < block_device_registry_count();
                                                     ++registry_index) {
                                                    if (block_device_registry_get(registry_index) == usb_block) {
                                                        registry_found = 1u; break;
                                                    }
                                                }
                                                if (registry_rc != PROS_BLOCK_OK || !registry_found) {
                                                    serial_write("ProsenjitOS: ERROR USB MSC block-device registration failed; rc = ");
                                                    serial_hex64((uint64_t)(int64_t)registry_rc);
                                                    serial_write("\n");
                                                } else {
                                                    serial_write("ProsenjitOS: USB MSC block-device registered in kernel registry; count = ");
                                                    serial_hex64(block_device_registry_count());
                                                    serial_write("\n");
                                                }
                                                serial_write("ProsenjitOS: xHCI USB MSC BOT/SCSI INQUIRY and READ CAPACITY passed; sectors = ");
                                                serial_hex64(resources->device_slot.msc.sector_count);
                                                serial_write("; sector size = ");
                                                serial_hex64(resources->device_slot.msc.sector_size);
                                                serial_write("\n");
                                                int persistence_rc =
                                                    xhci_usb_fatfs_persistence_test(
                                                        &resources->device_slot.msc);
                                                if (persistence_rc != PROS_STORAGE_OK) {
                                                    serial_write("ProsenjitOS: USB FAT32 persistence test failed; rc = ");
                                                    serial_hex64((uint64_t)(int64_t)persistence_rc);
                                                    serial_write("\n");
                                                }
                                            } else {
                                                serial_write("ProsenjitOS: xHCI USB MSC BOT/SCSI initialization failed; rc = ");
                                                serial_hex64((uint64_t)(int64_t)msc_init_rc);
                                                serial_write("\n");
                                            }
                                        } else {
                                            serial_write("ProsenjitOS: xHCI bulk endpoint configuration failed; rc = ");
                                            serial_hex64((uint64_t)(int64_t)bulk_config_rc);
                                            serial_write("\n");
                                        }
                                    } else {
                                        serial_write("ProsenjitOS: xHCI MSC interface configuration failed; rc = ");
                                        serial_hex64((uint64_t)(int64_t)msc_config_rc);
                                        serial_write("\n");
                                    }
                                } else {
                                    serial_write("ProsenjitOS: xHCI EP0 descriptor request failed; rc = ");
                                    serial_hex64((uint64_t)(int64_t)descriptor_rc);
                                    serial_write("\n");
                                }
                            } else {
                                serial_write("ProsenjitOS: xHCI Address Device command failed; rc = ");
                                serial_hex64((uint64_t)(int64_t)address_rc);
                                serial_write("\n");
                            }
                        } else {
                            serial_write("ProsenjitOS: xHCI Enable Slot command failed; rc = ");
                            serial_hex64((uint64_t)(int64_t)slot_rc);
                            serial_write("\n");
                        }
                    }
                    }
                    else {
                        serial_write("ProsenjitOS: xHCI polling No-op command failed; rc = ");
                        serial_hex64((uint64_t)(int64_t)rc);
                        serial_write("\n");
                        {
                            serial_write("ProsenjitOS: xHCI pre-recovery snapshot; USBCMD = ");
                            serial_hex64(resources->diagnostic_usbcmd);
                            serial_write("; USBSTS = ");
                            serial_hex64(resources->diagnostic_usbsts);
                            serial_write("; IMAN = ");
                            serial_hex64(resources->diagnostic_iman);
                            serial_write("; Doorbell = ");
                            serial_hex64(resources->diagnostic_doorbell);
                            serial_write("; CRCR = ");
                            serial_hex64(resources->diagnostic_crcr);
                            serial_write("; ERDP = ");
                            serial_hex64(resources->diagnostic_erdp);
                            serial_write("; command TRB control = ");
                            serial_hex64(resources->diagnostic_command_control);
                            serial_write("; event TRB control = ");
                            serial_hex64(resources->diagnostic_event_control);
                            serial_write("; DMA DCBAA/CRCR/Event/ERST = ");
                            serial_hex64(resources->dcbaa.physical_address);
                            serial_write("/");
                            serial_hex64(resources->command_ring_dma.physical_address);
                            serial_write("/");
                            serial_hex64(resources->event_ring_dma.physical_address);
                            serial_write("/");
                            serial_hex64(resources->erst_dma.physical_address);
                            serial_write("; ERST segment base/size = ");
                            serial_hex64(resources->erst.entries[0].segment_base);
                            serial_write("/");
                            serial_hex64(resources->erst.entries[0].segment_size);
                            serial_write("; scratchpad array/pool/count = ");
                            serial_hex64(resources->scratchpads.pointer_array.physical_address);
                            serial_write("/");
                            serial_hex64(resources->scratchpads.buffer_pool.physical_address);
                            serial_write("/");
                            serial_hex64(resources->scratchpads.count);
                            serial_write("; event dequeue/cycle = ");
                            serial_hex64(((uint64_t)resources->diagnostic_event_dequeue_index << 8) |
                                         resources->diagnostic_event_cycle);
                            serial_write("; command enqueue/outstanding/cycle = ");
                            serial_hex64(((uint64_t)resources->diagnostic_command_enqueue_index << 16) |
                                         ((uint64_t)resources->diagnostic_command_outstanding << 8) |
                                         resources->diagnostic_command_cycle);
                            serial_write("\n");
                        }
                    }
                }

                if (rc == PROS_USB_XHCI_OK || resources->hardware_referenced) {
                    /* A published DMA address permanently pins this owner. */
                    xhci_attached_controllers[owner_index] = controller;
                    /*
                     * The controller discovered in this loop is stack-local.
                     * Any published MSC transport must instead retain the
                     * persistent controller copy for subsequent block I/O.
                     */
                    if (pros_xhci_pin_controller_owner(resources,
                            &controller,
                            &xhci_attached_controllers[owner_index]) !=
                            PROS_USB_XHCI_OK) {
                        int quiesce_rc = pros_xhci_controller_quiesce(
                            &controller, resources, 1000000u);
                        int release_rc = quiesce_rc == PROS_USB_XHCI_OK ?
                            pros_xhci_dma_resources_release(resources) :
                            quiesce_rc;
                        if (release_rc == PROS_USB_XHCI_OK) {
                            /* No callback can outlive the retired owner; unmap only after DMA release. */
                            pros_xhci_detach(&controller);
                            xhci_attached_controllers[owner_index] =
                                (struct pros_xhci_controller){0};
                            serial_write("ProsenjitOS: xHCI owner rebinding failed; controller quiesced and DMA safely released\n");
                        } else {
                            /* Preserve the BAR and every DMA allocation on uncertainty. */
                            serial_write("ProsenjitOS: ERROR xHCI owner rebinding failed; quiesce/release rc = ");
                            serial_hex64((uint64_t)(int64_t)release_rc);
                            serial_write("; DMA owner retained\n");
                        }
                    }
                    ++xhci_attached_count;
                    if (rc == PROS_USB_XHCI_OK) {
                        ++xhci_dma_programmed;
                        serial_write("ProsenjitOS: xHCI persistent DMA resources programmed; BDF = ");
                    } else {
                        ++xhci_dma_failures;
                        serial_write("ProsenjitOS: xHCI DMA programming failed; resources retained safely; rc = ");
                        serial_hex64((uint64_t)(int64_t)rc);
                        serial_write("; BDF = ");
                    }
                    serial_hex64(((uint64_t)pci_inventory[i].bus << 16) |
                                 ((uint64_t)pci_inventory[i].slot << 8) |
                                 pci_inventory[i].function);
                    serial_write("\n");
                } else {
                    /* No address was published: rollback is safe to attempt. */
                    int release_rc = pros_xhci_dma_resources_release(resources);
                    if (release_rc == PROS_USB_XHCI_OK) {
                        pros_xhci_detach(&controller);
                    } else {
                        /* Preserve partial allocator ownership for retry/lifetime safety. */
                        xhci_attached_controllers[owner_index] = controller;
                        ++xhci_attached_count;
                    }
                    ++xhci_dma_failures;
                    serial_write("ProsenjitOS: xHCI DMA resource setup failed; rc = ");
                    serial_hex64((uint64_t)(int64_t)rc);
                    serial_write("; release rc = ");
                    serial_hex64((uint64_t)(int64_t)release_rc);
                    serial_write("\n");
                }
            }
        }
        serial_write("ProsenjitOS: xHCI PCI probe summary; detected = ");
        serial_hex64(xhci_probe_count);
        serial_write("; failures = ");
        serial_hex64(xhci_probe_failures);
        serial_write("\n");
        serial_write("ProsenjitOS: xHCI lifecycle summary; reset = ");
        serial_hex64(xhci_reset_count);
        serial_write("; failures = ");
        serial_hex64(xhci_lifecycle_failures);
        serial_write("\n");
        serial_write("ProsenjitOS: xHCI persistent DMA summary; programmed = ");
        serial_hex64(xhci_dma_programmed);
        serial_write("; failures = ");
        serial_hex64(xhci_dma_failures);
        serial_write("; retained controllers = ");
        serial_hex64(xhci_attached_count);
        serial_write("\n");
    }

#ifndef PROSENJIT_TEST_BOOT
    /*
     * A production native-root boot must not execute the embedded CPL3
     * acceptance program. Start only the manifest-authenticated ProsenjitFS
     * /init and enter the interrupt-driven scheduler from the bootstrap stack.
     * Test workers may exist in the run queue from earlier kernel self-tests;
     * the pinned first-task publication guarantees the BSP selects native init
     * before any of that ordinary queued work.
     */
    if (!native_storage_boot) {
        serial_write("ProsenjitOS: ERROR production boot requires native ProsenjitFS root discovery\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    {
        struct pros_cpu_local *boot_cpu = kernel_cpu_current_local();
        int init_rc;
        if (!boot_cpu || boot_cpu->logical_id >= 64u) {
            serial_write("ProsenjitOS: ERROR BSP logical CPU identity unavailable for native init admission\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (process_create(&init_process, &native_init_process, 0x1A170000ULL,
                           PROS_SECURITY_LIMITED) != 0) {
            serial_write("ProsenjitOS: ERROR could not create native init process\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        init_rc = pros_init_start(&native_init_process,
                                  &native_init_result,
                                  &native_init_thread,
                                  0x1A170001ULL,
                                  1ULL << boot_cpu->logical_id);
        if (init_rc != PROS_INIT_OK) {
            serial_write("ProsenjitOS: ERROR signed native /init startup failed rc=");
            serial_hex64((uint64_t)(int64_t)init_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: trusted native /init published as BSP-first runnable task\n");
        /*
         * The boot-time scheduler self-tests deliberately clear process_current
         * after their isolated VFS/process fixtures. Restore the bootstrap
         * thread's owning process before detaching its FS/GS state and parking.
         */
        if (!thread_current() ||
            thread_current()->process != scheduler_test_owner ||
            thread_state(thread_current()) != PROS_THREAD_RUNNING) {
            serial_write("ProsenjitOS: ERROR bootstrap scheduler thread ownership is inconsistent\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        process_set_current(scheduler_test_owner);
        if (process_current() != scheduler_test_owner) {
            serial_write("ProsenjitOS: ERROR bootstrap process context restore failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: entering interrupt-driven native init scheduler\n");
        thread_scheduler_idle();
    }
#endif

#if defined(PROSENJIT_TEST_BOOT)
    /*
     * Build the real CPL3 test address space from the already initialized
     * init process. The user entry point lives in .user_text in the kernel
     * image, so map each image page into the fixed user code VA range.
     * User stack and test-data pages are private physical pages.
     */
    uint64_t user_data_page = physical_page_alloc_user();
    uint64_t user_text_start = (uint64_t)(uintptr_t)__user_text_start;
    uint64_t user_text_end = (uint64_t)(uintptr_t)__user_text_end;

    if (!user_data_page ||
        user_text_end <= user_text_start) {
        serial_write("ProsenjitOS: ERROR CPL3 user-page allocation/layout failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    uint64_t user_text_size = user_text_end - user_text_start;
    const uint64_t boot_elf_offset = 0x1000ULL;
    const uint64_t boot_elf_header_size =
        sizeof(struct boot_elf_header) + sizeof(struct boot_elf_phdr);
    if (user_text_size > BOOT_ELF_IMAGE_CAP - boot_elf_offset ||
        boot_elf_header_size > boot_elf_offset) {
        serial_write("ProsenjitOS: ERROR boot ELF image capacity exceeded\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    for (uint32_t i = 0; i < BOOT_ELF_IMAGE_CAP; ++i)
        boot_user_elf[i] = 0;

    struct boot_elf_header *eh =
        (struct boot_elf_header *)(uintptr_t)boot_user_elf;
    struct boot_elf_phdr *ph =
        (struct boot_elf_phdr *)(uintptr_t)(boot_user_elf + sizeof(*eh));
    eh->ident[0] = 0x7F; eh->ident[1] = 'E'; eh->ident[2] = 'L'; eh->ident[3] = 'F';
    eh->ident[4] = 2; eh->ident[5] = 1; eh->ident[6] = 1; eh->ident[7] = 0;
    eh->type = 2; eh->machine = 62; eh->version = 1;
    eh->entry = PROSENJIT_USER_CODE_VA;
    eh->phoff = sizeof(*eh);
    eh->ehsize = sizeof(*eh);
    eh->phentsize = sizeof(*ph);
    eh->phnum = 1;

    ph->type = 1;
    ph->flags = 1 | 4; /* PF_X | PF_R: executable and non-writable. */
    ph->offset = boot_elf_offset;
    ph->vaddr = PROSENJIT_USER_CODE_VA;
    ph->paddr = 0;
    ph->filesz = user_text_size;
    ph->memsz = user_text_size;
    ph->align = PROSENJIT_PAGE_SIZE;

    for (uint64_t i = 0; i < user_text_size; ++i)
        boot_user_elf[boot_elf_offset + i] = ((const uint8_t *)(uintptr_t)user_text_start)[i];

    struct pros_elf_load_result elf_result;
    const char *elf_argv[] = { "/init", "elf-runtime" };
    const char *elf_envp[] = { "PROS_ELF_RUNTIME=1" };
    int elf_load_rc = pros_elf_load_with_args(&init_process, boot_user_elf,
                                              boot_elf_offset + user_text_size,
                                              elf_argv, 2u, elf_envp, 1u,
                                              &elf_result);
    if (elf_load_rc != PROS_ELF_OK ||
        elf_result.entry != PROSENJIT_USER_CODE_VA ||
        elf_result.mapped_pages < 2u ||
        elf_result.stack_top < PROSENJIT_USER_STACK_VA ||
        elf_result.stack_top > PROSENJIT_USER_STACK_TOP ||
        (elf_result.stack_top & 0xFULL) != 0) {
        serial_write("ProsenjitOS: ERROR ELF userspace load/stack construction failed rc=");
        serial_hex64((uint64_t)(int64_t)elf_load_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* Runtime loader contract: inspect the actual mapped PT_LOAD page and
     * initial user stack through the process address space before CPL3 entry. */
    {
        uint64_t entry_physical = 0, entry_flags = 0;
        uint64_t stack_physical = 0, stack_flags = 0;
        uint64_t stack_word = 0;
        if (address_space_translate_user(&init_process.address_space,
                                         elf_result.entry,
                                         &entry_physical, &entry_flags) != 0 ||
            !(entry_flags & PROSENJIT_PAGE_USER) ||
            (entry_flags & PROSENJIT_PAGE_NX) != 0 ||
            (entry_flags & PROSENJIT_PAGE_WRITABLE) != 0 ||
            ((uint8_t *)(uintptr_t)entry_physical)[0] !=
                ((uint8_t *)(uintptr_t)user_text_start)[0] ||
            address_space_translate_user(&init_process.address_space,
                                         elf_result.stack_top,
                                         &stack_physical, &stack_flags) != 0 ||
            !(stack_flags & PROSENJIT_PAGE_USER) ||
            !(stack_flags & PROSENJIT_PAGE_WRITABLE) ||
            !(stack_flags & PROSENJIT_PAGE_NX) ||
            (((uint64_t *)(uintptr_t)stack_physical)[0] != 2u)) {
            serial_write("ProsenjitOS: ERROR ELF runtime mapping/stack verification failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        stack_word = ((uint64_t *)(uintptr_t)stack_physical)[0];
        serial_write("ProsenjitOS: ELF runtime mapping/stack verification passed argc=");
        serial_hex64(stack_word);
        serial_write("\n");
    }
    serial_write("ProsenjitOS: ELF64 userspace image loaded, mapped, and stack-validated\n");

    for (uint64_t i = 0; i < PROSENJIT_PAGE_SIZE; ++i)
        ((uint8_t *)(uintptr_t)user_data_page)[i] = 0;

    if (address_space_map_user_page_owned(&init_process.address_space,
                                          PROSENJIT_USER_TEST_VA,
                                          user_data_page,
                                          PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 user stack/data mapping failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * The second CPL3 thread gets an independent user stack page. The ELF
     * text and test-data mappings are shared by both threads in init_process.
     */
    const uint64_t worker_stack_va = 0x0000008000004000ULL;
    const uint64_t worker_stack_2_va = 0x0000008000006000ULL;
    const uint64_t worker_stack_3_va = 0x0000008000008000ULL;
    const uint64_t worker_stack_4_va = 0x0000008000010000ULL;
    if (worker_stack_4_va <
            PROSENJIT_USER_SMP_TLB_TEST_VA +
                (uint64_t)KERNEL_SMP_RUNTIME_STRESS_ROUNDS * PROSENJIT_PAGE_SIZE &&
        PROSENJIT_USER_SMP_TLB_TEST_VA <
            worker_stack_4_va + PROSENJIT_PAGE_SIZE) {
        serial_write("ProsenjitOS: ERROR CPL3 spare stack overlaps the SMP TLB reclaim probe range\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    uint64_t worker_stack_existing = 0u;
    uint64_t worker_stack_flags = 0u;
    uint64_t worker_stack_page = physical_page_alloc_user();
    if (!worker_stack_page ||
        address_space_translate_user(&init_process.address_space,
                                     worker_stack_va,
                                     &worker_stack_existing,
                                     &worker_stack_flags) == 0 ||
        address_space_map_user_page_owned(
            &init_process.address_space, worker_stack_va, worker_stack_page,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        if (worker_stack_page)
            physical_page_free(worker_stack_page);
        serial_write("ProsenjitOS: ERROR second CPL3 user stack mapping failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (kernel_smp_map_private_user_stack(
            &init_process, worker_stack_2_va) != 0 ||
        kernel_smp_map_private_user_stack(
            &init_process, worker_stack_3_va) != 0 ||
        kernel_smp_map_private_user_stack(
            &init_process, worker_stack_4_va) != 0) {
        serial_write("ProsenjitOS: ERROR multi-AP private user-stack mapping failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ((volatile uint8_t *)(uintptr_t)user_data_page)[8] = 0u;
    volatile uint64_t *user_handoff_counter =
        (volatile uint64_t *)(uintptr_t)user_data_page + 3u;
    kernel_user_handoff_probe_counter = user_handoff_counter;
    kernel_user_handoff_worker_marker =
        (volatile uint8_t *)(uintptr_t)user_data_page + 8u;
    __atomic_store_n(user_handoff_counter, 0u, __ATOMIC_RELEASE);
    if (thread_set_user_handoff_probe(
            &init_process, user_handoff_counter) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 user handoff probe publication failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 user-visible handoff probe published; process-local counter=0\n");

    serial_write("ProsenjitOS: switching to CPL3 user address space\n");
    /*
     * Keep the process-context identity synchronized with CR3. The syscall
     * dispatcher resolves capabilities through process_current(); switching
     * only the page tables here can leave a valid user address space paired
     * with a NULL process context after earlier lifecycle self-tests.
     */
    process_set_current(&init_process);
    if (process_current() != &init_process ||
        address_space_switch(&init_process.address_space) != 0) {
        serial_write("ProsenjitOS: ERROR final user process/address-space switch failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_cpu_local *initial_cpu = kernel_cpu_current_local();
    uint64_t smp_ipc_sender_cpu_mask = 0u;
    struct pros_cpu_local_registry *smp_cpu_registry =
        kernel_cpu_local_registry();
    if (initial_cpu && smp_cpu_registry &&
        smp_cpu_registry->count <= 64u &&
        initial_cpu->logical_id < smp_cpu_registry->count) {
        for (uint32_t cpu_id = 0u; cpu_id < smp_cpu_registry->count; ++cpu_id) {
            if (cpu_id != initial_cpu->logical_id) {
                smp_ipc_sender_cpu_mask = 1ULL << cpu_id;
                break;
            }
        }
    }
    if (!initial_cpu) {
        serial_write("ProsenjitOS: ERROR BSP CPU-local record unavailable before CPL3 entry\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_thread *initial_user_thread = thread_current();
    if (!initial_user_thread ||
        initial_user_thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        initial_user_thread->process != &init_process ||
        process_current() != &init_process ||
        __atomic_load_n(&initial_cpu->current_thread, __ATOMIC_ACQUIRE) !=
            (uint64_t)(uintptr_t)initial_user_thread ||
        __atomic_load_n(&initial_cpu->current_process, __ATOMIC_ACQUIRE) !=
            (uint64_t)(uintptr_t)&init_process ||
        pros_segment_state_validate_current_thread(initial_user_thread) !=
            PROS_SEGMENT_STATE_OK) {
        serial_write("ProsenjitOS: ERROR initial CPL3 thread/process/CPU-local FS/GS state mismatch\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Keep the blocked IPC receiver on the BSP so the sender is truly remote. */
    initial_user_thread->cpu_affinity_mask = 1ULL << initial_cpu->logical_id;
    if (thread_state(&worker_thread) != PROS_THREAD_READY ||
        worker_thread.process != &init_process ||
        worker_thread.wait_channel != 0 ||
        worker_thread.blocked_syscall != 0 ||
        (uint64_t)(uintptr_t)user_preempt_worker_entry <
            (uint64_t)(uintptr_t)__user_text_start ||
        (uint64_t)(uintptr_t)user_preempt_worker_entry >=
            (uint64_t)(uintptr_t)__user_text_end) {
        serial_write("ProsenjitOS: ERROR second CPL3 thread is not a ready, valid process thread; state=");
        serial_hex64(thread_state(&worker_thread));
        serial_write("; owner=");
        serial_hex64((uint64_t)(uintptr_t)worker_thread.process);
        serial_write("; expected=");
        serial_hex64((uint64_t)(uintptr_t)&init_process);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * Earlier interrupt-frame unit regressions intentionally leave a synthetic
     * CPL0 frame attached to this READY worker. Replace that test frame only
     * after confirming it is not current, blocked, or waiting.
     */
    worker_thread.interrupt_frame = 0;
    worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    {
        struct pros_interrupt_frame *worker_frame =
            &worker_thread.user_interrupt_frame_storage;
        uint64_t *frame_words = (uint64_t *)(uintptr_t)worker_frame;
        for (uint32_t i = 0u;
             i < sizeof(*worker_frame) / sizeof(uint64_t); ++i)
            frame_words[i] = 0u;
        worker_frame->rip = PROSENJIT_USER_CODE_VA +
            ((uint64_t)(uintptr_t)user_preempt_worker_entry -
             (uint64_t)(uintptr_t)__user_text_start);
        worker_frame->cs = 0x1Bu;
        worker_frame->rflags = 0x202u;
        worker_frame->user_rsp = worker_stack_va + PROSENJIT_PAGE_SIZE;
        worker_frame->user_ss = 0x23u;
        worker_thread.interrupt_frame = worker_frame;
        worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
        if (worker_frame->rip < PROSENJIT_USER_CODE_VA ||
            worker_frame->rip >= PROSENJIT_USER_CODE_VA + user_text_size ||
            worker_frame->user_rsp != 0x0000008000005000ULL) {
            serial_write("ProsenjitOS: ERROR second CPL3 IRET frame validation failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (kernel_smp_prepare_user_worker_thread(
            &worker_thread_2, &init_process, 0x100u,
            (uint64_t)(uintptr_t)__user_text_start,
            (uint64_t)(uintptr_t)__user_text_end,
            worker_stack_2_va + PROSENJIT_PAGE_SIZE,
            (uint64_t)(uintptr_t)user_preempt_worker_entry, 0u, 0u) != 0 ||
        kernel_smp_prepare_user_worker_thread(
            &worker_thread_3, &init_process, 0x101u,
            (uint64_t)(uintptr_t)__user_text_start,
            (uint64_t)(uintptr_t)__user_text_end,
            worker_stack_3_va + PROSENJIT_PAGE_SIZE,
            (uint64_t)(uintptr_t)user_smp_ipc_sender_entry,
            smp_ipc_test_handle, smp_ipc_sender_cpu_mask) != 0) {
        serial_write("ProsenjitOS: ERROR additional CPL3 process workers could not be prepared\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: second CPL3 thread and private user stack published\n");
    serial_write("ProsenjitOS: additional CPL3 process workers and private stacks published; count=0x0000000000000003\n");
    serial_write("ProsenjitOS: initial CPL3 thread FS/GS state validated\n");
    {
        uint64_t smp_tlb_test_pages[KERNEL_SMP_RUNTIME_STRESS_ROUNDS] = {0};
        int ap_admitted;
        if (boot_ap_ready_count != 0u) {
            for (uint32_t round = 0u;
                 round < KERNEL_SMP_RUNTIME_STRESS_ROUNDS; ++round) {
                uint64_t test_va = PROSENJIT_USER_SMP_TLB_TEST_VA +
                    (uint64_t)round * PROSENJIT_PAGE_SIZE;
                int prepare_rc = kernel_smp_runtime_tlb_reclaim_prepare(
                    &init_process, test_va, &smp_tlb_test_pages[round]);
                if (prepare_rc != 0) {
                    serial_write("ProsenjitOS: ERROR SMP TLB reclaim probe preparation failed; round=");
                    serial_hex64(round + 1u);
                    serial_write("; rc=");
                    serial_hex64((uint64_t)(int64_t)prepare_rc);
                    serial_write("\n");
                    for (;;) __asm__ volatile ("cli; hlt");
                }
            }
        }

        {
            uint32_t expected_process_threads =
                boot_ap_ready_count < 3u ? boot_ap_ready_count : 3u;
            ap_admitted =
                kernel_ap_admit_ready_cpus(expected_process_threads);
        }
        if (ap_admitted < 0) {
            serial_write("ProsenjitOS: ERROR AP ONLINE admission failed; stage-code=");
            serial_hex64((uint64_t)(int64_t)ap_admitted);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (ap_admitted > 0) {
            int reschedule_rc =
                kernel_smp_runtime_reschedule_ipi_verify();
            if (reschedule_rc <= 0) {
                serial_write("ProsenjitOS: ERROR SMP runtime reschedule IPI/EOI failed; rc=");
                serial_hex64((uint64_t)(int64_t)reschedule_rc);
                serial_write("\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            uint32_t expected_remote_targets =
                (uint32_t)ap_admitted < 3u ? (uint32_t)ap_admitted : 3u;
            for (uint32_t round = 0u;
                 round < KERNEL_SMP_RUNTIME_STRESS_ROUNDS; ++round) {
                uint64_t test_va = PROSENJIT_USER_SMP_TLB_TEST_VA +
                    (uint64_t)round * PROSENJIT_PAGE_SIZE;
                int reclaim_rc = kernel_smp_runtime_tlb_reclaim_verify(
                    &init_process, test_va, smp_tlb_test_pages[round],
                    expected_remote_targets, round);
                if (reclaim_rc <= 0) {
                    serial_write("ProsenjitOS: ERROR SMP runtime TLB shootdown/reclaim failed; round=");
                    serial_hex64(round + 1u);
                    serial_write("; rc=");
                    serial_hex64((uint64_t)(int64_t)reclaim_rc);
                    serial_write("\n");
                    for (;;) __asm__ volatile ("cli; hlt");
                }
            }
        } else {
            serial_write("ProsenjitOS: SMP runtime TLB shootdown/reclaim skipped; no AP admitted\n");
        }
        if (ap_admitted > 0) {
            int teardown_rc = kernel_smp_runtime_process_teardown_verify(
                &init_process, (uint32_t)ap_admitted);
            if (teardown_rc <= 0) {
                serial_write("ProsenjitOS: ERROR SMP multi-CPU process/thread teardown failed; rc=");
                serial_hex64((uint64_t)(int64_t)teardown_rc);
                serial_write("\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        if (ap_admitted > 0 && smp_ipc_sender_cpu_mask != 0u) {
            /*
             * The sender is pinned to the first admitted non-BSP AP. One AP
             * is sufficient for the 2-vCPU SMP v1 test; 4-vCPU uses the same
             * receiver/sender CPU separation with the remaining APs active.
             */
            ((volatile uint64_t *)(uintptr_t)user_data_page)[5] =
                smp_ipc_test_handle;
            serial_write("ProsenjitOS: SMP cross-CPU IPC runtime test armed; remote AP workers admitted=");
            serial_hex64((uint64_t)(uint32_t)ap_admitted);
            serial_write("\n");
        } else {
            ((volatile uint64_t *)(uintptr_t)user_data_page)[5] = 0u;
            serial_write("ProsenjitOS: SMP cross-CPU IPC runtime test unavailable; no remote AP admitted\n");
        }
#ifdef PROSENJIT_TEST_BOOT
        if (ap_admitted > 0) {
            int race_rc = kernel_smp_runtime_exec_trust_race_verify(
                &init_process, boot_user_elf,
                boot_elf_offset + user_text_size);
            if (race_rc <= 0) {
                serial_write("ProsenjitOS: ERROR SMP execution-trust N-18b/c real multi-CPU race failed; rc=");
                serial_hex64((uint64_t)(int64_t)race_rc);
                serial_write("\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        } else if (boot_ap_ready_count == 0u) {
            /*
             * The legacy SeaBIOS ISO fixture deliberately rejects its
             * untrusted ACPI table and therefore has no admitted AP to run a
             * cross-CPU race. This is an explicit fixture-only skip; the
             * 2/4-vCPU UEFI repeated-boot gate still requires the PASS marker.
             */
            serial_write("ProsenjitOS: SMP execution-trust N-18b/c real multi-CPU race skipped; BIOS ISO fixture has no AP candidates\n");
        } else {
            serial_write("ProsenjitOS: ERROR SMP execution-trust N-18b/c race had READY AP candidates but none were admitted\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
#endif
    }

    /*
     * AP admission consumes one runnable CPL3 worker per admitted AP. Keep a
     * distinct spare worker queued after admission so a four-CPU system does
     * not enter the user-mode preemption test with every worker already
     * resident on an AP and an empty global run queue. The BSP's initial user
     * thread and AP workers must have a real next USER frame to switch to.
     */
    if (kernel_smp_prepare_user_worker_thread(
            &worker_thread_4, &init_process, 0x102u,
            (uint64_t)(uintptr_t)__user_text_start,
            (uint64_t)(uintptr_t)__user_text_end,
            worker_stack_4_va + PROSENJIT_PAGE_SIZE,
            (uint64_t)(uintptr_t)user_preempt_worker_entry, 0u,
            1ULL << initial_cpu->logical_id) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 scheduler reserve worker could not be queued\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 spare process worker queued after AP admission; runnable worker reserve=0x0000000000000001\n");
    serial_write("ProsenjitOS: entering two-thread CPL3 timer-preemption test\n");

    serial_write("ProsenjitOS: TEST BOOT — embedded CPL3 acceptance harness only; native /init intentionally not launched\n");

    enter_user_mode(elf_result.entry, elf_result.stack_top, user_test_handle);
#else
    /* Production must never fall through into the embedded unsigned test loader. */
    serial_write("ProsenjitOS: ERROR production boot escaped native init scheduler handoff\n");
    for (;;) __asm__ volatile ("cli; hlt");
#endif
}
