#include "prosenjit.h"
#include "memory.h"
#include "paging.h"
#include "acpi.h"
#include "acpi_discovery.h"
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
#include "input.h"
#include "grub_boot_adapter.h"
#include "initramfs.h"
#include "initramfs_vfs.h"
#include "intent.h"
#include "ipc.h"
#include "usercopy.h"
#include "pci.h"
#include "usb_msc.h"
#include "usb_dma.h"
#include "usb_xhci.h"
#include "usb_xhci_ring.h"
#include "usb_desc.h"
#include "usb_hid.h"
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

static volatile uint64_t scheduler_test_init_progress;
static volatile uint64_t scheduler_test_worker_progress;
/* One-shot CPL3 blocked-receive integration test, serviced by the kernel worker. */
static struct pros_ipc_channel *scheduler_ipc_wake_channel;
static struct pros_thread *scheduler_ipc_wake_receiver;
static struct pros_thread *scheduler_ipc_wake_sender;
static struct pros_thread *scheduler_ipc_wake_return_thread;
static volatile uint8_t scheduler_ipc_wake_enabled;
static volatile uint8_t scheduler_worker_rsp0_verified;
extern uint64_t cpu_get_kernel_stack(void);
/* Used by the early scheduler worker before the serial implementation. */
static void serial_write(const char *text);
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
static uint8_t ps2_keyboard_available;

/*
 * The native BIOS handoff lives in low memory, which paging_init() removes
 * from the direct map. Keep an owned compact copy of the validated memory map
 * for post-paging ACPI reserved-range checks.
 */
#define ACPI_BOOT_SNAPSHOT_BYTES \
    (PROSENJIT_BOOT_V1_HEADER_SIZE + \
     PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES * \
         sizeof(struct pros_boot_v1_mmap_entry))
static uint8_t acpi_boot_snapshot[ACPI_BOOT_SNAPSHOT_BYTES]
    __attribute__((aligned(8)));

static int acpi_snapshot_boot_view(
    const struct pros_boot_v1_view *source,
    struct pros_boot_v1_view *snapshot)
{
    struct pros_boot_v1_header *header;
    uint8_t *destination = acpi_boot_snapshot;
    const uint8_t *source_header;
    const uint8_t *source_map;

    if (!source || !source->header || !source->mmap || !snapshot ||
        source->header->mmap_count == 0u ||
        source->header->mmap_count > PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES ||
        source->header->mmap_entry_size !=
            sizeof(struct pros_boot_v1_mmap_entry))
        return -1;

    source_header = (const uint8_t *)source->header;
    for (uint32_t i = 0u; i < PROSENJIT_BOOT_V1_HEADER_SIZE; ++i)
        destination[i] = source_header[i];

    header = (struct pros_boot_v1_header *)destination;
    header->mmap_offset = PROSENJIT_BOOT_V1_HEADER_SIZE;
    header->total_size = PROSENJIT_BOOT_V1_HEADER_SIZE +
        source->header->mmap_count *
            (uint32_t)sizeof(struct pros_boot_v1_mmap_entry);
    header->modules_offset = 0u;
    header->modules_count = 0u;
    header->module_entry_size = 0u;
    header->boot_device_offset = 0u;
    header->boot_device_size = 0u;
    header->boot_device_kind = PROSENJIT_BOOT_DEVICE_NONE;

    source_map = (const uint8_t *)source->mmap;
    for (uint32_t i = 0u;
         i < source->header->mmap_count *
                 (uint32_t)sizeof(struct pros_boot_v1_mmap_entry);
         ++i)
        destination[PROSENJIT_BOOT_V1_HEADER_SIZE + i] = source_map[i];

    snapshot->header = header;
    snapshot->mmap = (const struct pros_boot_v1_mmap_entry *)
        (destination + PROSENJIT_BOOT_V1_HEADER_SIZE);
    snapshot->modules = 0;
    snapshot->boot_device = 0;
    return 0;
}

/* PCI bus_data pointers retained by the driver model must outlive this scope. */
static struct pros_pci_device pci_inventory[PROS_PCI_MAX_DEVICES];

/* xHCI controller and DMA owners must outlive every published hardware address. */
#define PROS_XHCI_MAX_ATTACHED 8u
static struct pros_xhci_controller xhci_attached_controllers[PROS_XHCI_MAX_ATTACHED];
static struct pros_xhci_dma_resources xhci_attached_dma[PROS_XHCI_MAX_ATTACHED];
static uint32_t xhci_attached_count;
static struct pros_storage_volume xhci_storage_volumes[PROS_STORAGE_MAX_VOLUMES];
static struct pros_vfs_mount xhci_storage_mounts[PROS_STORAGE_MAX_VOLUMES];



#define BOOT_ELF_IMAGE_CAP 65536u
static uint8_t boot_user_elf[BOOT_ELF_IMAGE_CAP] __attribute__((aligned(16)));
static uint8_t grub_boot_v1_storage[PROS_GRUB_BOOT_V1_STORAGE_SIZE]
    __attribute__((aligned(8)));
