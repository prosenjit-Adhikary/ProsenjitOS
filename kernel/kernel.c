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
#include "service_manager.h"
#include "usercopy.h"
#include "object.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "pic.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "pci.h"
#include "usb_msc.h"
#include "usb_dma.h"
#include "usb_xhci.h"
#include "usb_xhci_ring.h"
#include "usb_desc.h"
#include "driver.h"
#include "network.h"
#include "device_broker.h"
#include "display.h"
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
#include "acpi_boot.h"
#include "acpi_root.h"
#include "acpi_fadt.h"
#include "acpi_madt.h"
#include "cpu_features.h"
#include "cpu_topology.h"
#include "cpu_runtime.h"
#include "cpu_local.h"
#include "cpu_arch.h"
#include "segment_state.h"
#include "kernel_cpu.h"
#include "apic.h"
#include "tlb_shootdown.h"
#include "ap_trampoline_page.h"
#include "ap_startup.h"
#include "../include/abi/syscall.h"
#include "../include/abi/boot.h"

extern char __kernel_start[];
extern char __kernel_end[];
extern char __kernel_text_start[];
extern char __kernel_text_end[];
extern char pros_ap_long_mode_transition[];
extern const uint8_t _binary_ap_trampoline_bin_start[];
extern const uint8_t _binary_ap_trampoline_bin_end[];

/* Bootstrap stack symbols are consumed by early LAPIC/CPU-local initialization. */
extern char stack_top[];
extern char ist1_stack_top[];
extern char ist2_stack_top[];
extern char ist3_stack_top[];

#define MULTIBOOT2_BOOT_MAGIC 0x36D76289u
#define PROSENJIT_NATIVE_BOOT_MAGIC 0x534F5250u
#define VGA_ADDRESS 0xB8000u
#define VGA_COLUMNS 80u
#define VGA_ROWS 25u
#define IDT_ENTRIES 256u
#define USER_DATA_VA PROSENJIT_USER_TEST_VA

static volatile uint16_t *const VGA = (uint16_t *)VGA_ADDRESS;

static int kernel_process_lookup_matches(uint64_t pid,
                                            const struct pros_process *expected)
{
    struct pros_process *process = process_lookup_retain(pid);
    int matches = process == expected;
    if (process && object_release(&process->object) != 0)
        return 0;
    return matches;
}

/* Read BIOS Data Area fields without forming a C pointer to low address zero. */
static uint16_t kernel_read_bda_u16(uint16_t physical_address)
{
    uint16_t value;
    const uintptr_t address = (uintptr_t)physical_address;
    __asm__ volatile ("movw (%1), %0"
                      : "=r"(value)
                      : "r"(address)
                      : "memory");
    return value;
}

static struct pros_interrupt_frame scheduler_init_frame;
static struct pros_interrupt_frame scheduler_worker_frame;
/* Real CPL3 IPC runtime-test sender; channel storage remains owned by kernel_main. */
static struct pros_thread ipc_runtime_sender_thread;
static struct pros_ipc_channel *ipc_runtime_sender_channel;
static struct pros_thread *ipc_runtime_receiver_thread;
static volatile uint32_t ipc_runtime_sender_sent;

static volatile uint64_t scheduler_test_init_progress;
static volatile uint64_t scheduler_test_worker_progress;
static volatile uint64_t health_exception_count;
static volatile uint64_t health_nmi_count;
static uint64_t kernel_nmi_count(void);
static volatile uint64_t health_page_fault_count;
static volatile uint64_t health_recovered_page_fault_count;
static volatile uint64_t health_last_exception_vector;
static volatile uint64_t health_last_exception_rip;
static volatile uint64_t health_previous_crash_sequence;
static volatile uint64_t health_previous_crash_rip;
static volatile uint8_t health_previous_crash_pending;
/* Prevent a fault in exception reporting from recursively re-entering it. */
static volatile uint8_t exception_dispatch_active;

/* PCI bus_data pointers retained by the driver model must outlive this scope. */
static struct pros_pci_device pci_inventory[PROS_PCI_MAX_DEVICES];

/* xHCI controller and DMA owners must outlive every published hardware address. */
#define PROS_XHCI_MAX_ATTACHED 8u
static struct pros_xhci_controller xhci_attached_controllers[PROS_XHCI_MAX_ATTACHED];
static struct pros_xhci_dma_resources xhci_attached_dma[PROS_XHCI_MAX_ATTACHED];
static uint32_t xhci_attached_count;
static struct pros_storage_volume xhci_storage_volumes[PROS_STORAGE_MAX_VOLUMES];
static struct pros_vfs_mount xhci_storage_mounts[PROS_STORAGE_MAX_VOLUMES];

#define BOOT_ACPI_EARLY_PHYS_LIMIT (1ULL << 30)
#define PROS_CPU_AP_STACK_BYTES (16u * 1024u)
#define PROS_CPU_AP_STACK_COUNT 4u
static uint8_t boot_acpi_rsdp[PROS_ACPI_MB2_MAX_RSDP_SIZE]
    __attribute__((aligned(16)));
static size_t boot_acpi_rsdp_size;
static struct pros_acpi_root_result boot_acpi_topology;
static struct pros_acpi_pm_timer boot_acpi_pm_timer;
static uint8_t boot_acpi_pm_timer_valid;
static volatile uint32_t *boot_acpi_pm_timer_mmio;
static struct pros_acpi_madt_info boot_acpi_madt;
static struct pros_cpu_features boot_cpu_features;
static struct pros_cpu_topology boot_cpu_topology;
static struct pros_cpu_runtime boot_cpu_runtime;
static struct pros_cpu_local_registry boot_cpu_local_registry;
/* Per-logical-CPU descriptor storage and private AP stacks. APs remain offline
 * until a later INIT/SIPI path installs this state on the target processor. */
static struct pros_cpu_arch_state boot_cpu_arch_states[PROS_CPU_TOPOLOGY_MAX_CPUS]
    __attribute__((aligned(64)));
static volatile uint32_t boot_cpu_arch_live;
static uint8_t boot_cpu_ap_stacks[PROS_CPU_TOPOLOGY_MAX_CPUS]
    [PROS_CPU_AP_STACK_COUNT][PROS_CPU_AP_STACK_BYTES]
    __attribute__((aligned(4096)));
static struct pros_apic_base_info boot_apic_base;
/* Firmware-selected SIPI page remains inert until its image is copied below. */
static uint64_t boot_sipi_page_candidate;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
static volatile uint32_t boot_ap_startup_debug_stage;
/* Test-only rendezvous holds each AP in its NMI handler until all arrived. */
static volatile uint32_t boot_ap_nmi_rendezvous_active;
static volatile uint32_t boot_ap_nmi_rendezvous_release;
static volatile uint64_t boot_ap_nmi_rendezvous_arrived;
static volatile uint64_t boot_ap_nmi_rendezvous_completed;
/* Maskable fixed-IPI rendezvous is isolated to the AP-startup test image. */
static volatile uint32_t boot_ap_ipi_rendezvous_active;
static volatile uint32_t boot_ap_ipi_rendezvous_release;
static volatile uint64_t boot_ap_ipi_rendezvous_arrived;
static volatile uint64_t boot_ap_ipi_rendezvous_completed;
/* Concurrent TLB shootdown test rendezvous; never used in production builds. */
static volatile uint32_t boot_ap_tlb_rendezvous_active;
static volatile uint32_t boot_ap_tlb_rendezvous_release;
static volatile uint64_t boot_ap_tlb_rendezvous_arrived;
static volatile uint64_t boot_ap_tlb_rendezvous_completed;
#endif
/* One BSP-side transaction at a time fans invalidations out to all targets. */
static volatile uint32_t kernel_tlb_shootdown_sender_busy;
static volatile uint32_t *boot_lapic_mmio;
static struct pros_apic_lapic_info boot_lapic_info;
static struct pros_apic_ioapic_probe
    boot_ioapic_probes[PROS_ACPI_MADT_MAX_IOAPICS];
static uint32_t boot_ioapic_count;
static uint8_t boot_ioapic_routes_masked;
static uint8_t boot_lapic_lint0_extint_enabled;
static uint8_t boot_apic_lapic_timer_scheduler_active;
static volatile uint64_t boot_pic_extint_lapic_eoi_count;
static volatile uint64_t apic_spurious_interrupt_count;
static volatile uint64_t apic_error_interrupt_count;
static volatile uint64_t apic_unexpected_interrupt_count;
static volatile uint64_t apic_eoi_dispatch_count;
static volatile uint64_t apic_lapic_timer_eoi_count;
static volatile uint64_t apic_lapic_timer_dispatch_count;

/* Count fixed-vector dispatches separately from legacy PIC timer ticks. */
static void apic_lapic_timer_dispatch(uint64_t *frame)
{
    __atomic_fetch_add(&apic_lapic_timer_dispatch_count, 1u, __ATOMIC_RELAXED);
    timer_dispatch(frame);
}
static struct pros_apic_vector_registry boot_apic_vectors;
static pros_apic_irq_handler boot_apic_handlers[256];
static uint32_t boot_apic_vector_gsi[256];
static uint8_t boot_apic_vector_gsi_valid[256];
static uint8_t boot_apic_vector_pic_irq[256];
static uint8_t boot_apic_vector_pic_valid[256];
static uint8_t boot_apic_vector_pic_snapshot_valid[256];
static uint8_t boot_apic_vector_pic_was_masked[256];

/*
 * Resolve the executing processor only through the initialized xAPIC
 * identity register and validated online registry. No GS_BASE assumption is
 * made; before LAPIC/registry publication this accessor fails closed.
 */
struct pros_cpu_local *kernel_cpu_current_local(void)
{
    struct pros_cpu_local *cpu = 0;
    if (!boot_lapic_mmio || boot_cpu_local_registry.count == 0u ||
        boot_cpu_local_registry.count != boot_cpu_topology.count)
        return 0;

    const uint32_t id_register =
        boot_lapic_mmio[0x20u / sizeof(uint32_t)];
    if (pros_cpu_local_current_xapic(
            &boot_cpu_local_registry, id_register, &cpu) !=
        PROS_CPU_LOCAL_OK)
        return 0;
    return cpu;
}

/* Resolve the executing CPU during its early AP C-entry, before the AP is
 * published online. Registry validation still checks every CPU record and
 * rejects duplicate APIC IDs, bad self pointers and malformed topology. */
struct pros_cpu_local *kernel_cpu_current_local_candidate(void)
{
    uint32_t logical_id = UINT32_MAX;
    if (!boot_lapic_mmio || boot_cpu_local_registry.count == 0u ||
        boot_cpu_local_registry.count != boot_cpu_topology.count)
        return 0;

    const uint32_t id_register =
        boot_lapic_mmio[0x20u / sizeof(uint32_t)];
    if ((id_register & 0x00FFFFFFu) != 0u ||
        pros_cpu_local_find_apic_id(
            &boot_cpu_local_registry, id_register >> 24, &logical_id) !=
            PROS_CPU_LOCAL_OK ||
        logical_id >= boot_cpu_local_registry.count)
        return 0;

    struct pros_cpu_local *cpu =
        &boot_cpu_local_registry.cpus[logical_id];
    if (cpu->logical_id != logical_id ||
        cpu->topology_index != logical_id ||
        cpu->self != (uint64_t)(uintptr_t)cpu)
        return 0;
    return cpu;
}

struct pros_cpu_arch_state *kernel_cpu_current_arch_state(
    struct pros_cpu_local **cpu_out)
{
    if (!cpu_out)
        return 0;
    *cpu_out = 0;

    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    if (!cpu)
        return 0;

    struct pros_cpu_arch_state *state = pros_cpu_arch_state_for_cpu(
        cpu, boot_cpu_arch_states, boot_cpu_topology.count);
    if (!state)
        return 0;

    *cpu_out = cpu;
    return state;
}
static uint8_t boot_apic_vector_pic_cascade_was_masked[256];
static uint8_t boot_apic_vector_unmasked[256];
static volatile uint32_t boot_apic_rtc_periodic_count;
static volatile uint32_t boot_apic_rtc_handler_entries;
extern char pros_apic_rdmsr_fault_site[];
extern char pros_apic_rdmsr_fault_fixup[];
extern char pros_apic_wrmsr_fault_site[];
extern char pros_apic_wrmsr_fault_fixup[];



#define BOOT_ELF_IMAGE_CAP 65536u
static uint8_t boot_user_elf[BOOT_ELF_IMAGE_CAP] __attribute__((aligned(16)));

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
static void serial_putc(char c) {
    while (!serial_ready()) __asm__ volatile ("pause");
    io_out8(COM1_PORT, (uint8_t)c);
}
static void serial_write(const char *text) {
    for (uint32_t i = 0; text[i] != '\0'; ++i) {
        if (text[i] == '\n') serial_putc('\r');
        serial_putc(text[i]);
    }
}

static void ipc_runtime_sender_entry(void) {
    static const uint8_t payload[3] = { 'I', 'P', 'C' };
    /* Keep the receiver parked until send and duplicate-wake assertions finish. */
    __asm__ volatile ("cli" ::: "memory");
    struct pros_ipc_channel *channel = ipc_runtime_sender_channel;
    if (!channel || !ipc_runtime_receiver_thread ||
        ipc_channel_send(channel, payload, sizeof(payload)) != PROSENJIT_IPC_OK ||
        /* A second wake for the same reservation must not enqueue the receiver again. */
        ipc_channel_wake_thread(channel, ipc_runtime_receiver_thread) !=
            PROSENJIT_IPC_EEMPTY)
        __atomic_store_n(&ipc_runtime_sender_sent, 2u, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&ipc_runtime_sender_sent, 1u, __ATOMIC_RELEASE);
    /* Only now allow a timer tick to switch to the fully-woken receiver. */
    __asm__ volatile ("sti" ::: "memory");
    /* Stay schedulable so a timer interrupt can hand the CPU to the woken CPL3 receiver. */
    for (;;) __asm__ volatile ("pause" ::: "memory");
}
static void serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    serial_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4) serial_putc(hex[(value >> shift) & 0xFu]);
}

/* One root header + full root, every bounded root candidate header, and
 * full MADT/FADT tables. Keep this in static storage: the maximum is larger
 * than a safe bootstrap kernel-stack allocation. */
#define BOOT_ACPI_READER_MAX_MAPPINGS (PROS_ACPI_ROOT_MAX_ENTRIES + 4u)

struct boot_acpi_reader_mapping {
    uint64_t physical;
    uint64_t length;
    uint64_t virtual_address;
};

struct boot_acpi_reader_context {
    uint32_t mapping_count;
    struct boot_acpi_reader_mapping mappings[BOOT_ACPI_READER_MAX_MAPPINGS];
};

