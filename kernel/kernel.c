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
#include "acpi_osl.h"
#include "serial.h"
#include "../include/abi/syscall.h"
#include "../include/abi/boot.h"

#define MULTIBOOT2_BOOT_MAGIC 0x36D76289u
#define PROSENJIT_NATIVE_BOOT_MAGIC 0x534F5250u
#define VGA_ADDRESS 0xB8000u
#define VGA_COLUMNS 80u
#define VGA_ROWS 25u
#define IDT_ENTRIES 256u
#define USER_DATA_VA PROSENJIT_USER_TEST_VA

static volatile uint16_t *const VGA = (uint16_t *)VGA_ADDRESS;

static struct pros_interrupt_frame scheduler_init_frame;
static struct pros_interrupt_frame scheduler_worker_frame;

/* QEMU end-to-end CPL3 IPC blocking test: a kernel sender wakes this receiver. */
static struct pros_ipc_channel *cpl3_ipc_test_channel;
static struct pros_thread *cpl3_ipc_test_receiver;
static struct pros_thread cpl3_ipc_sender_thread;
static struct pros_process *cpl3_spawn_child;
static struct pros_thread *cpl3_spawn_child_thread;
static struct pros_thread cpl3_spawn_reap_worker;
static struct pros_process *cpl3_spawn_parent;
static uint64_t cpl3_spawn_child_pid;
static uint64_t cpl3_spawn_image_size;
static volatile uint8_t cpl3_spawn_timer_preempt_observed;


static volatile uint64_t scheduler_test_init_progress;
static volatile uint64_t scheduler_test_worker_progress;
static volatile uint64_t health_exception_count;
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
/* Keep the validated firmware RSDP in one page-aligned kernel-owned page.
 * ACPICA's OSL consumes its physical address, not the original firmware pointer. */
static uint8_t boot_acpi_rsdp[PROS_ACPI_MB2_MAX_RSDP_SIZE]
    __attribute__((aligned(4096)));
static size_t boot_acpi_rsdp_size;
static struct pros_acpi_root_result boot_acpi_topology;

#define ACPI_BOOT_MAP_NONE 0u
#define ACPI_BOOT_MAP_MULTIBOOT2 1u
#define ACPI_BOOT_MAP_V1 2u
struct acpi_boot_memory_context {
    uint32_t kind;
    uint32_t multiboot2_info;
    struct pros_boot_v1_view v1;
};
static struct acpi_boot_memory_context boot_acpi_memory;

void *pros_acpi_get_boot_memory_context(void)
{
    return &boot_acpi_memory;
}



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
void pros_serial_write(const char *text) {
    if (!text) return;
    for (uint32_t i = 0; text[i] != '\0'; ++i) {
        if (text[i] == '\n') serial_putc('\r');
        serial_putc(text[i]);
    }
}
static void serial_write(const char *text) { pros_serial_write(text); }
static void serial_hex64(uint64_t value);

static void cpl3_ipc_sender_thread_entry(void) {
    static const uint8_t payload[] = { 'W', 'A', 'K', 'E' };
    struct pros_thread *receiver = cpl3_ipc_test_receiver;

    /* Keep the send and post-wake validation in one UP critical section. */
    __asm__ volatile ("cli" ::: "memory");
    if (!cpl3_ipc_test_channel || !receiver ||
        ipc_channel_send(cpl3_ipc_test_channel, payload, sizeof(payload)) !=
            PROSENJIT_IPC_OK) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC sender could not publish payload\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* The sender runs only after the CPL3 receiver blocks in INT 0x80. */
    if (thread_state(receiver) != PROS_THREAD_READY ||
        receiver->wait_channel != cpl3_ipc_test_channel ||
        receiver->blocked_syscall != 0 ||
        cpl3_ipc_test_channel->waiter_count != 1u ||
        receiver->interrupt_frame != &receiver->user_interrupt_frame_storage ||
        receiver->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        receiver->interrupt_frame->rax != PROSENJIT_SYS_IPC_RECEIVE ||
        receiver->interrupt_frame->cs != 0x1Bu ||
        receiver->interrupt_frame->user_ss != 0x23u ||
        receiver->interrupt_frame->user_rsp == 0u) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC receiver frame was not safely woken\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    serial_write("ProsenjitOS: CPL3 blocked IPC sender wake/frame verification passed\n");
    /* Timer IRQ on this CPL0 sender context hands off to the saved CPL3 frame. */
    for (;;) __asm__ volatile ("sti; hlt" ::: "memory");
}

static void serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    serial_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4) serial_putc(hex[(value >> shift) & 0xFu]);
}

int pros_acpi_map_phys(void *context, uint64_t physical,
                          size_t length,
                          struct pros_acpi_phys_mapping *mapping)
{
    const struct acpi_boot_memory_context *boot =
        (const struct acpi_boot_memory_context *)context;
    uint64_t end, page_start, page_end, rounded_length;
    uint64_t virtual_address = 0u;

    if (!boot || !mapping || length == 0u ||
        (uint64_t)length > UINT64_MAX - physical)
        return -1;
    mapping->bytes = 0;
    mapping->token = 0u;
    end = physical + (uint64_t)length;

    /* ACPICA's root-pointer API returns the trusted kernel-owned RSDP copy.
     * Admit that exact buffer even though its backing pages are ordinary
     * kernel RAM rather than firmware ACPI memory-map types. */
    {
        uint64_t rsdp_physical = 0u;
        size_t rsdp_length = 0u;
        if (pros_acpi_get_boot_rsdp(&rsdp_physical, &rsdp_length) ==
                PROS_ACPI_BOOT_OK &&
            physical >= rsdp_physical &&
            physical - rsdp_physical <= (uint64_t)rsdp_length &&
            length <= rsdp_length - (size_t)(physical - rsdp_physical)) {
            mapping->bytes = boot_acpi_rsdp +
                             (size_t)(physical - rsdp_physical);
            return 0;
        }
    }

    /* Existing identity mapping is safe for exact low-memory intervals. */
    if (end <= BOOT_ACPI_EARLY_PHYS_LIMIT) {
        if (boot->kind == ACPI_BOOT_MAP_MULTIBOOT2) {
            uint32_t info = boot->multiboot2_info;
            if (!info || info >= BOOT_ACPI_EARLY_PHYS_LIMIT ||
                !pros_acpi_multiboot2_range_reserved(
                    (const void *)(uintptr_t)info,
                    (size_t)(BOOT_ACPI_EARLY_PHYS_LIMIT - (uint64_t)info),
                    physical, length))
                return -1;
        } else if (boot->kind == ACPI_BOOT_MAP_V1) {
            const struct pros_boot_v1_view *view = &boot->v1;
            if (!view->header || !view->mmap ||
                !pros_boot_v1_mmap_range_acpi(
                    view->mmap, view->header->mmap_count, physical, length))
                return -1;
        } else {
            return -1;
        }
        mapping->bytes = (const uint8_t *)(uintptr_t)physical;
        return 0;
    }

    /* The VMM maps whole 4-KiB pages. Validate the page-rounded physical
     * interval, not merely the requested bytes, before creating that alias. */
    page_start = physical & ~0xFFFULL;
    if (end > UINT64_MAX - 0xFFFu)
        return -1;
    page_end = (end + 0xFFFu) & ~0xFFFULL;
    rounded_length = page_end - page_start;
    if (rounded_length > SIZE_MAX)
        return -1;

    /* The mapper creates a WB alias for every page in the rounded span.
     * Therefore every page, including any low-edge page, must be ACPI RAM;
     * generic reserved type 2 can include MMIO and is never aliased as WB. */
    if (boot->kind == ACPI_BOOT_MAP_MULTIBOOT2) {
        uint32_t info = boot->multiboot2_info;
        if (!info || info >= BOOT_ACPI_EARLY_PHYS_LIMIT ||
            !pros_acpi_multiboot2_range_acpi_ram(
                (const void *)(uintptr_t)info,
                (size_t)(BOOT_ACPI_EARLY_PHYS_LIMIT - (uint64_t)info),
                page_start, (size_t)rounded_length))
            return -1;
    } else if (boot->kind == ACPI_BOOT_MAP_V1) {
        const struct pros_boot_v1_view *view = &boot->v1;
        if (!view->header || !view->mmap ||
            !pros_boot_v1_mmap_range_acpi_ram(
                view->mmap, view->header->mmap_count,
                page_start, rounded_length))
            return -1;
    } else {
        return -1;
    }

    if (paging_map_firmware_ram_region(physical, length,
                                       &virtual_address) != 0)
        return -1;
    mapping->bytes = (const uint8_t *)(uintptr_t)virtual_address;
    mapping->token = virtual_address;
    return 0;
}

void pros_acpi_unmap_phys(void *context,
                            struct pros_acpi_phys_mapping *mapping,
                            size_t length)
{
    (void)context;
    if (!mapping) return;
    if (mapping->token != 0u)
        paging_unmap_firmware_ram_region(mapping->token, length);
    mapping->bytes = 0;
    mapping->token = 0u;
}