static struct pros_initramfs boot_initramfs;
static struct pros_vfs_mount boot_root_mount;
static uint64_t boot_initramfs_physical_start;
#define PROS_INITRAMFS_VA_BASE  0xFFFFA00000000000ULL
#define PROS_INITRAMFS_VA_SIZE  (512ULL * 1024ULL * 1024ULL)
extern char __kernel_start[];
extern char __kernel_end[];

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
    static const uint8_t wake_payload[] = { 'B', 'L', 'K' };
    for (;;) {
        /*
         * The CPL3 test enables this only immediately before entering user
         * mode. Do not send until the receiver is actually registered: this
         * forces syscall_dispatch() to block and the interrupt scheduler to
         * publish its per-thread USER frame before the worker wakes it.
         */
        if (__atomic_load_n(&scheduler_ipc_wake_enabled, __ATOMIC_ACQUIRE) != 0u) {
            struct pros_ipc_channel *channel = scheduler_ipc_wake_channel;
            struct pros_thread *receiver = scheduler_ipc_wake_receiver;
            struct pros_thread *sender = scheduler_ipc_wake_sender;
            /*
             * This code executes only after the interrupt scheduler has
             * restored the worker's kernel IRET frame. Verify that the live
             * thread and TSS.RSP0 now agree before it wakes the CPL3 waiter.
             */
            if (!sender || thread_current() != sender ||
                cpu_get_kernel_stack() !=
                    (uint64_t)(uintptr_t)sender->kernel_stack_base +
                    sender->kernel_stack_size) {
                serial_write("ProsenjitOS: ERROR worker TSS RSP0 did not follow interrupt scheduler switch\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
            __atomic_store_n(&scheduler_worker_rsp0_verified, 1u, __ATOMIC_RELEASE);
            if (channel && receiver &&
                ipc_channel_has_waiter(channel, receiver) == PROSENJIT_IPC_OK &&
                ipc_channel_send(channel, wake_payload,
                                 (uint32_t)sizeof(wake_payload)) == PROSENJIT_IPC_OK) {
                __atomic_store_n(&scheduler_ipc_wake_enabled, 0u, __ATOMIC_RELEASE);
            }
        }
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


static int acpi_boot_range_reserved(void *context, uint64_t physical,
                                    uint64_t length)
{
    const struct pros_boot_v1_view *view =
        (const struct pros_boot_v1_view *)context;
    return pros_boot_v1_range_is_reserved(view, physical, length);
}

static int acpi_boot_map_readonly(void *context, uint64_t physical,
                                 uint64_t length, const void **mapped)
{
    uint64_t virtual_address = 0u;
    (void)context;
    if (!mapped || paging_map_readonly_region(physical, length,
                                               &virtual_address) != 0)
        return -1;
    *mapped = (const void *)(uintptr_t)virtual_address;
    return 0;
}

static void acpi_boot_unmap_readonly(void *context, const void *mapped,
                                     uint64_t length)
{
    (void)context;
    if (mapped)
        paging_unmap_readonly_region((uint64_t)(uintptr_t)mapped, length);
}

static int acpi_ioapic_map_uncached(void *context, uint64_t physical,
                                    uint64_t length,
                                    volatile uint32_t **registers)
{
    uint64_t virtual_address = 0u;
    (void)context;
    if (!registers ||
        paging_map_mmio_region(physical, length, &virtual_address) != 0)
        return -1;
    *registers = (volatile uint32_t *)(uintptr_t)virtual_address;
    return 0;
}

static void acpi_ioapic_unmap_uncached(void *context,
                                       volatile uint32_t *registers,
                                       uint64_t length)
{
    (void)context;
    if (registers)
        paging_unmap_mmio_region((uint64_t)(uintptr_t)registers, length);
}

/* IOAPIC uses an indirect IOREGSEL/IOWIN pair within the mapped MMIO page. */
static int acpi_ioapic_read_register(void *context,
                                     volatile uint32_t *registers,
                                     uint8_t index, uint32_t *value)
{
    (void)context;
    if (!registers || !value)
        return -1;
    registers[0] = index;
    __asm__ volatile ("mfence" ::: "memory");
    *value = registers[4];
    __asm__ volatile ("mfence" ::: "memory");
    return 0;
}

static int acpi_ioapic_write_register(void *context,
                                      volatile uint32_t *registers,
                                      uint8_t index, uint32_t value)
{
    (void)context;
    if (!registers)
        return -1;
    registers[0] = index;
    __asm__ volatile ("mfence" ::: "memory");
    registers[4] = value;
    __asm__ volatile ("mfence" ::: "memory");
    return 0;
}

/* One IOAPIC selector/data pair and its route transaction are indivisible. */
static volatile uint8_t acpi_ioapic_lock_state;

static uint64_t acpi_ioapic_lock(void *context)
{
    uint64_t flags;
    (void)context;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    while (__atomic_test_and_set(&acpi_ioapic_lock_state, __ATOMIC_ACQUIRE))
        __asm__ volatile ("pause");
    return flags;
}

static void acpi_ioapic_unlock(void *context, uint64_t flags)
{
    (void)context;
    __atomic_clear(&acpi_ioapic_lock_state, __ATOMIC_RELEASE);
    if (flags & (1ull << 9))
        __asm__ volatile ("sti" ::: "memory");
}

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
static int map_boot_initramfs_readonly(void)
{
    const uint64_t page_size = PROSENJIT_PAGE_SIZE;
    uint64_t offset, aligned_start, span, rounded, pages, mapped = 0u;

    if (boot_initramfs.magic != PROS_INITRAMFS_MAGIC)
        return 0;
    if (!boot_initramfs_physical_start || !boot_initramfs.archive ||
        boot_initramfs.archive_size == 0u ||
        boot_initramfs.archive_size > PROS_INITRAMFS_MAX_SIZE)
        return -1;

    offset = boot_initramfs_physical_start & (page_size - 1u);
    aligned_start = boot_initramfs_physical_start & ~(page_size - 1u);
    if ((uint64_t)boot_initramfs.archive_size > UINT64_MAX - offset)
        return -1;
    span = offset + (uint64_t)boot_initramfs.archive_size;
    if (span > UINT64_MAX - (page_size - 1u))
        return -1;
    rounded = (span + page_size - 1u) & ~(page_size - 1u);
    if (rounded == 0u || rounded > PROS_INITRAMFS_VA_SIZE)
        return -1;
    pages = rounded / page_size;

    while (mapped < pages) {
        uint64_t virtual_address =
            PROS_INITRAMFS_VA_BASE + mapped * page_size;
        uint64_t physical_address = aligned_start + mapped * page_size;
        if (paging_translate(virtual_address) != 0u ||
            paging_map_page(virtual_address, physical_address,
                            PROSENJIT_PAGE_NX) != 0) {
            while (mapped != 0u) {
                --mapped;
                paging_unmap_page(PROS_INITRAMFS_VA_BASE +
                                  mapped * page_size);
            }
            return -1;
        }
        ++mapped;
    }

    /* Reserved boot-module pages are exposed read-only, never to the PMM. */
    boot_initramfs.archive =
        (const uint8_t *)(uintptr_t)(PROS_INITRAMFS_VA_BASE + offset);
    return 0;
}

static void serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    serial_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4) serial_putc(hex[(value >> shift) & 0xFu]);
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
extern void isr33(void);
extern void enter_user_mode(uint64_t entry, uint64_t stack_top, uint64_t initial_handle);
extern void cpu_load_tss(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern void thread_start_trampoline(void);
extern void user_test_entry(void);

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
    idt_set_gate(33, isr33, 0);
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

void user_mode_test_complete(void) {
    /*
     * Reaching this completion syscall means every CPL3 assertion returned
     * successfully. When GRUB supplied the validated initramfs, the user
     * test also completed FILE_OPEN, FILE_READ, byte comparison and CLOSE.
     */
    if (boot_initramfs.magic == PROS_INITRAMFS_MAGIC)
        serial_write("ProsenjitOS: CPL3 FILE_OPEN/FILE_READ/HANDLE_CLOSE test passed\n");
    if (!scheduler_ipc_wake_return_thread ||
        thread_current() != scheduler_ipc_wake_return_thread ||
        thread_state(scheduler_ipc_wake_return_thread) != PROS_THREAD_RUNNING ||
        !__atomic_load_n(&scheduler_worker_rsp0_verified, __ATOMIC_ACQUIRE) ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)scheduler_ipc_wake_return_thread->kernel_stack_base +
            scheduler_ipc_wake_return_thread->kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR CPL3 return TSS RSP0 did not follow interrupt scheduler switch\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: TSS RSP0 follows live CPL3 interrupt scheduler switches passed\n");
    serial_write("ProsenjitOS: CPL3 blocked IPC receive/wakeup/IRETQ test passed\n");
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
    uint8_t native_storage_boot =
        (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC ||
         boot_magic == PROSENJIT_BOOT_V1_MAGIC) ? 1u : 0u;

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
    struct pros_boot_v1_view acpi_boot_view;
    uint64_t acpi_rsdp_phys = 0u;
    uint32_t acpi_rsdp_size = 0u;
    uint8_t acpi_boot_view_valid = 0u;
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
                 0, 0u, physical_limit, &boot_v1_view);
        }
        if (grub_adapter_rc != 0) {
            serial_write("ProsenjitOS: ERROR GRUB Multiboot2 to Boot Protocol v1 translation rc=");
            serial_hex64((uint64_t)(int64_t)grub_adapter_rc);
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
        /*
         * The native BIOS handoff is at 0x6000. paging_init() intentionally
         * removes low identity mappings, so post-paging firmware discovery
         * must not retain pointers into that borrowed handoff allocation.
         */
        acpi_rsdp_phys = boot_v1_view.header->acpi_rsdp_phys;
        acpi_rsdp_size = boot_v1_view.header->acpi_rsdp_size;
        if (acpi_snapshot_boot_view(&boot_v1_view, &acpi_boot_view) == 0)
            acpi_boot_view_valid = 1u;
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
            boot_initramfs_physical_start = initramfs_module->start;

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
    if (timer_init(100) != 0) {
        serial_write("ProsenjitOS: ERROR PIT timer initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: PIT timer initialized at 100 Hz\n");
    if (pros_input_selftest() != PROS_INPUT_OK) {
        serial_write("ProsenjitOS: ERROR native input queue/decoder self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    pros_input_init();
    {
        int keyboard_rc = pros_ps2_keyboard_init();
        ps2_keyboard_available = (uint8_t)(keyboard_rc == PROS_INPUT_OK);
        if (keyboard_rc == PROS_INPUT_OK) {
            serial_write("ProsenjitOS: PS/2 keyboard input IRQ1 online\n");
        } else {
            serial_write("ProsenjitOS: PS/2 keyboard unavailable rc=");
            serial_hex64((uint64_t)(int64_t)keyboard_rc);
            serial_write("\n");
        }
    }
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
    if (map_boot_initramfs_readonly() != 0) {
        serial_write("ProsenjitOS: ERROR reserved GRUB initramfs read-only mapping failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (boot_initramfs.magic == PROS_INITRAMFS_MAGIC)
        serial_write("ProsenjitOS: GRUB initramfs reserved pages mapped read-only\n");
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

    /*
     * ACPI firmware addresses are never dereferenced directly. The discovery
     * layer proves each complete range reserved, maps it read-only/NX, copies
     * parser input, and releases each mapping before the next table.
     */
    if (boot_magic == PROSENJIT_BOOT_V1_MAGIC &&
        acpi_boot_view_valid && acpi_rsdp_phys != 0u &&
        acpi_rsdp_size != 0u) {
        const struct pros_acpi_physical_ops acpi_ops = {
            &acpi_boot_view,
            acpi_boot_range_reserved,
            acpi_boot_map_readonly,
            acpi_boot_unmap_readonly
        };
        struct pros_acpi_discovery acpi_info;
        int acpi_rc = pros_acpi_discover(
            acpi_rsdp_phys, acpi_rsdp_size, &acpi_ops, &acpi_info);
        if (acpi_rc == PROS_ACPI_DISCOVERY_OK) {
            serial_write("ProsenjitOS: ACPI root validated; format = ");
            serial_write(acpi_info.is_xsdt ? "XSDT" : "RSDT");
            serial_write("; entries = ");
            serial_hex64(acpi_info.root_entry_count);
            serial_write("\n");
            if (acpi_info.has_madt) {
                uint8_t max_entries[PROS_ACPI_MAX_IOAPICS] = {0u};
                uint8_t ioapic_metadata_valid =
                    (uint8_t)(acpi_info.madt.ioapic_count != 0u);
                const struct pros_acpi_ioapic_mmio_ops ioapic_ops = {
                    &acpi_boot_view,
                    acpi_boot_range_reserved,
                    acpi_ioapic_map_uncached,
                    acpi_ioapic_unmap_uncached,
                    acpi_ioapic_read_register,
                    acpi_ioapic_write_register,
                    acpi_ioapic_lock,
                    acpi_ioapic_unlock
                };

                serial_write("ProsenjitOS: ACPI MADT parsed; LAPIC = ");
                serial_hex64(acpi_info.madt.local_apic_address);
                serial_write("; CPUs = ");
                serial_hex64(acpi_info.madt.processor_count);
                serial_write("; IOAPICs = ");
                serial_hex64(acpi_info.madt.ioapic_count);
                serial_write("\n");

                /* Read-only xAPIC inspection is permitted only when CPUID
                 * advertises APIC and firmware already enabled xAPIC mode. */
                {
                    uint32_t cpuid_eax = 1u;
                    uint32_t cpuid_ebx;
                    uint32_t cpuid_ecx = 0u;
                    uint32_t cpuid_edx;
                    __asm__ volatile ("cpuid"
                        : "+a"(cpuid_eax), "=b"(cpuid_ebx),
                          "+c"(cpuid_ecx), "=d"(cpuid_edx));
                    (void)cpuid_eax;
                    (void)cpuid_ebx;
                    (void)cpuid_ecx;
                    if ((cpuid_edx & (1u << 9)) != 0u) {
                        uint32_t apic_base_lo;
                        uint32_t apic_base_hi;
                        uint64_t apic_base_msr;
                        __asm__ volatile ("rdmsr"
                            : "=a"(apic_base_lo), "=d"(apic_base_hi)
                            : "c"(0x1Bu));
                        apic_base_msr = ((uint64_t)apic_base_hi << 32) |
                                        apic_base_lo;
                        if ((apic_base_msr & (1ULL << 11)) != 0u &&
                            (apic_base_msr & (1ULL << 10)) == 0u &&
                            (apic_base_msr & 0x0000000FFFFFF000ULL) ==
                                acpi_info.madt.local_apic_address) {
                            struct pros_acpi_lapic_metadata lapic;
                            int lapic_rc = pros_acpi_lapic_read_metadata(
                                acpi_info.madt.local_apic_address,
                                &ioapic_ops, &lapic);
                            if (lapic_rc == PROS_ACPI_LAPIC_OK) {
                                serial_write("ProsenjitOS: xAPIC read-only metadata; ID = ");
                                serial_hex64(lapic.apic_id);
                                serial_write("; version = ");
                                serial_hex64(lapic.version);
                                serial_write("; max LVT = ");
                                serial_hex64(lapic.max_lvt);
                                serial_write("\n");
                            } else {
                                serial_write("ProsenjitOS: xAPIC metadata read rejected; rc = ");
                                serial_hex64((uint64_t)(int64_t)lapic_rc);
                                serial_write("\n");
                            }
                        } else {
                            serial_write("ProsenjitOS: xAPIC metadata skipped; firmware APIC mode/base not eligible\n");
                        }
                    } else {
                        serial_write("ProsenjitOS: CPU does not advertise local APIC; metadata skipped\n");
                    }
                }

                for (uint32_t i = 0u; i < acpi_info.madt.ioapic_count; ++i) {
                    uint32_t version = 0u;
                    int ioapic_rc = pros_acpi_ioapic_read_version(
                        &acpi_info.madt.ioapics[i], &ioapic_ops, &version);
                    if (ioapic_rc != PROS_ACPI_IOAPIC_OK) {
                        ioapic_metadata_valid = 0u;
                        serial_write("ProsenjitOS: IOAPIC MMIO version read rejected; rc = ");
                        serial_hex64((uint64_t)(int64_t)ioapic_rc);
                        serial_write("\n");
                        break;
                    }
                    ioapic_rc = pros_acpi_ioapic_decode_version(
                        version, &max_entries[i]);
                    if (ioapic_rc != PROS_ACPI_IOAPIC_OK) {
                        ioapic_metadata_valid = 0u;
                        serial_write("ProsenjitOS: IOAPIC version reserved bits rejected; rc = ");
                        serial_hex64((uint64_t)(int64_t)ioapic_rc);
                        serial_write("\n");
                        break;
                    }
                }

                if (ioapic_metadata_valid && acpi_info.madt.ioapic_count != 0u) {
                    for (uint32_t i = 0u; i < acpi_info.madt.override_count; ++i) {
                        struct pros_acpi_isa_irq_route isa_route;
                        struct pros_acpi_gsi_route gsi_route;
                        if (pros_acpi_resolve_isa_irq(
                                &acpi_info.madt,
                                acpi_info.madt.overrides[i].source,
                                &isa_route) != PROS_ACPI_IRQ_OK ||
                            pros_acpi_resolve_gsi(
                                &acpi_info.madt, max_entries,
                                acpi_info.madt.ioapic_count, isa_route.gsi,
                                &gsi_route) != PROS_ACPI_IRQ_OK) {
                            ioapic_metadata_valid = 0u;
                            serial_write("ProsenjitOS: ACPI IRQ override outside validated IOAPIC ranges; APIC remains disabled\n");
                            break;
                        }
                    }
                }
                serial_write(ioapic_metadata_valid
                    ? "ProsenjitOS: IOAPIC MMIO metadata validated; interrupt routing remains disabled\n"
                    : "ProsenjitOS: IOAPIC metadata unavailable; APIC remains disabled\n");
            } else {
                serial_write("ProsenjitOS: ACPI MADT not present; APIC remains disabled\n");
            }
        } else {
            serial_write("ProsenjitOS: ACPI discovery safely skipped; rc = ");
            serial_hex64((uint64_t)(int64_t)acpi_rc);
            serial_write("\n");
        }
    } else {
        serial_write("ProsenjitOS: ACPI RSDP unavailable in this boot handoff; skipped\n");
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
        __atomic_load_n(&lifecycle_object.refcount, __ATOMIC_ACQUIRE) != 2u ||
        process_exit(&lifecycle_parent, 13) != 0 ||
        process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != 0 ||
        waited_exit != 13 ||
        __atomic_load_n(&lifecycle_object.refcount, __ATOMIC_ACQUIRE) != 1u ||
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

    struct pros_thread init_thread;
    struct pros_thread worker_thread;
    if (thread_manager_init() != 0 ||
        thread_kernel_selftest() != 0 ||
        thread_init(&init_thread, &init_process, 1,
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
            thread_set_state(&ipc_exit_thread, PROS_THREAD_BLOCKED) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter process-exit setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (object_retain(&ipc_exit_channel.object) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter channel pin setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.blocked_object = &ipc_exit_channel.object;
        ipc_exit_thread.wait_channel = &ipc_exit_channel;
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;

        /* Missing channel registration must reject exit before any mutation. */
        uint32_t ipc_exit_original_state = ipc_exit_process.state;
        if (process_exit(&ipc_exit_process, 21) == 0 ||
            ipc_exit_process.state != ipc_exit_original_state ||
            ipc_exit_thread.state != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.wait_channel != &ipc_exit_channel ||
            ipc_exit_thread.blocked_object != &ipc_exit_channel.object ||
            __atomic_load_n(&ipc_exit_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u ||
            ipc_exit_channel.waiter_count != 0u) {
            serial_write("ProsenjitOS: ERROR IPC waiter preflight was destructive\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        /*
         * Model the valid channel registration, then corrupt only the thread's
         * back-pointer. Teardown must reject without dropping the pin or
         * leaving the channel's waiter entry behind.
         */
        ipc_exit_channel.waiters[0] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 1u;
        ipc_exit_thread.wait_channel = 0;
        if (process_exit(&ipc_exit_process, 20) == 0 ||
            ipc_exit_thread.state != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.blocked_object != &ipc_exit_channel.object ||
            ipc_exit_channel.waiter_count != 1u ||
            ipc_exit_channel.waiters[0] != &ipc_exit_thread ||
            __atomic_load_n(&ipc_exit_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
            serial_write("ProsenjitOS: ERROR IPC orphan waiter metadata preflight was destructive\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.wait_channel = &ipc_exit_channel;

        /* A retained IPC pin must also identify the blocked receive syscall. */
        ipc_exit_thread.blocked_syscall = 0u;
        if (process_exit(&ipc_exit_process, 19) == 0 ||
            ipc_exit_thread.state != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.wait_channel != &ipc_exit_channel ||
            ipc_exit_thread.blocked_object != &ipc_exit_channel.object ||
            ipc_exit_channel.waiter_count != 1u ||
            ipc_exit_channel.waiters[0] != &ipc_exit_thread ||
            __atomic_load_n(&ipc_exit_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u) {
            serial_write("ProsenjitOS: ERROR IPC blocked-syscall ownership preflight failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;

        /* Restore an empty queue before the duplicate-registration regression. */
        ipc_exit_channel.waiters[0] = 0;
        ipc_exit_channel.waiter_count = 0u;
        serial_write("ProsenjitOS: IPC orphan waiter metadata preflight regression passed\n");

        /* Duplicate waiter entries must also reject exit without mutation. */
        ipc_exit_channel.waiters[0] = &ipc_exit_thread;
        ipc_exit_channel.waiters[1] = &ipc_exit_thread;
        ipc_exit_channel.waiter_count = 2u;
        if (process_exit(&ipc_exit_process, 23) == 0 ||
            ipc_exit_process.state != ipc_exit_original_state ||
            ipc_exit_thread.state != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.wait_channel != &ipc_exit_channel ||
            ipc_exit_thread.blocked_object != &ipc_exit_channel.object ||
            __atomic_load_n(&ipc_exit_channel.object.refcount, __ATOMIC_ACQUIRE) != 2u ||
            ipc_exit_channel.waiter_count != 2u ||
            ipc_exit_channel.waiters[0] != &ipc_exit_thread ||
            ipc_exit_channel.waiters[1] != &ipc_exit_thread) {
            serial_write("ProsenjitOS: ERROR duplicate IPC waiter preflight was destructive\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        /* Restore the single valid registration for the successful exit path. */
        ipc_exit_channel.waiters[1] = 0;
        ipc_exit_channel.waiter_count = 1u;
        if (process_exit(&ipc_exit_process, 22) != 0 ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_DEAD ||
            ipc_exit_channel.waiter_count != 0u ||
            ipc_exit_channel.waiters[0] != 0 ||
            ipc_exit_thread.wait_channel != 0 ||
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
    serial_write("ProsenjitOS: IPC wait-queue regression stage 1 begin\n");
    struct pros_ipc_channel ipc_wait_test;
    init_thread.user_interrupt_frame_storage.rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    init_thread.user_interrupt_frame_storage.rip = 0x1002;
    init_thread.user_interrupt_frame_storage.cs = 0x1B;
    init_thread.user_interrupt_frame_storage.rflags = 0x202;
    init_thread.user_interrupt_frame_storage.user_rsp = PROSENJIT_USER_STACK_TOP;
    init_thread.user_interrupt_frame_storage.user_ss = 0x23;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    serial_write("ProsenjitOS: IPC wait-queue regression stage 2 before channel init\n");
    if (ipc_channel_init(&ipc_wait_test) != PROSENJIT_IPC_OK ||
        object_retain(&ipc_wait_test.object) != 0) {
        serial_write("ProsenjitOS: ERROR IPC wait-block ownership setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC wait-queue regression stage 3 channel initialized\n");
    /*
     * Match syscall_dispatch(): an IPC receiver pins its channel before
     * registering the waiter, so thread_block() can validate the complete
     * continuation ownership edge rather than accepting a bare syscall tag.
     */
    init_thread.blocked_object = &ipc_wait_test.object;
    uint64_t ipc_wait_flags_before = 0u, ipc_wait_flags_after = 0u;
    if (thread_current() != &init_thread) {
        serial_write("ProsenjitOS: ERROR IPC wait-block current-thread setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    __asm__ volatile ("pushfq; popq %0" : "=r"(ipc_wait_flags_before) :: "memory");
    serial_write("ProsenjitOS: IPC wait-queue regression stage 4 before ipc_channel_wait\n");
    int ipc_wait_rc = ipc_channel_wait(&ipc_wait_test, &init_thread);
    serial_write("ProsenjitOS: IPC wait-queue regression stage 5 after ipc_channel_wait\n");
    __asm__ volatile ("pushfq; popq %0" : "=r"(ipc_wait_flags_after) :: "memory");
    serial_write("ProsenjitOS: IPC wait result rc="); serial_hex64((uint64_t)(int64_t)ipc_wait_rc);
    serial_write(" flags-before="); serial_hex64(ipc_wait_flags_before);
    serial_write(" flags-after="); serial_hex64(ipc_wait_flags_after);
    serial_write(" thread-state="); serial_hex64(thread_state(&init_thread));
    serial_write(" wait-channel="); serial_hex64((uint64_t)(uintptr_t)init_thread.wait_channel);
    serial_write(" expected-channel="); serial_hex64((uint64_t)(uintptr_t)&ipc_wait_test);
    serial_write(" blocked-object="); serial_hex64((uint64_t)(uintptr_t)init_thread.blocked_object);
    serial_write(" expected-object="); serial_hex64((uint64_t)(uintptr_t)&ipc_wait_test.object);
    serial_write(" object-refcount="); serial_hex64(__atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE));
    serial_write("\n");
    if (ipc_wait_rc != PROSENJIT_IPC_OK ||
        ((ipc_wait_flags_before ^ ipc_wait_flags_after) & (1ull << 9)) != 0u ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        init_thread.blocked_object != &ipc_wait_test.object ||
        __atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) < 2u) {
        serial_write("ProsenjitOS: ERROR IPC wait-block/IF-preservation regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* Neither a KERNEL tag nor a malformed USER tail may resume IPC. */
    init_thread.interrupt_frame = &init_thread.user_interrupt_frame_storage;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    serial_write("ProsenjitOS: IPC invalid-kernel-frame wake begin\n");
    int ipc_invalid_kernel_wake_rc = thread_wake(&init_thread);
    serial_write("ProsenjitOS: IPC invalid-kernel-frame wake returned rc=");
    serial_hex64((uint64_t)(int64_t)ipc_invalid_kernel_wake_rc);
    serial_write("\n");
    if (ipc_invalid_kernel_wake_rc == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR kernel-frame IPC wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    init_thread.user_interrupt_frame_storage.user_ss = 0x08;
    serial_write("ProsenjitOS: IPC malformed-user-frame wake begin\\n");
    int ipc_malformed_user_wake_rc = thread_wake(&init_thread);
    serial_write("ProsenjitOS: IPC malformed-user-frame wake returned rc=");
    serial_hex64((uint64_t)(int64_t)ipc_malformed_user_wake_rc);
    serial_write("\\n");
    if (ipc_malformed_user_wake_rc == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR malformed user-frame wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.user_interrupt_frame_storage.user_ss = 0x23;
    init_thread.user_interrupt_frame_storage.rflags = 0x3202;
    serial_write("ProsenjitOS: IPC privileged-RFLAGS wake begin\\n");
    int ipc_privileged_rflags_wake_rc = thread_wake(&init_thread);
    serial_write("ProsenjitOS: IPC privileged-RFLAGS wake returned rc=");
    serial_hex64((uint64_t)(int64_t)ipc_privileged_rflags_wake_rc);
    serial_write("\\n");
    if (ipc_privileged_rflags_wake_rc == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR privileged user RFLAGS wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.user_interrupt_frame_storage.rflags = 0x202;

    /*
     * Model a sender winning after waiter registration but before the
     * scheduler has saved this syscall's frame. The stale frame is invalidated,
     * so the first wake must leave the waiter queued for the scheduler retry.
     */
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    const uint8_t wait_message[] = { 'W', 'A', 'K', 'E' };
    serial_write("ProsenjitOS: IPC early-send begin\\n");
    int ipc_early_send_rc = ipc_channel_send(&ipc_wait_test, wait_message,
                                             sizeof(wait_message));
    serial_write("ProsenjitOS: IPC early-send returned rc=");
    serial_hex64((uint64_t)(int64_t)ipc_early_send_rc);
    serial_write("\\n");
    if (ipc_early_send_rc != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        init_thread.blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE ||
        ipc_wait_test.waiter_count != 1 ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR early IPC wake was not deferred safely\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * Publish a valid per-thread USER continuation after the early send.
     * This unit test exercises deferred wake without fabricating an active
     * interrupt-entry frame on a global/static address. The real CPL3 syscall
     * -> interrupt scheduler -> worker send -> IRETQ path is tested below.
     */
    init_thread.user_interrupt_frame_storage.rax =
        PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    init_thread.user_interrupt_frame_storage.rip = 0x1002;
    init_thread.user_interrupt_frame_storage.cs = 0x1B;
    init_thread.user_interrupt_frame_storage.rflags = 0x202;
    init_thread.user_interrupt_frame_storage.user_rsp =
        PROSENJIT_USER_STACK_TOP;
    init_thread.user_interrupt_frame_storage.user_ss = 0x23;
    init_thread.interrupt_frame =
        &init_thread.user_interrupt_frame_storage;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (ipc_channel_wake_one(&ipc_wait_test) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.interrupt_frame !=
            &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.user_interrupt_frame_storage.rax !=
            PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.user_interrupt_frame_storage.rip != 0x1000 ||
        init_thread.user_interrupt_frame_storage.user_rsp !=
            PROSENJIT_USER_STACK_TOP ||
        init_thread.user_interrupt_frame_storage.user_ss != 0x23 ||
        ipc_wait_test.waiter_count != 0 ||
        ipc_channel_count(&ipc_wait_test) != 1 ||
        init_thread.blocked_object != &ipc_wait_test.object ||
        thread_remove_queued(&init_thread) != 0) {
        serial_write("ProsenjitOS: ERROR IPC deferred wake after USER-frame publication failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * This self-test is still executing on init_thread's bootstrap C stack;
     * restore its scheduler state after removing the test-only READY entry.
     * A USER frame must not be selected by the cooperative scheduler.
     */
    init_thread.state = PROS_THREAD_RUNNING;
    if (thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC deferred-wake test cleanup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC wait-queue block/deferred-wakeup unit test passed\n");
    serial_write("ProsenjitOS: IPC stale-frame wake deferred until USER-frame publication passed\\n");

    /*
     * Regression: if a message is already queued when a receiver tries to
     * register as a waiter, the wait operation must report EALREADY without
     * blocking the thread or adding a stale waiter. syscall_dispatch() must
     * retry receive for this result rather than return a spurious error.
     */
    uint64_t ipc_already_flags_before = 0u, ipc_already_flags_after = 0u;
    if (thread_current() != &init_thread) {
        serial_write("ProsenjitOS: ERROR IPC EALREADY current-thread setup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    __asm__ volatile ("pushfq; popq %0" : "=r"(ipc_already_flags_before) :: "memory");
    int ipc_already_rc = ipc_channel_wait(&ipc_wait_test, &init_thread);
    __asm__ volatile ("pushfq; popq %0" : "=r"(ipc_already_flags_after) :: "memory");
    if (ipc_already_rc != PROSENJIT_IPC_EALREADY ||
        ((ipc_already_flags_before ^ ipc_already_flags_after) & (1ull << 9)) != 0u ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        ipc_wait_test.waiter_count != 0 ||
        ipc_channel_count(&ipc_wait_test) != 1) {
        serial_write("ProsenjitOS: ERROR IPC queued-message waiter/IF regression failed\\n");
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
        ipc_channel_has_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK) {
        serial_write("ProsenjitOS: ERROR IPC waiter ownership setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Corrupt the waiter queue with a duplicate: mutating APIs must fail closed. */
    ipc_wait_test.waiters[1] = &init_thread;
    ipc_wait_test.waiter_count = 2u;
    if (ipc_channel_has_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_count(&ipc_wait_test) != 0u ||
        ipc_wait_test.waiter_count != 2u ||
        ipc_wait_test.waiters[0] != &init_thread ||
        ipc_wait_test.waiters[1] != &init_thread) {
        serial_write("ProsenjitOS: ERROR duplicate IPC waiter queue was mutated\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* A null hole inside waiter_count must not be mistaken for a valid queue. */
    ipc_wait_test.waiters[1] = 0;
    ipc_wait_test.waiter_count = 2u;
    if (ipc_channel_has_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != 2u ||
        ipc_wait_test.waiters[0] != &init_thread ||
        ipc_wait_test.waiters[1] != 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR null IPC waiter slot was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* A count beyond capacity must be rejected before indexing the waiter array. */
    ipc_wait_test.waiter_count = PROSENJIT_IPC_CAPACITY + 1u;
    if (ipc_channel_has_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(&ipc_wait_test) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != PROSENJIT_IPC_CAPACITY + 1u ||
        ipc_wait_test.waiters[0] != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR oversized IPC waiter count was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiter_count = 1u;

    /* A stale nonzero tail slot is also corruption, not an extra waiter. */
    ipc_wait_test.waiters[PROSENJIT_IPC_CAPACITY - 1u] = &init_thread;
    if (ipc_channel_has_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(&ipc_wait_test) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.waiter_count != 1u ||
        ipc_wait_test.waiters[0] != &init_thread ||
        ipc_wait_test.waiters[PROSENJIT_IPC_CAPACITY - 1u] != &init_thread) {
        serial_write("ProsenjitOS: ERROR stale IPC waiter tail was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiters[PROSENJIT_IPC_CAPACITY - 1u] = 0;
    if (ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        ipc_wait_test.waiter_count != 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_channel != &ipc_wait_test ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_EEMPTY) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation registration regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * A corrupt waiter list must not allow receive() to consume a queued
     * message. The failed operation must preserve both message and outputs.
     */
    uint32_t corrupt_receive_length = 0xA5A5A5A5u;
    uint8_t corrupt_receive_buffer[sizeof(wait_message)];
    for (uint32_t i = 0; i < sizeof(corrupt_receive_buffer); ++i)
        corrupt_receive_buffer[i] = 0xCCu;
    if (ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) != PROSENJIT_IPC_OK ||
        ipc_channel_count(&ipc_wait_test) != 1u) {
        serial_write("ProsenjitOS: ERROR IPC receive-corruption setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiters[0] = &init_thread;
    ipc_wait_test.waiters[1] = &init_thread;
    ipc_wait_test.waiter_count = 2u;
    if (ipc_channel_receive(&ipc_wait_test, corrupt_receive_buffer,
                            sizeof(corrupt_receive_buffer),
                            &corrupt_receive_length) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_count(&ipc_wait_test) != 1u ||
        corrupt_receive_length != 0xA5A5A5A5u ||
        corrupt_receive_buffer[0] != 0xCCu) {
        serial_write("ProsenjitOS: ERROR IPC receive consumed data from corrupt waiter queue\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.waiters[0] = 0;
    ipc_wait_test.waiters[1] = 0;
    ipc_wait_test.waiter_count = 0u;
    uint32_t recovered_receive_length = 0u;
    if (ipc_channel_receive(&ipc_wait_test, corrupt_receive_buffer,
                            sizeof(corrupt_receive_buffer),
                            &recovered_receive_length) != PROSENJIT_IPC_OK ||
        recovered_receive_length != sizeof(wait_message) ||
        ipc_channel_count(&ipc_wait_test) != 0u ||
        corrupt_receive_buffer[0] != wait_message[0] ||
        corrupt_receive_buffer[sizeof(wait_message) - 1u] !=
            wait_message[sizeof(wait_message) - 1u]) {
        serial_write("ProsenjitOS: ERROR IPC receive recovery after queue repair failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * Corrupt ring metadata must fail closed before send, receive, waiter
     * mutation, or count reporting can observe or alter the queue.
     */
    uint32_t ring_saved_tail = ipc_wait_test.tail;
    ipc_wait_test.tail = (ring_saved_tail + 1u) % PROSENJIT_IPC_CAPACITY;
    corrupt_receive_length = 0x5A5A5A5Au;
    if (ipc_channel_count(&ipc_wait_test) != 0u ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(&ipc_wait_test, corrupt_receive_buffer,
                            sizeof(corrupt_receive_buffer),
                            &corrupt_receive_length) != PROSENJIT_IPC_EINVAL ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_has_waiter(&ipc_wait_test, &init_thread) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_wake_one(&ipc_wait_test) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.count != 0u ||
        corrupt_receive_length != 0x5A5A5A5Au) {
        serial_write("ProsenjitOS: ERROR IPC ring-index corruption was not rejected\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.tail = ring_saved_tail;

    /*
     * Empty slots must not retain message lengths. Reject stale slot metadata
     * without modifying it, then recover after the test repairs the slot.
     */
    uint32_t ring_slot = ipc_wait_test.head;
    ipc_wait_test.messages[ring_slot].length =
        PROSENJIT_IPC_MESSAGE_MAX + 1u;
    if (ipc_channel_count(&ipc_wait_test) != 0u ||
        ipc_channel_send(&ipc_wait_test, wait_message, sizeof(wait_message)) !=
            PROSENJIT_IPC_EINVAL ||
        ipc_channel_receive(&ipc_wait_test, corrupt_receive_buffer,
                            sizeof(corrupt_receive_buffer),
                            &corrupt_receive_length) != PROSENJIT_IPC_EINVAL ||
        ipc_wait_test.messages[ring_slot].length !=
            PROSENJIT_IPC_MESSAGE_MAX + 1u) {
        serial_write("ProsenjitOS: ERROR IPC stale message-slot metadata was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    ipc_wait_test.messages[ring_slot].length = 0u;

    /*
     * Exercise a complete ring traversal starting at the current non-zero
     * head/tail. This covers wraparound, full detection, FIFO order, and
     * exact empty-state restoration after draining.
     */
    uint8_t ring_payloads[PROSENJIT_IPC_CAPACITY];
    uint32_t ring_tail_before_full = ipc_wait_test.tail;
    for (uint32_t i = 0; i < PROSENJIT_IPC_CAPACITY; ++i) {
        ring_payloads[i] = (uint8_t)(0x30u + i);
        if (ipc_channel_send(&ipc_wait_test, &ring_payloads[i], 1u) !=
                PROSENJIT_IPC_OK) {
            serial_write("ProsenjitOS: ERROR IPC ring wraparound enqueue failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (ipc_channel_count(&ipc_wait_test) != PROSENJIT_IPC_CAPACITY ||
        ipc_wait_test.tail != ring_tail_before_full) {
        serial_write("ProsenjitOS: ERROR IPC full ring metadata mismatch\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    uint8_t overflow_payload = 0xEEu;
    if (ipc_channel_send(&ipc_wait_test, &overflow_payload, 1u) !=
            PROSENJIT_IPC_EFULL ||
        ipc_channel_count(&ipc_wait_test) != PROSENJIT_IPC_CAPACITY ||
        ipc_wait_test.tail != ring_tail_before_full) {
        serial_write("ProsenjitOS: ERROR IPC full ring accepted overflow\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    for (uint32_t i = 0; i < PROSENJIT_IPC_CAPACITY; ++i) {
        uint8_t received_payload = 0u;
        uint32_t received_size = 0u;
        if (ipc_channel_receive(&ipc_wait_test, &received_payload,
                                sizeof(received_payload), &received_size) !=
                PROSENJIT_IPC_OK ||
            received_size != 1u || received_payload != ring_payloads[i]) {
            serial_write("ProsenjitOS: ERROR IPC ring FIFO/wraparound mismatch\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    if (ipc_channel_count(&ipc_wait_test) != 0u ||
        ipc_wait_test.head != ipc_wait_test.tail) {
        serial_write("ProsenjitOS: ERROR IPC ring did not return to empty state\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (thread_wake(&init_thread) != 0 ||
        thread_state(&init_thread) != PROS_THREAD_READY ||
        init_thread.wait_channel != 0 ||
        init_thread.blocked_syscall != 0 ||
        init_thread.user_interrupt_frame_storage.rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.user_interrupt_frame_storage.rip != 0x2000 ||
        init_thread.blocked_object != &ipc_wait_test.object ||
        thread_remove_queued(&init_thread) != 0 ||
        object_release(&ipc_wait_test.object) != 0) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation wake recovery regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.state = PROS_THREAD_RUNNING;
    if (thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC waiter wake test cleanup failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.blocked_object = 0;
    if (__atomic_load_n(&ipc_wait_test.object.refcount, __ATOMIC_ACQUIRE) != 1u) {
        serial_write("ProsenjitOS: ERROR IPC continuation pin release regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: IPC waiter cancellation and wake recovery regression passed\\n");

    /*
     * Active interrupt frames must come from the current thread's guarded
     * kernel stack. Do not feed global synthetic frames to the interrupt
     * scheduler; a separate CPL3 interrupt-entry fixture is required to cover capture and IRETQ.
     */
    if (init_thread.interrupt_frame !=
            &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        worker_thread.interrupt_frame != 0 ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR per-thread interrupt-frame ownership invariant failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    uint64_t worker_stack_begin =
        (uint64_t)(uintptr_t)worker_thread.kernel_stack_base;
    uint64_t worker_stack_end = worker_stack_begin + worker_thread.kernel_stack_size;
    if (worker_thread.interrupt_frame ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE ||
        worker_thread.context.rsp < worker_stack_begin ||
        worker_thread.context.rsp >= worker_stack_end ||
        worker_thread.context.rip != worker_thread.entry) {
        serial_write("ProsenjitOS: ERROR synthetic scheduler frame leaked into worker runtime\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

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

        /*
         * The only remaining queued thread is init's saved CPL3 frame.
         * Cooperative scheduling must refuse it; only the interrupt scheduler
         * may restore that frame with IRETQ. The running kernel worker and its
         * address-space/stack ownership must remain unchanged.
         */
        serial_write("ProsenjitOS: scheduler rollback diag 9 CPL3 cooperative-skip begin\n");
        stage_rc = thread_schedule();
        serial_write("ProsenjitOS: scheduler rollback diag 9 cooperative-skip rc=");
        serial_hex64((uint64_t)(int64_t)stage_rc);
        serial_write("\n");
        if (stage_rc == 0 || thread_current() != &worker_thread ||
            thread_state(&worker_thread) != PROS_THREAD_RUNNING ||
            thread_state(&init_thread) != PROS_THREAD_READY ||
            init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
            init_thread.interrupt_frame !=
                &init_thread.user_interrupt_frame_storage ||
            process_current() != &init_process ||
            cpu_get_kernel_stack() !=
                (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
                worker_thread.kernel_stack_size) {
            serial_write("ProsenjitOS: ERROR scheduler CPL3 cooperative-skip invariant failed\\n");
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
    if (boot_initramfs.magic == PROS_INITRAMFS_MAGIC) {
        int initramfs_vfs_rc =
            pros_initramfs_vfs_selftest(&boot_initramfs, &boot_root_mount);
        if (initramfs_vfs_rc != PROS_VFS_OK) {
            serial_write("ProsenjitOS: ERROR initramfs read-only VFS root self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)initramfs_vfs_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: initramfs read-only VFS root mount and file/directory I/O passed\n");
        serial_write("ProsenjitOS: initramfs /init negative admission fixture quarantined fail-closed\n");
    }

    /*
     * The initramfs VFS self-test above mounts and remounts boot_root_mount.
     * Only now may the bootstrap process acquire a reference to that root.
     */
    /*
     * Attach the validated read-only initramfs root to the bootstrap process.
     * This establishes real process-owned namespace/lifetime state, but does
     * not execute /init: executable trust admission remains fail-closed.
     */
    if (boot_initramfs.magic == PROS_INITRAMFS_MAGIC &&
        process_set_root(&init_process, &boot_root_mount) != 0) {
        serial_write("ProsenjitOS: ERROR bootstrap process root assignment failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (boot_initramfs.magic == PROS_INITRAMFS_MAGIC) {
        static const char expected_root_file[] =
            "ProsenjitOS GRUB initramfs module handoff test.\n";
        struct pros_vfs_file root_file = {0};
        char root_readback[sizeof(expected_root_file)];
        uint32_t root_bytes = 0u;
        int root_rc = process_root_mount(&init_process) == &boot_root_mount
            ? process_vfs_file_open(&init_process,
                "/etc/prosenjitos-boot-handoff.txt", PROS_VFS_O_READ,
                &root_file)
            : PROS_VFS_ESTALE;
        if (root_rc == PROS_VFS_OK)
            root_rc = vfs_file_read(&root_file, root_readback,
                                    sizeof(expected_root_file) - 1u,
                                    &root_bytes);
        if (root_rc != PROS_VFS_OK ||
            root_bytes != sizeof(expected_root_file) - 1u) {
            if (root_file.open) (void)vfs_file_close(&root_file);
            serial_write("ProsenjitOS: ERROR process-rooted initramfs read failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        for (uint32_t i = 0u; i < sizeof(expected_root_file) - 1u; ++i) {
            if (root_readback[i] != expected_root_file[i]) {
                (void)vfs_file_close(&root_file);
                serial_write("ProsenjitOS: ERROR process-rooted initramfs data mismatch\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        if (vfs_file_close(&root_file) != PROS_VFS_OK) {
            serial_write("ProsenjitOS: ERROR process-rooted initramfs close failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: bootstrap process root assignment and process-scoped read passed\n");
    }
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
    if (object_lifetime_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR capability object lifetime self-test failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: capability object destructor/refcount self-test passed\\n");
    if (process_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR process lifecycle self-test failed\n");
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
    if (native_storage_boot) {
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
    /*
     * The self-test owns and resets the singleton registry. Reinitialize it
     * before runtime so no test callbacks or stack-backed contexts survive
     * into the kernel service-manager lifetime.
     */
    if (service_manager_init() != PROS_SERVICE_OK) {
        serial_write("ProsenjitOS: ERROR runtime service manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: runtime kernel service registry initialized (empty; no userspace init implied)\n");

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

    /*
     * Register the logical native input stream independently of any one
     * hardware backend. PS/2 may be absent and USB HID can publish into the
     * same queue when its interrupt-IN path is brought online. No process
     * receives a grant here; trusted-service admission must grant READ later.
     */
    {
        uint32_t input_device_id = 0u;
        if (pros_input_register_device(&input_device_id) != PROS_INPUT_OK ||
            input_device_id == 0u) {
            serial_write("ProsenjitOS: ERROR native input stream registration failed\\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: native input event stream registered; device id = ");
        serial_hex64(input_device_id);
        serial_write("\n");
    }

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
    if (pros_usb_hid_selftest() != PROS_USB_HID_OK) {
        serial_write("ProsenjitOS: ERROR USB HID boot-keyboard descriptor self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: USB HID boot-keyboard descriptor self-test passed\n");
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
                                        if (msc_config_rc == PROS_USB_XHCI_EUNSUPPORTED) {
                                            int hid_config_rc =
                                                pros_xhci_configure_hid_keyboard_interface(
                                                    &controller, resources, 0u, 1000000u);
                                            if (hid_config_rc == PROS_USB_XHCI_OK) {
                                                int hid_endpoint_rc =
                                                    pros_xhci_configure_hid_interrupt_endpoint(
                                                        &controller, resources, 0u, 1000000u);
                                                serial_write("ProsenjitOS: xHCI HID boot-keyboard interface configured; interface = ");
                                                serial_hex64(resources->device_slot.hid_interface_number);
                                                serial_write("; Interrupt-IN = ");
                                                serial_hex64(resources->device_slot.hid_endpoint_in);
                                                serial_write("; report descriptor bytes = ");
                                                serial_hex64(resources->device_slot.hid_report_descriptor_length);
                                                serial_write("; SET_PROTOCOL, SET_IDLE and Report Descriptor fetch passed\n");
                                                if (hid_endpoint_rc == PROS_USB_XHCI_OK) {
                                                    serial_write("ProsenjitOS: xHCI HID Interrupt-IN endpoint context configured; DCI = ");
                                                    serial_hex64(resources->device_slot.hid_dci);
                                                    serial_write("; report transfer not yet started\n");
                                                } else {
                                                    serial_write("ProsenjitOS: xHCI HID Interrupt-IN endpoint configuration failed; rc = ");
                                                    serial_hex64((uint64_t)(int64_t)hid_endpoint_rc);
                                                    serial_write("\n");
                                                }
                                            } else {
                                                serial_write("ProsenjitOS: xHCI HID boot-keyboard configuration unavailable; rc = ");
                                                serial_hex64((uint64_t)(int64_t)hid_config_rc);
                                                serial_write("\n");
                                            }
                                        }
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

    /*
     * The CPL3 test exercises real file syscalls only when this process owns
     * the validated GRUB initramfs root. Native BIOS boot currently has no
     * initramfs module handoff, so its unrelated IPC/syscall test must remain
     * runnable without pretending a filesystem root exists.
     */
    uint8_t *user_test_data = (uint8_t *)(uintptr_t)user_data_page;
    user_test_data[64] =
        (boot_initramfs.magic == PROS_INITRAMFS_MAGIC &&
         process_root_mount(&init_process) == &boot_root_mount) ? 1u : 0u;
    serial_write(user_test_data[64]
        ? "ProsenjitOS: CPL3 initramfs file syscall test enabled\n"
        : "ProsenjitOS: CPL3 initramfs file syscall test skipped (no validated root)\n");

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
     * The scheduler rollback regression intentionally leaves worker_thread
     * RUNNING while init_thread's saved CPL3 frame remains queued. Perform a
     * one-way boot handoff: queue the outgoing worker, publish init_thread as
     * current, and install its owned stack as TSS.RSP0 before user entry.
     * Interrupts remain disabled until the first CPL3 IRETQ.
     */
    if (thread_prepare_user_handoff(&init_thread) != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING ||
        thread_state(&worker_thread) != PROS_THREAD_READY ||
        !thread_has_runnable() ||
        process_current() != &init_process) {
        serial_write("ProsenjitOS: ERROR CPL3 initial scheduler handoff failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: CPL3 initial thread/TSS handoff passed\n");
    scheduler_ipc_wake_channel = &user_test_channel;
    scheduler_ipc_wake_receiver = &init_thread;
    scheduler_ipc_wake_sender = &worker_thread;
    scheduler_ipc_wake_return_thread = &init_thread;
    __atomic_store_n(&scheduler_worker_rsp0_verified, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&scheduler_ipc_wake_enabled, 1u, __ATOMIC_RELEASE);
    /*
     * Capture the exact privilege-entry stack selected for the first CPL3
     * transition. The QEMU fault showed IRETQ reading beyond the mapped stack;
     * this makes the TSS value and owned mapping boundary explicit in serial
     * output before user execution begins.
     */
    uint64_t expected_rsp0 =
        (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
        init_thread.kernel_stack_size;
    uint64_t active_rsp0 = cpu_get_kernel_stack();
    serial_write("ProsenjitOS: CPL3 RSP0 expected=");
    serial_hex64(expected_rsp0);
    serial_write(" active=");
    serial_hex64(active_rsp0);
    serial_write(" stack_base=");
    serial_hex64((uint64_t)(uintptr_t)init_thread.kernel_stack_base);
    serial_write(" size=");
    serial_hex64(init_thread.kernel_stack_size);
    serial_write("\\n");
    if (active_rsp0 != expected_rsp0 ||
        (expected_rsp0 & 0xFULL) != 0u) {
        serial_write("ProsenjitOS: ERROR CPL3 RSP0 does not match owned stack top\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: entering CPL3 blocked IPC receive/wakeup test\n");
    enter_user_mode(elf_result.entry, elf_result.stack_top, user_test_handle);
}