static int acpi_phys_reader(void *context, uint64_t physical,
                            size_t length, const uint8_t **mapped)
{
    struct boot_acpi_reader_context *reader =
        (struct boot_acpi_reader_context *)context;

    if (!reader || !mapped || length == 0u)
        return -1;

    /*
     * Always use a dedicated read-only, NX firmware alias instead of the
     * broad writable bootstrap identity map. This gives ACPI-reclaim/NVS
     * tables one consistent access policy and also supports tables above
     * the 1-GiB bootstrap identity-map window.
     */

    for (uint32_t i = 0u; i < reader->mapping_count; ++i) {
        const struct boot_acpi_reader_mapping *entry =
            &reader->mappings[i];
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
    {
        int map_rc = paging_map_ram_region(physical, (uint64_t)length,
                                           &virtual_address);
        if (map_rc != 0) {
            serial_write("ProsenjitOS: ACPI firmware RAM map failed; phys=");
            serial_hex64(physical);
            serial_write("; length=");
            serial_hex64((uint64_t)length);
            serial_write("; rc=");
            serial_hex64((uint64_t)(int64_t)map_rc);
            serial_write("\n");
            return -1;
        }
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

static uint32_t acpi_read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static int acpi_scan_rsdp_region(uint64_t start, uint64_t end)
{
    static const uint8_t signature[8] =
        {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};

    if (start >= end || end > BOOT_ACPI_EARLY_PHYS_LIMIT)
        return 0;
    start = (start + 15u) & ~15ULL;

    for (uint64_t address = start;
         address <= end && end - address >= 20u;
         address += 16u) {
        const uint8_t *candidate = (const uint8_t *)(uintptr_t)address;
        size_t length = 20u;
        uint8_t matches = 1u;

        for (uint32_t i = 0u; i < sizeof(signature); ++i)
            if (candidate[i] != signature[i]) {
                matches = 0u;
                break;
            }
        if (!matches || candidate[15] == 1u)
            continue;
        if (candidate[15] >= 2u) {
            if (end - address < 36u)
                continue;
            length = acpi_read_le32(candidate + 20u);
            if (length < 36u || length > sizeof(boot_acpi_rsdp) ||
                (uint64_t)length > end - address)
                continue;
        } else if (candidate[15] != 0u) {
            continue;
        }

        for (size_t i = 0u; i < length; ++i)
            boot_acpi_rsdp[i] = candidate[i];
        if (pros_boot_v1_validate_rsdp(boot_acpi_rsdp, length) == 0) {
            boot_acpi_rsdp_size = length;
            serial_write("ProsenjitOS: BIOS memory scan found ACPI RSDP; physical=");
            serial_hex64(address);
            serial_write("; bytes=");
            serial_hex64(length);
            serial_write("\n");
            return 1;
        }
    }
    return 0;
}

static void acpi_scan_bios_rsdp(void)
{
    uint16_t ebda_segment;
    const uintptr_t bda_address = 0x40Eu;
    __asm__ volatile ("movw (%1), %0"
                      : "=r"(ebda_segment)
                      : "r"(bda_address)
                      : "memory");
    uint64_t ebda_base = (uint64_t)ebda_segment << 4;

    if (ebda_base >= 0x400u && ebda_base + 1024u <= 0xA0000u &&
        acpi_scan_rsdp_region(ebda_base, ebda_base + 1024u))
        return;
    if (acpi_scan_rsdp_region(0xE0000u, 0x100000u))
        return;

    serial_write("ProsenjitOS: BIOS EBDA/ROM scan found no valid ACPI RSDP\n");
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
        if (physical < BOOT_ACPI_EARLY_PHYS_LIMIT &&
            length <= BOOT_ACPI_EARLY_PHYS_LIMIT - physical &&
            length <= sizeof(boot_acpi_rsdp) &&
            pros_boot_v1_validate_rsdp((const void *)(uintptr_t)physical,
                                       length) == 0) {
            for (uint32_t i = 0u; i < length; ++i)
                boot_acpi_rsdp[i] = ((const uint8_t *)(uintptr_t)physical)[i];
            boot_acpi_rsdp_size = length;
            serial_write("ProsenjitOS: native Boot Protocol ACPI RSDP copied and validated; bytes=");
            serial_hex64(length);
            serial_write("\n");
            return;
        }
        serial_write("ProsenjitOS: native Boot Protocol ACPI RSDP invalid; falling back to BIOS scan\n");
    }

    /* The native BIOS loader may not publish an RSDP in the Boot Protocol.
     * ACPI specifies the EBDA-first, then BIOS-ROM scan on 16-byte boundaries. */
    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC)
        acpi_scan_bios_rsdp();
}

static int acpi_pm_timer_read(uint32_t *value_out)
{
    uint32_t value;

    if (!value_out || !boot_acpi_pm_timer_valid)
        return -1;
    if (boot_acpi_pm_timer.address_space == PROS_ACPI_GAS_SYSTEM_IO) {
        uint16_t port;
        if (boot_acpi_pm_timer.address > 0xFFFCu)
            return -1;
        port = (uint16_t)boot_acpi_pm_timer.address;
        __asm__ volatile ("inl %w1, %0" : "=a"(value) : "Nd"(port));
    } else if (boot_acpi_pm_timer.address_space ==
                   PROS_ACPI_GAS_SYSTEM_MEMORY &&
               boot_acpi_pm_timer_mmio) {
        value = *boot_acpi_pm_timer_mmio;
    } else {
        return -1;
    }

    *value_out = value & boot_acpi_pm_timer.counter_mask;
    return 0;
}

static uint32_t acpi_pm_timer_delta(uint32_t start, uint32_t end)
{
    return (end - start) & boot_acpi_pm_timer.counter_mask;
}

/* Busy-wait against the validated ACPI PM timer, never against an assumed
 * CPU-frequency spin count. The finite poll budget is only a failure bound;
 * elapsed time is determined exclusively by the hardware counter. */
static int acpi_pm_timer_wait_us(uint32_t microseconds)
{
    uint32_t start;
    uint32_t current;
    uint32_t target_ticks;
    /* Bound a stalled firmware timer without letting 10M port reads hang a CPU. */
    uint64_t poll_budget = 1000000ULL;

    if (!boot_acpi_pm_timer_valid ||
        pros_acpi_pm_timer_ticks_for_us(&boot_acpi_pm_timer,
                                        microseconds,
                                        &target_ticks) !=
            PROS_ACPI_FADT_OK)
        return -1;
    if (acpi_pm_timer_read(&start) != 0)
        return -1;

    while (poll_budget-- != 0u) {
        uint32_t elapsed;
        if (acpi_pm_timer_read(&current) != 0)
            return -1;
        if (pros_acpi_pm_timer_elapsed(start, current,
                                       boot_acpi_pm_timer.counter_mask,
                                       &elapsed) != PROS_ACPI_FADT_OK)
            return -1;
        if (elapsed >= target_ticks)
            return 0;
        __asm__ volatile ("pause" ::: "memory");
    }
    return -1;
}

static int acpi_pm_timer_selftest(void)
{
    uint32_t start;
    uint32_t current;
    uint32_t elapsed;

    if (acpi_pm_timer_read(&start) != 0)
        return -1;
    if (acpi_pm_timer_wait_us(10u) != 0)
        return -1;
    if (acpi_pm_timer_read(&current) != 0)
        return -1;
    if (pros_acpi_pm_timer_elapsed(start, current,
                                   boot_acpi_pm_timer.counter_mask,
                                   &elapsed) != PROS_ACPI_FADT_OK ||
        elapsed == 0u)
        return -1;
    return 0;
}

static void acpi_discover_fadt_pm_timer(
    struct boot_acpi_reader_context *reader)
{
    static const uint8_t signature[4] = {'F', 'A', 'C', 'P'};
    struct pros_acpi_table_result fadt;
    struct pros_acpi_pm_timer decoded;
    const uint8_t *fadt_bytes = 0;
    int rc;

    if (!reader)
        return;
    rc = pros_acpi_find_table(boot_acpi_rsdp, boot_acpi_rsdp_size,
                              acpi_phys_reader, reader, signature, &fadt);
    if (rc != PROS_ACPI_ROOT_OK) {
        serial_write("ProsenjitOS: ACPI FADT/FACP lookup unavailable rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; independent PM timer reference unavailable\n");
        return;
    }
    rc = acpi_phys_reader(reader, fadt.table_phys, fadt.table_length,
                          &fadt_bytes);
    if (rc != 0) {
        serial_write("ProsenjitOS: ACPI FADT mapping failed; PM timer unavailable\n");
        return;
    }
    rc = pros_acpi_fadt_decode_pm_timer(fadt_bytes, fadt.table_length,
                                        &decoded);
    if (rc != PROS_ACPI_FADT_OK) {
        serial_write("ProsenjitOS: ACPI FADT PM timer descriptor rejected rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return;
    }

    boot_acpi_pm_timer = decoded;
    if (decoded.address_space == PROS_ACPI_GAS_SYSTEM_MEMORY) {
        uint64_t virtual_address = 0u;
        if (paging_map_mmio_region(decoded.address, sizeof(uint32_t),
                                   &virtual_address) != 0) {
            serial_write("ProsenjitOS: ACPI PM timer MMIO mapping failed; PM timer unavailable\n");
            return;
        }
        boot_acpi_pm_timer_mmio =
            (volatile uint32_t *)(uintptr_t)virtual_address;
    }

    boot_acpi_pm_timer_valid = 1u;
    if (acpi_pm_timer_selftest() != 0) {
        boot_acpi_pm_timer_valid = 0u;
        if (boot_acpi_pm_timer_mmio) {
            paging_unmap_mmio_region(
                (uint64_t)(uintptr_t)boot_acpi_pm_timer_mmio,
                sizeof(uint32_t));
            boot_acpi_pm_timer_mmio = 0;
        }
        serial_write("ProsenjitOS: ACPI PM timer monotonic-read self-test failed; reference rejected\n");
        return;
    }

    serial_write("ProsenjitOS: ACPI FADT PM timer validated; address space=");
    serial_hex64(decoded.address_space);
    serial_write("; address=");
    serial_hex64(decoded.address);
    serial_write("; width=");
    serial_hex64(decoded.width_bits);
    serial_write("; mask=");
    serial_hex64(decoded.counter_mask);
    serial_write("; frequency=");
    serial_hex64(PROS_ACPI_PM_TIMER_HZ);
    serial_write("\n");
}

static void acpi_discover_boot_topology(void)
{
    static struct boot_acpi_reader_context reader;
    int rc;
    /* Repeated discovery must not inherit stale aliases or consume budget. */
    acpi_release_reader_mappings(&reader);
    if (boot_acpi_rsdp_size == 0u) {
        serial_write("ProsenjitOS: ACPI topology discovery skipped: no boot RSDP\n");
        return;
    }
    {
        uint64_t rsdt_physical =
            (uint64_t)(uint32_t)boot_acpi_rsdp[16] |
            ((uint64_t)(uint32_t)boot_acpi_rsdp[17] << 8) |
            ((uint64_t)(uint32_t)boot_acpi_rsdp[18] << 16) |
            ((uint64_t)(uint32_t)boot_acpi_rsdp[19] << 24);
        serial_write("ProsenjitOS: ACPI RSDP revision=");
        serial_hex64(boot_acpi_rsdp[15]);
        serial_write("; RSDT physical=");
        serial_hex64(rsdt_physical);
        serial_write("; RSDP bytes=");
        for (uint32_t i = 0u; i < 20u; ++i)
            serial_hex64(boot_acpi_rsdp[i]);
        serial_write("; root signature read deferred to the checked firmware mapping path\n");
    }
    rc = pros_acpi_find_madt(boot_acpi_rsdp, boot_acpi_rsdp_size,
                             acpi_phys_reader, &reader,
                             &boot_acpi_topology);
    if (rc != PROS_ACPI_ROOT_OK) {
        acpi_release_reader_mappings(&reader);
        serial_write("ProsenjitOS: ACPI RSDT/XSDT MADT discovery failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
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

    /* FADT is optional; its absence must not invalidate a usable MADT. */
    acpi_discover_fadt_pm_timer(&reader);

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

#if defined(PROS_APIC_QEMU_TEST_FORCE_LINT0_NMI)
    /*
     * Test-only boot image hook: inject a valid all-processors LINT0 NMI
     * route after the production MADT parser has completed. This exercises
     * the otherwise firmware-dependent PM-timer scheduler handoff in QEMU.
     */
    if (boot_acpi_madt.cpu_count == 0u ||
        boot_acpi_madt.nmi_count >= PROS_ACPI_MADT_MAX_NMIS) {
        serial_write("ProsenjitOS: QEMU LINT0-NMI test injection cannot fit a MADT route; halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (!pros_acpi_madt_has_lint_nmi(
            &boot_acpi_madt, boot_acpi_madt.cpus[0].processor_uid, 0u)) {
        struct pros_acpi_madt_nmi *test_nmi =
            &boot_acpi_madt.nmis[boot_acpi_madt.nmi_count++];
        test_nmi->processor_uid = UINT32_MAX;
        test_nmi->flags = 0u;
        test_nmi->lint = 0u;
        test_nmi->all_processors = 1u;
    }
    serial_write("ProsenjitOS: QEMU test injected BSP LINT0 NMI reservation\n");
#endif

    serial_write("ProsenjitOS: ACPI MADT parsed; CPUs=");
    serial_hex64(boot_acpi_madt.cpu_count);
    serial_write("; IOAPICs=");
    serial_hex64(boot_acpi_madt.ioapic_count);
    serial_write("; interrupt overrides=");
    serial_hex64(boot_acpi_madt.iso_count);
    serial_write("\n");
}

static int apic_madt_contains_bsp_id(uint8_t apic_id)
{
    for (uint32_t i = 0u; i < boot_acpi_madt.cpu_count; ++i) {
        const struct pros_acpi_madt_cpu *cpu = &boot_acpi_madt.cpus[i];
        if ((cpu->flags & PROS_ACPI_MADT_CPU_ENABLED) != 0u &&
            cpu->apic_id == apic_id)
            return 1;
    }
    return 0;
}

static int apic_quiesce_enabled_lapic_before_ioapic(void)
{
    uint64_t mapped = 0u;
    uint32_t id_register;
    uint32_t version_register;
    struct pros_apic_lapic_info info;
    volatile uint32_t *registers;
    int rc;

    if (!boot_apic_base.globally_enabled)
        return PROS_APIC_OK;
    rc = paging_map_mmio_region(boot_apic_base.physical_base, 0x1000u,
                                &mapped);
    if (rc != 0)
        return PROS_APIC_ERANGE;

    registers = (volatile uint32_t *)(uintptr_t)mapped;
    /* Stop software interrupt delivery before touching any IOAPIC selector. */
    registers[0x0F0u / sizeof(uint32_t)] &=
        ~(uint32_t)(1u << 8);
    __asm__ volatile ("mfence" ::: "memory");
    if ((registers[0x0F0u / sizeof(uint32_t)] & (1u << 8)) != 0u) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        return PROS_APIC_EBUSY;
    }

    id_register = registers[0x020u / sizeof(uint32_t)];
    version_register = registers[0x030u / sizeof(uint32_t)];
    rc = pros_apic_decode_lapic_registers(id_register, version_register,
                                          &info);
    if (rc == PROS_APIC_OK &&
        !apic_madt_contains_bsp_id(info.apic_id))
        rc = PROS_APIC_EFORMAT;
    if (rc == PROS_APIC_OK &&
        (info.max_lvt_entry < 5u || info.max_lvt_entry > 6u))
        rc = PROS_APIC_EUNSUPPORTED;

    if (rc == PROS_APIC_OK) {
        pros_apic_lapic_disable_delivery(registers, info.max_lvt_entry);
        if ((registers[0x0F0u / sizeof(uint32_t)] & (1u << 8)) != 0u ||
            (registers[0x320u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (registers[0x330u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (registers[0x340u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (registers[0x350u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (registers[0x360u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (registers[0x370u / sizeof(uint32_t)] & (1u << 16)) == 0u ||
            (info.max_lvt_entry >= 6u &&
             (registers[0x2F0u / sizeof(uint32_t)] & (1u << 16)) == 0u))
            rc = PROS_APIC_EBUSY;
    }

    paging_unmap_mmio_region(mapped, 0x1000u);
    return rc;
}

static int boot_cpu_ap_stack_is_kernel_rw_nx(uint64_t stack_top)
{
    const uint64_t stack_bytes = PROS_CPU_AP_STACK_BYTES;
    const uint64_t page_bytes = 0x1000u;
    uint64_t stack_base;
    if ((stack_top & (page_bytes - 1u)) != 0u || stack_top < stack_bytes)
        return 0;
    stack_base = stack_top - stack_bytes;
    for (uint64_t offset = 0u; offset < stack_bytes; offset += page_bytes) {
        const uint64_t page = stack_base + offset;
        uint64_t flags = 0u;
        if (paging_query_page(page, &flags) != 0 ||
            paging_translate(page) == 0u ||
            (flags & PROSENJIT_PAGE_PRESENT) == 0u ||
            (flags & PROSENJIT_PAGE_WRITABLE) == 0u ||
            (flags & PROSENJIT_PAGE_USER) != 0u ||
            (flags & PROSENJIT_PAGE_NX) == 0u)
            return 0;
    }
    return 1;
}

static void apic_probe_boot_lapic(void)
{
    uint64_t mapped = 0u;
    uint32_t id_register;
    uint32_t version_register;
    int rc;

    if (boot_lapic_mmio || !boot_apic_base.globally_enabled)
        return;

    rc = paging_map_mmio_region(boot_apic_base.physical_base, 0x1000u,
                                &mapped);
    if (rc != 0) {
        serial_write("ProsenjitOS: LAPIC uncached MMIO mapping failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; PIC/PIT retained\n");
        return;
    }

    {
        volatile uint32_t *registers = (volatile uint32_t *)(uintptr_t)mapped;
        /* Also quiesce firmware-enabled SVR before the read-only probe. */
        registers[0x0F0u / sizeof(uint32_t)] &=
            ~(uint32_t)(1u << 8);
        __asm__ volatile ("mfence" ::: "memory");
        if ((registers[0x0F0u / sizeof(uint32_t)] & (1u << 8)) != 0u) {
            paging_unmap_mmio_region(mapped, 0x1000u);
            serial_write("ProsenjitOS: LAPIC software delivery could not be disabled before initialization; PIC/PIT retained\n");
            return;
        }
        id_register = registers[0x20u / sizeof(uint32_t)];
        version_register = registers[0x30u / sizeof(uint32_t)];
        __asm__ volatile ("" ::: "memory");
    }

    rc = pros_apic_decode_lapic_registers(id_register, version_register,
                                          &boot_lapic_info);
    if (rc != PROS_APIC_OK ||
        !apic_madt_contains_bsp_id(boot_lapic_info.apic_id)) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        serial_write("ProsenjitOS: LAPIC ID/version or BSP MADT identity validation failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; PIC/PIT retained\n");
        return;
    }

    {
        volatile uint32_t *registers = (volatile uint32_t *)(uintptr_t)mapped;
        rc = pros_apic_lapic_initialize(registers,
                                        boot_lapic_info.max_lvt_entry,
                                        PROS_APIC_VECTOR_SPURIOUS,
                                        PROS_APIC_VECTOR_ERROR);
        if (rc != PROS_APIC_OK) {
            paging_unmap_mmio_region(mapped, 0x1000u);
            serial_write("ProsenjitOS: LAPIC safe initialization rejected rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; PIC/PIT retained\n");
            return;
        }
        boot_lapic_mmio = registers;
    }

    /*
     * Publish only a validated xAPIC-mode CPU candidate registry. This is
     * discovery/lifecycle metadata, not AP startup: INIT/SIPI and per-CPU
     * architectural state remain disabled until their own implementation
     * and multi-vCPU validation are complete. x2APIC-format entries are
     * deliberately rejected while the active backend is xAPIC-only.
     */
    {
        int topology_rc = pros_cpu_topology_build(
            &boot_acpi_madt, boot_lapic_info.apic_id, 0u,
            &boot_cpu_topology);
        int runtime_rc = topology_rc == PROS_CPU_TOPOLOGY_OK ?
            pros_cpu_runtime_init(&boot_cpu_runtime, &boot_cpu_topology) :
            PROS_CPU_RUNTIME_EINVAL;
        int local_rc = runtime_rc == PROS_CPU_RUNTIME_OK ?
            pros_cpu_local_init(&boot_cpu_local_registry, &boot_cpu_topology) :
            PROS_CPU_LOCAL_EINVAL;
        int arch_rc = PROS_CPU_ARCH_EINVAL;

        if (topology_rc == PROS_CPU_TOPOLOGY_OK &&
            runtime_rc == PROS_CPU_RUNTIME_OK &&
            local_rc == PROS_CPU_LOCAL_OK) {
            struct pros_cpu_local *bsp =
                &boot_cpu_local_registry.cpus[boot_cpu_topology.bsp_index];
            struct pros_cpu_local *current_cpu =
                kernel_cpu_current_local();

            /*
             * Cross-check the hardware ID register against the online
             * registry before preparing the BSP's private descriptor image.
             * The shared accessor is the scheduler/architecture boundary;
             * it does not infer identity from GS_BASE.
             */
            if (!current_cpu || current_cpu != bsp ||
                pros_segment_state_init_cpu(bsp) != PROS_SEGMENT_STATE_OK) {
                arch_rc = PROS_CPU_ARCH_EFORMAT;
            } else {
                arch_rc = pros_cpu_arch_prepare(
                    &boot_cpu_arch_states[boot_cpu_topology.bsp_index], bsp,
                    (uint64_t)(uintptr_t)stack_top,
                    (uint64_t)(uintptr_t)ist1_stack_top,
                    (uint64_t)(uintptr_t)ist2_stack_top,
                    (uint64_t)(uintptr_t)ist3_stack_top);
                if (arch_rc == PROS_CPU_ARCH_OK)
                    bsp->bootstrap_stack_top = bsp->kernel_stack_top;
            }

            /*
             * Prepare private, page-aligned kernel/IST stacks and GDT/TSS
             * images for every discovered AP. Verify the complete stack
             * mappings are present, supervisor-writable and NX before
             * embedding their tops in a TSS. This remains memory preparation:
             * no AP is started, no privileged descriptor load is executed,
             * and AP lifecycle state remains DISCOVERED/offline.
             */
            for (uint32_t cpu_index = 0u;
                 arch_rc == PROS_CPU_ARCH_OK &&
                 cpu_index < boot_cpu_topology.count; ++cpu_index) {
                struct pros_cpu_local *cpu =
                    &boot_cpu_local_registry.cpus[cpu_index];
                if (cpu_index == boot_cpu_topology.bsp_index)
                    continue;
                if (cpu->is_bsp != 0u ||
                    __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
                    pros_cpu_runtime_state(&boot_cpu_runtime, cpu_index) !=
                        PROS_CPU_DISCOVERED) {
                    arch_rc = PROS_CPU_ARCH_EFORMAT;
                    break;
                }
                uint64_t stack_tops[PROS_CPU_AP_STACK_COUNT];
                for (uint32_t stack_index = 0u;
                     stack_index < PROS_CPU_AP_STACK_COUNT; ++stack_index) {
                    stack_tops[stack_index] = (uint64_t)(uintptr_t)
                        &boot_cpu_ap_stacks[cpu_index][stack_index]
                            [PROS_CPU_AP_STACK_BYTES];
                    if (!boot_cpu_ap_stack_is_kernel_rw_nx(
                            stack_tops[stack_index])) {
                        arch_rc = PROS_CPU_ARCH_EADDRESS;
                        break;
                    }
                }
                if (arch_rc != PROS_CPU_ARCH_OK)
                    break;
                arch_rc = pros_cpu_arch_prepare(
                    &boot_cpu_arch_states[cpu_index], cpu,
                    stack_tops[0], stack_tops[1],
                    stack_tops[2], stack_tops[3]);
                if (arch_rc == PROS_CPU_ARCH_OK)
                    cpu->bootstrap_stack_top = cpu->kernel_stack_top;
            }

            /*
             * Publish only immutable IDT image metadata for every discovered
             * CPU slot. This does not load an AP IDT or mark an AP online;
             * AP startup remains gated until INIT/SIPI and privileged entry
             * sequencing are implemented and validated.
             */
            for (uint32_t cpu_index = 0u;
                 arch_rc == PROS_CPU_ARCH_OK &&
                 cpu_index < boot_cpu_topology.count; ++cpu_index) {
                struct idt_pointer cpu_idtr;
                struct pros_cpu_local *cpu =
                    &boot_cpu_local_registry.cpus[cpu_index];
                if (pros_cpu_idt_get_pointer(cpu_index, &cpu_idtr) != 0) {
                    arch_rc = PROS_CPU_ARCH_EFORMAT;
                    break;
                }
                cpu->idt_base = cpu_idtr.base;
                cpu->idt_limit = cpu_idtr.limit;
            }

            if (arch_rc == PROS_CPU_ARCH_OK) {
                for (uint32_t cpu_index = 0u;
                     cpu_index < boot_cpu_topology.count; ++cpu_index) {
                    const struct pros_cpu_local *cpu =
                        &boot_cpu_local_registry.cpus[cpu_index];
                    if (pros_cpu_arch_validate(
                            &boot_cpu_arch_states[cpu_index], cpu) !=
                        PROS_CPU_ARCH_OK) {
                        arch_rc = PROS_CPU_ARCH_EFORMAT;
                        break;
                    }
                    if (cpu_index != boot_cpu_topology.bsp_index &&
                        (cpu->kernel_stack_top == 0u ||
                         cpu->ist1_stack_top == 0u ||
                         cpu->ist2_stack_top == 0u ||
                         cpu->ist3_stack_top == 0u ||
                         __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
                         pros_cpu_runtime_state(&boot_cpu_runtime, cpu_index) !=
                             PROS_CPU_DISCOVERED)) {
                        arch_rc = PROS_CPU_ARCH_EFORMAT;
                        break;
                    }
                }
            }
            if (arch_rc == PROS_CPU_ARCH_OK &&
                pros_cpu_local_validate(&boot_cpu_local_registry) !=
                    PROS_CPU_LOCAL_OK)
                arch_rc = PROS_CPU_ARCH_EFORMAT;

            /* Exercise the actual privileged SWAPGS/NMI path and per-thread
             * FS/GS save/restore only after IDT, TSS and BSP CPU-local state
             * have all been installed. */
            if (arch_rc == PROS_CPU_ARCH_OK &&
                (pros_segment_state_selftest(bsp) != PROS_SEGMENT_STATE_OK ||
                 pros_segment_state_thread_switch_selftest() !=
                    PROS_SEGMENT_STATE_OK ||
                 pros_segment_state_validate_kernel_context() !=
                    PROS_SEGMENT_STATE_OK))
                arch_rc = PROS_CPU_ARCH_EFORMAT;
        }

        if (topology_rc == PROS_CPU_TOPOLOGY_OK &&
            runtime_rc == PROS_CPU_RUNTIME_OK &&
            local_rc == PROS_CPU_LOCAL_OK &&
            arch_rc == PROS_CPU_ARCH_OK) {
            __atomic_store_n(
                &boot_cpu_local_registry.cpus[
                    boot_cpu_topology.bsp_index].ipi_ready,
                1u, __ATOMIC_RELEASE);
            serial_write("ProsenjitOS: BSP kernel GS_BASE initialized and FSGSBASE disabled\n");
            serial_write("ProsenjitOS: SWAPGS round-trip and vector-2 paranoid NMI selftest passed\n");
            serial_write("ProsenjitOS: per-thread FS_BASE/KERNEL_GS_BASE scheduler transition selftest passed\n");
            serial_write("ProsenjitOS: CPU lifecycle/local registries and private GDT/TSS/IDT metadata prepared; candidates=");
            serial_hex64(boot_cpu_topology.count);
            serial_write("; online=");
            serial_hex64(pros_cpu_runtime_online_count(&boot_cpu_runtime));
            serial_write("; AP private stack sets prepared=");
            serial_hex64(boot_cpu_topology.count - 1u);
            serial_write("; APs remain offline; INIT/SIPI remains gated\n");
        } else {
            serial_write("ProsenjitOS: CPU topology/lifecycle/local registry rejected; AP startup remains gated; topology rc=");
            serial_hex64((uint64_t)(int64_t)topology_rc);
            serial_write("; runtime rc=");
            serial_hex64((uint64_t)(int64_t)runtime_rc);
            serial_write("; local rc=");
            serial_hex64((uint64_t)(int64_t)local_rc);
            serial_write("; arch rc=");
            serial_hex64((uint64_t)(int64_t)arch_rc);
            serial_write("\n");
        }
    }

    serial_write("ProsenjitOS: LAPIC ID/version validated; LVTs masked; SVR enabled; APIC ID=");
    serial_hex64(boot_lapic_info.apic_id);
    serial_write("; version=");
    serial_hex64(boot_lapic_info.version);
    serial_write("; max LVT=");
    serial_hex64(boot_lapic_info.max_lvt_entry);
    serial_write("; initialization readback passed; EOI handlers armed\n");
}

static void apic_probe_boot_ioapics(void)
{
    uint32_t redirection_counts[PROS_ACPI_MADT_MAX_IOAPICS] = {0u};
    uint32_t mapped_count = 0u;
    int rc;

    if (boot_ioapic_count != 0u || boot_ioapic_routes_masked)
        return;
    if (boot_acpi_madt.ioapic_count == 0u ||
        boot_acpi_madt.ioapic_count > PROS_ACPI_MADT_MAX_IOAPICS) {
        serial_write("ProsenjitOS: MADT has no usable IOAPIC entries; PIC/PIT retained\n");
        return;
    }

    for (uint32_t i = 0u; i < boot_acpi_madt.ioapic_count; ++i) {
        rc = pros_apic_probe_ioapic(&boot_acpi_madt.ioapics[i],
                                    &boot_ioapic_probes[i]);
        if (rc != PROS_APIC_OK) {
            for (uint32_t j = 0u; j < mapped_count; ++j)
                pros_apic_unmap_ioapic(&boot_ioapic_probes[j]);
            serial_write("ProsenjitOS: IOAPIC read-only probe failed index=");
            serial_hex64(i);
            serial_write(" rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; all acquired IOAPIC mappings rolled back\n");
            return;
        }
        redirection_counts[i] = boot_ioapic_probes[i].redirection_count;
        ++mapped_count;
    }

    rc = pros_apic_validate_ioapic_gsi_ranges(&boot_acpi_madt,
                                               redirection_counts);
    if (rc != PROS_APIC_OK) {
        for (uint32_t i = 0u; i < mapped_count; ++i)
            pros_apic_unmap_ioapic(&boot_ioapic_probes[i]);
        serial_write("ProsenjitOS: IOAPIC GSI ownership validation failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; all acquired IOAPIC mappings rolled back\n");
        return;
    }

    for (uint32_t i = 0u; i < mapped_count; ++i) {
        rc = pros_apic_ioapic_mask_all(&boot_ioapic_probes[i]);
        if (rc != PROS_APIC_OK) {
            for (uint32_t j = 0u; j < mapped_count; ++j)
                pros_apic_unmap_ioapic(&boot_ioapic_probes[j]);
            serial_write("ProsenjitOS: IOAPIC mask-all readback failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; APIC software enable withheld; PIC/PIT retained\n");
            return;
        }
    }

    boot_ioapic_count = mapped_count;
    boot_ioapic_routes_masked = 1u;
    for (uint32_t i = 0u; i < boot_ioapic_count; ++i) {
        serial_write("ProsenjitOS: IOAPIC probe and mask-all passed; ID=");
        serial_hex64(boot_acpi_madt.ioapics[i].id);
        serial_write("; GSI base=");
        serial_hex64(boot_acpi_madt.ioapics[i].gsi_base);
        serial_write("; redirections=");
        serial_hex64(boot_ioapic_probes[i].redirection_count);
        serial_write("; version=");
        serial_hex64(boot_ioapic_probes[i].version & 0xFFu);
        serial_write("\n");
    }
    serial_write("ProsenjitOS: all MADT ISO GSIs have exactly one IOAPIC owner; every redirection entry masked and readback verified\n");
}

static int apic_disable_global_delivery(void)
{
    uint64_t value = boot_apic_base.physical_base |
        (boot_apic_base.is_bsp ? PROS_APIC_BASE_BSP : 0u);
    uint64_t verified_raw = 0u;
    int rc = pros_apic_write_base_msr(value);

    if (rc == PROS_APIC_OK)
        rc = pros_apic_read_base_msr(boot_cpu_features.has_msr,
                                     boot_cpu_features.has_apic,
                                     &verified_raw);
    if (rc != PROS_APIC_OK ||
        (verified_raw & PROS_APIC_BASE_ENABLE) != 0u ||
        (verified_raw & PROS_APIC_BASE_X2APIC) != 0u ||
        (verified_raw & PROS_APIC_BASE_ADDRESS_MASK) !=
            boot_apic_base.physical_base ||
        (verified_raw & PROS_APIC_BASE_BSP) !=
            (boot_apic_base.is_bsp ? PROS_APIC_BASE_BSP : 0u) ||
        (verified_raw & ~(PROS_APIC_BASE_ADDRESS_MASK |
                          PROS_APIC_BASE_ENABLE | PROS_APIC_BASE_X2APIC |
                          PROS_APIC_BASE_BSP)) != 0u) {
        if (rc == PROS_APIC_OK)
            rc = PROS_APIC_EBUSY;
        serial_write("ProsenjitOS: guarded APIC global-disable rollback/readback failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return rc;
    }

    boot_apic_base.globally_enabled = 0u;
    return PROS_APIC_OK;
}

static void apic_fallback_to_legacy_pic_pit(const char *reason)
{
    uint64_t flags;
    uint8_t irq0_masked = 1u;
    int rc = PROS_APIC_OK;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    if (boot_lapic_mmio && boot_apic_base.globally_enabled) {
        pros_apic_lapic_disable_delivery(
            boot_lapic_mmio, boot_lapic_info.max_lvt_entry);
        rc = apic_disable_global_delivery();
    }
    if (rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: FATAL APIC-to-PIC/PIT fallback could not disable APIC; halting rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pic_set_irq_mask(0u, 0u) != 0 ||
        pic_get_irq_mask(0u, &irq0_masked) != 0 || irq0_masked != 0u) {
        serial_write("ProsenjitOS: FATAL APIC-to-PIC/PIT fallback could not restore PIT IRQ0; halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    boot_lapic_mmio = 0;
    boot_lapic_lint0_extint_enabled = 0u;
    boot_apic_lapic_timer_scheduler_active = 0u;
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
    serial_write("ProsenjitOS: ");
    serial_write(reason ? reason : "APIC scheduler clock unavailable");
    serial_write("; legacy PIC/PIT restored with IRQ0 unmasked and IOAPIC routes masked\n");
}

static void apic_quiesce_boot_lapic(void)
{
    uint64_t mapped = 0u;
    if (!boot_apic_base.globally_enabled)
        return;
    if (paging_map_mmio_region(boot_apic_base.physical_base, 0x1000u,
                               &mapped) != 0) {
        serial_write("ProsenjitOS: could not map LAPIC to quiesce delivery after IOAPIC mask failure; attempting guarded global disable\n");
        (void)apic_disable_global_delivery();
        return;
    }
    {
        volatile uint32_t *registers = (volatile uint32_t *)(uintptr_t)mapped;
        uint8_t max_lvt = (uint8_t)(registers[0x30u / 4u] >> 16);
        pros_apic_lapic_disable_delivery(registers, max_lvt);
    }
    paging_unmap_mmio_region(mapped, 0x1000u);
    apic_disable_global_delivery();
    serial_write("ProsenjitOS: LAPIC software/global delivery disabled after IOAPIC mask failure; PIC/PIT retained\n");
}

static void apic_discover_boot_base(uint8_t physical_bits)
{
    uint64_t raw = 0u;
    uint64_t verified_raw = 0u;
    struct pros_apic_base_info decoded;
    int rc = pros_apic_read_base_msr(boot_cpu_features.has_msr,
                                     boot_cpu_features.has_apic, &raw);
    if (rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: APIC base MSR unavailable; PIC/PIT retained rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return;
    }

    rc = pros_apic_decode_base_msr(raw, boot_cpu_features.has_msr,
                                   boot_cpu_features.has_apic,
                                   physical_bits, &decoded);
    if (rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: APIC base MSR rejected rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return;
    }

    if (decoded.x2apic_enabled) {
        serial_write("ProsenjitOS: x2APIC mode detected; first milestone supports xAPIC only; PIC/PIT retained\n");
        return;
    }
    if (!decoded.is_bsp) {
        serial_write("ProsenjitOS: current processor is not identified as the BSP; LAPIC bring-up withheld\n");
        return;
    }
    if (boot_acpi_madt.cpu_count == 0u) {
        serial_write("ProsenjitOS: no validated MADT; APIC hardware routing remains disabled\n");
        return;
    }

    rc = pros_apic_validate_madt_topology(&boot_acpi_madt, physical_bits);
    if (rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: MADT APIC topology rejected rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return;
    }
    if (decoded.physical_base != boot_acpi_madt.local_apic_address) {
        serial_write("ProsenjitOS: IA32_APIC_BASE and MADT LAPIC address disagree; PIC/PIT retained\n");
        return;
    }

    boot_apic_base = decoded;

    /* If firmware left xAPIC globally enabled, first clear SVR software
     * delivery and mask every supported LVT before touching IOAPIC routes. */
    if (decoded.globally_enabled) {
        rc = apic_quiesce_enabled_lapic_before_ioapic();
        if (rc != PROS_APIC_OK) {
            serial_write("ProsenjitOS: early LAPIC quiesce failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; attempting guarded global disable; PIC/PIT retained\n");
            (void)apic_disable_global_delivery();
            return;
        }
    }

    /* Quiesce every IOAPIC redirection entry before allowing LAPIC delivery.
     * The PIC/PIT timer remains the only enabled external interrupt source. */
    apic_probe_boot_ioapics();
    if (boot_acpi_madt.ioapic_count != 0u && !boot_ioapic_routes_masked) {
        serial_write("ProsenjitOS: IOAPICs could not be fully masked; LAPIC enable withheld\n");
        apic_quiesce_boot_lapic();
        return;
    }

    if (!decoded.globally_enabled) {
        rc = pros_apic_write_base_msr(raw | PROS_APIC_BASE_ENABLE);
        if (rc != PROS_APIC_OK) {
            serial_write("ProsenjitOS: guarded xAPIC global-enable write failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("; PIC/PIT retained\n");
            return;
        }
        rc = pros_apic_read_base_msr(boot_cpu_features.has_msr,
                                     boot_cpu_features.has_apic,
                                     &verified_raw);
        if (rc != PROS_APIC_OK) {
            (void)pros_apic_write_base_msr(raw & ~PROS_APIC_BASE_ENABLE);
            serial_write("ProsenjitOS: APIC base readback failed; global-enable rollback attempted; PIC/PIT retained\n");
            return;
        }
        rc = pros_apic_decode_base_msr(verified_raw,
                                       boot_cpu_features.has_msr,
                                       boot_cpu_features.has_apic,
                                       physical_bits, &decoded);
        if (rc != PROS_APIC_OK || !decoded.globally_enabled ||
            decoded.x2apic_enabled ||
            decoded.physical_base != boot_acpi_madt.local_apic_address ||
            !decoded.is_bsp) {
            (void)pros_apic_write_base_msr(raw & ~PROS_APIC_BASE_ENABLE);
            serial_write("ProsenjitOS: APIC enable readback mismatch; global-enable rollback attempted rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            return;
        }
        boot_apic_base = decoded;
    }

    serial_write("ProsenjitOS: xAPIC base validated and globally enabled; BSP flag=");
    serial_hex64((uint64_t)boot_apic_base.is_bsp);
    serial_write("\n");
    apic_probe_boot_lapic();
    if (!boot_lapic_mmio) {
        apic_disable_global_delivery();
        serial_write("ProsenjitOS: LAPIC initialization failed; global APIC delivery disabled; IOAPIC entries stay masked\n");
    }
}


/*
 * Enable only BSP firmware-declared LINT NMI routes after IDT/IST1 and the
 * private BSP GDT/TSS are installed and validated. APs remain offline.
 */
static void apic_enable_bsp_lint_nmis(void)
{
    uint32_t bsp_uid = 0u;
    uint8_t bsp_found = 0u;
    uint64_t saved_flags;
    struct pros_cpu_local *current = 0;
    struct pros_cpu_arch_state *state;
    uint32_t configured = 0u;
    if (!boot_lapic_mmio)
        return;
    state = kernel_cpu_current_arch_state(&current);
    if (!state || !current || current->is_bsp != 1u ||
        current->apic_id != boot_lapic_info.apic_id ||
        current->idt_base == 0u || current->idt_limit != 4095u ||
        pros_cpu_arch_validate(state, current) != PROS_CPU_ARCH_OK) {
        serial_write("ProsenjitOS: BSP NMI routes withheld; IDT/IST/TSS readiness not proven\n");
        return;
    }
    for (uint32_t i = 0u; i < boot_acpi_madt.cpu_count; ++i) {
        if (boot_acpi_madt.cpus[i].apic_id == boot_lapic_info.apic_id) {
            bsp_uid = boot_acpi_madt.cpus[i].processor_uid;
            bsp_found = 1u;
            break;
        }
    }
    if (!bsp_found) {
        serial_write("ProsenjitOS: BSP NMI routes withheld; firmware UID absent from MADT\n");
        return;
    }
    /*
     * LINT0 may carry the firmware NMI reservation only after a validated
     * scheduler clock is already running on the fixed LAPIC timer vector.
     * Without that handoff, the compatibility stage keeps legacy PIC/PIT.
     */
    if (pros_acpi_madt_has_lint_nmi(&boot_acpi_madt, bsp_uid, 0u) &&
        !boot_apic_lapic_timer_scheduler_active) {
        serial_write("ProsenjitOS: BSP LINT0 NMI route deferred; no validated LAPIC scheduler clock is active\n");
        return;
    }
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(saved_flags) : : "memory");
    {
        const uint64_t before = kernel_nmi_count();
        int self_rc = pros_apic_lapic_send_nmi_self(boot_lapic_mmio, 1000000u);
        uint32_t spin_budget = 1000000u;
        while (self_rc == PROS_APIC_OK && spin_budget-- != 0u &&
               kernel_nmi_count() == before)
            __asm__ volatile ("pause" ::: "memory");
        if (self_rc != PROS_APIC_OK || kernel_nmi_count() == before) {
            __asm__ volatile ("pushq %0; popfq" : : "r"(saved_flags) : "memory", "cc");
            serial_write("ProsenjitOS: BSP self-NMI/IST1 verification failed; firmware LINT inputs remain masked rc=");
            serial_hex64((uint64_t)(int64_t)(self_rc == PROS_APIC_OK ? PROS_APIC_EBUSY : self_rc));
            serial_write("\n");
            return;
        }
    }
    for (uint8_t lint = 0u; lint < 2u; ++lint) {
        uint16_t nmi_flags = 0u;
        int found = pros_acpi_madt_find_lint_nmi(
            &boot_acpi_madt, bsp_uid, lint, &nmi_flags);
        int rc;
        if (found == 0)
            continue; /* Unspecified LINT inputs stay masked. */
        if (found < 0) {
            serial_write("ProsenjitOS: malformed/ambiguous BSP MADT NMI route; LINT remains masked\n");
            continue;
        }
        rc = pros_apic_lapic_lint_nmi_configure(
            boot_lapic_mmio, lint, nmi_flags, 1u);
        if (rc == PROS_APIC_OK)
            rc = pros_apic_lapic_lint_nmi_configure(
                boot_lapic_mmio, lint, nmi_flags, 0u);
        if (rc != PROS_APIC_OK) {
            (void)pros_apic_lapic_lint_nmi_configure(
                boot_lapic_mmio, lint, nmi_flags, 1u);
            serial_write("ProsenjitOS: BSP LINT NMI setup failed; input kept masked rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            continue;
        }
        ++configured;
    }
    __asm__ volatile ("pushq %0; popfq" : : "r"(saved_flags) : "memory", "cc");
    serial_write("ProsenjitOS: BSP firmware LINT NMI routes enabled = ");
    serial_hex64(configured);
    serial_write("; AP LINT setup deferred until AP startup\n");
}

/*
 * Select the safe bootstrap clock route. Use LINT0 ExtINT only when firmware
 * has not reserved it for NMI; otherwise retain the LAPIC for PM-timer-based
 * calibration only when a validated independent FADT timer is available.
 */
static void apic_enable_pic_extint_compat(void)
{
    uint32_t bsp_uid = 0u;
    uint8_t bsp_found = 0u;
    uint64_t flags;
    int rc;

    if (!boot_lapic_mmio)
        return;

    for (uint32_t i = 0u; i < boot_acpi_madt.cpu_count; ++i) {
        if (boot_acpi_madt.cpus[i].apic_id == boot_lapic_info.apic_id) {
            bsp_uid = boot_acpi_madt.cpus[i].processor_uid;
            bsp_found = 1u;
            break;
        }
    }
    if (!bsp_found) {
        serial_write("ProsenjitOS: PIC ExtINT compatibility withheld; BSP UID absent from MADT\n");
        return;
    }
    if (pros_acpi_madt_has_lint_nmi(&boot_acpi_madt, bsp_uid, 0u)) {
        /* Never borrow a firmware-reserved NMI pin for PIC ExtINT. If a
         * validated ACPI PM timer exists, retain the LAPIC and calibrate its
         * scheduler timer independently; otherwise use the legacy fallback. */
        boot_lapic_lint0_extint_enabled = 0u;
        if (boot_acpi_pm_timer_valid) {
            serial_write("ProsenjitOS: BSP LINT0 reserved for NMI; ExtINT withheld; FADT PM timer selected as independent LAPIC calibration reference\n");
            return;
        }
        apic_fallback_to_legacy_pic_pit(
            "BSP LINT0 reserved for NMI and no validated ACPI PM timer exists");
        return;
    }

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    rc = pros_apic_lapic_lint0_set_extint(boot_lapic_mmio);
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
    if (rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: LINT0 PIC ExtINT configuration failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; PIT forwarding unavailable\n");
        if (!boot_acpi_pm_timer_valid)
            apic_fallback_to_legacy_pic_pit(
                "LINT0 ExtINT setup failed and no validated ACPI PM timer exists");
        return;
    }

    boot_lapic_lint0_extint_enabled = 1u;
    serial_write("ProsenjitOS: LINT0 ExtINT forwarding enabled; PIC/PIT IRQ0 path preserved\n");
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

/*
 * Each logical CPU owns a page-aligned IDT image. All images start identical;
 * later CPU bring-up may load only its own image with LIDT. No AP is started
 * by this allocation/copy step.
 */
static struct idt_gate idt[PROS_CPU_TOPOLOGY_MAX_CPUS][IDT_ENTRIES]
    __attribute__((aligned(4096)));
static uint8_t idt_cpu_images_ready;
extern void idt_load(const struct idt_pointer *ptr);
extern void isr128(void);
extern void isr32(void);
extern void isr254(void);
extern void isr255(void);
extern void (*apic_vector_stub_table[])(void);
extern void enter_user_mode(uint64_t entry, uint64_t stack_top, uint64_t initial_handle);
extern void cpu_load_tss(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern char ist1_stack_top[];
extern char ist2_stack_top[];
extern char ist3_stack_top[];
extern void thread_start_trampoline(void);
extern void user_test_entry(void);

struct gdtr_snapshot {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

extern int cpu_load_private_gdt_tss(const struct gdtr_snapshot *gdtr,
                                    uint16_t selector);

/*
 * Install only the executing BSP's already-validated private GDT/TSS.
 * APs remain offline; this path does not touch GS_BASE or IDT entry protocol.
 */
int kernel_cpu_install_current_arch(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    struct pros_cpu_local *cpu = 0;
    struct pros_cpu_arch_state *state = kernel_cpu_current_arch_state(&cpu);
    int rc;
    if (!state || !cpu) { rc = -10; goto out; }
    if (cpu->is_bsp != 1u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 1u ||
        cpu->gdt_limit != sizeof(state->gdt) - 1u ||
        cpu->tss_selector != PROS_CPU_ARCH_TSS_SELECTOR ||
        pros_cpu_arch_validate(state, cpu) != PROS_CPU_ARCH_OK) {
        rc = -11; goto out;
    }
    {
        const struct gdtr_snapshot gdtr = {
            .limit = cpu->gdt_limit, .base = cpu->gdt_base
        };
        if (cpu_load_private_gdt_tss(&gdtr, cpu->tss_selector) != 0) {
            rc = -12; goto out;
        }
    }
    if (pros_cpu_arch_validate(state, cpu) != PROS_CPU_ARCH_OK) {
        rc = -13; goto out;
    }
    __atomic_store_n(&boot_cpu_arch_live, 1u, __ATOMIC_RELEASE);
    {
        const uint64_t initial_rsp0 = state->tss.rsp0;
        if (kernel_cpu_get_kernel_stack() == initial_rsp0 &&
            kernel_cpu_set_kernel_stack(0u) != 0 &&
            kernel_cpu_get_kernel_stack() == initial_rsp0 &&
            kernel_cpu_set_kernel_stack(initial_rsp0) == 0 &&
            kernel_cpu_get_kernel_stack() == initial_rsp0)
            rc = 0;
        else {
            __atomic_store_n(&boot_cpu_arch_live, 0u, __ATOMIC_RELEASE);
            rc = -14;
        }
    }
out:
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
    return rc;
}

/*
 * First-stage AP C entry. This installs only the target CPU's private GDT/TSS,
 * IDT and local-APIC software-enable state. It deliberately does NOT publish
 * the AP online, enable interrupts, start its scheduler, or return to work.
 * The trampoline halts the AP after this function returns.
 */
__attribute__((noreturn))
void kernel_ap_entry(struct pros_ap_startup_mailbox *mailbox,
                     uint64_t observed_apic_id, uint64_t logical_id)
{
    struct pros_cpu_local *cpu = 0;
    struct pros_cpu_arch_state *arch = 0;
    struct gdtr_snapshot gdtr;
    struct pros_apic_lapic_info apic_info;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) loaded_idtr;
    struct gdtr_snapshot loaded_gdtr;
    uint16_t loaded_tr = 0u;
    uint32_t apic_base_msr_low = 0u;
    uint32_t apic_base_msr_high = 0u;
    uint64_t apic_base_msr;
    uint64_t mailbox_address = (uint64_t)(uintptr_t)mailbox;
    uint64_t trampoline_page = mailbox_address &
        ~((uint64_t)PROS_AP_STARTUP_PAGE_BYTES - 1u);
    uint32_t apic_id = (uint32_t)observed_apic_id;
    int rc = PROS_AP_STARTUP_EINVAL;

    __asm__ volatile ("cli" ::: "memory");
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 1u, __ATOMIC_RELEASE);
#endif
    if (!mailbox || observed_apic_id > UINT32_MAX ||
        logical_id > UINT32_MAX || !boot_lapic_mmio ||
        !boot_cpu_local_registry.count ||
        logical_id >= boot_cpu_local_registry.count ||
        mailbox->logical_id != (uint32_t)logical_id ||
        mailbox->target_apic_id != apic_id)
        goto failed;

    rc = pros_ap_startup_mailbox_validate(
        mailbox, mailbox_address, trampoline_page, &boot_cpu_runtime,
        &boot_cpu_local_registry, boot_cpu_arch_states,
        (uint64_t)(uintptr_t)kernel_ap_entry);
    if (rc != PROS_AP_STARTUP_OK)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 2u, __ATOMIC_RELEASE);
#endif

    /*
     * IA32_APIC_BASE is per-CPU. The trampoline proved the AP advertises
     * MSR/APIC support and enabled xAPIC mode; now prove its physical base is
     * exactly the BSP-validated mapping before dereferencing the MMIO window.
     */
    __asm__ volatile ("rdmsr"
                      : "=a"(apic_base_msr_low), "=d"(apic_base_msr_high)
                      : "c"(0x1Bu));
    apic_base_msr = ((uint64_t)apic_base_msr_high << 32) |
                    apic_base_msr_low;
    if (!boot_apic_base.globally_enabled || boot_apic_base.x2apic_enabled ||
        (apic_base_msr & ~0xFFFULL) != boot_apic_base.physical_base ||
        (apic_base_msr & (1ULL << 11)) == 0u ||
        (apic_base_msr & ((1ULL << 10) | (1ULL << 8))) != 0u)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 3u, __ATOMIC_RELEASE);
#endif

    cpu = &boot_cpu_local_registry.cpus[(uint32_t)logical_id];
    arch = pros_cpu_arch_state_for_cpu(
        cpu, boot_cpu_arch_states, boot_cpu_local_registry.count);
    if (!arch || cpu->is_bsp != 0u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        pros_apic_decode_lapic_registers(
            boot_lapic_mmio[0x20u / sizeof(uint32_t)],
            boot_lapic_mmio[0x30u / sizeof(uint32_t)],
            &apic_info) != PROS_APIC_OK ||
        apic_info.apic_id != apic_id)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 4u, __ATOMIC_RELEASE);
#endif

    if (pros_ap_startup_mailbox_transition(
            mailbox, PROS_AP_STARTUP_STATE_PREPARED,
            PROS_AP_STARTUP_STATE_ENTERED) != PROS_AP_STARTUP_OK)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 5u, __ATOMIC_RELEASE);
#endif

    gdtr.limit = cpu->gdt_limit;
    gdtr.base = cpu->gdt_base;
    if (cpu_load_private_gdt_tss(&gdtr, cpu->tss_selector) != 0)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 6u, __ATOMIC_RELEASE);
#endif

    idtr.limit = cpu->idt_limit;
    idtr.base = cpu->idt_base;
    __asm__ volatile ("lidt %0" : : "m"(idtr) : "memory");

    __asm__ volatile ("sgdt %0" : "=m"(loaded_gdtr));
    __asm__ volatile ("sidt %0" : "=m"(loaded_idtr));
    __asm__ volatile ("str %0" : "=r"(loaded_tr));
    if (loaded_gdtr.limit != gdtr.limit ||
        loaded_gdtr.base != gdtr.base ||
        loaded_idtr.limit != idtr.limit ||
        loaded_idtr.base != idtr.base ||
        loaded_tr != cpu->tss_selector ||
        pros_cpu_arch_validate(arch, cpu) != PROS_CPU_ARCH_OK)
        goto failed;

    /* Every AP must install its own kernel GS record before it can report
     * READY. The AP remains offline and interrupts/scheduling stay disabled. */
    if (pros_segment_state_init_cpu(cpu) != PROS_SEGMENT_STATE_OK)
        goto failed;
    {
        uint64_t ap_gs, ap_fs, ap_user_gs;
        pros_segment_state_read_bases(&ap_gs, &ap_fs, &ap_user_gs);
        if (ap_gs != cpu->self || ap_fs != 0u || ap_user_gs != 0u)
            goto failed;
    }
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    serial_write("ProsenjitOS: AP-local kernel GS_BASE initialized; logical CPU = ");
    serial_hex64(logical_id);
    serial_write("\n");
    __atomic_store_n(&boot_ap_startup_debug_stage, 7u, __ATOMIC_RELEASE);
#endif

    if (pros_apic_lapic_initialize(
            boot_lapic_mmio, apic_info.max_lvt_entry,
            PROS_APIC_VECTOR_SPURIOUS, PROS_APIC_VECTOR_ERROR) !=
        PROS_APIC_OK)
        goto failed;
    __atomic_store_n(&cpu->ipi_ready, 1u, __ATOMIC_RELEASE);
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 8u, __ATOMIC_RELEASE);
#endif

    if (pros_ap_startup_mailbox_transition(
            mailbox, PROS_AP_STARTUP_STATE_ENTERED,
            PROS_AP_STARTUP_STATE_READY) != PROS_AP_STARTUP_OK)
        goto failed;
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    __atomic_store_n(&boot_ap_startup_debug_stage, 9u, __ATOMIC_RELEASE);

    /*
     * Exercise this AP's private LAPIC timer gate with one real one-shot
     * interrupt. The callback updates only this CPU's timer clock; one tick
     * must not trigger scheduler preemption (the policy is every tenth tick).
     * This test-only path never publishes AP online state or a current thread.
     */
    {
        uint64_t tick_before = __atomic_load_n(
            &cpu->timer_local_tick_count, __ATOMIC_ACQUIRE);
        uint64_t eoi_before = __atomic_load_n(
            &cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE);
        uint32_t timer_budget = 500000000u;
        int timer_rc = pros_apic_lapic_timer_configure(
            boot_lapic_mmio, PROS_APIC_VECTOR_TIMER, 0u, 3u, 200000u);
        if (timer_rc == PROS_APIC_OK)
            timer_rc = pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u);
        if (timer_rc == PROS_APIC_OK) {
            __asm__ volatile ("sti" ::: "memory");
            while (timer_budget-- != 0u &&
                   __atomic_load_n(&cpu->timer_local_tick_count,
                                   __ATOMIC_ACQUIRE) == tick_before)
                __asm__ volatile ("pause" ::: "memory");
            __asm__ volatile ("cli" ::: "memory");
        }
        {
            int stop_rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
            if (timer_rc == PROS_APIC_OK && stop_rc != PROS_APIC_OK)
                timer_rc = stop_rc;
        }
        if (timer_rc == PROS_APIC_OK &&
            __atomic_load_n(&cpu->timer_local_tick_count,
                            __ATOMIC_ACQUIRE) == tick_before + 1u &&
            __atomic_load_n(&cpu->lapic_timer_eoi_count,
                            __ATOMIC_ACQUIRE) == eoi_before + 1u &&
            timer_should_preempt() == 0 &&
            __atomic_load_n(&cpu->timer_last_preempt_tick,
                            __ATOMIC_ACQUIRE) == tick_before + 1u &&
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) == 0u &&
            cpu->current_thread == 0u && cpu->current_process == 0u) {
            __atomic_store_n(&cpu->ap_timer_test_state, 1u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&cpu->ap_timer_test_state, 2u, __ATOMIC_RELEASE);
        }
    }
#endif

    /*
     * Production APs remain interrupt-disabled and unschedulable here.
     * Only the dedicated QEMU test image enables maskable fixed IPIs, so it
     * can prove this AP's private IDT/GS/LAPIC entry and EOI path.
     */
    __asm__ volatile ("" : : : "memory");
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
#else
    for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
#endif

failed:
    if (mailbox) {
        uint32_t state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
        if (state == PROS_AP_STARTUP_STATE_PREPARED)
            (void)pros_ap_startup_mailbox_transition(
                mailbox, PROS_AP_STARTUP_STATE_PREPARED,
                PROS_AP_STARTUP_STATE_FAILED);
        else if (state == PROS_AP_STARTUP_STATE_ENTERED)
            (void)pros_ap_startup_mailbox_transition(
                mailbox, PROS_AP_STARTUP_STATE_ENTERED,
                PROS_AP_STARTUP_STATE_FAILED);
    }
    if (boot_cpu_runtime.topology.count &&
        logical_id < boot_cpu_runtime.topology.count)
        (void)pros_cpu_runtime_mark_failed(
            &boot_cpu_runtime, (uint32_t)logical_id);
    for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
}

#if defined(PROS_AP_STARTUP_QEMU_TEST)
#define AP_STARTUP_QEMU_ICR_SPIN_BUDGET 100000u
/* Implemented by the fixed-IPI transport below; used by the QEMU AP fixture. */
static int kernel_tlb_shootdown_test_mask(uint64_t target_mask,
                                          uint64_t virtual_address);

static volatile uint32_t ap_startup_qemu_wait_calls;

static int ap_startup_qemu_send_init(
    void *context, uint32_t destination_apic_id, uint8_t asserted)
{
    int rc;
    (void)context;
    serial_write(asserted ?
        "ProsenjitOS: AP-QEMU INIT assert callback begin\n" :
        "ProsenjitOS: AP-QEMU INIT deassert callback begin\n");
    if (!boot_lapic_mmio)
        return -1;
    rc = pros_apic_lapic_send_init(
        boot_lapic_mmio, destination_apic_id, asserted,
        AP_STARTUP_QEMU_ICR_SPIN_BUDGET) == PROS_APIC_OK ? 0 : -1;
    serial_write(rc == 0 ?
        "ProsenjitOS: AP-QEMU INIT callback complete\n" :
        "ProsenjitOS: AP-QEMU INIT callback failed\n");
    return rc;
}

static int ap_startup_qemu_send_sipi(
    void *context, uint32_t destination_apic_id, uint8_t startup_vector)
{
    int rc;
    (void)context;
    serial_write("ProsenjitOS: AP-QEMU SIPI callback begin\n");
    if (!boot_lapic_mmio)
        return -1;
    rc = pros_apic_lapic_send_startup(
        boot_lapic_mmio, destination_apic_id, startup_vector,
        AP_STARTUP_QEMU_ICR_SPIN_BUDGET) == PROS_APIC_OK ? 0 : -1;
    serial_write(rc == 0 ?
        "ProsenjitOS: AP-QEMU SIPI callback complete\n" :
        "ProsenjitOS: AP-QEMU SIPI callback failed\n");
    return rc;
}

static int ap_startup_qemu_wait_us(void *context, uint32_t microseconds)
{
    uint64_t flags;
    int rc;
    uint32_t call_number;
    (void)context;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    call_number = __atomic_add_fetch(&ap_startup_qemu_wait_calls, 1u,
                                     __ATOMIC_RELAXED);
    if (call_number <= 4u) {
        serial_write("ProsenjitOS: AP-QEMU PM wait begin us=");
        serial_hex64(microseconds);
        serial_write("\n");
    }
    if ((flags & (1ULL << 9)) != 0u)
        return -1;

    /*
     * The first two protocol delays occur before SIPI and use the validated
     * hardware PM timer. During TCG AP execution the virtual PM timer can stop
     * advancing while vCPUs are running, so the test-only post-SIPI poll uses
     * a bounded PAUSE loop. Production startup continues to use its hardware
     * timer callback.
     */
    if (call_number <= 2u) {
        if (!boot_acpi_pm_timer_valid)
            return -1;
        rc = acpi_pm_timer_wait_us(microseconds);
        if (rc != 0) {
            serial_write("ProsenjitOS: AP-QEMU PM wait failed us=");
            serial_hex64(microseconds);
            serial_write("\n");
        } else if (call_number <= 4u) {
            serial_write("ProsenjitOS: AP-QEMU PM wait complete\n");
        }
        return rc;
    }

    if (microseconds > 10000u)
        return -1;
    {
        const uint64_t iterations = (uint64_t)microseconds * 3000ULL;
        for (uint64_t i = 0u; i < iterations; ++i)
            __asm__ volatile ("nop" ::: "memory");
    }
    if (call_number <= 4u)
        serial_write("ProsenjitOS: AP-QEMU bounded TCG delay complete\n");
    return 0;
}

/*
 * Test-only hardware activation. It starts exactly one AP, waits for the
 * C-entry READY handshake, and verifies that the AP remains offline. Normal
 * production builds do not compile or call this path.
 */
/*
 * Hold every AP simultaneously in its private NMI/IST context. A single
 * sequential NMI check proves delivery but not cross-CPU concurrency; this
 * barrier requires all discovered APs to enter before any may leave.
 */
static int ap_startup_qemu_nmi_rendezvous(uint32_t count)
{
    uint64_t expected_mask = 0u;
    uint64_t before[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint32_t bsp_index = boot_cpu_runtime.topology.bsp_index;
    uint32_t spin_budget = 50000000u;
    struct pros_cpu_local *bsp;

    if (!boot_lapic_mmio || count < 2u ||
        count > PROS_CPU_TOPOLOGY_MAX_CPUS || count > 64u ||
        bsp_index >= count)
        return PROS_AP_STARTUP_ESTATE;
    bsp = &boot_cpu_local_registry.cpus[bsp_index];
    if (bsp->is_bsp == 0u ||
        __atomic_load_n(&bsp->online, __ATOMIC_ACQUIRE) == 0u)
        return PROS_AP_STARTUP_ESTATE;

    uint64_t bsp_before = __atomic_load_n(
        &bsp->nmi_entry_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        if (cpu->logical_id != i || cpu->is_bsp != 0u ||
            cpu->apic_id >= 0xFFu ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            pros_cpu_runtime_state(&boot_cpu_runtime, i) !=
                PROS_CPU_STARTING ||
            cpu->current_thread != 0u || cpu->current_process != 0u)
            return PROS_AP_STARTUP_ESTATE;
        before[i] = __atomic_load_n(
            &cpu->nmi_entry_count, __ATOMIC_ACQUIRE);
        expected_mask |= 1ULL << i;
    }
    if (expected_mask == 0u)
        return PROS_AP_STARTUP_ESTATE;

    __atomic_store_n(&boot_ap_nmi_rendezvous_arrived, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_nmi_rendezvous_completed, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_nmi_rendezvous_release, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_nmi_rendezvous_active, 1u,
                     __ATOMIC_RELEASE);

    /* Send every IPI before waiting: earlier APs remain inside NMI while the
     * BSP delivers the remaining IPIs to their distinct physical APIC IDs. */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        int send_rc = pros_apic_lapic_send_nmi(
            boot_lapic_mmio, cpu->apic_id, 100000u);
        if (send_rc != PROS_APIC_OK) {
            __atomic_store_n(&boot_ap_nmi_rendezvous_release, 1u,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&boot_ap_nmi_rendezvous_active, 0u,
                             __ATOMIC_RELEASE);
            return PROS_AP_STARTUP_ESTATE;
        }
    }

    while (spin_budget-- != 0u &&
           (__atomic_load_n(&boot_ap_nmi_rendezvous_arrived,
                            __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        __asm__ volatile ("pause" ::: "memory");

    if ((__atomic_load_n(&boot_ap_nmi_rendezvous_arrived,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask ||
        __atomic_load_n(&bsp->nmi_entry_count, __ATOMIC_ACQUIRE) !=
            bsp_before) {
        __atomic_store_n(&boot_ap_nmi_rendezvous_release, 1u,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&boot_ap_nmi_rendezvous_active, 0u,
                         __ATOMIC_RELEASE);
        return PROS_AP_STARTUP_EFORMAT;
    }

    /* All APs are now simultaneously inside nmi_dispatch() on their own
     * private IST1 stacks. Release them only after the full arrival mask. */
    __atomic_store_n(&boot_ap_nmi_rendezvous_release, 1u, __ATOMIC_RELEASE);
    spin_budget = 50000000u;
    while (spin_budget-- != 0u &&
           (__atomic_load_n(&boot_ap_nmi_rendezvous_completed,
                            __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        __asm__ volatile ("pause" ::: "memory");
    __atomic_store_n(&boot_ap_nmi_rendezvous_active, 0u, __ATOMIC_RELEASE);

    if ((__atomic_load_n(&boot_ap_nmi_rendezvous_completed,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        return PROS_AP_STARTUP_EFORMAT;

    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        if (__atomic_load_n(&cpu->nmi_entry_count, __ATOMIC_ACQUIRE) !=
                before[i] + 1u ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            pros_cpu_runtime_state(&boot_cpu_runtime, i) !=
                PROS_CPU_STARTING ||
            cpu->current_thread != 0u || cpu->current_process != 0u)
            return PROS_AP_STARTUP_EFORMAT;
    }

    serial_write("ProsenjitOS: AP-QEMU concurrent directed NMI rendezvous passed; all AP callbacks overlapped; APs remain offline\n");
    return PROS_AP_STARTUP_OK;
}

/*
 * Test-only concurrent maskable fixed-IPI rendezvous. All APs must be
 * interrupt-enabled in their private bootstrap loops and simultaneously enter
 * the fixed IPI callback before the BSP releases any of them.
 */
static int ap_startup_qemu_ipi_rendezvous(uint32_t count)
{
    uint64_t expected_mask = 0u;
    uint64_t before_entries[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t before_eois[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint32_t bsp_index = boot_cpu_runtime.topology.bsp_index;
    uint32_t spin_budget = 50000000u;
    struct pros_cpu_local *bsp;

    if (!boot_lapic_mmio || count < 2u ||
        count > PROS_CPU_TOPOLOGY_MAX_CPUS || count > 64u ||
        bsp_index >= count)
        return PROS_AP_STARTUP_ESTATE;
    bsp = &boot_cpu_local_registry.cpus[bsp_index];
    if (bsp->is_bsp == 0u ||
        __atomic_load_n(&bsp->online, __ATOMIC_ACQUIRE) == 0u)
        return PROS_AP_STARTUP_ESTATE;

    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        if (cpu->logical_id != i || cpu->is_bsp != 0u ||
            cpu->apic_id >= 0xFFu ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            pros_cpu_runtime_state(&boot_cpu_runtime, i) !=
                PROS_CPU_STARTING ||
            cpu->current_thread != 0u || cpu->current_process != 0u)
            return PROS_AP_STARTUP_ESTATE;
        before_entries[i] = __atomic_load_n(
            &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
        before_eois[i] = __atomic_load_n(
            &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
        expected_mask |= 1ULL << i;
    }
    if (expected_mask == 0u)
        return PROS_AP_STARTUP_ESTATE;

    __atomic_store_n(&boot_ap_ipi_rendezvous_arrived, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_ipi_rendezvous_completed, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_ipi_rendezvous_release, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_ipi_rendezvous_active, 1u,
                     __ATOMIC_RELEASE);

    /* Dispatch all fixed IPIs before waiting. Earlier AP handlers remain
     * inside the callback until the full arrival mask is visible. */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        int send_rc = pros_apic_lapic_send_smp_ipi(
            boot_lapic_mmio, cpu->apic_id, 100000u);
        if (send_rc != PROS_APIC_OK) {
            __atomic_store_n(&boot_ap_ipi_rendezvous_release, 1u,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&boot_ap_ipi_rendezvous_active, 0u,
                             __ATOMIC_RELEASE);
            return PROS_AP_STARTUP_ESTATE;
        }
    }

    while (spin_budget-- != 0u &&
           (__atomic_load_n(&boot_ap_ipi_rendezvous_arrived,
                            __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        __asm__ volatile ("pause" ::: "memory");

    if ((__atomic_load_n(&boot_ap_ipi_rendezvous_arrived,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask) {
        __atomic_store_n(&boot_ap_ipi_rendezvous_release, 1u,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&boot_ap_ipi_rendezvous_active, 0u,
                         __ATOMIC_RELEASE);
        return PROS_AP_STARTUP_EFORMAT;
    }

    /* Every AP is simultaneously inside the real maskable vector handler. */
    __atomic_store_n(&boot_ap_ipi_rendezvous_release, 1u, __ATOMIC_RELEASE);
    spin_budget = 50000000u;
    while (spin_budget-- != 0u &&
           (__atomic_load_n(&boot_ap_ipi_rendezvous_completed,
                            __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        __asm__ volatile ("pause" ::: "memory");

    if ((__atomic_load_n(&boot_ap_ipi_rendezvous_completed,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask) {
        __atomic_store_n(&boot_ap_ipi_rendezvous_active, 0u, __ATOMIC_RELEASE);
        return PROS_AP_STARTUP_EFORMAT;
    }

    spin_budget = 50000000u;
    for (;;) {
        uint32_t pending = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
            if (i == bsp_index)
                continue;
            if (__atomic_load_n(&cpu->smp_ipi_eoi_count,
                                __ATOMIC_ACQUIRE) != before_eois[i] + 1u)
                ++pending;
        }
        if (pending == 0u)
            break;
        if (spin_budget-- == 0u) {
            __atomic_store_n(&boot_ap_ipi_rendezvous_active, 0u,
                             __ATOMIC_RELEASE);
            return PROS_AP_STARTUP_EFORMAT;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    __atomic_store_n(&boot_ap_ipi_rendezvous_active, 0u, __ATOMIC_RELEASE);

    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *cpu = &boot_cpu_local_registry.cpus[i];
        if (i == bsp_index)
            continue;
        if (__atomic_load_n(&cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE) !=
                before_entries[i] + 1u ||
            __atomic_load_n(&cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE) !=
                before_eois[i] + 1u ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            pros_cpu_runtime_state(&boot_cpu_runtime, i) !=
                PROS_CPU_STARTING ||
            cpu->current_thread != 0u || cpu->current_process != 0u)
            return PROS_AP_STARTUP_EFORMAT;
        serial_write("ProsenjitOS: AP-QEMU fixed system IPI and local EOI verified logical ID=");
        serial_hex64(i);
        serial_write("\n");
    }

    serial_write("ProsenjitOS: AP-QEMU concurrent fixed SMP IPI rendezvous passed; all AP handlers overlapped; exactly-once EOI per AP; APs remain offline\n");
    return PROS_AP_STARTUP_OK;
}

static int ap_startup_qemu_selftest(void)
{
    serial_write("ProsenjitOS: AP-QEMU self-test entered\n");
    struct pros_ap_startup_mailbox *mailbox;
    struct pros_cpu_local *cpu;
    uint64_t page = boot_sipi_page_candidate;
    uint64_t mailbox_physical;
    uint64_t cr3;
    uint32_t count = boot_cpu_runtime.topology.count;
    uint32_t started = 0u;
    int rc;

    if (page == 0u || !boot_lapic_mmio || !boot_acpi_pm_timer_valid ||
        __atomic_load_n(&boot_cpu_arch_live, __ATOMIC_ACQUIRE) == 0u ||
        count < 2u || count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        boot_cpu_runtime.topology.bsp_index >= count ||
        boot_cpu_local_registry.count != count) {
        serial_write("ProsenjitOS: AP-QEMU prerequisite check failed\n");
        return PROS_AP_STARTUP_ESTATE;
    }
    serial_write("ProsenjitOS: AP-QEMU prerequisites passed\n");

    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    mailbox_physical = page + PROS_AP_STARTUP_MAILBOX_OFFSET;
    mailbox = (struct pros_ap_startup_mailbox *)(uintptr_t)mailbox_physical;

    /*
     * Start every discovered AP serially. READY means the AP has left the
     * shared SIPI page and is parked in kernel_ap_entry(), so only then may
     * the BSP clear and reuse the single-page mailbox for the next AP.
     */
    for (uint32_t target = 0u; target < count; ++target) {
        if (target == boot_cpu_runtime.topology.bsp_index)
            continue;
        if (pros_cpu_runtime_state(&boot_cpu_runtime, target) !=
            PROS_CPU_DISCOVERED)
            continue;

        serial_write("ProsenjitOS: AP-QEMU selected logical ID=");
        serial_hex64(target);
        serial_write("\n");

        cpu = &boot_cpu_local_registry.cpus[target];
        if (cpu->is_bsp != 0u ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u)
            return PROS_AP_STARTUP_ESTATE;

        /* The prior AP is parked after READY and no longer reads this ABI. */
#if defined(PROS_AP_STARTUP_QEMU_TEST)
        __atomic_store_n(&boot_ap_startup_debug_stage, 0u, __ATOMIC_RELEASE);
#endif
        for (uint32_t byte = 0u; byte < sizeof(*mailbox); ++byte)
            ((volatile uint8_t *)mailbox)[byte] = 0u;
        __atomic_thread_fence(__ATOMIC_RELEASE);

        serial_write("ProsenjitOS: AP-QEMU mailbox preparation begin\n");
        rc = pros_ap_startup_mailbox_prepare(
            mailbox, mailbox_physical, page, &boot_cpu_runtime,
            &boot_cpu_local_registry, boot_cpu_arch_states, target, cr3,
            (uint64_t)(uintptr_t)kernel_ap_entry,
            0xA5000000ULL | (uint64_t)(target + 1u));
        if (rc != PROS_AP_STARTUP_OK) {
            serial_write("ProsenjitOS: AP-QEMU mailbox preparation failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            return rc;
        }
        serial_write("ProsenjitOS: AP-QEMU mailbox preparation complete\n");
        serial_write("ProsenjitOS: AP-QEMU validated INIT/SIPI transaction begin\n");

        rc = pros_ap_startup_start_validated(
            mailbox, mailbox_physical, page, &boot_cpu_runtime,
            &boot_cpu_local_registry, boot_cpu_arch_states,
            (uint64_t)(uintptr_t)kernel_ap_entry,
            ap_startup_qemu_send_init, ap_startup_qemu_send_sipi,
            ap_startup_qemu_wait_us, 0, 100u);
        serial_write("ProsenjitOS: AP-QEMU transaction rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write(" mailbox=");
        serial_hex64(__atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE));
        serial_write(" runtime=");
        serial_hex64(pros_cpu_runtime_state(&boot_cpu_runtime, target));
        serial_write(" AP-C-stage=");
        serial_hex64(__atomic_load_n(&boot_ap_startup_debug_stage,
                                     __ATOMIC_ACQUIRE));
        serial_write("\n");
        if (rc != PROS_AP_STARTUP_OK)
            return rc;

        if (__atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) !=
                PROS_AP_STARTUP_STATE_READY ||
            pros_cpu_runtime_state(&boot_cpu_runtime, target) !=
                PROS_CPU_STARTING ||
            __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            cpu->current_thread != 0u || cpu->current_process != 0u)
            return PROS_AP_STARTUP_ESTATE;

        ++started;
        serial_write("ProsenjitOS: AP-QEMU AP READY logical ID=");
        serial_hex64(target);
        serial_write("\n");

    }

    /*
     * The AP one-shot tests run independently while the BSP starts the rest
     * of the APs. Require one timer entry, one local EOI and no preemption on
     * each AP, while all APs remain offline with no current thread/process.
     */
    for (uint32_t target = 0u; target < count; ++target) {
        struct pros_cpu_local *target_cpu =
            &boot_cpu_local_registry.cpus[target];
        uint32_t timer_budget = 500000000u;
        if (target == boot_cpu_runtime.topology.bsp_index)
            continue;
        while (timer_budget-- != 0u &&
               __atomic_load_n(&target_cpu->ap_timer_test_state,
                               __ATOMIC_ACQUIRE) == 0u)
            __asm__ volatile ("pause" ::: "memory");
        if (__atomic_load_n(&target_cpu->ap_timer_test_state,
                            __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&target_cpu->timer_local_tick_count,
                            __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&target_cpu->timer_last_preempt_tick,
                            __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&target_cpu->lapic_timer_eoi_count,
                            __ATOMIC_ACQUIRE) != 1u ||
            __atomic_load_n(&target_cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            target_cpu->current_thread != 0u ||
            target_cpu->current_process != 0u) {
            serial_write("ProsenjitOS: ERROR AP-QEMU local LAPIC timer test failed logical ID=");
            serial_hex64(target);
            serial_write("\n");
            return PROS_AP_STARTUP_EFORMAT;
        }
        serial_write("ProsenjitOS: AP-QEMU local LAPIC timer one-shot and exactly-once EOI verified logical ID=");
        serial_hex64(target);
        serial_write("\n");
    }
    serial_write("ProsenjitOS: AP-QEMU private LAPIC timer delivery passed; APs remain offline and unscheduled\n");

    if (started == 0u || started != count - 1u) {
        serial_write("ProsenjitOS: AP-QEMU discovered AP count mismatch started=");
        serial_hex64(started);
        serial_write(" expected=");
        serial_hex64(count - 1u);
        serial_write("\n");
        return PROS_AP_STARTUP_ESTATE;
    }

    rc = ap_startup_qemu_nmi_rendezvous(count);
    if (rc != PROS_AP_STARTUP_OK) {
        serial_write("ProsenjitOS: ERROR AP-QEMU concurrent directed NMI rendezvous failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return rc;
    }
    for (uint32_t target = 0u; target < count; ++target) {
        if (target == boot_cpu_runtime.topology.bsp_index)
            continue;
        serial_write("ProsenjitOS: AP-QEMU directed NMI/IST delivery verified logical ID=");
        serial_hex64(target);
        serial_write("\n");
    }

    rc = ap_startup_qemu_ipi_rendezvous(count);
    if (rc != PROS_AP_STARTUP_OK) {
        serial_write("ProsenjitOS: ERROR AP-QEMU concurrent fixed SMP IPI rendezvous failed rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("\n");
        return rc;
    }

    /*
     * All APs remain offline, but their test-only interrupt readiness permits
     * a real directed 0x7F IPI to exercise the per-CPU TLB request/ack mailbox.
     * The requested user VA is deliberately unmapped in the kernel CR3: INVLPG
     * is harmless while still proving receiver-side service and generation ack.
     */
    {
        uint64_t target_mask =
            ((1ULL << count) - 1ULL) &
            ~(1ULL << boot_cpu_runtime.topology.bsp_index);
        uint64_t before_invalidations[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
        uint64_t before_entries[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
        uint64_t before_eois[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
        uint64_t before_generation[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
        for (uint32_t target = 0u; target < count; ++target) {
            if (target == boot_cpu_runtime.topology.bsp_index)
                continue;
            struct pros_cpu_local *cpu =
                &boot_cpu_local_registry.cpus[target];
            if (__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
                pros_cpu_runtime_state(&boot_cpu_runtime, target) !=
                    PROS_CPU_STARTING ||
                cpu->current_thread != 0u || cpu->current_process != 0u)
                return PROS_AP_STARTUP_ESTATE;
            before_invalidations[target] = __atomic_load_n(
                &cpu->tlb_ipi_invalidation_count, __ATOMIC_ACQUIRE);
            before_entries[target] = __atomic_load_n(
                &cpu->smp_ipi_entry_count, __ATOMIC_ACQUIRE);
            before_eois[target] = __atomic_load_n(
                &cpu->smp_ipi_eoi_count, __ATOMIC_ACQUIRE);
            before_generation[target] = __atomic_load_n(
                &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        }
        rc = kernel_tlb_shootdown_test_mask(
            target_mask, PROSENJIT_USER_CODE_VA);
        if (rc != PROS_TLB_SHOOTDOWN_OK) {
            serial_write("ProsenjitOS: ERROR AP-QEMU remote TLB shootdown failed rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
            return PROS_AP_STARTUP_ESTATE;
        }
        for (uint32_t target = 0u; target < count; ++target) {
            if (target == boot_cpu_runtime.topology.bsp_index)
                continue;
            struct pros_cpu_local *cpu =
                &boot_cpu_local_registry.cpus[target];
            uint64_t request = __atomic_load_n(
                &cpu->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
            uint64_t acknowledged = __atomic_load_n(
                &cpu->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
            uint32_t eoi_budget = 50000000u;
            while (eoi_budget-- != 0u &&
                   __atomic_load_n(&cpu->smp_ipi_eoi_count,
                                   __ATOMIC_ACQUIRE) != before_eois[target] + 1u)
                __asm__ volatile ("pause" ::: "memory");
            if (request == before_generation[target] ||
                acknowledged != request ||
                __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE) != 0u ||
                __atomic_load_n(&cpu->tlb_ipi_invalidation_count,
                                __ATOMIC_ACQUIRE) != before_invalidations[target] + 1u ||
                __atomic_load_n(&cpu->smp_ipi_entry_count,
                                __ATOMIC_ACQUIRE) != before_entries[target] + 1u ||
                __atomic_load_n(&cpu->smp_ipi_eoi_count,
                                __ATOMIC_ACQUIRE) != before_eois[target] + 1u ||
                __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
                cpu->current_thread != 0u || cpu->current_process != 0u)
                return PROS_AP_STARTUP_EFORMAT;
            serial_write("ProsenjitOS: AP-QEMU remote TLB generation/ack and exactly-once EOI verified logical ID=");
            serial_hex64(target);
            serial_write("\n");
        }
    }
    serial_write("ProsenjitOS: AP-QEMU remote TLB invalidation and generation ACK passed; all APs remain offline\n");

    serial_write("ProsenjitOS: AP hardware INIT/SIPI, C-entry READY, concurrent NMI/IST, fixed SMP IPI and remote TLB ACK QEMU test passed; APs started=");
    serial_hex64(started);
    serial_write("; all CPUs remain offline except BSP\n");
    return PROS_AP_STARTUP_OK;
}
#endif

/* Scheduler-facing RSP0 setter; preserve IF and update the live TSS in place. */
int kernel_cpu_set_kernel_stack(uint64_t stack_top)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) : : "memory");

    int rc;
    if (__atomic_load_n(&boot_cpu_arch_live, __ATOMIC_ACQUIRE) != 0u) {
        struct pros_cpu_local *cpu = 0;
        struct pros_cpu_arch_state *state =
            kernel_cpu_current_arch_state(&cpu);
        rc = state && cpu &&
             pros_cpu_arch_set_rsp0(state, cpu, stack_top) ==
                 PROS_CPU_ARCH_OK ? 0 : -1;
    } else {
        rc = cpu_set_kernel_stack(stack_top);
    }

    __asm__ volatile ("pushq %0; popfq"
                      : : "r"(flags) : "memory", "cc");
    return rc;
}

uint64_t kernel_cpu_get_kernel_stack(void)
{
    if (__atomic_load_n(&boot_cpu_arch_live, __ATOMIC_ACQUIRE) == 0u)
        return cpu_get_kernel_stack();

    struct pros_cpu_local *cpu = 0;
    struct pros_cpu_arch_state *state =
        kernel_cpu_current_arch_state(&cpu);
    return state && cpu ? state->tss.rsp0 : 0u;
}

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

static void idt_set_gate(uint32_t n, void (*handler)(void), uint8_t ist) {
    uint64_t addr = (uint64_t)handler;
    idt[0][n].offset_low = (uint16_t)addr;
    idt[0][n].selector = 0x08;
    idt[0][n].ist = ist & 0x07u;
    idt[0][n].type_attr = 0x8E;
    idt[0][n].offset_mid = (uint16_t)(addr >> 16);
    idt[0][n].offset_high = (uint32_t)(addr >> 32);
    idt[0][n].zero = 0;
}
void idt_init(void) {
    static void (*const handlers[IDT_ENTRIES])(void) = {
        isr0,isr1,isr2,isr3,isr4,isr5,isr6,isr7,isr8,isr9,isr10,isr11,isr12,isr13,isr14,isr15,
        isr16,isr17,isr18,isr19,isr20,isr21,isr22,isr23,isr24,isr25,isr26,isr27,isr28,isr29,isr30,isr31
    };
    for (uint32_t i = 0; i < IDT_ENTRIES; ++i) idt[0][i].type_attr = 0;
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
    for (uint32_t vector = PROS_APIC_VECTOR_FIRST_EXTERNAL;
         vector <= PROS_APIC_VECTOR_LAST_EXTERNAL; ++vector) {
        idt_set_gate(vector, apic_vector_stub_table[
                     vector - PROS_APIC_VECTOR_FIRST_EXTERNAL], 0);
    }
    /*
     * The fixed system IPI is outside the device range but uses the same
     * APIC interrupt-frame ABI and receiving-CPU EOI dispatcher. ERROR 0x4F
     * is installed by the canonical loop above, so its stub passes 0x4F (not
     * the retired legacy 0xFE value) to apic_interrupt_dispatch().
     */
    idt_set_gate(PROS_APIC_VECTOR_SMP_IPI, apic_vector_stub_table[
                 PROS_APIC_VECTOR_SMP_IPI -
                 PROS_APIC_VECTOR_FIRST_EXTERNAL], 0);
    idt_set_gate(PROS_APIC_VECTOR_SPURIOUS, isr255, 0);
    pros_apic_vector_registry_init(&boot_apic_vectors);
    /* The fixed scheduler timer vector is not dynamically allocated. Register
     * its callback up front so the dispatcher can account a real monotonic
     * tick before any future code unmasks the local timer. */
    if (pros_apic_vector_register_handler(
            &boot_apic_vectors, PROS_APIC_VECTOR_LAPIC_TIMER,
            PROS_APIC_VECTOR_OWNER_LAPIC_TIMER) != PROS_APIC_OK) {
        for (;;) __asm__ volatile ("cli; hlt");
    }
    boot_apic_handlers[PROS_APIC_VECTOR_LAPIC_TIMER] = apic_lapic_timer_dispatch;
    /* CPL3 syscall entry uses the scheduler-published per-thread RSP0.
     * Keep IST=0 so each syscall frame lives on its owning thread's kernel
     * stack rather than the shared IST1 stack. */
    idt_set_gate(128, isr128, 0);
    idt[0][128].type_attr = 0xEE;
    /*
     * Copy the fully built BSP template into every bounded logical-CPU slot.
     * Each 256-entry image is exactly one 4 KiB page and independently
     * aligned, so future LIDT operands never point into a shared IDT.
     */
    for (uint32_t cpu = 1u; cpu < PROS_CPU_TOPOLOGY_MAX_CPUS; ++cpu) {
        for (uint32_t vector = 0u; vector < IDT_ENTRIES; ++vector)
            idt[cpu][vector] = idt[0][vector];
    }

    /* Validate critical gates and every private image before loading BSP IDT. */
    if (idt[0][2].ist != 1u || idt[0][8].ist != 2u ||
        idt[0][14].ist != 3u || idt[0][128].type_attr != 0xEEu) {
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (uint32_t cpu = 1u; cpu < PROS_CPU_TOPOLOGY_MAX_CPUS; ++cpu) {
        for (uint32_t vector = 0u; vector < IDT_ENTRIES; ++vector) {
            const struct idt_gate *a = &idt[0][vector];
            const struct idt_gate *b = &idt[cpu][vector];
            if (a->offset_low != b->offset_low ||
                a->selector != b->selector || a->ist != b->ist ||
                a->type_attr != b->type_attr ||
                a->offset_mid != b->offset_mid ||
                a->offset_high != b->offset_high || a->zero != b->zero) {
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
    }

    idt_cpu_images_ready = 1u;
    struct idt_pointer ptr;
    struct idt_pointer first;
    if (pros_cpu_idt_get_pointer(0u, &first) != 0) {
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (uint32_t cpu = 0u; cpu < PROS_CPU_TOPOLOGY_MAX_CPUS; ++cpu) {
        struct idt_pointer candidate;
        if (pros_cpu_idt_get_pointer(cpu, &candidate) != 0 ||
            candidate.base != first.base + (uint64_t)cpu * 4096u ||
            candidate.limit != 4095u) {
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    struct idt_pointer invalid_probe = {0xA55Au, 0x1122334455667788ULL};
    if (pros_cpu_idt_get_pointer(PROS_CPU_TOPOLOGY_MAX_CPUS,
                                 &invalid_probe) == 0 ||
        invalid_probe.limit != 0xA55Au ||
        invalid_probe.base != 0x1122334455667788ULL) {
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ptr = first;
    idt_load(&ptr);
}

/* Return a private LIDT operand for a bounded logical CPU slot. */
int pros_cpu_idt_get_pointer(uint32_t logical_id, struct idt_pointer *out)
{
    struct idt_pointer candidate;
    if (!out || !idt_cpu_images_ready ||
        logical_id >= PROS_CPU_TOPOLOGY_MAX_CPUS)
        return -1;

    candidate.limit = (uint16_t)(sizeof(idt[logical_id]) - 1u);
    candidate.base = (uint64_t)&idt[logical_id][0];
    /*
     * The current kernel image is linked at 1 MiB and executes through the
     * low canonical identity map. Accept either architecturally canonical
     * x86-64 range; requiring the high-half range rejects the live kernel.
     */
    {
        uint64_t upper = candidate.base >> 48;
        uint8_t sign = (uint8_t)((candidate.base >> 47) & 1u);
        if ((candidate.base & 0xFFFu) != 0u ||
            candidate.limit != 4095u ||
            upper != (sign ? 0xFFFFu : 0u) ||
            candidate.base > UINT64_MAX - candidate.limit)
            return -1;
    }

    *out = candidate;
    return 0;
}
uint64_t kernel_exception_count(void) { return health_exception_count; }
uint64_t kernel_page_fault_count(void) { return health_page_fault_count; }
uint64_t kernel_recovered_page_fault_count(void) { return health_recovered_page_fault_count; }
uint64_t kernel_last_exception_vector(void) { return health_last_exception_vector; }
uint64_t kernel_last_exception_rip(void) { return health_last_exception_rip; }

/*
 * Service one receiver-owned TLB invalidation request. The sender publishes
 * the address before request_generation with release ordering; this callback
 * invalidates locally before publishing the matching acknowledgement. It
 * takes no lock and does not touch address-space metadata.
 */
static int kernel_tlb_virtual_address_valid(uint64_t virtual_address);

static uint64_t apic_smp_ipi_service_tlb(struct pros_cpu_local *cpu)
{
    uint64_t generation;
    uint64_t acknowledged;
    uint64_t virtual_address;

    if (!cpu ||
        __atomic_load_n(&cpu->tlb_ipi_busy, __ATOMIC_ACQUIRE) == 0u)
        return 0u;
    generation = __atomic_load_n(&cpu->tlb_ipi_request_generation,
                                 __ATOMIC_ACQUIRE);
    acknowledged = __atomic_load_n(&cpu->tlb_ipi_ack_generation,
                                   __ATOMIC_ACQUIRE);
    if (generation == 0u || generation == acknowledged)
        return 0u;

    virtual_address = __atomic_load_n(&cpu->tlb_ipi_virtual_address,
                                      __ATOMIC_RELAXED);
    if (!kernel_tlb_virtual_address_valid(virtual_address))
        return 0u;

    __asm__ volatile ("invlpg (%0)" : : "r"(virtual_address) : "memory");
    __atomic_fetch_add(&cpu->tlb_ipi_invalidation_count, 1u,
                       __ATOMIC_RELAXED);
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    if (cpu->is_bsp == 0u && cpu->logical_id < 64u &&
        __atomic_load_n(&boot_ap_tlb_rendezvous_active,
                        __ATOMIC_ACQUIRE) != 0u) {
        uint64_t bit = 1ULL << cpu->logical_id;
        __atomic_fetch_or(&boot_ap_tlb_rendezvous_arrived, bit,
                          __ATOMIC_RELEASE);
        while (__atomic_load_n(&boot_ap_tlb_rendezvous_release,
                               __ATOMIC_ACQUIRE) == 0u)
            __asm__ volatile ("pause" ::: "memory");
        __atomic_fetch_or(&boot_ap_tlb_rendezvous_completed, bit,
                          __ATOMIC_RELEASE);
    }
#endif
    /* The dispatcher publishes this generation only after its local EOI. */
    return generation;
}

/*
 * Invalidate one virtual page on every CPU in target_mask. A timeout leaves
 * that CPU's mailbox busy, preventing a later sender from overwriting an
 * unacknowledged request. The caller holds the owning address-space lock so
 * residency cannot be added while the snapshot is being invalidated.
 */
static int kernel_tlb_virtual_address_valid(uint64_t virtual_address)
{
    uint64_t upper = virtual_address >> 48;
    uint64_t sign = (virtual_address >> 47) & 1u;
    return virtual_address != 0u &&
           (virtual_address & 0xFFFu) == 0u &&
           upper == (sign ? 0xFFFFu : 0u);
}

/*
 * Recover a mailbox abandoned after a send error/timeout, but only after the
 * target CPU has published the exact matching generation ACK. busy=2 is an
 * exclusive recovery state; a second sender cannot steal the mailbox while
 * its abandoned generation is being retired.
 */
static int kernel_tlb_recover_abandoned_mailbox(
    struct pros_cpu_local *target)
{
    uint64_t request;
    uint64_t ack;
    uint64_t abandoned;
    uint32_t expected_busy = 1u;

    if (!target ||
        __atomic_load_n(&target->tlb_ipi_busy, __ATOMIC_ACQUIRE) != 1u)
        return PROS_TLB_SHOOTDOWN_EBUSY;

    request = __atomic_load_n(&target->tlb_ipi_request_generation,
                              __ATOMIC_ACQUIRE);
    ack = __atomic_load_n(&target->tlb_ipi_ack_generation,
                          __ATOMIC_ACQUIRE);
    abandoned = __atomic_load_n(&target->tlb_ipi_abandoned_generation,
                                __ATOMIC_ACQUIRE);
    if (abandoned == 0u || abandoned != request || ack != abandoned)
        return PROS_TLB_SHOOTDOWN_EBUSY;

    if (!__atomic_compare_exchange_n(&target->tlb_ipi_busy,
                                     &expected_busy, 2u, 0,
                                     __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return PROS_TLB_SHOOTDOWN_EBUSY;

    /* Revalidate after owning recovery state; ACK must still match exactly. */
    if (__atomic_load_n(&target->tlb_ipi_request_generation,
                        __ATOMIC_ACQUIRE) != abandoned ||
        __atomic_load_n(&target->tlb_ipi_ack_generation,
                        __ATOMIC_ACQUIRE) != abandoned ||
        __atomic_load_n(&target->tlb_ipi_abandoned_generation,
                        __ATOMIC_ACQUIRE) != abandoned) {
        __atomic_store_n(&target->tlb_ipi_busy, 1u, __ATOMIC_RELEASE);
        return PROS_TLB_SHOOTDOWN_EBUSY;
    }

    __atomic_store_n(&target->tlb_ipi_abandoned_generation, 0u,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&target->tlb_ipi_busy, 0u, __ATOMIC_RELEASE);
    return PROS_TLB_SHOOTDOWN_OK;
}

static int kernel_tlb_shootdown_mask_internal(uint64_t target_mask,
                                               uint64_t virtual_address,
                                               int allow_starting_test_cpus)
{
    struct pros_cpu_local *current = pros_segment_state_current_cpu();
    uint64_t valid_mask;
    uint64_t generation[PROS_CPU_TOPOLOGY_MAX_CPUS] = {0};
    uint64_t reserved_mask = 0u;
    uint64_t pending_mask;
    uint64_t send_failed_mask = 0u;
    uint32_t count;
    uint32_t expected_sender = 0u;
    int result = PROS_TLB_SHOOTDOWN_OK;

    if (!boot_lapic_mmio || !current ||
        current->logical_id >= 64u ||
        !kernel_tlb_virtual_address_valid(virtual_address) ||
        __atomic_load_n(&current->ipi_ready, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&current->online, __ATOMIC_ACQUIRE) == 0u)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    count = boot_cpu_local_registry.count;
    if (count == 0u || count > PROS_CPU_TOPOLOGY_MAX_CPUS || count > 64u ||
        current->logical_id >= count)
        return PROS_TLB_SHOOTDOWN_EINVAL;
    valid_mask = count == 64u ? UINT64_MAX : ((1ULL << count) - 1u);
    if ((target_mask & ~valid_mask) != 0u)
        return PROS_TLB_SHOOTDOWN_EINVAL;

    /* The caller invalidates its local translation before calling us. */
    target_mask &= ~(1ULL << current->logical_id);
    if (target_mask == 0u)
        return PROS_TLB_SHOOTDOWN_OK;

    /*
     * Two spaces may be unmapped concurrently on the BSP. Serialize the
     * multi-mailbox transaction so it can reserve every target before sending
     * any IPI; a competing caller fails closed rather than partially
     * publishing a fan-out set.
     */
    if (!__atomic_compare_exchange_n(&kernel_tlb_shootdown_sender_busy,
                                     &expected_sender, 1u, 0,
                                     __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return PROS_TLB_SHOOTDOWN_EBUSY;

    /* Preflight every target and retire only previously ACKed abandoned slots. */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *target;
        uint32_t busy_state;

        if ((target_mask & (1ULL << i)) == 0u)
            continue;
        target = &boot_cpu_local_registry.cpus[i];
        if (target->logical_id != i || target->is_bsp != 0u ||
            target->apic_id >= 0xFFu ||
            __atomic_load_n(&target->ipi_ready, __ATOMIC_ACQUIRE) == 0u) {
            result = PROS_TLB_SHOOTDOWN_EBUSY;
            goto out_unlock;
        }

        if (__atomic_load_n(&target->online, __ATOMIC_ACQUIRE) == 0u &&
            (!allow_starting_test_cpus ||
             pros_cpu_runtime_state(&boot_cpu_runtime, i) !=
                 PROS_CPU_STARTING ||
             target->current_thread != 0u ||
             target->current_process != 0u)) {
            result = PROS_TLB_SHOOTDOWN_EBUSY;
            goto out_unlock;
        }

        busy_state = __atomic_load_n(&target->tlb_ipi_busy,
                                     __ATOMIC_ACQUIRE);
        if (busy_state == 1u) {
            /*
             * A previous sender failed or timed out. Never overwrite it
             * unless the exact abandoned generation has now been ACKed.
             */
            if (kernel_tlb_recover_abandoned_mailbox(target) !=
                PROS_TLB_SHOOTDOWN_OK) {
                result = PROS_TLB_SHOOTDOWN_EBUSY;
                goto out_unlock;
            }
        } else if (busy_state != 0u) {
            result = PROS_TLB_SHOOTDOWN_EBUSY;
            goto out_unlock;
        }

        if (__atomic_load_n(&target->tlb_ipi_request_generation,
                            __ATOMIC_ACQUIRE) !=
                __atomic_load_n(&target->tlb_ipi_ack_generation,
                                __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&target->tlb_ipi_abandoned_generation,
                            __ATOMIC_ACQUIRE) != 0u) {
            result = PROS_TLB_SHOOTDOWN_EBUSY;
            goto out_unlock;
        }
    }

    /* Reserve every target mailbox before publishing any request. */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *target;
        uint32_t expected_busy = 0u;

        if ((target_mask & (1ULL << i)) == 0u)
            continue;
        target = &boot_cpu_local_registry.cpus[i];
        if (!__atomic_compare_exchange_n(&target->tlb_ipi_busy,
                                         &expected_busy, 1u, 0,
                                         __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            result = PROS_TLB_SHOOTDOWN_EBUSY;
            goto out_release_unpublished;
        }
        reserved_mask |= 1ULL << i;
    }

    /* Publish a distinct generation and VA to every target. */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *target;
        uint64_t prior_request;

        if ((target_mask & (1ULL << i)) == 0u)
            continue;
        target = &boot_cpu_local_registry.cpus[i];
        prior_request = __atomic_load_n(
            &target->tlb_ipi_request_generation, __ATOMIC_ACQUIRE);
        generation[i] = prior_request + 1u;
        if (generation[i] == 0u)
            generation[i] = 1u;
        __atomic_store_n(&target->tlb_ipi_virtual_address, virtual_address,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&target->tlb_ipi_request_generation, generation[i],
                         __ATOMIC_RELEASE);
    }

    /*
     * Send to every CPU before waiting for any ACK. Under the QEMU test flag,
     * every AP then rendezvous inside this handler after INVLPG and before ACK,
     * proving the invalidations overlap rather than merely occurring in
     * sequential AP service windows.
     */
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *target;
        if ((target_mask & (1ULL << i)) == 0u)
            continue;
        target = &boot_cpu_local_registry.cpus[i];
        if (pros_apic_lapic_send_smp_ipi(
                boot_lapic_mmio, target->apic_id, 100000u) != PROS_APIC_OK)
            send_failed_mask |= 1ULL << i;
    }

#if defined(PROS_AP_STARTUP_QEMU_TEST)
    if (allow_starting_test_cpus) {
        uint32_t spin_budget = 50000000u;
        while (spin_budget-- != 0u &&
               (__atomic_load_n(&boot_ap_tlb_rendezvous_arrived,
                                __ATOMIC_ACQUIRE) & target_mask) != target_mask)
            __asm__ volatile ("pause" ::: "memory");
        if ((__atomic_load_n(&boot_ap_tlb_rendezvous_arrived,
                             __ATOMIC_ACQUIRE) & target_mask) != target_mask) {
            __atomic_store_n(&boot_ap_tlb_rendezvous_release, 1u,
                             __ATOMIC_RELEASE);
            result = PROS_TLB_SHOOTDOWN_ETIMEOUT;
        } else {
            __atomic_store_n(&boot_ap_tlb_rendezvous_release, 1u,
                             __ATOMIC_RELEASE);
        }
    }
#else
    (void)allow_starting_test_cpus;
#endif

    /* Fan-in exact generation ACKs after all IPIs have been issued. */
    pending_mask = target_mask;
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_cpu_local *target;
        uint32_t spin_budget = 50000000u;
        uint64_t acknowledged;

        if ((target_mask & (1ULL << i)) == 0u)
            continue;
        target = &boot_cpu_local_registry.cpus[i];
        while (spin_budget-- != 0u &&
               __atomic_load_n(&target->tlb_ipi_ack_generation,
                               __ATOMIC_ACQUIRE) != generation[i])
            __asm__ volatile ("pause" ::: "memory");
        acknowledged = __atomic_load_n(
            &target->tlb_ipi_ack_generation, __ATOMIC_ACQUIRE);
        if (acknowledged == generation[i]) {
            __atomic_store_n(&target->tlb_ipi_abandoned_generation, 0u,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&target->tlb_ipi_busy, 0u, __ATOMIC_RELEASE);
            pending_mask &= ~(1ULL << i);
        } else {
            __atomic_store_n(&target->tlb_ipi_abandoned_generation,
                             generation[i], __ATOMIC_RELEASE);
            if (result == PROS_TLB_SHOOTDOWN_OK)
                result = (send_failed_mask & (1ULL << i)) != 0u
                    ? PROS_TLB_SHOOTDOWN_ESEND
                    : PROS_TLB_SHOOTDOWN_ETIMEOUT;
        }
    }

    if (pending_mask != 0u && result == PROS_TLB_SHOOTDOWN_OK)
        result = PROS_TLB_SHOOTDOWN_ETIMEOUT;
    if (result != PROS_TLB_SHOOTDOWN_OK) {
        /* Any target with no matching ACK remains busy and cannot be reused. */
        for (uint32_t i = 0u; i < count; ++i) {
            struct pros_cpu_local *target;
            if ((pending_mask & (1ULL << i)) == 0u)
                continue;
            target = &boot_cpu_local_registry.cpus[i];
            __atomic_store_n(&target->tlb_ipi_abandoned_generation,
                             generation[i], __ATOMIC_RELEASE);
        }
    }

    __atomic_store_n(&kernel_tlb_shootdown_sender_busy, 0u, __ATOMIC_RELEASE);
    return result;

out_release_unpublished:
    /*
     * No request generation or IPI was published yet. Release only the
     * mailboxes reserved by this failed preflight; their prior ACKs still
     * match the prior request generations.
     */
    for (uint32_t i = 0u; i < count; ++i) {
        if ((reserved_mask & (1ULL << i)) != 0u)
            __atomic_store_n(
                &boot_cpu_local_registry.cpus[i].tlb_ipi_busy,
                0u, __ATOMIC_RELEASE);
    }
out_unlock:
    __atomic_store_n(&kernel_tlb_shootdown_sender_busy, 0u, __ATOMIC_RELEASE);
    return result;
}

int kernel_tlb_shootdown_mask(uint64_t target_mask,
                              uint64_t virtual_address)
{
    return kernel_tlb_shootdown_mask_internal(target_mask, virtual_address, 0);
}

#if defined(PROS_AP_STARTUP_QEMU_TEST)
static int kernel_tlb_shootdown_test_mask(uint64_t target_mask,
                                          uint64_t virtual_address)
{
    __atomic_store_n(&boot_ap_tlb_rendezvous_arrived, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_tlb_rendezvous_completed, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_tlb_rendezvous_release, 0u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&boot_ap_tlb_rendezvous_active, 1u,
                     __ATOMIC_RELEASE);
    int rc = kernel_tlb_shootdown_mask_internal(
        target_mask, virtual_address, 1);
    __atomic_store_n(&boot_ap_tlb_rendezvous_release, 1u, __ATOMIC_RELEASE);
    uint64_t expected_mask = target_mask &
        ~(1ULL << boot_cpu_runtime.topology.bsp_index);
    if (rc == PROS_TLB_SHOOTDOWN_OK &&
        (__atomic_load_n(&boot_ap_tlb_rendezvous_arrived,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        rc = PROS_TLB_SHOOTDOWN_ETIMEOUT;
    if (rc == PROS_TLB_SHOOTDOWN_OK &&
        (__atomic_load_n(&boot_ap_tlb_rendezvous_completed,
                         __ATOMIC_ACQUIRE) & expected_mask) != expected_mask)
        rc = PROS_TLB_SHOOTDOWN_ETIMEOUT;
    __atomic_store_n(&boot_ap_tlb_rendezvous_active, 0u, __ATOMIC_RELEASE);
    return rc;
}
#endif
/*
 * Fixed system IPI callback. It runs on the receiving CPU with IF=0, takes no
 * locks, allocates nothing, and leaves local EOI ownership to the dispatcher.
 */
static struct pros_cpu_local *apic_smp_ipi_dispatch(
    uint64_t *tlb_ack_generation_out)
{
    struct pros_cpu_local *cpu = pros_segment_state_current_cpu();
    if (tlb_ack_generation_out)
        *tlb_ack_generation_out = 0u;
    if (!cpu)
        return 0;
    __atomic_fetch_add(&cpu->smp_ipi_entry_count, 1u, __ATOMIC_RELAXED);
    if (tlb_ack_generation_out)
        *tlb_ack_generation_out = apic_smp_ipi_service_tlb(cpu);
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    if (cpu->is_bsp == 0u && cpu->logical_id < 64u &&
        __atomic_load_n(&boot_ap_ipi_rendezvous_active,
                        __ATOMIC_ACQUIRE) != 0u) {
        uint64_t bit = 1ULL << cpu->logical_id;
        __atomic_fetch_or(&boot_ap_ipi_rendezvous_arrived, bit,
                          __ATOMIC_RELEASE);
        while (__atomic_load_n(&boot_ap_ipi_rendezvous_release,
                               __ATOMIC_ACQUIRE) == 0u)
            __asm__ volatile ("pause" ::: "memory");
        __atomic_fetch_or(&boot_ap_ipi_rendezvous_completed, bit,
                          __ATOMIC_RELEASE);
    }
#endif
    return cpu;
}

void apic_interrupt_dispatch(uint64_t *frame)
{
    uint8_t vector;
    if (!frame)
        return;
    vector = (uint8_t)frame[0];

    /*
     * One fixed system vector is reserved for cross-CPU notifications. Its
     * callback is local to the receiving CPU; acknowledge exactly once before
     * returning to the interrupted AP bootstrap loop.
     */
    if (vector == PROS_APIC_VECTOR_SMP_IPI) {
        uint64_t tlb_ack_generation = 0u;
        struct pros_cpu_local *cpu =
            apic_smp_ipi_dispatch(&tlb_ack_generation);
        if (boot_lapic_mmio)
            pros_apic_lapic_eoi(boot_lapic_mmio);
        if (cpu) {
            __atomic_fetch_add(&cpu->smp_ipi_eoi_count, 1u,
                               __ATOMIC_RELEASE);
            /*
             * ACK follows INVLPG and local EOI. Therefore a sender cannot
             * recycle this CPU's mailbox while the previous vector is still
             * in service; a subsequent same-vector IPI cannot be coalesced
             * into the first handler's unretired interrupt.
             */
            if (tlb_ack_generation != 0u)
                __atomic_store_n(&cpu->tlb_ipi_ack_generation,
                                 tlb_ack_generation, __ATOMIC_RELEASE);
        }
        return;
    }

    /* The architectural spurious vector is not in service and must not EOI. */
    if (vector == PROS_APIC_VECTOR_SPURIOUS) {
        ++apic_spurious_interrupt_count;
        return;
    }

    if (vector == PROS_APIC_VECTOR_ERROR) {
        ++apic_error_interrupt_count;
        if (boot_lapic_mmio) {
            (void)pros_apic_lapic_read_clear_esr(boot_lapic_mmio);
            pros_apic_lapic_eoi(boot_lapic_mmio);
            ++apic_eoi_dispatch_count;
        }
        return;
    }

    if (vector >= PROS_APIC_VECTOR_FIRST_EXTERNAL &&
        vector <= PROS_APIC_VECTOR_LAST_EXTERNAL &&
        vector != PROS_APIC_VECTOR_SYSCALL &&
        boot_apic_handlers[vector]) {
        /* Device callbacks run with IF=0 and must never issue their own EOI. */
        boot_apic_handlers[vector](frame);
    } else {
        ++apic_unexpected_interrupt_count;
    }

    /* Exactly one LAPIC EOI for every non-spurious accepted APIC vector. */
    if (boot_lapic_mmio) {
        pros_apic_lapic_eoi(boot_lapic_mmio);
        ++apic_eoi_dispatch_count;
        if (vector == PROS_APIC_VECTOR_LAPIC_TIMER) {
            __atomic_fetch_add(&apic_lapic_timer_eoi_count, 1u, __ATOMIC_RELEASE);
            struct pros_cpu_local *timer_cpu =
                pros_segment_state_current_cpu();
            if (timer_cpu)
                __atomic_fetch_add(&timer_cpu->lapic_timer_eoi_count, 1u,
                                   __ATOMIC_RELEASE);
        }
    }
}


/* PIC IRQ0 delivered through LINT0 ExtINT requires both 8259 and LAPIC EOI.
 * Keep this accounting separate from fixed-delivery IOAPIC/APIC vectors. */
void kernel_timer_irq_eoi(void)
{
    pic_eoi_master();
    if (boot_lapic_mmio && boot_lapic_lint0_extint_enabled) {
        pros_apic_lapic_eoi(boot_lapic_mmio);
        ++boot_pic_extint_lapic_eoi_count;
    }
}

static uint64_t apic_local_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static void apic_local_irq_restore(uint64_t flags)
{
    __asm__ volatile ("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
}

static int apic_find_gsi(uint32_t gsi, struct pros_apic_ioapic_probe **probe_out,
                         uint32_t *pin_out)
{
    if (!probe_out || !pin_out)
        return PROS_APIC_EINVAL;
    for (uint32_t i = 0u; i < boot_ioapic_count; ++i) {
        uint32_t pin = 0u;
        int rc = pros_apic_gsi_to_ioapic_pin(&boot_acpi_madt.ioapics[i],
                                             boot_ioapic_probes[i].redirection_count,
                                             gsi, &pin);
        if (rc == PROS_APIC_OK) {
            *probe_out = &boot_ioapic_probes[i];
            *pin_out = pin;
            return PROS_APIC_OK;
        }
        if (rc != PROS_APIC_ENOTFOUND)
            return rc;
    }
    return PROS_APIC_ENOTFOUND;
}

int kernel_apic_vector_allocate(uint8_t owner, uint8_t *vector_out)
{
    uint64_t flags = apic_local_irq_save();
    int rc = pros_apic_vector_allocate(&boot_apic_vectors, owner, vector_out);
    if (rc == PROS_APIC_OK && vector_out) {
        boot_apic_handlers[*vector_out] = 0;
        boot_apic_vector_gsi_valid[*vector_out] = 0u;
        boot_apic_vector_pic_valid[*vector_out] = 0u;
        boot_apic_vector_pic_snapshot_valid[*vector_out] = 0u;
        boot_apic_vector_pic_irq[*vector_out] = 0u;
        boot_apic_vector_pic_was_masked[*vector_out] = 0u;
        boot_apic_vector_pic_cascade_was_masked[*vector_out] = 0u;
        boot_apic_vector_unmasked[*vector_out] = 0u;
    }
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_vector_register_handler(uint8_t vector, uint8_t owner,
                                        pros_apic_irq_handler handler)
{
    uint64_t flags;
    int rc;
    if (!handler)
        return PROS_APIC_EINVAL;
    flags = apic_local_irq_save();
    rc = pros_apic_vector_register_handler(&boot_apic_vectors, vector, owner);
    if (rc == PROS_APIC_OK)
        boot_apic_handlers[vector] = handler;
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_route_gsi_masked(uint32_t gsi, uint8_t vector, uint8_t owner,
                                 uint8_t active_low, uint8_t level_triggered)
{
    struct pros_apic_ioapic_probe *probe = 0;
    uint32_t pin = 0u;
    uint64_t flags = apic_local_irq_save();
    int rc;

    struct pros_apic_isa_route timer_route;
    if (!boot_lapic_mmio || !boot_ioapic_routes_masked ||
        !boot_apic_handlers[vector] ||
        boot_apic_vectors.slots[vector].route_active) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    /* Never migrate the PIT IRQ0 GSI: the legacy PIC timer remains the
     * scheduler heartbeat until a separately validated timer migration. */
    rc = pros_apic_resolve_isa_irq(&boot_acpi_madt, 0u, &timer_route);
    if (rc != PROS_APIC_OK || gsi == timer_route.gsi) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    for (uint32_t existing = 0u; existing < 256u; ++existing) {
        if (existing != vector && boot_apic_vector_gsi_valid[existing] &&
            boot_apic_vector_gsi[existing] == gsi) {
            apic_local_irq_restore(flags);
            return PROS_APIC_EBUSY;
        }
    }
    rc = pros_apic_vector_can_route(&boot_apic_vectors, vector, owner);
    if (rc == PROS_APIC_OK)
        rc = apic_find_gsi(gsi, &probe, &pin);
    if (rc == PROS_APIC_OK)
        rc = pros_apic_ioapic_program_masked(probe, pin, vector,
                                              boot_lapic_info.apic_id,
                                              active_low, level_triggered);
    if (rc == PROS_APIC_OK)
        rc = pros_apic_vector_activate(&boot_apic_vectors, vector, owner);
    if (rc == PROS_APIC_OK) {
        boot_apic_vector_gsi[vector] = gsi;
        boot_apic_vector_gsi_valid[vector] = 1u;
        boot_apic_vector_unmasked[vector] = 0u;
        boot_apic_vector_pic_valid[vector] = 0u;
        boot_apic_vector_pic_snapshot_valid[vector] = 0u;
        boot_apic_vector_pic_irq[vector] = 0u;
        boot_apic_vector_pic_was_masked[vector] = 0u;
        boot_apic_vector_pic_cascade_was_masked[vector] = 0u;
    }
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_route_isa_irq_masked(uint8_t source_irq, uint8_t vector,
                                     uint8_t owner)
{
    struct pros_apic_isa_route route;
    uint64_t flags = apic_local_irq_save();
    int rc;

    /* IRQ0 is the active PIT clock; IRQ2 is the master/slave cascade. */
    if (source_irq == 0u || source_irq == 2u) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    rc = pros_apic_resolve_isa_irq(&boot_acpi_madt, source_irq, &route);
    if (rc != PROS_APIC_OK) {
        apic_local_irq_restore(flags);
        return rc;
    }

    rc = kernel_apic_route_gsi_masked(route.gsi, vector, owner,
                                      route.active_low,
                                      route.level_triggered);
    if (rc == PROS_APIC_OK) {
        boot_apic_vector_pic_irq[vector] = source_irq;
        boot_apic_vector_pic_valid[vector] = 1u;
        boot_apic_vector_pic_snapshot_valid[vector] = 0u;
    }
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_unmask_gsi(uint32_t gsi, uint8_t vector, uint8_t owner)
{
    struct pros_apic_ioapic_probe *probe = 0;
    uint32_t pin = 0u;
    uint64_t flags = apic_local_irq_save();
    int rc;

    if (!boot_lapic_mmio || !boot_apic_handlers[vector] ||
        !boot_apic_vector_gsi_valid[vector] ||
        boot_apic_vector_gsi[vector] != gsi ||
        boot_apic_vectors.slots[vector].owner != owner ||
        !boot_apic_vectors.slots[vector].route_active) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    if (boot_apic_vector_unmasked[vector]) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    rc = apic_find_gsi(gsi, &probe, &pin);
    if (rc == PROS_APIC_OK && boot_apic_vector_pic_valid[vector]) {
        uint8_t source_irq = boot_apic_vector_pic_irq[vector];
        if (pic_get_irq_mask(source_irq,
                             &boot_apic_vector_pic_was_masked[vector]) != 0 ||
            (source_irq >= 8u &&
             pic_get_irq_mask(2u,
                &boot_apic_vector_pic_cascade_was_masked[vector]) != 0)) {
            rc = PROS_APIC_EBUSY;
        } else {
            boot_apic_vector_pic_snapshot_valid[vector] = 1u;
            if (!boot_apic_vector_pic_was_masked[vector] &&
                pic_set_irq_mask(source_irq, 1u) != 0)
                rc = PROS_APIC_EBUSY;
        }
    }
    if (rc == PROS_APIC_OK)
        rc = pros_apic_ioapic_set_mask(probe, pin, 0u);
    if (rc == PROS_APIC_OK) {
        boot_apic_vector_unmasked[vector] = 1u;
    } else if (boot_apic_vector_pic_valid[vector] &&
               boot_apic_vector_pic_snapshot_valid[vector]) {
        (void)pic_set_irq_mask(boot_apic_vector_pic_irq[vector],
                               boot_apic_vector_pic_was_masked[vector]);
        if (boot_apic_vector_pic_irq[vector] >= 8u)
            (void)pic_set_irq_mask(2u,
                boot_apic_vector_pic_cascade_was_masked[vector]);
        boot_apic_vector_pic_snapshot_valid[vector] = 0u;
    }
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_mask_gsi(uint32_t gsi, uint8_t vector, uint8_t owner)
{
    struct pros_apic_ioapic_probe *probe = 0;
    uint32_t pin = 0u;
    uint64_t flags = apic_local_irq_save();
    int rc;

    if (!boot_apic_vector_gsi_valid[vector] ||
        boot_apic_vector_gsi[vector] != gsi ||
        boot_apic_vectors.slots[vector].owner != owner ||
        !boot_apic_vectors.slots[vector].route_active) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EBUSY;
    }
    rc = apic_find_gsi(gsi, &probe, &pin);
    if (rc == PROS_APIC_OK)
        rc = pros_apic_ioapic_set_mask(probe, pin, 1u);
    if (rc == PROS_APIC_OK && boot_apic_vector_pic_valid[vector] &&
        boot_apic_vector_pic_snapshot_valid[vector]) {
        if (pic_set_irq_mask(boot_apic_vector_pic_irq[vector],
                             boot_apic_vector_pic_was_masked[vector]) != 0 ||
            (boot_apic_vector_pic_irq[vector] >= 8u &&
             pic_set_irq_mask(2u,
                boot_apic_vector_pic_cascade_was_masked[vector]) != 0))
            rc = PROS_APIC_EBUSY;
        else
            boot_apic_vector_pic_snapshot_valid[vector] = 0u;
    }
    if (rc == PROS_APIC_OK) {
        boot_apic_vector_unmasked[vector] = 0u;
        rc = pros_apic_vector_deactivate(&boot_apic_vectors, vector, owner);
    }
    apic_local_irq_restore(flags);
    return rc;
}

int kernel_apic_unmask_vector(uint8_t vector, uint8_t owner)
{
    uint64_t flags = apic_local_irq_save();
    uint32_t gsi;
    if (!boot_apic_vector_gsi_valid[vector] ||
        boot_apic_vectors.slots[vector].owner != owner) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EINVAL;
    }
    gsi = boot_apic_vector_gsi[vector];
    apic_local_irq_restore(flags);
    return kernel_apic_unmask_gsi(gsi, vector, owner);
}

int kernel_apic_mask_vector(uint8_t vector, uint8_t owner)
{
    uint64_t flags = apic_local_irq_save();
    uint32_t gsi;
    if (!boot_apic_vector_gsi_valid[vector] ||
        boot_apic_vectors.slots[vector].owner != owner) {
        apic_local_irq_restore(flags);
        return PROS_APIC_EINVAL;
    }
    gsi = boot_apic_vector_gsi[vector];
    apic_local_irq_restore(flags);
    return kernel_apic_mask_gsi(gsi, vector, owner);
}

int kernel_apic_vector_release(uint8_t vector, uint8_t owner)
{
    uint64_t flags = apic_local_irq_save();
    int rc = pros_apic_vector_release(&boot_apic_vectors, vector, owner);
    if (rc == PROS_APIC_OK) {
        boot_apic_handlers[vector] = 0;
        boot_apic_vector_gsi_valid[vector] = 0u;
        boot_apic_vector_gsi[vector] = 0u;
        boot_apic_vector_pic_valid[vector] = 0u;
        boot_apic_vector_pic_snapshot_valid[vector] = 0u;
        boot_apic_vector_pic_irq[vector] = 0u;
        boot_apic_vector_pic_was_masked[vector] = 0u;
        boot_apic_vector_pic_cascade_was_masked[vector] = 0u;
        boot_apic_vector_unmasked[vector] = 0u;
    }
    apic_local_irq_restore(flags);
    return rc;
}

/* CMOS RTC helpers preserve the currently selected register and NMI mask. */
static uint8_t apic_rtc_cmos_read(uint8_t reg)
{
    uint8_t previous_index;
    uint8_t value;
    __asm__ volatile ("inb $0x70, %0" : "=a"(previous_index));
    __asm__ volatile ("outb %0, $0x70" : : "a"((uint8_t)((previous_index & 0x80u) | (reg & 0x7Fu))));
    __asm__ volatile ("inb $0x71, %0" : "=a"(value));
    __asm__ volatile ("outb %0, $0x70" : : "a"(previous_index));
    return value;
}

static void apic_rtc_cmos_write(uint8_t reg, uint8_t value)
{
    uint8_t previous_index;
    __asm__ volatile ("inb $0x70, %0" : "=a"(previous_index));
    __asm__ volatile ("outb %0, $0x70" : : "a"((uint8_t)((previous_index & 0x80u) | (reg & 0x7Fu))));
    __asm__ volatile ("outb %0, $0x71" : : "a"(value));
    __asm__ volatile ("outb %0, $0x70" : : "a"(previous_index));
}

static void apic_rtc_periodic_test_handler(uint64_t *frame)
{
    uint8_t status_c;
    (void)frame;
    ++boot_apic_rtc_handler_entries;

    /* Reading Status C acknowledges the RTC source before LAPIC EOI. */
    status_c = apic_rtc_cmos_read(0x0Cu);
    if ((status_c & 0x40u) != 0u)
        ++boot_apic_rtc_periodic_count;
}

static int apic_vector_pending(uint8_t vector)
{
    uint32_t bank = (uint32_t)vector / 32u;
    uint32_t bit = 1u << ((uint32_t)vector % 32u);
    uint32_t isr_offset = (0x100u + bank * 0x10u) / sizeof(uint32_t);
    uint32_t irr_offset = (0x200u + bank * 0x10u) / sizeof(uint32_t);

    if (!boot_lapic_mmio)
        return 1;
    __asm__ volatile ("" ::: "memory");
    return ((boot_lapic_mmio[isr_offset] |
             boot_lapic_mmio[irr_offset]) & bit) != 0u;
}

static int apic_wait_vector_quiescent(uint8_t vector)
{
    uint64_t deadline = timer_ticks() + 100u; /* One second at 100 Hz. */
    uint64_t spin_budget = 10000000ULL;

    /* Never let a broken reference clock turn IRQ teardown into an infinite
     * boot hang. IF is opened only while polling; return with IF=0. */
    while (apic_vector_pending(vector) && timer_ticks() < deadline &&
           spin_budget != 0u) {
        --spin_budget;
        __asm__ volatile ("sti; pause" ::: "memory");
    }
    __asm__ volatile ("cli" ::: "memory");
    return !apic_vector_pending(vector);
}

/*
 * Exercise a real, non-critical level-triggered legacy GSI without moving
 * IRQ0/PIT. RTC periodic mode is changed only for this bounded boot test and
 * the original CMOS A/B state and PIC masks are restored afterwards.
 */
static void apic_test_rtc_gsi_delivery(void)
{
    serial_write("ProsenjitOS: APIC RTC test entered; LAPIC and IOAPIC state check follows\n");
    const uint8_t owner = 0xA8u;
    const uint32_t required_interrupts = 2u;
    uint8_t old_register_a;
    uint8_t old_register_b;
    uint8_t vector = 0u;
    uint8_t route_active = 0u;
    uint8_t rtc_configured = 0u;
    uint8_t route_quiescent = 0u;
    uint64_t eoi_count_before;
    uint64_t timer_eoi_count_before;
    uint64_t eoi_count_delta;
    uint64_t timer_eoi_delta;
    uint64_t irq_flags;
    int rc;

    if (!boot_lapic_mmio || !boot_ioapic_routes_masked ||
        boot_ioapic_count == 0u) {
        serial_write("ProsenjitOS: APIC RTC GSI delivery test unavailable; scheduler clock retained\n");
        return;
    }

    irq_flags = apic_local_irq_save();
    eoi_count_before = apic_eoi_dispatch_count;
    timer_eoi_count_before = apic_lapic_timer_eoi_count;
    apic_local_irq_restore(irq_flags);

    serial_write("ProsenjitOS: APIC RTC checkpoint 1; reading CMOS state\n");
    old_register_a = apic_rtc_cmos_read(0x0Au);
    old_register_b = apic_rtc_cmos_read(0x0Bu);
    serial_write("ProsenjitOS: APIC RTC checkpoint 2; CMOS state captured\n");

    /* Stop periodic/update/alarm delivery while changing the rate. */
    apic_rtc_cmos_write(0x0Bu, (uint8_t)(old_register_b & ~0x70u));
    apic_rtc_cmos_write(0x0Au, (uint8_t)((old_register_a & 0xF0u) | 0x0Fu));
    (void)apic_rtc_cmos_read(0x0Cu);
    boot_apic_rtc_periodic_count = 0u;
    boot_apic_rtc_handler_entries = 0u;

    serial_write("ProsenjitOS: APIC RTC checkpoint 3; CMOS periodic source disabled\n");
    rc = kernel_apic_vector_allocate(owner, &vector);
    if (rc == PROS_APIC_OK) {
        rc = kernel_apic_vector_register_handler(vector, owner,
                                                   apic_rtc_periodic_test_handler);
    }
    if (rc == PROS_APIC_OK)
        rc = kernel_apic_route_isa_irq_masked(8u, vector, owner);
    serial_write("ProsenjitOS: APIC RTC checkpoint 4; vector and masked route prepared\n");
    if (rc == PROS_APIC_OK) {
        route_active = 1u;
        rc = kernel_apic_unmask_vector(vector, owner);
    }
    if (rc == PROS_APIC_OK) {
        rtc_configured = 1u;
        serial_write("ProsenjitOS: APIC RTC checkpoint 5; route unmasked; enabling RTC periodic mode\n");
        /* Enable only periodic interrupts; preserve unrelated RTC mode bits. */
        apic_rtc_cmos_write(0x0Bu, (uint8_t)((old_register_b & ~0x30u) | 0x40u));
        {
            uint64_t deadline = timer_ticks() + 500u; /* Five seconds at 100 Hz. */
            while (boot_apic_rtc_periodic_count < required_interrupts &&
                   timer_ticks() < deadline)
                __asm__ volatile ("sti; hlt" ::: "memory");
            __asm__ volatile ("cli" ::: "memory");
        }
    }

    serial_write("ProsenjitOS: APIC RTC checkpoint 6; delivery wait complete; cleanup begins\n");
    /* Disable the generated source before masking and deactivating its route. */
    apic_rtc_cmos_write(0x0Bu, (uint8_t)(old_register_b & ~0x70u));
    (void)apic_rtc_cmos_read(0x0Cu);

    if (route_active) {
        int mask_rc = kernel_apic_mask_vector(vector, owner);
        if (mask_rc != PROS_APIC_OK) {
            /* Fail closed: never release ownership while hardware may deliver. */
            (void)pic_set_irq_mask(8u, 1u);
            apic_fallback_to_legacy_pic_pit(
                "APIC RTC GSI route mask failed; local APIC delivery disabled");
            serial_write("ProsenjitOS: APIC RTC GSI vector retained after route-mask failure rc=");
            serial_hex64((uint64_t)(int64_t)mask_rc);
            serial_write("\n");
            route_active = 0u; /* Ownership deliberately remains allocated. */
            rc = mask_rc;
        } else {
            route_active = 0u;
            route_quiescent = (uint8_t)apic_wait_vector_quiescent(vector);
            if (!route_quiescent) {
                /* A pending vector must keep its handler/owner alive. */
                apic_fallback_to_legacy_pic_pit(
                    "APIC RTC vector did not drain after masking; local APIC delivery disabled");
                rc = PROS_APIC_EBUSY;
                serial_write("ProsenjitOS: APIC RTC vector retained after failed drain\n");
            }
        }
    }

    /* Restore RTC registers only after the APIC route is confirmed masked. */
    apic_rtc_cmos_write(0x0Bu, old_register_b);
    apic_rtc_cmos_write(0x0Au, old_register_a);
    (void)apic_rtc_cmos_read(0x0Cu);

    /*
     * A handler-registered vector cannot be recycled until a hardware-backed
     * cross-CPU retirement protocol exists. This one-shot boot diagnostic
     * deliberately retains its now-masked vector slot and handler for the
     * remainder of boot; attempting release here must return EBUSY by policy.
     */

    irq_flags = apic_local_irq_save();
    eoi_count_delta = apic_eoi_dispatch_count - eoi_count_before;
    timer_eoi_delta = apic_lapic_timer_eoi_count - timer_eoi_count_before;
    apic_local_irq_restore(irq_flags);

    if (rtc_configured && rc == PROS_APIC_OK &&
        route_quiescent &&
        boot_apic_rtc_periodic_count >= required_interrupts &&
        eoi_count_delta >= timer_eoi_delta &&
        eoi_count_delta - timer_eoi_delta ==
            boot_apic_rtc_handler_entries) {
        serial_write("ProsenjitOS: APIC RTC GSI interrupt delivery and exactly-once EOI round-trip passed; count=");
        serial_hex64(boot_apic_rtc_periodic_count);
        serial_write("; handler entries=");
        serial_hex64(boot_apic_rtc_handler_entries);
        serial_write("; EOI count=");
        serial_hex64(eoi_count_delta - timer_eoi_delta);
        serial_write("; scheduler clock source retained; RTC state restored\n");
    } else {
        if (rc == PROS_APIC_OK)
            rc = PROS_APIC_EBUSY;
        serial_write("ProsenjitOS: ERROR APIC RTC GSI interrupt delivery test failed; rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; delivered=");
        serial_hex64(boot_apic_rtc_periodic_count);
        serial_write("; RTC state restored; scheduler clock source unchanged\n");
    }
}


/*
 * Calibrate and exercise the scheduler-owned fixed LAPIC timer vector.
 * Device vectors are intentionally not accepted by the LAPIC timer LVT:
 * using the fixed timer entry keeps timer_dispatch(), tick accounting and
 * exactly-once EOI on the same production path as scheduler operation.
 *
 * If BSP LINT0 is reserved for firmware NMI, the independent FADT PM timer
 * is used as the calibration reference; LINT0 is never borrowed for ExtINT.
 */
static int apic_activate_lapic_scheduler_clock(uint32_t periodic_count)
{
    const uint8_t vector = PROS_APIC_VECTOR_LAPIC_TIMER;
    const uint32_t required_interrupts = 3u;
    uint8_t pit_masked = 1u;
    uint8_t verify_masked = 1u;
    uint64_t flags;
    uint64_t irq_before;
    uint64_t timer_eoi_before;
    uint64_t spin_budget = 500000000ULL;
    int rc;
    int stop_rc;

    if (!boot_lapic_mmio || periodic_count == 0u ||
        pic_get_irq_mask(0u, &pit_masked) != 0 || pit_masked != 0u)
        return PROS_APIC_EBUSY;

    flags = apic_local_irq_save();
    rc = pros_apic_lapic_timer_configure(
        boot_lapic_mmio, vector, 1u, 3u, periodic_count);
    if (rc != PROS_APIC_OK) {
        apic_local_irq_restore(flags);
        return rc;
    }

    /* Break-before-make: verify PIT IRQ0 is masked before LAPIC is unmasked. */
    rc = pic_set_irq_mask(0u, 1u) == 0 ? PROS_APIC_OK : PROS_APIC_EBUSY;
    if (rc == PROS_APIC_OK &&
        (pic_get_irq_mask(0u, &verify_masked) != 0 || verify_masked != 1u))
        rc = PROS_APIC_EBUSY;
    if (rc == PROS_APIC_OK)
        rc = pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u);

    if (rc != PROS_APIC_OK) {
        stop_rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
        if (stop_rc != PROS_APIC_OK) {
            apic_local_irq_restore(flags);
            serial_write("ProsenjitOS: FATAL LAPIC timer could not be stopped after failed handoff; halting\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (pic_set_irq_mask(0u, 0u) != 0 ||
            pic_get_irq_mask(0u, &verify_masked) != 0 || verify_masked != 0u) {
            apic_local_irq_restore(flags);
            serial_write("ProsenjitOS: FATAL PIT IRQ0 rollback failed after LAPIC handoff; halting\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        apic_local_irq_restore(flags);
        return rc;
    }

    irq_before = timer_irq_count();
    timer_eoi_before = apic_lapic_timer_eoi_count;
    apic_local_irq_restore(flags);

    /* A spin bound is retained even if the newly selected source is dead. */
    while ((timer_irq_count() - irq_before) < required_interrupts &&
           spin_budget != 0u) {
        --spin_budget;
        __asm__ volatile ("sti; pause" ::: "memory");
    }
    __asm__ volatile ("cli" ::: "memory");

    if ((timer_irq_count() - irq_before) >= required_interrupts &&
        (apic_lapic_timer_eoi_count - timer_eoi_before) ==
            (timer_irq_count() - irq_before)) {
        boot_apic_lapic_timer_scheduler_active = 1u;
        serial_write("ProsenjitOS: LAPIC fixed-vector scheduler clock active; PIT IRQ0 masked; monotonic tick counter preserved; delivered=");
        serial_hex64(timer_irq_count() - irq_before);
        serial_write("; exactly-once EOI\n");
        return PROS_APIC_OK;
    }

    /* Failed delivery: stop first, then drain any already accepted vector. */
    flags = apic_local_irq_save();
    stop_rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
    apic_local_irq_restore(flags);
    if (stop_rc != PROS_APIC_OK) {
        serial_write("ProsenjitOS: FATAL LAPIC timer stop failed during PIT rollback; halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (!apic_wait_vector_quiescent(vector)) {
        serial_write("ProsenjitOS: FATAL LAPIC timer vector failed to drain; PIT remains masked; halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (pic_set_irq_mask(0u, 0u) != 0 ||
        pic_get_irq_mask(0u, &verify_masked) != 0 || verify_masked != 0u) {
        serial_write("ProsenjitOS: FATAL PIT IRQ0 rollback failed after LAPIC delivery timeout; halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    boot_apic_lapic_timer_scheduler_active = 0u;
    serial_write("ProsenjitOS: LAPIC scheduler-clock handoff failed; PIT IRQ0 restored; monotonic tick counter preserved\n");
    return PROS_APIC_EBUSY;
}


static void apic_test_lapic_timer(void)
{
    const uint8_t vector = PROS_APIC_VECTOR_LAPIC_TIMER;
    const uint32_t pit_reference_ticks = 10u;
    const uint32_t required_interrupts = 3u;
    const uint32_t calibration_start = UINT32_MAX;
    const uint32_t scheduler_hz = timer_frequency_hz();
    const uint8_t use_pm_timer = (uint8_t)!boot_lapic_lint0_extint_enabled;
    uint8_t timer_programmed = 0u;
    uint8_t vector_quiescent = 0u;
    uint8_t pit_irq_masked = 1u;
    uint64_t start_tick = 0u;
    uint64_t spin_budget;
    uint64_t timer_dispatch_before = 0u;
    uint64_t timer_eoi_before = 0u;
    uint64_t timer_dispatch_delta = 0u;
    uint64_t timer_eoi_delta = 0u;
    uint32_t pm_start = 0u;
    uint32_t pm_now = 0u;
    uint32_t pm_target_ticks = PROS_ACPI_PM_TIMER_HZ / 10u;
    uint32_t reference_hz = use_pm_timer ?
        PROS_ACPI_PM_TIMER_HZ : scheduler_hz;
    uint32_t reference_target_ticks = use_pm_timer ?
        pm_target_ticks : pit_reference_ticks;
    uint32_t reference_ticks = 0u;
    uint32_t current_count = 0u;
    uint32_t elapsed_counts = 0u;
    uint32_t periodic_count = 0u;
    uint64_t flags;
    int rc = PROS_APIC_EBUSY;

    if (!boot_lapic_mmio || scheduler_hz == 0u ||
        pic_get_irq_mask(0u, &pit_irq_masked) != 0 || pit_irq_masked) {
        serial_write("ProsenjitOS: LAPIC timer calibration unavailable; IRQ0 state or scheduler rate invalid\n");
        if (use_pm_timer)
            apic_fallback_to_legacy_pic_pit(
                "LAPIC timer preflight failed on PM-timer path");
        return;
    }
    if (use_pm_timer && !boot_acpi_pm_timer_valid) {
        serial_write("ProsenjitOS: FADT PM timer unavailable; refusing LINT0 NMI/APIC clock handoff\n");
        apic_fallback_to_legacy_pic_pit(
            "FADT PM timer unavailable for reserved-LINT0 calibration");
        return;
    }

    /*
     * The fixed vector is registered to a wrapper that records each
     * timer_dispatch call during IDT setup. Snapshot timer-specific counters;
     * unrelated device EOIs must
     * not affect this diagnostic's exactly-once accounting.
     */
    timer_dispatch_before = __atomic_load_n(
        &apic_lapic_timer_dispatch_count, __ATOMIC_ACQUIRE);
    timer_eoi_before = __atomic_load_n(
        &apic_lapic_timer_eoi_count, __ATOMIC_ACQUIRE);

    /* Sample the independent reference immediately before arming the LAPIC. */
    if (use_pm_timer) {
        if (acpi_pm_timer_read(&pm_start) != 0) {
            rc = PROS_APIC_EBUSY;
            goto cleanup;
        }
    } else {
        start_tick = timer_ticks();
    }

    flags = apic_local_irq_save();
    rc = pros_apic_lapic_timer_configure(
        boot_lapic_mmio, vector, 0u, 3u, calibration_start);
    if (rc == PROS_APIC_OK) {
        timer_programmed = 1u;
        rc = pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u);
    }
    apic_local_irq_restore(flags);
    if (rc != PROS_APIC_OK)
        goto cleanup;

    serial_write(use_pm_timer ?
        "ProsenjitOS: LAPIC timer one-shot calibration started against FADT PM timer\n" :
        "ProsenjitOS: LAPIC timer one-shot calibration started against PIT\n");

    if (use_pm_timer) {
        spin_budget = 500000000ULL;
        while (spin_budget != 0u) {
            if (acpi_pm_timer_read(&pm_now) != 0) {
                rc = PROS_APIC_EBUSY;
                break;
            }
            reference_ticks = acpi_pm_timer_delta(pm_start, pm_now);
            if (reference_ticks >= reference_target_ticks)
                break;
            --spin_budget;
            __asm__ volatile ("pause" ::: "memory");
        }
        if (reference_ticks < reference_target_ticks) {
            rc = PROS_APIC_EBUSY;
            serial_write("ProsenjitOS: FADT PM timer calibration reference timeout\n");
            goto cleanup;
        }
    } else {
        spin_budget = 10000000ULL;
        while ((timer_ticks() - start_tick) < reference_target_ticks &&
               spin_budget != 0u) {
            --spin_budget;
            __asm__ volatile ("sti; pause" ::: "memory");
        }
        __asm__ volatile ("cli" ::: "memory");
        reference_ticks = (uint32_t)(timer_ticks() - start_tick);
        if (reference_ticks < reference_target_ticks) {
            rc = PROS_APIC_EBUSY;
            serial_write("ProsenjitOS: PIT calibration reference-clock timeout\n");
            goto cleanup;
        }
    }

    current_count = pros_apic_lapic_timer_current_count(boot_lapic_mmio);
    if (current_count > calibration_start) {
        rc = PROS_APIC_EFORMAT;
        goto cleanup;
    }
    elapsed_counts = calibration_start - current_count;
    if (elapsed_counts == 0u) {
        rc = PROS_APIC_EUNSUPPORTED;
        goto cleanup;
    }

    flags = apic_local_irq_save();
    rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
    apic_local_irq_restore(flags);
    if (rc != PROS_APIC_OK)
        goto cleanup;
    timer_programmed = 0u;

    if (!apic_wait_vector_quiescent(vector)) {
        rc = PROS_APIC_EBUSY;
        apic_fallback_to_legacy_pic_pit(
            "LAPIC timer calibration vector did not drain after one-shot stop");
        goto cleanup;
    }

    rc = pros_apic_calculate_lapic_timer_count(
        elapsed_counts, reference_ticks, reference_hz, scheduler_hz,
        &periodic_count);
    if (rc != PROS_APIC_OK)
        goto cleanup;

    /* Validate periodic delivery through the production timer dispatch path. */
    timer_dispatch_before = __atomic_load_n(
        &apic_lapic_timer_dispatch_count, __ATOMIC_ACQUIRE);
    timer_eoi_before = __atomic_load_n(
        &apic_lapic_timer_eoi_count, __ATOMIC_ACQUIRE);
    flags = apic_local_irq_save();
    rc = pros_apic_lapic_timer_configure(
        boot_lapic_mmio, vector, 1u, 3u, periodic_count);
    if (rc == PROS_APIC_OK) {
        timer_programmed = 1u;
        rc = pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u);
    }
    apic_local_irq_restore(flags);
    if (rc != PROS_APIC_OK)
        goto cleanup;

    serial_write("ProsenjitOS: LAPIC fixed-vector periodic diagnostic delivery started\n");
    if (use_pm_timer) {
        if (acpi_pm_timer_read(&pm_start) != 0) {
            rc = PROS_APIC_EBUSY;
            goto cleanup;
        }
        spin_budget = 500000000ULL;
        while ((__atomic_load_n(&apic_lapic_timer_eoi_count, __ATOMIC_ACQUIRE) - timer_eoi_before) <
                   required_interrupts &&
               spin_budget != 0u) {
            if (acpi_pm_timer_read(&pm_now) != 0 ||
                acpi_pm_timer_delta(pm_start, pm_now) >=
                    PROS_ACPI_PM_TIMER_HZ / 2u)
                break;
            --spin_budget;
            __asm__ volatile ("sti; pause" ::: "memory");
        }
    } else {
        start_tick = timer_ticks();
        spin_budget = 500000000ULL;
        while ((apic_lapic_timer_eoi_count - timer_eoi_before) <
                   required_interrupts &&
               (timer_ticks() - start_tick) < 200u &&
               spin_budget != 0u) {
            --spin_budget;
            __asm__ volatile ("sti; pause" ::: "memory");
        }
    }
    __asm__ volatile ("cli" ::: "memory");

    /* Stop the source before checking/draining the final accepted vector. */
    flags = apic_local_irq_save();
    {
        int stop_rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
        if (stop_rc != PROS_APIC_OK && rc == PROS_APIC_OK)
            rc = stop_rc;
        else if (stop_rc == PROS_APIC_OK)
            timer_programmed = 0u;
    }
    apic_local_irq_restore(flags);

    vector_quiescent = (uint8_t)apic_wait_vector_quiescent(vector);
    if (!vector_quiescent) {
        apic_fallback_to_legacy_pic_pit(
            "LAPIC fixed timer vector did not drain after periodic diagnostic");
        if (rc == PROS_APIC_OK)
            rc = PROS_APIC_EBUSY;
    }

    timer_dispatch_delta = __atomic_load_n(
        &apic_lapic_timer_dispatch_count, __ATOMIC_ACQUIRE) -
        timer_dispatch_before;
    timer_eoi_delta = __atomic_load_n(
        &apic_lapic_timer_eoi_count, __ATOMIC_ACQUIRE) - timer_eoi_before;
    if (rc == PROS_APIC_OK &&
        timer_eoi_delta >= required_interrupts &&
        timer_dispatch_delta == timer_eoi_delta &&
        vector_quiescent) {
        serial_write("ProsenjitOS: LAPIC fixed-vector calibration and periodic timer/EOI test passed; reference source=");
        serial_write(use_pm_timer ? "ACPI PM timer" : "PIT/ExtINT");
        serial_write("; elapsed reference ticks=");
        serial_hex64(reference_ticks);
        serial_write("; elapsed LAPIC counts=");
        serial_hex64(elapsed_counts);
        serial_write("; periodic initial count=");
        serial_hex64(periodic_count);
        serial_write("; diagnostic deliveries=");
        serial_hex64(timer_eoi_delta);
        serial_write("; exactly-once EOI\n");

        rc = apic_activate_lapic_scheduler_clock(periodic_count);
        if (rc != PROS_APIC_OK) {
            serial_write("ProsenjitOS: LAPIC scheduler clock activation failed; rc=");
            serial_hex64((uint64_t)(int64_t)rc);
            serial_write("\n");
        }
    } else {
        if (rc == PROS_APIC_OK)
            rc = PROS_APIC_EBUSY;
        serial_write("ProsenjitOS: ERROR LAPIC timer calibration/diagnostic test failed; rc=");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; elapsed reference ticks=");
        serial_hex64(reference_ticks);
        serial_write("; elapsed LAPIC counts=");
        serial_hex64(elapsed_counts);
        serial_write("; timer dispatch delta=");
        serial_hex64(timer_dispatch_delta);
        serial_write("; timer EOI delta=");
        serial_hex64(timer_eoi_delta);
        serial_write("\n");
    }

cleanup:
    if (timer_programmed) {
        flags = apic_local_irq_save();
        {
            int stop_rc = pros_apic_lapic_timer_stop(boot_lapic_mmio);
            if (stop_rc != PROS_APIC_OK && rc == PROS_APIC_OK)
                rc = stop_rc;
        }
        apic_local_irq_restore(flags);
        if (!apic_wait_vector_quiescent(vector)) {
            apic_fallback_to_legacy_pic_pit(
                "LAPIC fixed timer vector did not drain during calibration cleanup");
            if (rc == PROS_APIC_OK)
                rc = PROS_APIC_EBUSY;
        }
    }

    if (use_pm_timer && rc != PROS_APIC_OK && boot_lapic_mmio)
        apic_fallback_to_legacy_pic_pit(
            "FADT PM timer calibrated LAPIC scheduler clock failed; legacy timer fallback selected");
}

/* Single NMI callback: no logging, locks, allocation, blocking or EOI. */
void nmi_dispatch(void)
{
    struct pros_cpu_local *cpu;
    __atomic_fetch_add(&health_nmi_count, 1u, __ATOMIC_RELAXED);
    cpu = pros_segment_state_current_cpu();
    if (cpu)
        __atomic_fetch_add(&cpu->nmi_entry_count, 1u, __ATOMIC_RELAXED);
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    /*
     * The dedicated four-vCPU regression deliberately rendezvous inside the
     * NMI handler. This is test-only; production NMI handling never waits.
     */
    if (cpu && cpu->is_bsp == 0u && cpu->logical_id < 64u &&
        __atomic_load_n(&boot_ap_nmi_rendezvous_active,
                        __ATOMIC_ACQUIRE) != 0u) {
        uint64_t bit = 1ULL << cpu->logical_id;
        __atomic_fetch_or(&boot_ap_nmi_rendezvous_arrived, bit,
                          __ATOMIC_RELEASE);
        while (__atomic_load_n(&boot_ap_nmi_rendezvous_release,
                               __ATOMIC_ACQUIRE) == 0u)
            __asm__ volatile ("pause" ::: "memory");
    }
#endif
    pros_segment_state_nmi_observe();
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    if (cpu && cpu->is_bsp == 0u && cpu->logical_id < 64u &&
        __atomic_load_n(&boot_ap_nmi_rendezvous_active,
                        __ATOMIC_ACQUIRE) != 0u) {
        __atomic_fetch_or(&boot_ap_nmi_rendezvous_completed,
                          1ULL << cpu->logical_id, __ATOMIC_RELEASE);
    }
#endif
}

static uint64_t kernel_nmi_count(void)
{
    return __atomic_load_n(&health_nmi_count, __ATOMIC_RELAXED);
}

void exception_dispatch(uint64_t *frame) {
    /* Recover only the exact privileged RDMSR instruction used for optional
     * APIC discovery. All unrelated #GP exceptions retain the fatal path. */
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

    /* A nested exception means this handler or its reporting path faulted. Stop
     * immediately rather than recursively corrupting the same exception frame. */
    if (exception_dispatch_active) {
        __asm__ volatile ("cli");
        for (;;) __asm__ volatile ("hlt");
    }
    exception_dispatch_active = 1u;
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
        exception_dispatch_active = 0u;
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
        exception_dispatch_active = 0u;
        return;
    }
    vga_write("ProsenjitOS: CPU exception - system halted", 0x4F);
    for (;;) __asm__ volatile ("cli; hlt");
}

void user_mode_test_complete(void) {
    if (!ipc_runtime_receiver_thread ||
        thread_current() != ipc_runtime_receiver_thread ||
        thread_state(ipc_runtime_receiver_thread) != PROS_THREAD_RUNNING ||
        __atomic_load_n(&ipc_runtime_sender_sent, __ATOMIC_ACQUIRE) != 1u ||
        !ipc_runtime_sender_channel ||
        ipc_channel_count(ipc_runtime_sender_channel) != 0u ||
        ipc_runtime_sender_channel->waiter_count != 0u ||
        ipc_runtime_sender_channel->wake_outstanding != 0u) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC sender/wake completion invariant failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC duplicate-wake suppression runtime test passed\n");
    serial_write("ProsenjitOS: CPL3 blocked IPC receive/wake/IRET runtime test passed\n");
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

        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            return rc;
        mount_active = 1u;

        rc = vfs_kernel_file_open(mount, path,
            PROS_VFS_O_READ | PROS_VFS_O_WRITE | PROS_VFS_O_CREATE, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        rc = vfs_file_write(&file, payload,
                            (uint32_t)(sizeof(payload) - 1u), &written);
        if (rc != PROS_VFS_OK || written != sizeof(payload) - 1u)
            goto failed;
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;

        rc = pros_storage_unmount_volume(mount);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 0u;

        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;
        rc = vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        rc = vfs_file_read(&file, readback,
                           (uint32_t)(sizeof(payload) - 1u), &read_bytes);
        if (rc != PROS_VFS_OK || read_bytes != sizeof(payload) - 1u)
            goto failed;
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;
        for (uint32_t j = 0u; j < sizeof(payload) - 1u; ++j)
            if (readback[j] != (uint8_t)payload[j])
                goto failed;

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

void kernel_main(uint32_t boot_magic, uint32_t boot_info,
                 uint32_t max_extended_leaf, uint32_t leaf8_eax,
                 uint32_t leaf1_edx) {
    uint8_t physical_bits = 0u;
    uint64_t physical_limit = 0u;

    serial_init();
    if (pros_cpu_features_decode_leaf1_edx(leaf1_edx,
                                           &boot_cpu_features) != 0) {
        serial_write("ProsenjitOS: ERROR boot CPU feature snapshot failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: boot CPU features MSR/PAE/APIC = ");
    serial_hex64(boot_cpu_features.has_msr);
    serial_write("/");
    serial_hex64(boot_cpu_features.has_pae);
    serial_write("/");
    serial_hex64(boot_cpu_features.has_apic);
    serial_write("\n");
    if (pros_boot_v1_decode_maxphyaddr(max_extended_leaf, leaf8_eax,
                                       leaf1_edx, &physical_bits,
                                       &physical_limit) != 0) {
        serial_write("ProsenjitOS: ERROR boot CPU MAXPHYADDR detection failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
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
    if (boot_magic != MULTIBOOT2_BOOT_MAGIC &&
        boot_magic != PROSENJIT_NATIVE_BOOT_MAGIC &&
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
        acpi_capture_boot_rsdp(boot_magic, boot_info, &boot_v1_view);
    } else if (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC) {
        serial_write("ProsenjitOS: native bootloader handoff accepted\n");
    } else {
        serial_write("ProsenjitOS: Multiboot2/GRUB handoff accepted\n");
        acpi_capture_boot_rsdp(boot_magic, boot_info, 0);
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
            kernel_cpu_get_kernel_stack() != bootstrap_rsp0 ||
            kernel_cpu_set_kernel_stack(0) == 0 ||
            kernel_cpu_get_kernel_stack() != bootstrap_rsp0 ||
            kernel_cpu_set_kernel_stack(bootstrap_rsp0 + 1u) == 0 ||
            kernel_cpu_get_kernel_stack() != bootstrap_rsp0) {
            serial_write("ProsenjitOS: ERROR TSS RSP0 setter validation failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: TSS RSP0 setter validation passed\n");
    if (timer_init(100) != 0) {
        serial_write("ProsenjitOS: ERROR PIT timer initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: PIT timer initialized at 100 Hz\n");
    serial_write("ProsenjitOS: IDT loaded; exceptions armed; hardware IRQs masked\n");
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

    serial_write("ProsenjitOS: physical memory manager online\n");
    /*
     * The PMM permanently excludes the first MiB on both boot paths. Select
     * a candidate only from firmware-reported conventional RAM, with the
     * BDA/EBDA boundary and all known boot-owned ranges excluded. This does
     * not start an AP or write a trampoline; it only proves a safe page exists.
     */
    {
        const uint16_t ebda_segment =
            kernel_read_bda_u16(0x40Eu);
        const uint16_t conventional_kilobytes =
            kernel_read_bda_u16(0x413u);
        const uint64_t kernel_base = (uint64_t)(uintptr_t)__kernel_start;
        const uint64_t kernel_length =
            (uint64_t)((uintptr_t)__kernel_end - (uintptr_t)__kernel_start);
        uint64_t sipi_page = 0u;
        int sipi_status;

        if (boot_magic == PROSENJIT_BOOT_V1_MAGIC) {
            sipi_status = pros_ap_trampoline_page_select_boot_v1(
                &boot_v1_view, kernel_base, kernel_length,
                ebda_segment, conventional_kilobytes, &sipi_page);
        } else {
            sipi_status = pros_ap_trampoline_page_select_multiboot2(
                (const void *)(uintptr_t)boot_info, 16u * 1024u * 1024u,
                kernel_base, kernel_length,
                ebda_segment, conventional_kilobytes, &sipi_page);
        }

        if (sipi_status == 0 && sipi_page < 0x100000u) {
            boot_sipi_page_candidate = sipi_page;
            serial_write("ProsenjitOS: SIPI candidate reserved by low-memory PMM policy = ");
            serial_hex64(sipi_page);
            serial_write("\n");
        } else {
            serial_write("ProsenjitOS: AP startup disabled; no safe SIPI page was proven\n");
        }
    }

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
     * paging_init() has installed a writable identity mapping for the low
     * physical-memory window. The first MiB is permanently PMM-reserved, and
     * the selector excluded firmware/boot-owned ranges; only now copy bytes.
     * The mailbox remains zero and no INIT/SIPI command is issued here.
     */
    if (boot_sipi_page_candidate != 0u) {
        const uintptr_t image_start =
            (uintptr_t)_binary_ap_trampoline_bin_start;
        const uintptr_t image_end =
            (uintptr_t)_binary_ap_trampoline_bin_end;
        if (image_end <= image_start ||
            image_end - image_start > PROS_AP_STARTUP_MAILBOX_OFFSET ||
            pros_ap_startup_trampoline_page_prepare(
                (void *)(uintptr_t)boot_sipi_page_candidate,
                boot_sipi_page_candidate,
                _binary_ap_trampoline_bin_start,
                (uint32_t)(image_end - image_start),
                (uint64_t)(uintptr_t)pros_ap_long_mode_transition,
                (uint64_t)(uintptr_t)__kernel_text_start,
                (uint64_t)(uintptr_t)__kernel_text_end) != PROS_AP_STARTUP_OK) {
            boot_sipi_page_candidate = 0u;
            serial_write("ProsenjitOS: AP startup disabled; trampoline page preparation failed\n");
        } else {
            serial_write("ProsenjitOS: SIPI trampoline copied; mailbox area zeroed; AP startup remains disabled\n");
        }
    }
    acpi_discover_boot_topology();
    apic_discover_boot_base(physical_bits);
    if (boot_lapic_mmio) {
        {
            const int install_rc = kernel_cpu_install_current_arch();
            if (install_rc != 0) {
                serial_write("ProsenjitOS: ERROR BSP private GDT/TSS installation failed rc=");
                serial_hex64((uint64_t)(int64_t)install_rc);
                serial_write("; stopping before scheduler startup\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: BSP private GDT/TSS installed and TR verified\n");
    }
#if defined(PROS_AP_STARTUP_QEMU_TEST)
    {
        const int ap_test_rc = ap_startup_qemu_selftest();
        serial_write("ProsenjitOS: AP-QEMU self-test return rc=");
        serial_hex64((uint64_t)(int64_t)ap_test_rc);
        serial_write("\n");
        if (ap_test_rc != PROS_AP_STARTUP_OK) {
            serial_write("ProsenjitOS: ERROR AP hardware startup QEMU test failed\n");
            for (;;) __asm__ volatile ("cli; hlt" ::: "memory");
        }
    }
#endif
    apic_enable_pic_extint_compat();
    apic_test_lapic_timer();
    apic_test_rtc_gsi_delivery();
    apic_enable_bsp_lint_nmis();
    if (percpu_init() != 0) {
        serial_write("ProsenjitOS: ERROR per-CPU usercopy fault state initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: per-CPU usercopy fault state online\n");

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
    if (object_handle_table_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR object handle-table self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: object handle-table reference validation passed\n");
    {
        int address_space_rc = address_space_selftest();
        if (address_space_rc != 0) {
            serial_write("ProsenjitOS: ERROR address-space deep self-test failed; rc=");
            serial_hex64((uint64_t)(int64_t)address_space_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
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
    int elf_selftest_rc = pros_elf_selftest();
    if (elf_selftest_rc != PROS_ELF_OK) {
        serial_write("ProsenjitOS: ERROR ELF validation negative self-test rc = ");
        serial_hex64((uint64_t)(int64_t)elf_selftest_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: ELF validation negative self-test passed\n");
    if (pros_init_selftest() != PROS_INIT_OK) {
        serial_write("ProsenjitOS: ERROR /init filesystem-boundary self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: /init filesystem-boundary negative self-test passed\n");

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
        process_register(&init_process) != 0 ||
        !kernel_process_lookup_matches(1, &init_process)) {
        serial_write("ProsenjitOS: ERROR process manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_ipc_channel user_test_channel;
    uint64_t user_test_handle;
    if (ipc_channel_init(&user_test_channel) != PROSENJIT_IPC_OK ||
        process_grant_handle(&init_process, &user_test_channel.object,
                             PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE |
                             PROSENJIT_CAP_DUPLICATE | PROSENJIT_CAP_TRANSFER,
                             &user_test_handle) != 0) {
        serial_write("ProsenjitOS: ERROR initial IPC test handle grant failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(&init_process);
    if (syscall_selftest(&init_process) != 0) {
        serial_write("ProsenjitOS: ERROR syscall dispatcher runtime self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: syscall dispatcher ABI/policy self-test passed\n");
    if (process_state(&init_process) != PROS_PROCESS_NEW ||
        process_set_state(&init_process, PROS_PROCESS_RUNNING) != 0 ||
        process_state(&init_process) != PROS_PROCESS_RUNNING) {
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
        !kernel_process_lookup_matches(child_process.pid, 0)) {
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
        !kernel_process_lookup_matches(lifecycle_parent.pid, 0)) {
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
    object_init(&lifecycle_object, PROS_OBJECT_FILE);
    if (!lifecycle_user_page ||
        process_create(&init_process, &lifecycle_parent, 6,
                       PROS_SECURITY_LIMITED) != 0 ||
        address_space_map_user_page_owned(&lifecycle_parent.address_space,
                                          PROSENJIT_USER_TEST_VA,
                                          lifecycle_user_page,
                                          PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0 ||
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

    struct pros_thread init_thread;
    struct pros_thread worker_thread;
    serial_write("ProsenjitOS: scheduler diagnostic manager-init begin\n");
    int scheduler_manager_rc = thread_manager_init();
    serial_write("ProsenjitOS: scheduler diagnostic manager-init rc=");
    serial_hex64((uint64_t)(int64_t)scheduler_manager_rc);
    serial_write("\n");
    if (scheduler_manager_rc != 0) {
        serial_write("ProsenjitOS: ERROR thread manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: scheduler diagnostic kernel-selftest begin\n");
    int scheduler_selftest_rc = thread_kernel_selftest();
    serial_write("ProsenjitOS: scheduler diagnostic kernel-selftest rc=");
    serial_hex64((uint64_t)(int64_t)scheduler_selftest_rc);
    serial_write("\n");
    if (scheduler_selftest_rc != 0) {
        serial_write("ProsenjitOS: ERROR kernel thread self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    uint32_t scheduler_failure_stage = 0u;
    if (thread_init(&init_thread, &init_process, 1,
                    (uint64_t)(uintptr_t)scheduler_test_init_entry) != 0)
        scheduler_failure_stage = 1u;
    else if (thread_init(&worker_thread, &init_process, 2,
                         (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0)
        scheduler_failure_stage = 2u;
    else if (thread_set_state(&init_thread, PROS_THREAD_READY) != 0)
        scheduler_failure_stage = 3u;
    else if (thread_set_state(&worker_thread, PROS_THREAD_READY) != 0)
        scheduler_failure_stage = 4u;
    else if (thread_enqueue(&init_thread) != 0)
        scheduler_failure_stage = 5u;
    else if (thread_enqueue(&worker_thread) != 0)
        scheduler_failure_stage = 6u;
    /* A queued thread must reject direct BLOCKED publication. */
    else if (thread_set_state(&worker_thread, PROS_THREAD_BLOCKED) == 0)
        scheduler_failure_stage = 7u;
    else if (thread_state(&worker_thread) != PROS_THREAD_READY)
        scheduler_failure_stage = 8u;
    else if (thread_schedule() != 0)
        scheduler_failure_stage = 9u;
    else if (thread_current() != &init_thread)
        scheduler_failure_stage = 10u;
    else if (thread_state(&init_thread) != PROS_THREAD_RUNNING)
        scheduler_failure_stage = 11u;
    else if (kernel_cpu_get_kernel_stack() !=
             (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
             init_thread.kernel_stack_size)
        scheduler_failure_stage = 12u;
    else if (thread_schedule() != 0)
        scheduler_failure_stage = 13u;
    /*
     * This self-test invokes the scheduler directly rather than entering
     * the assembly context-switch path. Model the assembly's post-stack-
     * switch release hook while still executing on the bootstrap stack.
     */
    else if ((thread_schedule_release_outgoing(),
              thread_current() != &worker_thread))
        scheduler_failure_stage = 14u;
    else if (thread_state(&worker_thread) != PROS_THREAD_RUNNING)
        scheduler_failure_stage = 15u;
    else if (kernel_cpu_get_kernel_stack() !=
             (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
             worker_thread.kernel_stack_size)
        scheduler_failure_stage = 16u;
    else if (thread_schedule() != 0)
        scheduler_failure_stage = 17u;
    else if ((thread_schedule_release_outgoing(),
              thread_current() != &init_thread))
        scheduler_failure_stage = 18u;
    else if (thread_state(&init_thread) != PROS_THREAD_RUNNING)
        scheduler_failure_stage = 19u;
    else if (kernel_cpu_get_kernel_stack() !=
             (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
             init_thread.kernel_stack_size)
        scheduler_failure_stage = 20u;
    if (scheduler_failure_stage != 0u) {
        serial_write("ProsenjitOS: scheduler foundation failure stage=");
        serial_hex64(scheduler_failure_stage);
        serial_write("; current=");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write("; init-state=");
        serial_hex64(thread_state(&init_thread));
        serial_write("; worker-state=");
        serial_hex64(thread_state(&worker_thread));
        serial_write("; TSS-RSP0=");
        serial_hex64(kernel_cpu_get_kernel_stack());
        serial_write("\nProsenjitOS: ERROR thread scheduler foundation test failed\n");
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
    if (thread_init(&init_thread, &init_process, 99,
                    (uint64_t)(uintptr_t)scheduler_test_init_entry) == 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        init_thread.interrupt_frame != 0 ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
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

    worker_thread.process = &init_process;
    worker_thread.state = PROS_THREAD_READY;
    if (thread_enqueue(&worker_thread) != 0 ||
        thread_schedule() != 0 ||
        thread_current() != &worker_thread ||
        thread_state(&worker_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR scheduler eligibility recovery switch-to-worker failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * This regression drives thread_schedule() directly from the bootstrap
     * test stack. Mirror the assembly post-switch release before scheduling
     * again, otherwise the outgoing CPU-owner reference remains published.
     */
    thread_schedule_release_outgoing();
    if (address_space_destroy(&scheduler_blocked_owner.address_space) != 0) {
        serial_write("ProsenjitOS: ERROR scheduler eligibility recovery address-space cleanup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Restore the scheduler's expected init-thread context for IPC tests. */
    if (thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR scheduler eligibility recovery switch-to-init failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    thread_schedule_release_outgoing();
    serial_write("ProsenjitOS: blocked/quarantined process scheduler regression passed\n");

    /*
     * A quarantine-clear queue admission can fail transiently (for example,
     * a stale linkage guard). The original process state and this thread's
     * saved runnable state must survive so a later clear can finish restore.
     */
    {
        struct pros_process retry_owner;
        struct pros_thread retry_thread;
        if (process_create(&init_process, &retry_owner, 0xB102u,
                           PROS_SECURITY_LIMITED) != 0 ||
            thread_init(&retry_thread, &retry_owner, 0xB102u,
                        (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
            thread_set_state(&retry_thread, PROS_THREAD_READY) != 0 ||
            thread_enqueue(&retry_thread) != 0 ||
            thread_process_quarantine(&retry_owner, 1) != 0 ||
            retry_owner.quarantined == 0u ||
            retry_thread.state != PROS_THREAD_BLOCKED ||
            retry_thread.quarantine_saved_valid == 0u) {
            serial_write("ProsenjitOS: ERROR quarantine restore-retry setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        /* Force only the run-queue linkage precondition to fail once. */
        retry_thread.next = &init_thread;
        int first_clear = thread_process_quarantine(&retry_owner, 0);
        if (first_clear == 0 || retry_owner.quarantined != 0u ||
            retry_owner.state != PROS_PROCESS_READY ||
            retry_owner.quarantine_previous_state !=
                (PROS_PROCESS_READY + 1u) ||
            retry_thread.state != PROS_THREAD_BLOCKED ||
            retry_thread.quarantine_saved_valid == 0u) {
            serial_write("ProsenjitOS: ERROR quarantine restore failure was not retained\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        retry_thread.next = 0;
        if (thread_process_quarantine(&retry_owner, 0) != 0 ||
            retry_owner.quarantined != 0u ||
            retry_owner.quarantine_previous_state != 0u ||
            retry_thread.state != PROS_THREAD_READY ||
            retry_thread.quarantine_saved_valid != 0u ||
            process_exit(&retry_owner, 24) != 0 ||
            process_wait(&init_process, retry_owner.pid, &waited_exit) != 0 ||
            waited_exit != 24 ||
            retry_thread.state != PROS_THREAD_DEAD ||
            retry_thread.kernel_stack_base != 0) {
            serial_write("ProsenjitOS: ERROR quarantine restore retry regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: quarantine partial-restore retry regression passed\n");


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
        uint64_t saved_rsp0 = kernel_cpu_get_kernel_stack();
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
            thread_set_state(&ipc_exit_thread, PROS_THREAD_BLOCKED) != 0 ||
            thread_reference_get(&ipc_exit_thread) != 0 ||
            object_retain(&ipc_exit_channel.object) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter process-exit setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.wait_channel = &ipc_exit_channel;
        ipc_exit_thread.blocked_object = &ipc_exit_channel.object;
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
        ipc_exit_channel.waiters[0] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 1u;

        if (process_exit(&ipc_exit_process, 22) != 0 ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_DEAD ||
            ipc_exit_channel.waiter_count != 0u ||
            ipc_exit_channel.waiters[0] != 0 ||
            ipc_exit_thread.wait_channel != 0 ||
            ipc_exit_thread.blocked_object != 0 ||
            ipc_exit_channel.object.refcount != 1u ||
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
        init_thread.wait_channel != &ipc_wait_test) {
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
    if (!early_wake_switch) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup returned null frame\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_current() != &worker_thread ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        worker_thread.interrupt_frame != 0 ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup scheduler selection failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (init_thread.wait_channel != 0 || init_thread.blocked_syscall != 0 ||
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
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup frame/queue validation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * The receiver now owns a valid saved USER IRET frame. A cooperative
     * context switch must leave it queued, preserve its queue reference, and
     * refuse to consume it through thread_context_switch().
     */
    /*
     * Keep the assertion window atomic with respect to the periodic timer:
     * otherwise a timer-driven IRET switch can legitimately change the
     * current thread between outgoing-reference release and this cooperative
     * scheduler check, making the expected worker/current-thread comparison
     * nondeterministic.
     */
    uint64_t cooperative_test_rflags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(cooperative_test_rflags) :: "memory");
    /*
     * The outgoing CPU-owner reference is expected to be released here:
     * the interrupt scheduler already selected worker_thread, and the real
     * assembly path performs this release only after moving to its stack.
     * This self-test remains on the bootstrap stack, so record the retained
     * READY/queue ownership baseline after modeling that release.
     */
    thread_schedule_release_outgoing();
    uint32_t early_wake_refs = thread_reference_count(&init_thread);
    int cooperative_schedule_rc = thread_schedule();
    int cooperative_user_frame_preserved =
        cooperative_schedule_rc != 0 &&
        thread_current() == &worker_thread &&
        thread_state(&init_thread) == PROS_THREAD_READY &&
        init_thread.interrupt_frame == &init_thread.user_interrupt_frame_storage &&
        init_thread.interrupt_frame_kind == PROS_INTERRUPT_FRAME_USER &&
        thread_reference_count(&init_thread) == early_wake_refs;
    __asm__ volatile ("pushq %0; popfq"
                      :: "r"(cooperative_test_rflags) : "memory", "cc");
    if (!cooperative_user_frame_preserved) {
        serial_write("ProsenjitOS: ERROR cooperative scheduler consumed saved USER frame; rc=");
        serial_hex64((uint64_t)(int64_t)cooperative_schedule_rc);
        serial_write("; current=");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write("; expected=");
        serial_hex64((uint64_t)(uintptr_t)&worker_thread);
        serial_write("; init-state=");
        serial_hex64(thread_state(&init_thread));
        serial_write("; refs=");
        serial_hex64(thread_reference_count(&init_thread));
        serial_write("; expected-refs=");
        serial_hex64(early_wake_refs);
        serial_write("\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* The interrupt scheduler is the only valid path to resume that frame. */
    scheduler_worker_frame.rax = 0x3333333333333333ULL;
    scheduler_worker_frame.rip =
        (uint64_t)(uintptr_t)thread_start_trampoline;
    scheduler_worker_frame.cs = 0x08u;
    scheduler_worker_frame.rflags = 0x202u;
    scheduler_worker_frame.user_rsp =
        (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
        worker_thread.kernel_stack_size;
    scheduler_worker_frame.user_ss = 0x10u;
    struct pros_interrupt_frame *early_wake_resume =
        thread_schedule_interrupt(&scheduler_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (early_wake_resume != &init_thread.user_interrupt_frame_storage ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        thread_state(&worker_thread) != PROS_THREAD_READY) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup IRET resume selection failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    thread_schedule_release_outgoing();

    /* This worker frame is a synthetic first-run fixture; no IRET executed. */
    if (thread_reset_unstarted_ready_frame(
            &worker_thread, &worker_thread.kernel_interrupt_frame_storage) != 0) {
        serial_write("ProsenjitOS: ERROR early-wakeup synthetic worker frame retirement failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC wait-queue block/wakeup test passed\n");
    serial_write("ProsenjitOS: IPC early-wakeup stale-frame retry regression passed\n");
    serial_write("ProsenjitOS: cooperative scheduler defers saved USER IRET frame passed\n");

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
     * A waiter without a published syscall continuation must never become
     * visible to senders. Drain the queued message, then verify registration
     * fails without changing scheduler state or acquiring waiter references.
     */
    {
        uint8_t drained_message[PROSENJIT_IPC_MESSAGE_MAX];
        uint32_t drained_length = 0u;
        if (ipc_channel_receive(&ipc_wait_test, drained_message,
                                sizeof(drained_message), &drained_length) !=
                PROSENJIT_IPC_OK ||
            drained_length != sizeof(wait_message)) {
            serial_write("ProsenjitOS: ERROR IPC continuation test could not drain queued message\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        uint32_t thread_refs_before = thread_reference_count(&init_thread);
        uint32_t object_refs_before = ipc_wait_test.object.refcount;
        if (init_thread.blocked_syscall != 0u ||
            ipc_channel_wait(&ipc_wait_test, &init_thread) !=
                PROSENJIT_IPC_EINVAL ||
            thread_state(&init_thread) != PROS_THREAD_RUNNING ||
            init_thread.wait_channel != 0 ||
            init_thread.blocked_object != 0 ||
            ipc_wait_test.waiter_count != 0u ||
            thread_reference_count(&init_thread) != thread_refs_before ||
            ipc_wait_test.object.refcount != object_refs_before) {
            serial_write("ProsenjitOS: ERROR unpublished IPC continuation registration regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: IPC unpublished continuation registration guard passed\n");
    if (ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) !=
        PROSENJIT_IPC_OK || ipc_channel_count(&ipc_wait_test) != 1u) {
        serial_write("ProsenjitOS: ERROR IPC cancellation fixture requeue failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * Exact-waiter regression: with two receivers registered on one channel,
     * waking the second waiter must not consume the first waiter's slot or
     * transition the first thread. Teardown then verifies the remaining
     * waiter reference is cancelled and both thread objects can be reaped.
     */
    {
        struct pros_process multi_wait_process;
        struct pros_thread first_waiter;
        struct pros_thread second_waiter;
        struct pros_ipc_channel multi_wait_channel;
        const uint8_t queued[] = { 'M', 'U', 'L', 'T', 'I' };
        if (process_create(&init_process, &multi_wait_process, 0x4D574149u,
                           PROS_SECURITY_LIMITED) != 0 ||
            ipc_channel_init(&multi_wait_channel) != PROSENJIT_IPC_OK ||
            ipc_channel_send(&multi_wait_channel, queued, sizeof(queued)) !=
                PROSENJIT_IPC_OK ||
            thread_init(&first_waiter, &multi_wait_process, 0x4D5701u,
                        (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
            thread_init(&second_waiter, &multi_wait_process, 0x4D5702u,
                        (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
            thread_set_state(&first_waiter, PROS_THREAD_BLOCKED) != 0 ||
            thread_set_state(&second_waiter, PROS_THREAD_BLOCKED) != 0 ||
            thread_reference_get(&first_waiter) != 0 ||
            thread_reference_get(&second_waiter) != 0 ||
            object_retain(&multi_wait_channel.object) != 0 ||
            object_retain(&multi_wait_channel.object) != 0) {
            serial_write("ProsenjitOS: ERROR multi-waiter IPC setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        first_waiter.wait_channel = &multi_wait_channel;
        second_waiter.wait_channel = &multi_wait_channel;
        first_waiter.blocked_object = &multi_wait_channel.object;
        second_waiter.blocked_object = &multi_wait_channel.object;
        multi_wait_channel.waiters[0] = &first_waiter;
        multi_wait_channel.waiters[1] = &second_waiter;
        multi_wait_channel.waiter_count = 2u;

        if (thread_process_quarantine(&multi_wait_process, 1) != 0 ||
            ipc_channel_send(&multi_wait_channel, queued, sizeof(queued)) !=
                PROSENJIT_IPC_OK ||
            thread_state(&first_waiter) != PROS_THREAD_BLOCKED ||
            thread_state(&second_waiter) != PROS_THREAD_BLOCKED ||
            multi_wait_channel.waiter_count != 2u ||
            multi_wait_channel.wake_outstanding != 0u ||
            thread_process_quarantine(&multi_wait_process, 0) != 0 ||
            thread_state(&first_waiter) != PROS_THREAD_READY ||
            first_waiter.wait_channel != 0 ||
            thread_state(&second_waiter) != PROS_THREAD_BLOCKED ||
            multi_wait_channel.waiter_count != 1u ||
            multi_wait_channel.waiters[0] != &second_waiter ||
            multi_wait_channel.wake_outstanding != 1u ||
            ipc_channel_send(&multi_wait_channel, queued, sizeof(queued)) !=
                PROSENJIT_IPC_OK ||
            thread_state(&second_waiter) != PROS_THREAD_READY ||
            second_waiter.wait_channel != 0 ||
            multi_wait_channel.waiter_count != 0u ||
            multi_wait_channel.wake_outstanding != 2u ||
            thread_reference_count(&first_waiter) != 3u ||
            thread_reference_count(&second_waiter) != 3u) {
            serial_write("ProsenjitOS: ERROR exact IPC waiter wake isolation failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        /*
         * Exercise the receive-side reservation release as if each awakened
         * thread had resumed its syscall. Keep IRQs disabled while swapping
         * only the test CPU's current-thread identity; no context switch occurs.
         */
        {
            struct pros_cpu_local *test_cpu = kernel_cpu_current_local();
            uint64_t saved_flags = 0;
            uint64_t saved_current = 0;
            uint8_t receive_buffer[sizeof(queued)];
            uint32_t receive_length = 0;
            if (!test_cpu) {
                serial_write("ProsenjitOS: ERROR IPC reservation receive CPU lookup failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            __asm__ volatile ("pushfq; pop %0; cli"
                              : "=r"(saved_flags) :: "memory");
            saved_current = test_cpu->current_thread;
            test_cpu->current_thread = (uint64_t)(uintptr_t)&first_waiter;
            int first_receive = ipc_channel_receive(
                &multi_wait_channel, receive_buffer,
                sizeof(receive_buffer), &receive_length);
            int first_release_ok =
                first_receive == PROSENJIT_IPC_OK &&
                receive_length == sizeof(queued) &&
                receive_buffer[0] == queued[0] &&
                first_waiter.blocked_object == 0 &&
                first_waiter.ipc_wake_reserved == 0u &&
                multi_wait_channel.wake_outstanding == 1u &&
                multi_wait_channel.object.refcount == 2u &&
                thread_reference_count(&first_waiter) == 2u;

            int second_reservation_held =
                second_waiter.blocked_object == &multi_wait_channel.object &&
                second_waiter.ipc_wake_reserved != 0u &&
                multi_wait_channel.wake_outstanding == 1u &&
                multi_wait_channel.count == 2u &&
                multi_wait_channel.object.refcount == 2u &&
                thread_reference_count(&second_waiter) == 3u;
            test_cpu->current_thread = saved_current;
            __asm__ volatile ("push %0; popfq" :: "r"(saved_flags)
                              : "memory", "cc");
            if (!first_release_ok || !second_reservation_held) {
                serial_write("ProsenjitOS: ERROR IPC receive reservation release regression failed; first_rc=");
                serial_hex64((uint64_t)(int64_t)first_receive);
                serial_write(" first_len=");
                serial_hex64(receive_length);
                serial_write(" first_blocked=");
                serial_hex64((uint64_t)(uintptr_t)first_waiter.blocked_object);
                serial_write(" first_reserved=");
                serial_hex64(first_waiter.ipc_wake_reserved);
                serial_write(" wake_outstanding=");
                serial_hex64(multi_wait_channel.wake_outstanding);
                serial_write(" count=");
                serial_hex64(multi_wait_channel.count);
                serial_write(" object_refs=");
                serial_hex64(multi_wait_channel.object.refcount);
                serial_write(" first_thread_refs=");
                serial_hex64(thread_reference_count(&first_waiter));
                serial_write(" second_blocked=");
                serial_hex64((uint64_t)(uintptr_t)second_waiter.blocked_object);
                serial_write(" second_reserved=");
                serial_hex64(second_waiter.ipc_wake_reserved);
                serial_write(" second_thread_refs=");
                serial_hex64(thread_reference_count(&second_waiter));
                serial_write("\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        if (process_exit(&multi_wait_process, 23) != 0 ||
            multi_wait_channel.waiter_count != 0u ||
            multi_wait_channel.waiters[0] != 0 ||
            thread_state(&first_waiter) != PROS_THREAD_DEAD ||
            thread_state(&second_waiter) != PROS_THREAD_DEAD ||
            process_wait(&init_process, multi_wait_process.pid, &waited_exit) != 0 ||
            waited_exit != 23 ||
            first_waiter.kernel_stack_base != 0 ||
            second_waiter.kernel_stack_base != 0 ||
            multi_wait_channel.object.refcount != 1u ||
            multi_wait_channel.wake_outstanding != 0u ||
            first_waiter.blocked_object != 0 ||
            first_waiter.ipc_wake_reserved != 0u ||
            second_waiter.blocked_object != 0 ||
            second_waiter.ipc_wake_reserved != 0u) {
            serial_write("ProsenjitOS: ERROR multi-waiter IPC teardown failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: exact multi-waiter IPC wake isolation regression passed\n");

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
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        ipc_wait_test.waiter_count != 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EEMPTY) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation registration regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int cancel_wake_rc = thread_wake(&init_thread);
    if (cancel_wake_rc != 0 ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.user_interrupt_frame_storage.rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.user_interrupt_frame_storage.rip != 0x2000) {
        serial_write("ProsenjitOS: ERROR IPC cancellation wake stage 1; rc=");
        serial_hex64((uint64_t)(int64_t)cancel_wake_rc);
        serial_write(" state=");
        serial_hex64(thread_state(&init_thread));
        serial_write(" refs=");
        serial_hex64(thread_reference_count(&init_thread));
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    int cancel_schedule_first = thread_schedule();
    if (cancel_schedule_first != 0 ||
        thread_current() != &worker_thread) {
        serial_write("ProsenjitOS: ERROR IPC cancellation wake stage 2; rc=");
        serial_hex64((uint64_t)(int64_t)cancel_schedule_first);
        serial_write(" current=");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write(" worker=");
        serial_hex64((uint64_t)(uintptr_t)&worker_thread);
        serial_write(" init-state=");
        serial_hex64(thread_state(&init_thread));
        serial_write(" init-refs=");
        serial_hex64(thread_reference_count(&init_thread));
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Model the assembly stack handoff before the next cooperative switch. */
    thread_schedule_release_outgoing();

    scheduler_worker_frame.rax = 0x4444444444444444ULL;
    scheduler_worker_frame.rip =
        (uint64_t)(uintptr_t)thread_start_trampoline;
    scheduler_worker_frame.cs = 0x08u;
    scheduler_worker_frame.rflags = 0x202u;
    scheduler_worker_frame.user_rsp =
        (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
        worker_thread.kernel_stack_size;
    scheduler_worker_frame.user_ss = 0x10u;
    struct pros_interrupt_frame *cancel_resume =
        thread_schedule_interrupt(&scheduler_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (cancel_resume != &init_thread.user_interrupt_frame_storage ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        init_thread.interrupt_frame != 0 ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE) {
        serial_write("ProsenjitOS: ERROR IPC cancellation wake stage 3: IRET resume selection failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Release the outgoing worker CPU reference after the interrupt handoff. */
    thread_schedule_release_outgoing();

    /* A saved KERNEL continuation must also stay out of cooperative switching. */
    uint32_t kernel_frame_refs = thread_reference_count(&worker_thread);
    if (thread_schedule() == 0 ||
        thread_current() != &init_thread ||
        thread_state(&worker_thread) != PROS_THREAD_READY ||
        worker_thread.interrupt_frame !=
            &worker_thread.kernel_interrupt_frame_storage ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        thread_reference_count(&worker_thread) != kernel_frame_refs) {
        serial_write("ProsenjitOS: ERROR cooperative scheduler consumed saved KERNEL frame\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC waiter cancellation and wake recovery regression passed\n");
    serial_write("ProsenjitOS: cooperative scheduler defers saved KERNEL IRET frame passed\n");

    /* Regression guard for interrupt-driven scheduler frame save/restore. */
    scheduler_init_frame.rax = 0x1111111111111111ULL;
    scheduler_init_frame.rip =
        (uint64_t)(uintptr_t)thread_start_trampoline;
    scheduler_init_frame.cs = 0x08;
    scheduler_init_frame.rflags = 0x202;
    scheduler_init_frame.user_rsp =
        (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
        init_thread.kernel_stack_size;
    scheduler_init_frame.user_ss = 0x10u;
    struct pros_interrupt_frame *first_switch =
        thread_schedule_interrupt(&scheduler_init_frame, PROS_INTERRUPT_FRAME_KERNEL);
    if (thread_current() != &worker_thread ||
        first_switch != &worker_thread.kernel_interrupt_frame_storage ||
        worker_thread.interrupt_frame != 0 ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        first_switch->rip != (uint64_t)(uintptr_t)thread_start_trampoline ||
        kernel_cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
            worker_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR interrupt-frame first-switch regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * Directly invoking the interrupt scheduler bypasses isr32's entry-side
     * release on the incoming stack. Model that handoff before simulating
     * the next interrupt on the selected worker.
     */
    thread_schedule_release_outgoing();

    scheduler_worker_frame.rax = 0x2222222222222222ULL;
    scheduler_worker_frame.rip =
        (uint64_t)(uintptr_t)thread_start_trampoline;
    scheduler_worker_frame.cs = 0x08;
    scheduler_worker_frame.rflags = 0x202;
    scheduler_worker_frame.user_rsp =
        (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
        worker_thread.kernel_stack_size;
    scheduler_worker_frame.user_ss = 0x10u;
    struct pros_interrupt_frame *second_switch =
        thread_schedule_interrupt(&scheduler_worker_frame, PROS_INTERRUPT_FRAME_KERNEL);
    if (thread_current() != &init_thread ||
        second_switch != &init_thread.kernel_interrupt_frame_storage ||
        init_thread.interrupt_frame != 0 ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        scheduler_init_frame.rax != 0x1111111111111111ULL ||
        scheduler_init_frame.rip !=
            (uint64_t)(uintptr_t)thread_start_trampoline ||
        worker_thread.interrupt_frame != &worker_thread.kernel_interrupt_frame_storage ||
        kernel_cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR interrupt-frame save/restore regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Retire the worker owner after the simulated second interrupt handoff. */
    thread_schedule_release_outgoing();
    /* Retire the synthetic worker continuation before runtime scheduling. */
    if (thread_reset_unstarted_ready_frame(&worker_thread,
                                           &worker_thread.kernel_interrupt_frame_storage) != 0) {
        serial_write("ProsenjitOS: ERROR synthetic scheduler frame retirement failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: synthetic scheduler frame retired before runtime scheduling\\n");
    serial_write("ProsenjitOS: interrupt scheduler consumes selected IRET metadata passed\\n");
    serial_write("ProsenjitOS: interrupt-frame scheduler save/restore test passed\\n");
    serial_write("ProsenjitOS: TSS RSP0 follows interrupt-frame scheduler switches passed\\n");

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

        /*
         * This test calls the scheduler directly from the bootstrap stack.
         * Model the assembly's incoming-stack release before the next switch.
         */
        thread_schedule_release_outgoing();

        switch_failure_root = switch_failure_process.address_space.root;
        switch_failure_process.address_space.root = 0;
        serial_write("ProsenjitOS: scheduler rollback diag 6 failed-root second schedule begin\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 6 second thread_schedule rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc == 0 || thread_current() != &worker_thread ||
            thread_state(&worker_thread) != PROS_THREAD_RUNNING ||
            process_current() != &init_process ||
            thread_state(&switch_failure_thread) != PROS_THREAD_READY ||
            kernel_cpu_get_kernel_stack() !=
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

        serial_write("ProsenjitOS: scheduler rollback diag 9 state current=");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write(" init=");
        serial_hex64((uint64_t)(uintptr_t)&init_thread);
        serial_write(" init-state=");
        serial_hex64(thread_state(&init_thread));
        serial_write(" init-owner=");
        serial_hex64(init_thread.owner_kind);
        serial_write(" init-process=");
        serial_hex64((uint64_t)(uintptr_t)init_thread.process);
        serial_write(" init-refs=");
        serial_hex64(thread_reference_count(&init_thread));
        serial_write(" init-next=");
        serial_hex64((uint64_t)(uintptr_t)init_thread.next);
        serial_write(" init-prev=");
        serial_hex64((uint64_t)(uintptr_t)init_thread.prev);
        serial_write(" runnable=");
        serial_hex64((uint64_t)thread_has_runnable());
        serial_write("\\n");
        serial_write("ProsenjitOS: scheduler rollback diag 9 final thread_schedule begin\\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 9 final thread_schedule rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\\n");
        if (stage_rc != 0 || thread_current() != &init_thread ||
            thread_state(&init_thread) != PROS_THREAD_RUNNING ||
            kernel_cpu_get_kernel_stack() !=
                (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
                init_thread.kernel_stack_size) {
            serial_write("ProsenjitOS: ERROR scheduler switch-failure cleanup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        /* Retire the outgoing worker reference after this simulated handoff. */
        thread_schedule_release_outgoing();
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
    int process_test_rc = process_selftest();
    if (process_test_rc != 0) {
        serial_write("ProsenjitOS: ERROR process lifecycle self-test failed rc=");
        serial_hex64((uint64_t)(int64_t)process_test_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process lifecycle self-test passed\n");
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
    if (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC ||
        boot_magic == PROSENJIT_BOOT_V1_MAGIC) {
        struct pros_ata_pio native_ata;
        struct pros_partition partitions[4];
        struct pros_partition_device native_partition_view;
        struct pros_prosenjitfs native_fs;
        struct pros_vfs_file native_file;
        const struct pros_partition *native_partition = 0;
        uint32_t partition_count = 0u;
        uint32_t done = 0u;
        uint64_t translated_lba = 0u;
        uint32_t trace_count = 0u;
        uint8_t sector[512];
        static const uint8_t native_payload[] = {
            'N', 'A', 'T', 'I', 'V', 'E', '-', 'P', 'F', 'S', 0xA5u
        };
        uint8_t native_readback[sizeof(native_payload)];

        int native_rc = pros_ata_pio_selftest();
        if (native_rc != PROS_ATA_OK)
            native_storage_fail("ATA PIO probe/read", native_rc);
        serial_write("ProsenjitOS: ATA PIO real-disk block path self-test passed\n");

        native_rc = pros_ata_pio_probe(&native_ata);
        if (native_rc != PROS_ATA_OK)
            native_storage_fail("ATA PIO device probe", native_rc);
        native_rc = partition_read_mbr(&native_ata.block, partitions, 4u,
                                       &partition_count);
        if (native_rc != PROS_PARTITION_OK)
            native_storage_fail("MBR partition parse", native_rc);
        for (uint32_t i = 0u; i < partition_count; ++i) {
            if (partitions[i].mbr_type == 0xDAu &&
                partitions[i].first_lba == 2048u &&
                partitions[i].sector_count == 512u) {
                native_partition = &partitions[i];
                break;
            }
        }
        if (!native_partition)
            native_storage_fail("ProsenjitFS MBR partition missing", -1);
        native_rc = partition_device_init(&native_partition_view,
                                          &native_ata.block,
                                          native_partition);
        if (native_rc != PROS_PARTITION_OK)
            native_storage_fail("partition block-device setup", native_rc);

        if (block_device_read(&native_partition_view.device, 0u, 1u,
                              sector) != PROS_BLOCK_OK ||
            partition_trace_find(&native_partition_view, 0u, 0u,
                                 &translated_lba, &trace_count) !=
                PROS_PARTITION_OK ||
            translated_lba != native_partition->first_lba ||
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
            uint32_t tx_stage = 0u, tx_count = 0u;
            uint32_t tx_before_clear = 0u, tx_after_clear = 0u;
            int tx_clear_rc = PROSENJITFS_OK;
            (void)prosenjitfs_tx_diag_get(&tx_stage, &tx_count,
                                          &tx_before_clear,
                                          &tx_after_clear, &tx_clear_rc);
            serial_write("ProsenjitOS: native write diagnostics tx_stage=");
            serial_hex64(tx_stage);
            serial_write(" tx_count=");
            serial_hex64(tx_count);
            serial_write(" tx_before_clear=");
            serial_hex64(tx_before_clear);
            serial_write(" tx_after_clear=");
            serial_hex64(tx_after_clear);
            serial_write(" tx_clear_rc=");
            serial_hex64((uint64_t)(int64_t)tx_clear_rc);
            serial_write(" fs_io_lock=");
            serial_hex64(__atomic_load_n(&native_fs.io_lock, __ATOMIC_ACQUIRE));
            serial_write(" ata_trace_count=");
            serial_hex64(native_ata.trace_count);
            serial_write("\\n");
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
        serial_write("ProsenjitOS: ATA PIO -> MBR -> ProsenjitFS persistent mount test passed\n");
    }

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
        int network_selftest_rc = pros_net_selftest();
        if (network_selftest_rc != PROS_NET_OK) {
            serial_write("ProsenjitOS: ERROR network protocol/socket self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)network_selftest_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: network protocol/socket self-test passed\n");

    /*
     * PCI enumeration foundation: probe the standard PCI configuration
     * mechanism before entering CPL3. The scanner is deliberately read-only;
     * later driver work can build on this inventory without claiming device
     * ownership yet.
     */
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
    if (pros_usb_desc_selftest() != PROS_USB_DESC_OK) {
        serial_write("ProsenjitOS: ERROR USB descriptor self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: USB MSC descriptor self-test passed\n");
    {
        uint32_t pci_count = 0u;
        if (pci_scan(pci_inventory, PROS_PCI_MAX_DEVICES, &pci_count) != PROS_PCI_OK) {
            serial_write("ProsenjitOS: ERROR PCI enumeration failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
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
                        int detach_rc = pros_usb_msc_detach(
                            &resources->device_slot.msc);
                        serial_write("ProsenjitOS: ERROR xHCI MSC controller owner rebinding failed; block publication revoked; detach rc = ");
                        serial_hex64((uint64_t)(int64_t)detach_rc);
                        serial_write("; DMA owner retained\n");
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
    /*
     * Keep local interrupts disabled from worker publication through IRETQ:
     * otherwise a timer tick could run the sender before CPL3 issues RECEIVE,
     * turning this into an immediate queued-message test instead of a block/wake test.
     */
    __asm__ volatile ("cli" ::: "memory");
    ipc_runtime_sender_channel = &user_test_channel;
    ipc_runtime_receiver_thread = &init_thread;
    __atomic_store_n(&ipc_runtime_sender_sent, 0u, __ATOMIC_RELEASE);
    if (thread_init_kernel(&ipc_runtime_sender_thread, 0x49504353u,
                           (uint64_t)(uintptr_t)ipc_runtime_sender_entry) != 0 ||
        thread_set_state(&ipc_runtime_sender_thread, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&ipc_runtime_sender_thread) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 IPC sender worker setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: entering CPL3 blocked IPC receive runtime test\\n");
    enter_user_mode(elf_result.entry, elf_result.stack_top, user_test_handle);
}