static void acpi_capture_boot_rsdp(uint32_t boot_magic, uint32_t boot_info,
                                   const struct pros_boot_v1_view *boot_view)
{
    boot_acpi_rsdp_size = 0u;
    boot_acpi_memory.kind = ACPI_BOOT_MAP_NONE;
    boot_acpi_memory.multiboot2_info = 0u;

    if (boot_magic == MULTIBOOT2_BOOT_MAGIC) {
        boot_acpi_memory.kind = ACPI_BOOT_MAP_MULTIBOOT2;
        boot_acpi_memory.multiboot2_info = boot_info;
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

    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC && boot_view) {
        boot_acpi_memory.kind = ACPI_BOOT_MAP_V1;
        boot_acpi_memory.v1 = *boot_view;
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


/*
 * Publish the kernel-owned RSDP copy as a physical address for a future
 * ACPICA AcpiOsGetRootPointer() adapter. Call only after paging_init().
 * The page-aligned, one-page buffer guarantees the complete bounded RSDP
 * occupies one contiguous physical page.
 */
int pros_acpi_get_boot_rsdp(uint64_t *physical_address, size_t *length)
{
    uint64_t physical;
    if (!physical_address || !length)
        return PROS_ACPI_BOOT_EINVAL;
    *physical_address = 0u;
    *length = 0u;
    if (boot_acpi_rsdp_size == 0u)
        return PROS_ACPI_BOOT_ENOTFOUND;
    if (boot_acpi_rsdp_size > sizeof(boot_acpi_rsdp) ||
        pros_boot_v1_validate_rsdp(boot_acpi_rsdp, boot_acpi_rsdp_size) != 0)
        return PROS_ACPI_BOOT_ESTATE;
    physical = paging_translate((uint64_t)(uintptr_t)boot_acpi_rsdp);
    if (physical == 0u || (physical & 0xFFFu) != 0u ||
        physical >= BOOT_ACPI_EARLY_PHYS_LIMIT ||
        boot_acpi_rsdp_size > BOOT_ACPI_EARLY_PHYS_LIMIT - physical)
        return PROS_ACPI_BOOT_ESTATE;
    *physical_address = physical;
    *length = boot_acpi_rsdp_size;
    return PROS_ACPI_BOOT_OK;
}

static void acpi_discover_boot_topology(void)
{
    int rc;
    uint32_t root_offset;
    uint32_t root_width;
    uint64_t root_phys = 0u;
    if (boot_acpi_rsdp_size == 0u) {
        serial_write("ProsenjitOS: ACPI topology discovery skipped: no boot RSDP\n");
        return;
    }
    root_offset = boot_acpi_rsdp[15] >= 2u ? 24u : 16u;
    root_width = boot_acpi_rsdp[15] >= 2u ? 8u : 4u;
    for (uint32_t i = 0u; i < root_width; ++i)
        root_phys |= (uint64_t)boot_acpi_rsdp[root_offset + i] << (i * 8u);
    serial_write("ProsenjitOS: ACPI RSDP root physical address=");
    serial_hex64(root_phys);
    serial_write("; revision=");
    serial_hex64(boot_acpi_rsdp[15]);
    serial_write("\n");
    rc = pros_acpi_find_madt(boot_acpi_rsdp, boot_acpi_rsdp_size,
                             pros_acpi_map_phys, pros_acpi_unmap_phys,
                             &boot_acpi_memory, &boot_acpi_topology);
    if (rc != PROS_ACPI_ROOT_OK) {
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

static struct idt_gate idt[IDT_ENTRIES];
extern void idt_load(const struct idt_pointer *ptr);
extern void isr128(void);
extern void isr32(void);
extern void enter_user_mode_frame(struct pros_interrupt_frame *frame);
extern void cpu_load_tss(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern void thread_start_trampoline(void);
extern void user_test_entry(void);
extern void user_spawn_lifecycle_test_entry(void);
extern char user_spawn_preempt_spin_begin[];
extern char user_spawn_preempt_spin_end[];

struct gdtr_snapshot {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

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
    /* CPL3 syscall entry uses the scheduler-published per-thread RSP0.
     * Keep IST=0 so each syscall frame lives on its owning thread's kernel
     * stack rather than the shared IST1 stack. */
    idt_set_gate(128, isr128, 0);
    idt[128].type_attr = 0xEE;
    struct idt_pointer ptr = { (uint16_t)(sizeof(idt) - 1u), (uint64_t)idt };
    idt_load(&ptr);
}
uint64_t kernel_exception_count(void) { return health_exception_count; }
uint64_t kernel_page_fault_count(void) { return health_page_fault_count; }
uint64_t kernel_recovered_page_fault_count(void) { return health_recovered_page_fault_count; }
uint64_t kernel_last_exception_vector(void) { return health_last_exception_vector; }
uint64_t kernel_last_exception_rip(void) { return health_last_exception_rip; }

void exception_dispatch(uint64_t *frame) {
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

static void cpl3_spawn_reap_worker_entry(void) {
    int32_t exit_code = -1;
    uint64_t pid = cpl3_spawn_child_pid;
    if (!cpl3_spawn_parent || !cpl3_spawn_child ||
        !cpl3_spawn_child_thread || pid == 0u) {
        serial_write("ProsenjitOS: ERROR VFS CPL3 preemption test context missing\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * process_wait() is intentionally nonblocking (-2 while the child is
     * running). A PIT interrupt from CPL3 must save the VFS-loaded child's
     * USER frame, run this worker, then later resume that same child frame.
     */
    uint64_t user_text_start = (uint64_t)(uintptr_t)__user_text_start;
    uint64_t spin_begin = PROSENJIT_USER_CODE_VA +
        ((uint64_t)(uintptr_t)user_spawn_preempt_spin_begin - user_text_start);
    uint64_t spin_end = PROSENJIT_USER_CODE_VA +
        ((uint64_t)(uintptr_t)user_spawn_preempt_spin_end - user_text_start);
    for (;;) {
        int wait_rc = process_wait(cpl3_spawn_parent, pid, &exit_code);
        if (wait_rc == 0)
            break;
        if (wait_rc != -2) {
            serial_write("ProsenjitOS: ERROR VFS CPL3 child wait failed before exit\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        struct pros_interrupt_frame *saved =
            cpl3_spawn_child_thread->interrupt_frame;
        if (cpl3_spawn_child_thread->state == PROS_THREAD_READY &&
            cpl3_spawn_child_thread->interrupt_frame_kind ==
                PROS_INTERRUPT_FRAME_USER &&
            saved == &cpl3_spawn_child_thread->user_interrupt_frame_storage &&
            saved->rip >= spin_begin && saved->rip < spin_end)
            cpl3_spawn_timer_preempt_observed = 1u;

        __asm__ volatile ("pause");
    }

    if (!cpl3_spawn_timer_preempt_observed || exit_code != 37 ||
        process_lookup(pid) != 0 ||
        cpl3_spawn_child->object.refcount != 0u ||
        cpl3_spawn_child->address_space.root != 0 ||
        cpl3_spawn_child_thread->process != 0 ||
        cpl3_spawn_child_thread->interrupt_frame != 0 ||
        cpl3_spawn_child_thread->state != PROS_THREAD_DEAD) {
        serial_write("ProsenjitOS: ERROR VFS CPL3 timer-preempt/resume/exit/reap verification failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (vfs_spawn_path_scheduler_test_cleanup() != PROS_VFS_OK) {
        serial_write("ProsenjitOS: ERROR VFS CPL3 test mount/provider cleanup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS-backed path spawn reached scheduler-created CPL3 USER IRET frame\n");
    serial_write("ProsenjitOS: VFS-backed CPL3 child executed GET_VERSION and exited with status 37\n");
    serial_write("ProsenjitOS: parent wait/reap released child thread, handles, address space and test mount\n");
    serial_write("ProsenjitOS: real VFS CPL3 spawn/execute/exit/wait/reap lifecycle passed\n");
    vga_write("ProsenjitOS: Phase 1 VFS CPL3 lifecycle passed", 0x0F);
    for (;;) __asm__ volatile ("cli; hlt");
}
void user_mode_test_complete(void) {
    if (!cpl3_ipc_test_channel || !cpl3_ipc_test_receiver) {
        serial_write("ProsenjitOS: ERROR CPL3 IPC completion context missing\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (cpl3_ipc_test_channel->waiter_count != 0u ||
        cpl3_ipc_test_receiver->wait_channel != 0 ||
        cpl3_ipc_test_receiver->blocked_syscall != 0 ||
        cpl3_ipc_test_channel->object.refcount != 1u) {
        serial_write("ProsenjitOS: ERROR CPL3 IPC waiter/pin not released after receive retry\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 blocked IPC waiter detached after receive retry passed\n");
    serial_write("ProsenjitOS: CPL3 user-mode and IPC syscall test passed\n");

    struct boot_elf_header *header = (struct boot_elf_header *)(uintptr_t)boot_user_elf;
    if (!cpl3_spawn_parent || header->phnum != 1u ||
        header->phoff > BOOT_ELF_IMAGE_CAP - sizeof(struct boot_elf_phdr)) {
        serial_write("ProsenjitOS: ERROR CPL3 spawn lifecycle context/header invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct boot_elf_phdr *program =
        (struct boot_elf_phdr *)(uintptr_t)(boot_user_elf + header->phoff);
    if (program->offset > BOOT_ELF_IMAGE_CAP ||
        program->filesz > BOOT_ELF_IMAGE_CAP - program->offset ||
        program->offset + program->filesz < sizeof(*header) + sizeof(*program)) {
        serial_write("ProsenjitOS: ERROR CPL3 spawn ELF image bounds invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    cpl3_spawn_image_size = program->offset + program->filesz;
    uint64_t saved_entry = header->entry;
    uint64_t text_start = (uint64_t)(uintptr_t)__user_text_start;
    uint64_t child_entry_offset = (uint64_t)(uintptr_t)user_spawn_lifecycle_test_entry - text_start;
    if (child_entry_offset >= (uint64_t)(uintptr_t)__user_text_end - text_start) {
        serial_write("ProsenjitOS: ERROR spawned CPL3 entry lies outside user text\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    header->entry = PROSENJIT_USER_CODE_VA + child_entry_offset;
    uint64_t child_entry = header->entry;
    /*
     * Allocate the kernel reaper worker before recording VFS spawn baselines.
     * It is not enqueued yet, so FIFO scheduling still selects the child first.
     */
    if (thread_init_kernel(&cpl3_spawn_reap_worker, 0xD102u,
            (uint64_t)(uintptr_t)cpl3_spawn_reap_worker_entry) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 child reaper worker allocation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    const char *child_argv[] = { "/spawn-lifecycle-test" };
    const char *child_envp[] = { "PROSENJITOS_TEST=spawn-lifecycle" };
    int spawn_rc = vfs_spawn_path_scheduler_test_prepare(
        cpl3_spawn_parent, boot_user_elf, cpl3_spawn_image_size,
        child_argv, 1u, child_envp, 1u, &cpl3_spawn_child_pid);
    header->entry = saved_entry;
    cpl3_spawn_child = process_lookup(cpl3_spawn_child_pid);
    cpl3_spawn_child_thread =
        process_owned_thread_lookup(cpl3_spawn_child_pid);
    if (spawn_rc != PROS_VFS_OK || cpl3_spawn_child_pid == 0u ||
        !cpl3_spawn_child || !cpl3_spawn_child_thread ||
        cpl3_spawn_child->user_entry != child_entry ||
        cpl3_spawn_child->state != PROS_PROCESS_READY ||
        cpl3_spawn_child_thread->process != cpl3_spawn_child ||
        cpl3_spawn_child_thread->interrupt_frame_kind !=
            PROS_INTERRUPT_FRAME_USER ||
        cpl3_spawn_child_thread->interrupt_frame !=
            &cpl3_spawn_child_thread->user_interrupt_frame_storage) {
        serial_write("ProsenjitOS: ERROR VFS-backed scheduler CPL3 spawn preparation failed rc=");
        serial_hex64((uint64_t)(int64_t)spawn_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_set_state(&cpl3_spawn_reap_worker, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&cpl3_spawn_reap_worker) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 child reaper worker enqueue failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * The CPL3 IPC sender is a persistent kernel worker. It remains READY
     * after waking the receiver, so retire it from the run queue before
     * selecting the newly spawned child; otherwise FIFO scheduling would
     * select the sender instead of the child's USER IRET frame.
     */
    if (thread_state(&cpl3_ipc_sender_thread) == PROS_THREAD_READY) {
        if (thread_remove_queued(&cpl3_ipc_sender_thread) != 0 ||
            thread_set_state(&cpl3_ipc_sender_thread, PROS_THREAD_BLOCKED) != 0) {
            serial_write("ProsenjitOS: ERROR CPL3 IPC sender cleanup before child launch failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (thread_terminate_process(cpl3_spawn_parent) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 parent test-thread retirement failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_interrupt_frame bootstrap_frame = {0};
    bootstrap_frame.cs = 0x08u;
    struct pros_interrupt_frame *next_frame =
        thread_schedule_interrupt(&bootstrap_frame, PROS_INTERRUPT_FRAME_KERNEL);
    if (next_frame != cpl3_spawn_child_thread->interrupt_frame ||
        thread_current() != cpl3_spawn_child_thread ||
        process_current() != cpl3_spawn_child ||
        thread_state(cpl3_spawn_child_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR scheduler did not select spawned CPL3 child next/current/expected/process/current_process/state/runnable/sender=");
        serial_hex64((uint64_t)(uintptr_t)next_frame);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)cpl3_spawn_child_thread->interrupt_frame);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)cpl3_spawn_child_thread->process);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)process_current());
        serial_write("/");
        serial_hex64(thread_state(cpl3_spawn_child_thread));
        serial_write("/");
        serial_hex64(thread_runnable_count());
        serial_write("/");
        serial_hex64(thread_state(&cpl3_ipc_sender_thread));
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: entering scheduler-created native child at CPL3\n");
    enter_user_mode_frame(next_frame);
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
        uint32_t failure_stage = 0u;
        uint8_t mount_active = 0u, file_open = 0u;

        if (volume->filesystem != PROS_FS_PROVIDER)
            continue;

        serial_write("ProsenjitOS: USB FAT32/exFAT provider partition; start LBA = ");
        serial_hex64(volume->partition.first_lba);
        serial_write("; sectors = ");
        serial_hex64(volume->partition.sector_count);
        serial_write("\n");

        failure_stage = 1u;
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            return rc;
        mount_active = 1u;

        failure_stage = 2u;
        rc = vfs_kernel_file_open(mount, path,
            PROS_VFS_O_READ | PROS_VFS_O_WRITE | PROS_VFS_O_CREATE, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        failure_stage = 3u;
        rc = vfs_file_write(&file, payload,
                            (uint32_t)(sizeof(payload) - 1u), &written);
        if (rc != PROS_VFS_OK || written != sizeof(payload) - 1u)
            goto failed;
        failure_stage = 4u;
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;

        failure_stage = 5u;
        rc = pros_storage_unmount_volume(mount);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 0u;

        failure_stage = 6u;
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;
        failure_stage = 7u;
        rc = vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        failure_stage = 8u;
        rc = vfs_file_read(&file, readback,
                           (uint32_t)(sizeof(payload) - 1u), &read_bytes);
        if (rc != PROS_VFS_OK || read_bytes != sizeof(payload) - 1u)
            goto failed;
        failure_stage = 9u;
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;
        failure_stage = 10u;
        for (uint32_t j = 0u; j < sizeof(payload) - 1u; ++j)
            if (readback[j] != (uint8_t)payload[j])
                goto failed;

        failure_stage = 11u;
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
        serial_write("ProsenjitOS: USB filesystem persistence failure stage = ");
        serial_hex64(failure_stage);
        serial_write("; rc = ");
        serial_hex64((uint64_t)(int64_t)rc);
        serial_write("; written = ");
        serial_hex64(written);
        serial_write("; read = ");
        serial_hex64(read_bytes);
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

void kernel_main(uint32_t boot_magic, uint32_t boot_info,
                 uint32_t max_extended_leaf, uint32_t leaf8_eax,
                 uint32_t leaf1_edx) {
    uint8_t physical_bits = 0u;
    uint64_t physical_limit = 0u;

    serial_init();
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
    acpi_discover_boot_topology();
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
    {
        uint64_t rsdp_physical = UINT64_MAX;
        size_t rsdp_length = (size_t)-1;
        int rsdp_rc = pros_acpi_get_boot_rsdp(&rsdp_physical, &rsdp_length);
        if (rsdp_rc == PROS_ACPI_BOOT_OK) {
            if (rsdp_physical == 0u || (rsdp_physical & 0xFFFu) != 0u ||
                rsdp_physical != paging_translate((uint64_t)(uintptr_t)boot_acpi_rsdp) ||
                rsdp_length < 20u ||
                rsdp_length > PROS_ACPI_MB2_MAX_RSDP_SIZE) {
                serial_write("ProsenjitOS: ERROR kernel-owned ACPI RSDP accessor contract failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            struct pros_acpi_phys_mapping root_mapping = {0};
            if (pros_acpi_map_phys(&boot_acpi_memory, rsdp_physical,
                                   rsdp_length, &root_mapping) != 0 ||
                root_mapping.bytes != boot_acpi_rsdp ||
                root_mapping.token != 0u) {
                serial_write("ProsenjitOS: ERROR ACPI OSL root-pointer map contract failed\\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            pros_acpi_unmap_phys(&boot_acpi_memory, &root_mapping,
                                 rsdp_length);
            serial_write("ProsenjitOS: ACPI OSL kernel-owned RSDP mapping passed\\n");
            serial_write("ProsenjitOS: kernel-owned ACPI RSDP physical accessor passed; bytes=");
            serial_hex64(rsdp_length);
            serial_write("\n");
        } else if (rsdp_rc == PROS_ACPI_BOOT_ENOTFOUND) {
            if (rsdp_physical != 0u || rsdp_length != 0u) {
                serial_write("ProsenjitOS: ERROR absent ACPI RSDP accessor did not clear outputs\\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        } else {
            serial_write("ProsenjitOS: ERROR kernel-owned ACPI RSDP accessor failed rc=");
            serial_hex64((uint64_t)(int64_t)rsdp_rc);
            serial_write("\n");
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
    serial_write("ProsenjitOS: kernel heap deep invariant self-test passed\\n");
    {
        int acpi_osl_status = pros_acpi_osl_selftest();
        if (acpi_osl_status < 0) {
            serial_write("ProsenjitOS: ERROR ACPICA OSL self-test failed\\n");
            serial_hex64((uint64_t)(int64_t)acpi_osl_status);
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (acpi_osl_status == 0)
            serial_write("ProsenjitOS: ACPICA OSL primitives self-test passed\\n");
        else
            serial_write("ProsenjitOS: ACPICA OSL self-test skipped (no RSDP)\\n");
    }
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
        process_lookup(1) != &init_process) {
        serial_write("ProsenjitOS: ERROR process manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int ipc_integrity_rc = ipc_channel_integrity_selftest();
    if (ipc_integrity_rc != 0) {
        serial_write("ProsenjitOS: ERROR IPC reservation/waiter integrity self-test rc=");
        serial_hex64((uint64_t)(int64_t)ipc_integrity_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC reservation/waiter integrity self-test passed\n");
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
    if (thread_manager_init() != 0 || thread_kernel_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR thread manager foundation test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_owned_spawn_selftest(&init_process) != 0) {
        serial_write("ProsenjitOS: ERROR kernel-owned process slot rollback self-test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel-owned process slot rollback self-test passed\\n");
    if (process_spawn_path_contract_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR VFS executable path-spawn contract self-test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS executable path-spawn argument/slot contract self-test passed\\n");

    /*
     * Exhaust the bounded kernel-stack arena deliberately. The 65th thread
     * must fail before registry publication and without consuming PMM pages
     * or changing the allocator bitmap; then every successful probe is reaped.
     */
    static struct pros_thread stack_slot_exhaustion_threads[64];
    static struct pros_thread stack_slot_exhaustion_overflow_thread;
    uint32_t stack_slots_before = thread_test_stack_slots_in_use();
    uint32_t stack_slots_available = 64u - stack_slots_before;
    for (uint32_t i = 0; i < stack_slots_available; ++i) {
        if (thread_init_kernel(&stack_slot_exhaustion_threads[i],
                               0xD200u + i,
                               (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0) {
            serial_write("ProsenjitOS: ERROR kernel-stack slot exhaustion setup failed\\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    uint64_t stack_slots_full_free_pages = physical_memory_free_pages();
    if (thread_test_stack_slots_in_use() != 64u ||
        thread_init_kernel(&stack_slot_exhaustion_overflow_thread, 0xD280u,
                           (uint64_t)(uintptr_t)scheduler_test_worker_entry) == 0 ||
        thread_test_registry_contains_tid(0xD280u) ||
        stack_slot_exhaustion_overflow_thread.kernel_stack_base != 0 ||
        stack_slot_exhaustion_overflow_thread.kernel_stack_size != 0u ||
        thread_test_stack_slots_in_use() != 64u ||
        physical_memory_free_pages() != stack_slots_full_free_pages) {
        serial_write("ProsenjitOS: ERROR kernel-stack slot exhaustion rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (uint32_t i = 0; i < stack_slots_available; ++i) {
        if (thread_set_state(&stack_slot_exhaustion_threads[i], PROS_THREAD_DEAD) != 0 ||
            thread_reap_kernel(&stack_slot_exhaustion_threads[i]) != 0) {
            serial_write("ProsenjitOS: ERROR kernel-stack slot exhaustion cleanup failed\\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (thread_test_stack_slots_in_use() != stack_slots_before) {
        serial_write("ProsenjitOS: ERROR kernel-stack slot exhaustion leaked allocator slots\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel-stack slot exhaustion rollback passed\\n");

    if (thread_init(&init_thread, &init_process, 1,
                    (uint64_t)(uintptr_t)scheduler_test_init_entry) != 0 ||
        thread_init(&worker_thread, &init_process, 2,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0 ||
        thread_set_state(&init_thread, PROS_THREAD_READY) != 0 ||
        thread_set_state(&worker_thread, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&init_thread) != 0 ||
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
    if (thread_init(&init_thread, &init_process, 99,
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

    /*
     * IPC wake selection must skip a quarantined waiter without unlinking it,
     * then wake the next eligible receiver for the queued message. Both links
     * retain the channel until explicit receive retry/cancellation.
     */
    {
        struct pros_ipc_channel quarantine_wake_channel;
        const uint8_t quarantine_message[] = { 'Q', 'S', 'K', 'P' };
        uint8_t quarantine_received[sizeof(quarantine_message)];
        uint32_t quarantine_length = 0u;
        if (ipc_channel_init(&quarantine_wake_channel) != PROSENJIT_IPC_OK ||
            object_retain(&quarantine_wake_channel.object) != 0 ||
            object_retain(&quarantine_wake_channel.object) != 0) {
            serial_write("ProsenjitOS: ERROR IPC quarantine-wake setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        worker_thread.wait_channel = &quarantine_wake_channel;
        worker_thread.state = PROS_THREAD_BLOCKED;
        init_thread.wait_channel = &quarantine_wake_channel;
        init_thread.state = PROS_THREAD_BLOCKED;
        quarantine_wake_channel.waiters[0] = &worker_thread;
        quarantine_wake_channel.waiters[1] = &init_thread;
        quarantine_wake_channel.waiter_count = 2u;

        if (ipc_channel_send(&quarantine_wake_channel, quarantine_message,
                             sizeof(quarantine_message)) != PROSENJIT_IPC_OK ||
            worker_thread.state != PROS_THREAD_BLOCKED ||
            worker_thread.wait_channel != &quarantine_wake_channel ||
            init_thread.state != PROS_THREAD_READY ||
            init_thread.wait_channel != &quarantine_wake_channel ||
            quarantine_wake_channel.waiter_count != 2u ||
            quarantine_wake_channel.object.refcount != 3u ||
            ipc_channel_count(&quarantine_wake_channel) != 1u ||
            thread_schedule() != 0 ||
            thread_current() != &init_thread ||
            thread_state(&init_thread) != PROS_THREAD_RUNNING ||
            ipc_channel_cancel_waiter(&quarantine_wake_channel,
                                      &worker_thread) != PROSENJIT_IPC_OK ||
            ipc_channel_cancel_waiter(&quarantine_wake_channel,
                                      &init_thread) != PROSENJIT_IPC_OK ||
            quarantine_wake_channel.waiter_count != 0u ||
            worker_thread.wait_channel != 0 ||
            init_thread.wait_channel != 0 ||
            quarantine_wake_channel.object.refcount != 1u ||
            ipc_channel_receive(&quarantine_wake_channel,
                                quarantine_received,
                                sizeof(quarantine_received),
                                &quarantine_length) != PROSENJIT_IPC_OK ||
            quarantine_length != sizeof(quarantine_message) ||
            quarantine_received[0] != quarantine_message[0] ||
            quarantine_received[1] != quarantine_message[1] ||
            quarantine_received[2] != quarantine_message[2] ||
            quarantine_received[3] != quarantine_message[3] ||
            quarantine_wake_channel.count != 0u ||
            quarantine_wake_channel.object.refcount != 1u) {
            serial_write("ProsenjitOS: ERROR IPC quarantined-waiter skip regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: IPC quarantined-waiter skip/eligible-wake regression passed\n");

    worker_thread.process = &init_process;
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
            cpu_set_kernel_stack(dead_stack_top) != 0 ||
            thread_reap_process(&thread_lifecycle_process) == 0 ||
            cpu_set_kernel_stack(saved_rsp0) != 0) {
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
            object_retain(&ipc_exit_channel.object) != 0 ||
            thread_set_state(&ipc_exit_thread, PROS_THREAD_BLOCKED) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter process-exit setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.wait_channel = &ipc_exit_channel;
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
        ipc_exit_channel.waiters[0] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 1u;

        /* Corrupt duplicate membership must reject exit before any mutation. */
        ipc_exit_channel.waiters[1] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 2u;
        if (process_exit(&ipc_exit_process, 22) == 0 ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.wait_channel != &ipc_exit_channel ||
            ipc_exit_channel.waiter_count != 2u ||
            ipc_exit_channel.object.refcount != 2u) {
            serial_write("ProsenjitOS: ERROR process exit mutated state after waiter preflight failure\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_channel.waiters[1] = 0;
        ipc_exit_channel.waiter_count = 1u;

        if (process_exit(&ipc_exit_process, 22) != 0 ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_DEAD ||
            ipc_exit_channel.waiter_count != 0u ||
            ipc_exit_channel.waiters[0] != 0 ||
            ipc_exit_thread.wait_channel != 0 ||
            ipc_exit_thread.blocked_syscall != 0 ||
            ipc_exit_channel.object.refcount != 1u) {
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
    struct pros_handle_table ipc_wait_handles;
    uint64_t ipc_wait_handle = PROSENJIT_HANDLE_INVALID;
    scheduler_init_frame.rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    scheduler_init_frame.rip = 0x1002;
    scheduler_init_frame.cs = 0x1B;
    scheduler_init_frame.rflags = 0x202;
    scheduler_init_frame.user_rsp = PROSENJIT_USER_STACK_TOP;
    scheduler_init_frame.user_ss = 0x23;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    handle_table_init(&ipc_wait_handles);
    if (ipc_channel_init(&ipc_wait_test) != PROSENJIT_IPC_OK ||
        (ipc_wait_handle = handle_alloc(&ipc_wait_handles,
                                        &ipc_wait_test.object,
                                        PROSENJIT_CAP_READ)) == PROSENJIT_HANDLE_INVALID ||
        thread_current() != &init_thread ||
        ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_wait_test.object.refcount != 3u) {
        serial_write("ProsenjitOS: ERROR IPC wait-block regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Closing the final handle must not invalidate a channel pinned by a waiter. */
    if (handle_close(&ipc_wait_handles, ipc_wait_handle) != 0 ||
        ipc_wait_test.object.refcount != 2u ||
        ipc_wait_test.object.type != PROS_OBJECT_IPC) {
        serial_write("ProsenjitOS: ERROR IPC waiter did not retain channel lifetime\n");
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
    scheduler_init_frame.rip = 0x0000800000000000ULL;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR non-canonical user RIP wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame.rip = 0x1000;
    scheduler_init_frame.rflags = 0x3202;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR privileged user RFLAGS wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame.rflags = 0x202;
    /*
     * The negative-RIP probe above intentionally mutates this frame. Restore
     * the complete syscall-entry frame before the early-wakeup test:
     * thread_wake() must rewind 0x1002 to 0x1000 exactly once.
     */
    scheduler_init_frame.rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    scheduler_init_frame.rip = 0x1002;
    scheduler_init_frame.cs = 0x1B;
    scheduler_init_frame.user_rsp = PROSENJIT_USER_STACK_TOP;
    scheduler_init_frame.user_ss = 0x23;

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
        ipc_wait_test.object.refcount != 2u ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR early IPC wake was not deferred safely\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    struct pros_interrupt_frame *early_wake_switch =
        thread_schedule_interrupt(&scheduler_init_frame, PROS_INTERRUPT_FRAME_USER);
    if (!early_wake_switch ||
        thread_current() != &worker_thread ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != &ipc_wait_test ||
        init_thread.blocked_syscall != 0 ||
        ipc_wait_test.object.refcount != 2u ||
        init_thread.interrupt_frame != &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.interrupt_frame == &scheduler_init_frame ||
        scheduler_init_frame.rax != PROSENJIT_SYSCALL_INTERNAL_BLOCK ||
        scheduler_init_frame.rip != 0x1002 ||
        init_thread.interrupt_frame->rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.interrupt_frame->rip != 0x1000 ||
        init_thread.interrupt_frame->user_rsp != PROSENJIT_USER_STACK_TOP ||
        init_thread.interrupt_frame->user_ss != 0x23 ||
        ipc_wait_test.waiter_count != 1u ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup frame publication failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * A CPL3 continuation must be resumed only through the interrupt/IRET
     * scheduler. The cooperative context switch deliberately skips USER frames.
     */
    scheduler_worker_frame = (struct pros_interrupt_frame){
        .rip = (uint64_t)(uintptr_t)thread_start_trampoline,
        .cs = 0x08u,
        .rflags = 0x202u
    };
    struct pros_interrupt_frame *early_retry_frame =
        thread_schedule_interrupt(&scheduler_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (!early_retry_frame ||
        early_retry_frame != &init_thread.user_interrupt_frame_storage ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC early-wakeup scheduler retry regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    uint8_t early_message[sizeof(wait_message)];
    uint32_t early_length = 0u;
    if (ipc_channel_receive(&ipc_wait_test, early_message,
                            sizeof(early_message), &early_length) !=
            PROSENJIT_IPC_OK ||
        early_length != sizeof(wait_message) ||
        ipc_wait_test.waiter_count != 0u ||
        init_thread.wait_channel != 0 ||
        ipc_wait_test.object.refcount != 1u ||
        ipc_channel_count(&ipc_wait_test) != 0u) {
        serial_write("ProsenjitOS: ERROR IPC resumed waiter retry/detach failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC wait-queue block/wakeup test passed\n");
    serial_write("ProsenjitOS: IPC early-wakeup stale-frame retry regression passed\\n");

    /*
     * Two receivers may be awakened before either runs. If another receiver
     * owns the head-message reservation, the losing resumed receiver must
     * detach its waiter entry and release only its waiter pin.
     */
    uint64_t busy_reservation_token =
        ipc_wait_test.receive_reservation_sequence + 1u;
    uint8_t busy_message[sizeof(wait_message)];
    uint32_t busy_length = 0u;
    if (busy_reservation_token == 0u ||
        object_retain(&ipc_wait_test.object) != 0 ||
        object_retain(&ipc_wait_test.object) != 0 ||
        ipc_channel_send(&ipc_wait_test, wait_message,
                         sizeof(wait_message)) != PROSENJIT_IPC_OK) {
        serial_write("ProsenjitOS: ERROR IPC busy-reservation setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.receive_reserved = 1u;
    ipc_wait_test.receive_reservation_sequence = busy_reservation_token;
    ipc_wait_test.receive_reservation_token = busy_reservation_token;
    ipc_wait_test.waiters[0] = &init_thread;
    ipc_wait_test.waiter_count = 1u;
    init_thread.wait_channel = &ipc_wait_test;
    uint64_t losing_token = 0u;
    uint32_t losing_length = 0u;
    if (ipc_channel_receive_reserve(&ipc_wait_test, busy_message,
                                    sizeof(busy_message), &losing_length,
                                    &losing_token) != PROSENJIT_IPC_EBUSY ||
        ipc_wait_test.waiter_count != 0u ||
        init_thread.wait_channel != 0 ||
        !ipc_wait_test.receive_reserved ||
        ipc_wait_test.count != 1u ||
        ipc_wait_test.object.refcount != 2u ||
        ipc_channel_receive_cancel(&ipc_wait_test,
                                   busy_reservation_token) !=
            PROSENJIT_IPC_OK ||
        ipc_wait_test.object.refcount != 1u ||
        ipc_channel_receive(&ipc_wait_test, busy_message,
                            sizeof(busy_message), &busy_length) !=
            PROSENJIT_IPC_OK ||
        busy_length != sizeof(wait_message) ||
        ipc_wait_test.waiter_count != 0u ||
        init_thread.wait_channel != 0 ||
        ipc_wait_test.object.refcount != 1u) {
        serial_write("ProsenjitOS: ERROR IPC busy-reservation waiter-detach regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC busy-reservation waiter-detach regression passed\n");

    /*
     * A second receiver arriving while the head message is reserved must
     * block, then be woken if the first receiver cancels its reservation.
     */
    uint64_t waiting_reservation_token =
        ipc_wait_test.receive_reservation_sequence + 1u;
    if (waiting_reservation_token == 0u ||
        ipc_channel_send(&ipc_wait_test, wait_message,
                         sizeof(wait_message)) != PROSENJIT_IPC_OK ||
        object_retain(&ipc_wait_test.object) != 0) {
        serial_write("ProsenjitOS: ERROR IPC reserved-wait setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.receive_reserved = 1u;
    ipc_wait_test.receive_reservation_sequence = waiting_reservation_token;
    ipc_wait_test.receive_reservation_token = waiting_reservation_token;
    if (ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_wait_test.waiter_count != 1u ||
        ipc_wait_test.object.refcount != 3u) {
        serial_write("ProsenjitOS: ERROR IPC reserved waiter registration failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (ipc_channel_receive_cancel(&ipc_wait_test,
                                   waiting_reservation_token) !=
            PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_wait_test.waiter_count != 1u ||
        ipc_wait_test.object.refcount != 2u) {
        serial_write("ProsenjitOS: ERROR IPC reserved waiter cancellation/wakeup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_schedule() != 0 ||
        thread_current() != &worker_thread) {
        serial_write("ProsenjitOS: ERROR IPC reserved waiter first cooperative switch failed\n");
        serial_write("ProsenjitOS: IPC reserved waiter scheduler current/state = ");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write("/");
        serial_hex64(thread_state(&init_thread));
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * The woken receiver owns a CPL3 IRET frame. Cooperative scheduling must
     * skip it; only the interrupt-frame scheduler may resume it safely.
     */
    scheduler_worker_frame = (struct pros_interrupt_frame){
        .rip = (uint64_t)(uintptr_t)thread_start_trampoline,
        .cs = 0x08u,
        .rflags = 0x202u
    };
    struct pros_interrupt_frame *reserved_waiter_frame =
        thread_schedule_interrupt(&scheduler_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (!reserved_waiter_frame ||
        reserved_waiter_frame != &init_thread.user_interrupt_frame_storage ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC reserved waiter interrupt-frame switch failed\n");
        serial_write("ProsenjitOS: IPC reserved waiter scheduler current/state = ");
        serial_hex64((uint64_t)(uintptr_t)thread_current());
        serial_write("/");
        serial_hex64(thread_state(&init_thread));
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (ipc_channel_receive(&ipc_wait_test, busy_message,
                            sizeof(busy_message), &busy_length) !=
            PROSENJIT_IPC_OK ||
        busy_length != sizeof(wait_message) ||
        ipc_wait_test.waiter_count != 0u ||
        init_thread.wait_channel != 0 ||
        ipc_wait_test.object.refcount != 1u) {
        serial_write("ProsenjitOS: ERROR IPC reserved waiter receive retry/detach failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC waiter behind active reservation regression passed\n");

    /*
     * Regression: if a message is already queued when a receiver tries to
     * register as a waiter, the wait operation must report EALREADY without
     * blocking the thread or adding a stale waiter. syscall_dispatch() must
     * retry receive for this result rather than return a spurious error.
     */
    if (ipc_channel_send(&ipc_wait_test, wait_message,
                        sizeof(wait_message)) != PROSENJIT_IPC_OK ||
        thread_current() != &init_thread ||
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
        ipc_channel_count(&ipc_wait_test) != 0) {
        serial_write("ProsenjitOS: ERROR IPC cancellation test message drain failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* A failed block transition must roll back the channel pin before publishing a waiter. */
    init_thread.state = PROS_THREAD_READY;
    uint32_t failed_block_refcount = ipc_wait_test.object.refcount;
    if (ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        init_thread.state != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        ipc_wait_test.waiter_count != 0 ||
        ipc_wait_test.object.refcount != failed_block_refcount) {
        serial_write("ProsenjitOS: ERROR IPC failed-block pin rollback regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.state = PROS_THREAD_RUNNING;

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
        ipc_wait_test.object.refcount != 2u ||
        !ipc_channel_waiter_valid(&ipc_wait_test, &init_thread)) {
        serial_write("ProsenjitOS: ERROR IPC waiter pin registration regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* DEAD threads are never valid queued waiters, even with a stale backlink. */
    init_thread.state = PROS_THREAD_DEAD;
    if (ipc_channel_waiter_valid(&ipc_wait_test, &init_thread) ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != 1u ||
        ipc_wait_test.object.refcount != 2u ||
        init_thread.wait_channel != &ipc_wait_test) {
        serial_write("ProsenjitOS: ERROR dead IPC waiter was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.state = PROS_THREAD_BLOCKED;

    /* Every queued waiter needs one pin in addition to the channel owner reference. */
    ipc_wait_test.object.refcount = 1u;
    if (ipc_channel_waiter_valid(&ipc_wait_test, &init_thread) ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != 1u ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_wait_test.object.refcount != 1u) {
        serial_write("ProsenjitOS: ERROR under-pinned IPC waiter channel was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.object.refcount = 2u;

    /* Reject corrupted waiter counts before indexing the fixed waiter array. */
    ipc_wait_test.waiter_count = PROSENJIT_IPC_CAPACITY + 1u;
    if (ipc_channel_waiter_valid(&ipc_wait_test, &init_thread) ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.object.refcount != 2u ||
        init_thread.wait_channel != &ipc_wait_test) {
        serial_write("ProsenjitOS: ERROR oversized IPC waiter count was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiter_count = 1u;

    /* Missing queue membership must not consume the backlink or its pin. */
    ipc_wait_test.waiter_count = 0u;
    ipc_wait_test.waiters[0] = 0;
    if (ipc_channel_waiter_valid(&ipc_wait_test, &init_thread) ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EEMPTY ||
        ipc_wait_test.object.refcount != 2u ||
        init_thread.wait_channel != &ipc_wait_test) {
        serial_write("ProsenjitOS: ERROR missing IPC waiter membership was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiters[0] = &init_thread;
    ipc_wait_test.waiter_count = 1u;

    /* Duplicate queue membership must fail closed without consuming the pin. */
    ipc_wait_test.waiters[1] = &init_thread;
    ipc_wait_test.waiter_count = 2u;
    if (ipc_channel_waiter_valid(&ipc_wait_test, &init_thread) ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != 2u ||
        ipc_wait_test.object.refcount != 2u ||
        init_thread.wait_channel != &ipc_wait_test) {
        serial_write("ProsenjitOS: ERROR duplicate IPC waiter membership was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiters[1] = 0;
    ipc_wait_test.waiter_count = 1u;
    if (ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        ipc_wait_test.waiter_count != 0 ||
        ipc_wait_test.object.refcount != 1u ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != 0 ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EEMPTY) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation registration regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_wake(&init_thread) != 0 ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.user_interrupt_frame_storage.rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.user_interrupt_frame_storage.rip != 0x2000 ||
        thread_schedule() != 0 ||
        thread_current() != &worker_thread) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation wake publication failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * Cancellation wakes a CPL3 receiver whose continuation must retry the
     * receive syscall. Cooperative scheduling intentionally skips USER frames;
     * resume it only through the interrupt-frame scheduler and IRET path.
     * Preserve the worker's original trampoline frame: this is a synthetic
     * scheduler handoff used only by the boot regression.
     */
    struct pros_interrupt_frame *saved_worker_interrupt_frame =
        worker_thread.interrupt_frame;
    uint32_t saved_worker_frame_kind = worker_thread.interrupt_frame_kind;
    static struct pros_interrupt_frame scheduler_cancel_worker_frame;
    scheduler_cancel_worker_frame =
        (struct pros_interrupt_frame){ .cs = 0x08u };
    struct pros_interrupt_frame *cancel_wake_frame =
        thread_schedule_interrupt(&scheduler_cancel_worker_frame,
                                  PROS_INTERRUPT_FRAME_KERNEL);
    if (!cancel_wake_frame ||
        cancel_wake_frame != &init_thread.user_interrupt_frame_storage ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation IRET recovery regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    worker_thread.interrupt_frame = saved_worker_interrupt_frame;
    worker_thread.interrupt_frame_kind = saved_worker_frame_kind;
    serial_write("ProsenjitOS: IPC waiter cancellation and wake recovery regression passed\\n");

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
            process_current() != &init_process ||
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
    if (process_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR process lifecycle self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process lifecycle self-test passed\n");
    serial_write("ProsenjitOS: process root-mount inheritance/reap self-test passed\n");
    if (process_lookup(init_process.pid) != &init_process ||
        process_current() != &init_process ||
        process_state(&init_process) != PROS_PROCESS_RUNNING) {
        serial_write("ProsenjitOS: ERROR process self-test damaged live manager state\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process self-test preserved live manager state\\n");
    if (vfs_security_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR VFS permission/security self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS permission/security self-tests passed\n");
    serial_write("ProsenjitOS: persistent VFS mount lifetime reference self-test passed\n");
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
                        serial_write("; DMA owner retained\\n");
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
        if (address_space_validate_user_entry(&init_process.address_space,
                                                   elf_result.entry) != 0 ||
            address_space_validate_user_stack(&init_process.address_space,
                                              elf_result.stack_top) != 0 ||
            address_space_translate_user(&init_process.address_space,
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

    if (process_owned_spawn_lifecycle_selftest(
            &init_process, boot_user_elf,
            boot_elf_offset + user_text_size,
            elf_argv, 2u, elf_envp, 1u) != 0) {
        serial_write("ProsenjitOS: ERROR kernel-owned process slot publish/reap self-test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: kernel-owned process slot publish/reap self-test passed\\n");

    /*
     * Exercise the general native spawn prepare/publish transaction using
     * the already validated boot ELF image. The process must become visible
     * only with a complete user thread and stable CPL3 IRET frame.
     */
    static struct pros_process native_spawn_probe;
    static struct pros_thread native_spawn_thread;
    int native_spawn_rc = process_spawn(
        &init_process, &native_spawn_probe, &native_spawn_thread,
        0xD001u, 0xD001u, PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u, elf_envp, 1u);
    if (native_spawn_rc != 0) {
        serial_write("ProsenjitOS: native spawn diagnostic rc/pid/lookup/state/object/ref/root/thread_state/owner/process/frame/kind/entry/stack=");
        serial_hex64((uint64_t)(int64_t)native_spawn_rc);
        serial_write("/");
        serial_hex64(native_spawn_probe.pid);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)process_lookup(0xD001u));
        serial_write("/");
        serial_hex64(process_state(&native_spawn_probe));
        serial_write("/");
        serial_hex64(native_spawn_probe.object.type);
        serial_write("/");
        serial_hex64(native_spawn_probe.object.refcount);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)native_spawn_probe.address_space.root);
        serial_write("/");
        serial_hex64(thread_state(&native_spawn_thread));
        serial_write("/");
        serial_hex64(native_spawn_thread.owner_kind);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)native_spawn_thread.process);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)native_spawn_thread.interrupt_frame);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame_kind);
        serial_write("/");
        serial_hex64(native_spawn_probe.user_entry);
        serial_write("/");
        serial_hex64(native_spawn_probe.user_stack_top);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)process_lookup(init_process.pid));
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)&init_process);
        serial_write("/");
        serial_hex64(process_state(&init_process));
        serial_write("/");
        serial_hex64(init_process.security_level);
        serial_write("/");
        serial_hex64(init_process.object.type);
        serial_write("/");
        serial_hex64(init_process.object.refcount);
        serial_write("/");
        serial_hex64(init_process.quarantined);
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)process_current());
        serial_write("\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_lookup(0xD001u) != &native_spawn_probe ||
        process_state(&native_spawn_probe) != PROS_PROCESS_READY ||
        native_spawn_thread.state != PROS_THREAD_READY ||
        native_spawn_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        native_spawn_thread.interrupt_frame !=
            &native_spawn_thread.user_interrupt_frame_storage ||
        native_spawn_thread.interrupt_frame->rip != native_spawn_probe.user_entry ||
        native_spawn_thread.interrupt_frame->cs != 0x1Bu ||
        native_spawn_thread.interrupt_frame->user_ss != 0x23u ||
        native_spawn_thread.interrupt_frame->rflags != 0x202u) {
        serial_write("ProsenjitOS: native spawn publication/frame diagnostic lookup/state/thread/frame/kind/rip/entry/cs/ss/flags=");
        serial_hex64((uint64_t)(uintptr_t)process_lookup(0xD001u));
        serial_write("/");
        serial_hex64(process_state(&native_spawn_probe));
        serial_write("/");
        serial_hex64(thread_state(&native_spawn_thread));
        serial_write("/");
        serial_hex64((uint64_t)(uintptr_t)native_spawn_thread.interrupt_frame);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame_kind);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame->rip);
        serial_write("/");
        serial_hex64(native_spawn_probe.user_entry);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame->cs);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame->user_ss);
        serial_write("/");
        serial_hex64(native_spawn_thread.interrupt_frame->rflags);
        serial_write("\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Parent execute authority gates spawn; child policies are attenuated. */
    static struct pros_process limited_spawn_parent;
    static struct pros_process limited_spawn_child;
    static struct pros_thread limited_spawn_thread;
    static struct pros_ipc_channel spawn_inheritance_channel;
    uint64_t parent_ipc_handle = PROSENJIT_HANDLE_INVALID;
    if (process_create(&init_process, &limited_spawn_parent, 0xD010u,
                       PROS_SECURITY_LIMITED) != 0 ||
        ipc_channel_init(&spawn_inheritance_channel) != PROSENJIT_IPC_OK) {
        serial_write("ProsenjitOS: ERROR limited spawn parent setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    limited_spawn_parent.capability_policy = PROSENJIT_CAP_READ;
    limited_spawn_parent.syscall_policy =
        PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_GET_VERSION);
    if (process_spawn(&limited_spawn_parent, &limited_spawn_child,
                      &limited_spawn_thread, 0xD011u, 0xD011u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) == 0 ||
        limited_spawn_child.object.refcount != 0u ||
        limited_spawn_child.address_space.root != 0) {
        serial_write("ProsenjitOS: ERROR spawn without EXECUTE capability was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn execute capability denial regression passed\\n");

    limited_spawn_parent.capability_policy =
        PROSENJIT_CAP_READ | PROSENJIT_CAP_EXECUTE;
    if (process_spawn(&limited_spawn_parent, &limited_spawn_child,
                      &limited_spawn_thread, 0xD011u, 0xD011u,
                      PROS_SECURITY_SUPER, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) == 0 ||
        limited_spawn_child.object.refcount != 0u ||
        limited_spawn_child.address_space.root != 0) {
        serial_write("ProsenjitOS: ERROR limited parent privilege escalation was accepted\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_grant_handle(&limited_spawn_parent,
                             &spawn_inheritance_channel.object,
                             PROSENJIT_CAP_READ, &parent_ipc_handle) != 0 ||
        parent_ipc_handle == PROSENJIT_HANDLE_INVALID ||
        spawn_inheritance_channel.object.refcount != 2u) {
        serial_write("ProsenjitOS: ERROR spawn parent handle setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_spawn(&limited_spawn_parent, &limited_spawn_child,
                      &limited_spawn_thread, 0xD011u, 0xD011u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) != 0 ||
        (limited_spawn_child.capability_policy &
         ~limited_spawn_parent.capability_policy) != 0u ||
        (limited_spawn_child.syscall_policy &
         ~limited_spawn_parent.syscall_policy) != 0u) {
        serial_write("ProsenjitOS: ERROR native spawn least-privilege inheritance failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int child_has_inherited_handles = 0;
    for (size_t handle_index = 0;
         handle_index < sizeof(limited_spawn_child.handles.entries) /
                        sizeof(limited_spawn_child.handles.entries[0]);
         ++handle_index) {
        if (limited_spawn_child.handles.entries[handle_index].object)
            child_has_inherited_handles = 1;
    }
    if (child_has_inherited_handles ||
        process_handle_type(&limited_spawn_parent, parent_ipc_handle,
                            &(uint16_t){0}) != 0) {
        serial_write("ProsenjitOS: ERROR native spawn inherited parent handle\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn handle isolation regression passed\\n");
    if (process_exit(&limited_spawn_child, 0) != 0 ||
        process_wait(&limited_spawn_parent, 0xD011u, &waited_exit) != 0 ||
        waited_exit != 0 ||
        process_exit(&limited_spawn_parent, 0) != 0 ||
        process_wait(&init_process, 0xD010u, &waited_exit) != 0 ||
        waited_exit != 0 ||
        spawn_inheritance_channel.object.refcount != 1u ||
        object_release(&spawn_inheritance_channel.object) != 0) {
        serial_write("ProsenjitOS: ERROR native spawn least-privilege reap failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn privilege and policy inheritance regression passed\\n");

    /* A live TID collision must roll back the second unpublished process. */
    static struct pros_process duplicate_tid_probe;
    static struct pros_thread duplicate_tid_thread;
    if (process_spawn(&init_process, &duplicate_tid_probe,
                      &duplicate_tid_thread, 0xD004u, 0xD001u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) == 0 ||
        process_lookup(0xD004u) != 0 ||
        duplicate_tid_probe.address_space.root != 0 ||
        duplicate_tid_probe.object.refcount != 0u ||
        native_spawn_thread.state != PROS_THREAD_READY ||
        native_spawn_thread.process != &native_spawn_probe) {
        serial_write("ProsenjitOS: ERROR duplicate-TID native spawn rollback test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: duplicate-TID native spawn rollback test passed\n");

    /* A registered foreign thread object must not prevent child rollback. */
    static struct pros_process reused_thread_probe;
    if (process_spawn(&init_process, &reused_thread_probe,
                      &native_spawn_thread, 0xD006u, 0xD006u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) == 0 ||
        process_lookup(0xD006u) != 0 ||
        reused_thread_probe.address_space.root != 0 ||
        reused_thread_probe.object.refcount != 0u ||
        native_spawn_thread.process != &native_spawn_probe ||
        native_spawn_thread.state != PROS_THREAD_READY ||
        native_spawn_thread.interrupt_frame !=
            &native_spawn_thread.user_interrupt_frame_storage) {
        serial_write("ProsenjitOS: ERROR reused-thread rollback isolation test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: reused-thread rollback isolation test passed\\n");

    if (process_exit(&native_spawn_probe, 0) != 0 ||
        process_wait(&init_process, 0xD001u, &waited_exit) != 0 ||
        waited_exit != 0 || process_lookup(0xD001u) != 0 ||
        native_spawn_thread.process != 0 ||
        native_spawn_thread.interrupt_frame != 0) {
        serial_write("ProsenjitOS: ERROR native spawn exit/wait/reap test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: transactional native ELF prepare/publish + CPL3 frame test passed\n");

    /*
     * Wait/reap failure injection: fill every child handle slot, reject the
     * next allocation, then corrupt one occupied entry's reserved field.
     * A failed wait must preserve the ZOMBIE, address space, handles,
     * references and caller output so the reap can be retried.
     */
    static struct pros_process wait_preflight_probe;
    static struct pros_object wait_preflight_object;
    int32_t wait_preflight_exit = 0x13572468;
    if (process_create(&init_process, &wait_preflight_probe, 0xD012u,
                       PROS_SECURITY_LIMITED) != 0) {
        serial_write("ProsenjitOS: ERROR wait/reap preflight test setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    object_init(&wait_preflight_object, PROS_OBJECT_FILE);
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX - 1u; ++i) {
        if (handle_alloc(&wait_preflight_probe.handles,
                         &wait_preflight_object, PROSENJIT_CAP_READ) ==
            PROSENJIT_HANDLE_INVALID) {
            serial_write("ProsenjitOS: ERROR wait/reap handle exhaustion fixture failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (handle_alloc(&wait_preflight_probe.handles, &wait_preflight_object,
                     PROSENJIT_CAP_READ) != PROSENJIT_HANDLE_INVALID ||
        wait_preflight_object.refcount != PROSENJIT_HANDLE_MAX ||
        process_exit(&wait_preflight_probe, 73) != 0) {
        serial_write("ProsenjitOS: ERROR wait/reap handle exhaustion or exit gate failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    wait_preflight_probe.handles.entries[1].reserved = 1u;
    if (process_wait(&init_process, 0xD012u, &wait_preflight_exit) != -3 ||
        wait_preflight_probe.state != PROS_PROCESS_ZOMBIE ||
        !wait_preflight_probe.address_space.root ||
        wait_preflight_probe.object.refcount != 1u ||
        wait_preflight_object.refcount != PROSENJIT_HANDLE_MAX ||
        wait_preflight_probe.handles.entries[1].object != &wait_preflight_object ||
        wait_preflight_exit != 0x13572468) {
        serial_write("ProsenjitOS: ERROR wait/reap failed-preflight atomicity test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    wait_preflight_probe.handles.entries[1].reserved = 0u;
    if (address_space_switch(&wait_preflight_probe.address_space) != 0 ||
        process_wait(&init_process, 0xD012u, &wait_preflight_exit) != -3 ||
        wait_preflight_probe.state != PROS_PROCESS_ZOMBIE ||
        !wait_preflight_probe.address_space.root ||
        wait_preflight_object.refcount != PROSENJIT_HANDLE_MAX ||
        wait_preflight_exit != 0x13572468 ||
        address_space_switch(&init_process.address_space) != 0) {
        serial_write("ProsenjitOS: ERROR wait/reap active-CR3 preflight atomicity test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_wait(&init_process, 0xD012u, &wait_preflight_exit) != 0 ||
        wait_preflight_exit != 73 ||
        process_lookup(0xD012u) != 0 ||
        wait_preflight_probe.address_space.root != 0 ||
        wait_preflight_probe.object.refcount != 0u ||
        wait_preflight_object.refcount != 1u ||
        object_release(&wait_preflight_object) != 0) {
        serial_write("ProsenjitOS: ERROR wait/reap preflight retry commit failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: wait/reap malformed-handle preflight and 255-slot exhaustion retry passed\n");

    /* Invalid ELF admission must leave no PID, address-space root or object ref. */
    static struct pros_process failed_spawn_probe;
    static struct pros_thread failed_spawn_thread;
    static const uint8_t invalid_spawn_image[4] = { 0u, 1u, 2u, 3u };
    if (process_spawn(&init_process, &failed_spawn_probe,
                      &failed_spawn_thread, 0xD002u, 0xD002u,
                      PROS_SECURITY_LIMITED, invalid_spawn_image,
                      sizeof(invalid_spawn_image), elf_argv, 2u,
                      elf_envp, 1u) == 0 ||
        process_lookup(0xD002u) != 0 ||
        failed_spawn_probe.address_space.root != 0 ||
        failed_spawn_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR native spawn failed-load rollback test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn failed-load rollback test passed\n");

    /* Deterministically fail the first kernel-heap allocation while loading a
     * valid ELF. The unpublished process must release every prior resource. */
    static struct pros_process allocation_failed_spawn_probe;
    static struct pros_thread allocation_failed_spawn_thread;
    uint64_t spawn_heap_before = heap_used_bytes();
    heap_test_fail_after(0u);
    int allocation_failed_spawn_rc = process_spawn(
        &init_process, &allocation_failed_spawn_probe,
        &allocation_failed_spawn_thread, 0xD022u, 0xD022u,
        PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u,
        elf_envp, 1u);
    int allocation_failure_observed = heap_test_fail_was_triggered();
    heap_test_fail_clear();
    if (allocation_failed_spawn_rc == 0 || !allocation_failure_observed ||
        process_lookup(0xD022u) != 0 ||
        allocation_failed_spawn_probe.address_space.root != 0 ||
        allocation_failed_spawn_probe.object.refcount != 0u ||
        allocation_failed_spawn_thread.kernel_stack_base != 0 ||
        heap_used_bytes() != spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn first-allocation failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn first-allocation failure rollback passed\\n");

    /* Fail the second owned-page metadata allocation. The first ELF page
     * must be unmapped and its metadata/physical page reclaimed as the
     * loader unwinds the partially constructed address space. */
    static struct pros_process second_allocation_failed_spawn_probe;
    static struct pros_thread second_allocation_failed_spawn_thread;
    uint64_t second_spawn_heap_before = heap_used_bytes();
    heap_test_fail_after(1u);
    int second_allocation_failed_spawn_rc = process_spawn(
        &init_process, &second_allocation_failed_spawn_probe,
        &second_allocation_failed_spawn_thread, 0xD023u, 0xD023u,
        PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u,
        elf_envp, 1u);
    int second_allocation_failure_observed = heap_test_fail_was_triggered();
    heap_test_fail_clear();
    if (second_allocation_failed_spawn_rc == 0 ||
        !second_allocation_failure_observed ||
        process_lookup(0xD023u) != 0 ||
        second_allocation_failed_spawn_probe.address_space.root != 0 ||
        second_allocation_failed_spawn_probe.object.refcount != 0u ||
        second_allocation_failed_spawn_probe.address_space.owned_pages != 0 ||
        second_allocation_failed_spawn_thread.kernel_stack_base != 0 ||
        heap_used_bytes() != second_spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn second-allocation failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn second-allocation failure rollback passed\\n");

    /* Fail the first page-table allocation after process root and ELF image
     * page allocations have succeeded. The image page and heap ownership
     * record must be reclaimed while process_init's root is destroyed. */
    static struct pros_process pmm_failed_spawn_probe;
    static struct pros_thread pmm_failed_spawn_thread;
    uint64_t pmm_spawn_free_before = physical_memory_free_pages();
    uint64_t pmm_spawn_heap_before = heap_used_bytes();
    physical_memory_test_fail_after(2u);
    int pmm_failed_spawn_rc = process_spawn(
        &init_process, &pmm_failed_spawn_probe, &pmm_failed_spawn_thread,
        0xD024u, 0xD024u, PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u, elf_envp, 1u);
    int pmm_spawn_failure_observed =
        physical_memory_test_fail_was_triggered();
    physical_memory_test_fail_clear();
    if (pmm_failed_spawn_rc == 0 || !pmm_spawn_failure_observed ||
        process_lookup(0xD024u) != 0 ||
        pmm_failed_spawn_probe.address_space.root != 0 ||
        pmm_failed_spawn_probe.address_space.owned_pages != 0 ||
        pmm_failed_spawn_probe.object.refcount != 0u ||
        pmm_failed_spawn_thread.kernel_stack_base != 0 ||
        physical_memory_free_pages() != pmm_spawn_free_before ||
        heap_used_bytes() != pmm_spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn page-table allocation failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn page-table allocation failure rollback passed\\n");
    /* Fail the first physical-page request inside the child's kernel-stack
     * allocator, after ELF loading has completed. Spawn rollback must release
     * the loaded user image, stack, page tables, root and ownership records. */
    static struct pros_process stack_failed_spawn_probe;
    static struct pros_thread stack_failed_spawn_thread;
    uint64_t stack_spawn_free_before = physical_memory_free_pages();
    uint64_t stack_spawn_heap_before = heap_used_bytes();
    thread_stack_test_fail_after(0u);
    int stack_failed_spawn_rc = process_spawn(
        &init_process, &stack_failed_spawn_probe, &stack_failed_spawn_thread,
        0xD025u, 0xD025u, PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u, elf_envp, 1u);
    int stack_spawn_failure_observed = thread_stack_test_fail_was_triggered();
    thread_stack_test_fail_clear();
    if (stack_failed_spawn_rc == 0 || !stack_spawn_failure_observed ||
        process_lookup(0xD025u) != 0 ||
        stack_failed_spawn_probe.address_space.root != 0 ||
        stack_failed_spawn_probe.address_space.owned_pages != 0 ||
        stack_failed_spawn_probe.object.refcount != 0u ||
        stack_failed_spawn_thread.kernel_stack_base != 0 ||
        stack_failed_spawn_thread.kernel_stack_size != 0u ||
        physical_memory_free_pages() != stack_spawn_free_before ||
        heap_used_bytes() != stack_spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn kernel-stack allocation failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn kernel-stack allocation failure rollback passed\\n");

    /* Fail after one kernel-stack page has been allocated and mapped.
     * Verify partial unmap/free and process rollback, not only first-page
     * allocation failure. */
    static struct pros_process partial_stack_failed_spawn_probe;
    static struct pros_thread partial_stack_failed_spawn_thread;
    uint64_t partial_stack_spawn_free_before = physical_memory_free_pages();
    uint64_t partial_stack_spawn_heap_before = heap_used_bytes();
    uint32_t partial_stack_slots_before = thread_test_stack_slots_in_use();
    thread_stack_test_fail_after(1u);
    int partial_stack_failed_spawn_rc = process_spawn(
        &init_process, &partial_stack_failed_spawn_probe,
        &partial_stack_failed_spawn_thread, 0xD026u, 0xD026u,
        PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u, elf_envp, 1u);
    int partial_stack_spawn_failure_observed =
        thread_stack_test_fail_was_triggered();
    thread_stack_test_fail_clear();
    if (partial_stack_failed_spawn_rc == 0 ||
        !partial_stack_spawn_failure_observed ||
        thread_test_stack_slots_in_use() != partial_stack_slots_before ||
        thread_test_registry_contains_tid(0xD026u) ||
        process_lookup(0xD026u) != 0 ||
        partial_stack_failed_spawn_probe.address_space.root != 0 ||
        partial_stack_failed_spawn_probe.address_space.owned_pages != 0 ||
        partial_stack_failed_spawn_probe.object.refcount != 0u ||
        partial_stack_failed_spawn_thread.kernel_stack_base != 0 ||
        partial_stack_failed_spawn_thread.kernel_stack_size != 0u ||
        physical_memory_free_pages() != partial_stack_spawn_free_before ||
        heap_used_bytes() != partial_stack_spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn partial kernel-stack allocation failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn partial kernel-stack allocation failure rollback passed\\n");

    /* Fail the second stack mapping after its physical page is allocated.
     * Rollback must unmap page zero and free both physical pages. */
    static struct pros_process stack_map_failed_spawn_probe;
    static struct pros_thread stack_map_failed_spawn_thread;
    uint64_t stack_map_spawn_free_before = physical_memory_free_pages();
    uint64_t stack_map_spawn_heap_before = heap_used_bytes();
    uint32_t stack_map_slots_before = thread_test_stack_slots_in_use();
    uint32_t stack_map_probe_slot = thread_test_first_free_stack_slot();
    thread_stack_map_test_fail_after(1u);
    int stack_map_failed_spawn_rc = process_spawn(
        &init_process, &stack_map_failed_spawn_probe,
        &stack_map_failed_spawn_thread, 0xD027u, 0xD027u,
        PROS_SECURITY_LIMITED, boot_user_elf,
        boot_elf_offset + user_text_size, elf_argv, 2u, elf_envp, 1u);
    int stack_map_failure_observed = thread_stack_map_test_fail_was_triggered();
    thread_stack_map_test_fail_clear();
    if (stack_map_failed_spawn_rc == 0 ||
        !stack_map_failure_observed ||
        stack_map_probe_slot >= 64u ||
        !thread_test_stack_slot_is_unmapped(stack_map_probe_slot) ||
        thread_test_stack_slots_in_use() != stack_map_slots_before ||
        thread_test_registry_contains_tid(0xD027u) ||
        process_lookup(0xD027u) != 0 ||
        stack_map_failed_spawn_probe.address_space.root != 0 ||
        stack_map_failed_spawn_probe.address_space.owned_pages != 0 ||
        stack_map_failed_spawn_probe.object.refcount != 0u ||
        stack_map_failed_spawn_thread.kernel_stack_base != 0 ||
        stack_map_failed_spawn_thread.kernel_stack_size != 0u ||
        physical_memory_free_pages() != stack_map_spawn_free_before ||
        heap_used_bytes() != stack_map_spawn_heap_before) {
        serial_write("ProsenjitOS: ERROR native spawn kernel-stack mapping failure rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn kernel-stack mapping failure rollback passed\\n");

    /* Malformed argv/envp vectors must fail before publication and roll back. */
    static struct pros_process oversized_argv_spawn_probe;
    static struct pros_thread oversized_argv_spawn_thread;
    static struct pros_process null_argv_spawn_probe;
    static struct pros_thread null_argv_spawn_thread;
    if (process_spawn(&init_process, &oversized_argv_spawn_probe,
                      &oversized_argv_spawn_thread, 0xD013u, 0xD013u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size, elf_argv, 65u,
                      elf_envp, 1u) == 0 ||
        process_lookup(0xD013u) != 0 ||
        oversized_argv_spawn_probe.address_space.root != 0 ||
        oversized_argv_spawn_probe.object.refcount != 0u ||
        process_spawn(&init_process, &null_argv_spawn_probe,
                      &null_argv_spawn_thread, 0xD014u, 0xD014u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size, 0, 1u,
                      elf_envp, 1u) == 0 ||
        process_lookup(0xD014u) != 0 ||
        null_argv_spawn_probe.address_space.root != 0 ||
        null_argv_spawn_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR malformed native spawn argv rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: malformed native spawn argv/count rollback tests passed\\n");
    static struct pros_process oversized_string_spawn_probe;
    static struct pros_thread oversized_string_spawn_thread;
    static struct pros_process stack_overflow_spawn_probe;
    static struct pros_thread stack_overflow_spawn_thread;
    static char oversized_spawn_arg[4098];
    static char stack_pressure_a[2501];
    static char stack_pressure_b[2501];
    static const char *oversized_spawn_argv[1] = { oversized_spawn_arg };
    static const char *stack_pressure_argv[2] = {
        stack_pressure_a, stack_pressure_b
    };
    for (uint32_t i = 0; i < 4097u; ++i) oversized_spawn_arg[i] = 'A';
    oversized_spawn_arg[4097] = '\0';
    for (uint32_t i = 0; i < 2500u; ++i) {
        stack_pressure_a[i] = 'B';
        stack_pressure_b[i] = 'C';
    }
    stack_pressure_a[2500] = '\0';
    stack_pressure_b[2500] = '\0';
    if (process_spawn(&init_process, &oversized_string_spawn_probe,
                      &oversized_string_spawn_thread, 0xD015u, 0xD015u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size, oversized_spawn_argv,
                      1u, 0, 0u) == 0 ||
        process_lookup(0xD015u) != 0 ||
        oversized_string_spawn_probe.address_space.root != 0 ||
        oversized_string_spawn_probe.object.refcount != 0u ||
        process_spawn(&init_process, &stack_overflow_spawn_probe,
                      &stack_overflow_spawn_thread, 0xD016u, 0xD016u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size, stack_pressure_argv,
                      2u, 0, 0u) == 0 ||
        process_lookup(0xD016u) != 0 ||
        stack_overflow_spawn_probe.address_space.root != 0 ||
        stack_overflow_spawn_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR oversized native spawn string/stack rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: oversized native spawn string and aggregate stack-bound tests passed\\n");



    /* A queued but unpublished child thread must be removed by rollback. */
    static struct pros_process queued_spawn_abort_probe;
    static struct pros_thread queued_spawn_abort_thread;
    struct pros_elf_load_result queued_spawn_abort_loaded;
    if (process_init(&queued_spawn_abort_probe, 0xD007u,
                     PROS_SECURITY_LIMITED) != 0 ||
        pros_elf_load_with_args(&queued_spawn_abort_probe, boot_user_elf,
                                boot_elf_offset + user_text_size,
                                elf_argv, 2u, elf_envp, 1u,
                                &queued_spawn_abort_loaded) != PROS_ELF_OK) {
        serial_write("ProsenjitOS: ERROR queued spawn rollback setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    queued_spawn_abort_probe.user_entry = queued_spawn_abort_loaded.entry;
    queued_spawn_abort_probe.user_stack_top = queued_spawn_abort_loaded.stack_top;
    if (thread_init(&queued_spawn_abort_thread, &queued_spawn_abort_probe,
                    0xD007u, queued_spawn_abort_loaded.entry) != 0 ||
        thread_build_initial_user_frame(&queued_spawn_abort_thread,
                                        queued_spawn_abort_loaded.entry,
                                        queued_spawn_abort_loaded.stack_top,
                                        0u) != 0) {
        serial_write("ProsenjitOS: ERROR queued spawn rollback frame setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    queued_spawn_abort_probe.state = PROS_PROCESS_READY;
    if (thread_enqueue(&queued_spawn_abort_thread) != 0 ||
        queued_spawn_abort_thread.state != PROS_THREAD_READY ||
        process_spawn_abort(&queued_spawn_abort_probe,
                            &queued_spawn_abort_thread) != 0 ||
        process_lookup(0xD007u) != 0 ||
        queued_spawn_abort_probe.address_space.root != 0 ||
        queued_spawn_abort_probe.object.refcount != 0u ||
        queued_spawn_abort_thread.state != PROS_THREAD_DEAD ||
        queued_spawn_abort_thread.process != 0 ||
        queued_spawn_abort_thread.interrupt_frame != 0 ||
        queued_spawn_abort_thread.next != 0 ||
        queued_spawn_abort_thread.prev != 0) {
        serial_write("ProsenjitOS: ERROR queued native spawn rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn queued-thread rollback test passed\\n");

    /* A rollback blocked by an outstanding object reference must quarantine,
     * then succeed when the external reference is returned. */
    static struct pros_process retry_spawn_abort_probe;
    if (process_init(&retry_spawn_abort_probe, 0xD008u,
                     PROS_SECURITY_LIMITED) != 0 ||
        object_retain(&retry_spawn_abort_probe.object) != 0 ||
        process_spawn_abort(&retry_spawn_abort_probe, 0) != -5 ||
        !retry_spawn_abort_probe.quarantined ||
        retry_spawn_abort_probe.state != PROS_PROCESS_BLOCKED ||
        retry_spawn_abort_probe.object.refcount != 2u ||
        retry_spawn_abort_probe.address_space.root == 0 ||
        object_release(&retry_spawn_abort_probe.object) != 0 ||
        retry_spawn_abort_probe.object.refcount != 1u ||
        process_spawn_abort(&retry_spawn_abort_probe, 0) != 0 ||
        retry_spawn_abort_probe.quarantined ||
        retry_spawn_abort_probe.address_space.root != 0 ||
        retry_spawn_abort_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR retryable spawn rollback quarantine test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn rollback quarantine retry test passed\\n");

    /* Filesystem identity fields are 32-bit; reject unrepresentable PIDs. */
    static struct pros_process invalid_identity_spawn_probe;
    static struct pros_thread invalid_identity_spawn_thread;
    if (process_spawn(&init_process, &invalid_identity_spawn_probe,
                      &invalid_identity_spawn_thread, UINT32_MAX, 0xD009u,
                      PROS_SECURITY_LIMITED, boot_user_elf,
                      boot_elf_offset + user_text_size,
                      elf_argv, 2u, elf_envp, 1u) != -4 ||
        process_lookup(UINT32_MAX) != 0 ||
        invalid_identity_spawn_probe.address_space.root != 0 ||
        invalid_identity_spawn_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR native spawn filesystem identity gate failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: native spawn filesystem identity fail-closed regression passed\\n");

    /*
     * Rollback must discover registered child threads from the registry even
     * when the caller no longer has (or supplies) the original thread pointer.
     */
    static struct pros_process null_thread_abort_probe;
    static struct pros_thread null_thread_abort_thread;
    struct pros_elf_load_result null_thread_abort_loaded;
    if (process_init(&null_thread_abort_probe, 0xD005u,
                     PROS_SECURITY_LIMITED) != 0 ||
        pros_elf_load_with_args(&null_thread_abort_probe, boot_user_elf,
                                boot_elf_offset + user_text_size,
                                elf_argv, 2u, elf_envp, 1u,
                                &null_thread_abort_loaded) != PROS_ELF_OK) {
        serial_write("ProsenjitOS: ERROR registry-driven NULL-thread rollback setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    null_thread_abort_probe.user_entry = null_thread_abort_loaded.entry;
    null_thread_abort_probe.user_stack_top = null_thread_abort_loaded.stack_top;
    if (thread_init(&null_thread_abort_thread, &null_thread_abort_probe,
                    0xD005u, null_thread_abort_loaded.entry) != 0 ||
        thread_build_initial_user_frame(&null_thread_abort_thread,
                                        null_thread_abort_loaded.entry,
                                        null_thread_abort_loaded.stack_top,
                                        0u) != 0 ||
        process_spawn_abort(&null_thread_abort_probe, 0) != 0 ||
        null_thread_abort_probe.address_space.root != 0 ||
        null_thread_abort_probe.object.refcount != 0u ||
        null_thread_abort_thread.process != 0 ||
        null_thread_abort_thread.interrupt_frame != 0) {
        serial_write("ProsenjitOS: ERROR registry-driven NULL-thread rollback test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: registry-driven NULL-thread rollback test passed\\n");

    /* The CPL3 constructor must reject an out-of-range initial user RSP. */
    static struct pros_process failed_frame_probe;
    static struct pros_thread failed_frame_thread;
    struct pros_elf_load_result failed_frame_loaded;
    if (process_init(&failed_frame_probe, 0xD003u,
                     PROS_SECURITY_LIMITED) != 0 ||
        pros_elf_load_with_args(&failed_frame_probe, boot_user_elf,
                                boot_elf_offset + user_text_size,
                                elf_argv, 2u, elf_envp, 1u,
                                &failed_frame_loaded) != PROS_ELF_OK) {
        serial_write("ProsenjitOS: ERROR invalid CPL3 frame setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    failed_frame_probe.user_entry = failed_frame_loaded.entry;
    failed_frame_probe.user_stack_top = failed_frame_loaded.stack_top;
    if (thread_init(&failed_frame_thread, &failed_frame_probe,
                    0xD003u, failed_frame_loaded.entry) != 0 ||
        thread_build_initial_user_frame(&failed_frame_thread,
                                        failed_frame_loaded.entry,
                                        failed_frame_loaded.stack_top + 16u,
                                        0u) == 0 ||
        process_spawn_abort(&failed_frame_probe,
                            &failed_frame_thread) != 0 ||
        failed_frame_probe.address_space.root != 0 ||
        failed_frame_probe.object.refcount != 0u) {
        serial_write("ProsenjitOS: ERROR invalid CPL3 initial-frame rejection test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: invalid CPL3 initial-frame rejection test passed\n");

    /*
     * Remove the synthetic scheduler-test worker before entering real CPL3.
     * Its READY frame intentionally points at a test sentinel, not code.
     */
    __asm__ volatile ("cli" ::: "memory");
    if (thread_current() != &init_thread ||
        thread_state(&worker_thread) != PROS_THREAD_READY ||
        worker_thread.interrupt_frame != &scheduler_worker_frame ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        worker_thread.interrupt_frame->rip != 0xBBBBBBBBBBBBBBBBULL ||
        thread_remove_queued(&worker_thread) != 0 ||
        thread_set_state(&worker_thread, PROS_THREAD_BLOCKED) != 0 ||
        thread_has_runnable() ||
        ipc_channel_count(&user_test_channel) != 0u) {
        serial_write("ProsenjitOS: ERROR stale scheduler-test worker cleanup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    worker_thread.interrupt_frame = 0;
    worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;

    /*
     * Create the kernel sender while the canonical kernel page tables are
     * active. Its stack is supervisor-only and remains owned by the thread.
     */
    if (thread_init_kernel(&cpl3_ipc_sender_thread, 3u,
            (uint64_t)(uintptr_t)cpl3_ipc_sender_thread_entry) != 0) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC sender initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    uint64_t sender_stack_base =
        (uint64_t)(uintptr_t)cpl3_ipc_sender_thread.kernel_stack_base;
    uint64_t sender_stack_top =
        sender_stack_base + cpl3_ipc_sender_thread.kernel_stack_size;
    if (!sender_stack_base || sender_stack_top <= sender_stack_base ||
        cpl3_ipc_sender_thread.context.rsp < sender_stack_base ||
        cpl3_ipc_sender_thread.context.rsp >= sender_stack_top) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC sender kernel stack invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    serial_write("ProsenjitOS: switching to CPL3 user address space\n");
    /*
     * Keep process identity and CR3 synchronized. process_set_current() is
     * authoritative; the explicit switch verifies the target mapping again.
     */
    process_set_current(&init_process);
    if (process_current() != &init_process ||
        address_space_switch(&init_process.address_space) != 0) {
        serial_write("ProsenjitOS: ERROR final user process/address-space switch failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* Publish the sender only after the empty channel and receiver are ready. */
    cpl3_ipc_test_channel = &user_test_channel;
    cpl3_ipc_test_receiver = &init_thread;
    if (thread_set_state(&cpl3_ipc_sender_thread, PROS_THREAD_READY) != 0 ||
        thread_enqueue(&cpl3_ipc_sender_thread) != 0 ||
        !thread_has_runnable()) {
        serial_write("ProsenjitOS: ERROR CPL3 blocked IPC sender queue publication failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 blocked IPC runtime sender armed\n");
    cpl3_spawn_parent = &init_process;
    cpl3_spawn_image_size = boot_elf_offset + user_text_size;
    serial_write("ProsenjitOS: entering CPL3 user-mode syscall test\n");
    /*
     * Exercise failure atomicity before committing the valid initial frame.
     * A non-canonical RIP and a misaligned user RSP must be rejected without
     * changing the thread's saved frame bytes or publication metadata.
     */
    struct pros_interrupt_frame frame_before =
        init_thread.user_interrupt_frame_storage;
    struct pros_interrupt_frame *frame_pointer_before =
        init_thread.interrupt_frame;
    uint32_t frame_kind_before = init_thread.interrupt_frame_kind;
    uint32_t thread_state_before = thread_state(&init_thread);
    uint32_t process_state_before = process_state(&init_process);
    int frame_unchanged = 1;
    if (thread_build_initial_user_frame(
            &init_thread, 0x0000800000000000ULL,
            elf_result.stack_top, user_test_handle) == 0 ||
        thread_build_initial_user_frame(
            &init_thread, elf_result.entry + 1u,
            elf_result.stack_top, user_test_handle) == 0 ||
        thread_build_initial_user_frame(
            &init_thread, elf_result.entry,
            elf_result.stack_top + 1u, user_test_handle) == 0 ||
        init_thread.interrupt_frame != frame_pointer_before ||
        init_thread.interrupt_frame_kind != frame_kind_before ||
        thread_state(&init_thread) != thread_state_before ||
        process_state(&init_process) != process_state_before)
        frame_unchanged = 0;
    for (uint32_t i = 0; i < sizeof(frame_before) / sizeof(uint64_t); ++i) {
        if (((uint64_t *)&frame_before)[i] !=
            ((uint64_t *)&init_thread.user_interrupt_frame_storage)[i])
            frame_unchanged = 0;
    }
    if (!frame_unchanged ||
        thread_build_initial_user_frame(&init_thread, elf_result.entry,
                                        elf_result.stack_top,
                                        user_test_handle) != 0 ||
        init_thread.interrupt_frame !=
            &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.user_interrupt_frame_storage.rdi != user_test_handle ||
        init_thread.user_interrupt_frame_storage.rip != elf_result.entry ||
        init_thread.user_interrupt_frame_storage.cs != 0x1Bu ||
        init_thread.user_interrupt_frame_storage.rflags != 0x202u ||
        init_thread.user_interrupt_frame_storage.user_rsp != elf_result.stack_top ||
        init_thread.user_interrupt_frame_storage.user_ss != 0x23u ||
        thread_state(&init_thread) != thread_state_before ||
        process_state(&init_process) != process_state_before) {
        serial_write("ProsenjitOS: ERROR initial CPL3 IRET frame constructor failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (uint32_t i = 0; i < 15u; ++i) {
        if (i != 5u &&
            ((uint64_t *)&init_thread.user_interrupt_frame_storage)[i] != 0u) {
            serial_write("ProsenjitOS: ERROR initial CPL3 IRET GPR initialization failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: initial CPL3 IRET frame constructor passed\n");
    enter_user_mode_frame(&init_thread.user_interrupt_frame_storage);
}
