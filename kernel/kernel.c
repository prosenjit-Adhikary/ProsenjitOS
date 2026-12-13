#include "prosenjit.h"
#include "cpu_features.h"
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
#include "acpi.h"
#include "thread.h"
#include "wait_worker.h"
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
#include "linux_vfs_fd.h"
#include "prosenjitfs.h"
#include "vfs_provider.h"
#include "syscall.h"
#include "security_hardening.h"
#include "security_admission.h"
#include "../include/abi/syscall.h"
#include "../include/abi/boot.h"

#define MULTIBOOT2_BOOT_MAGIC 0x36D76289u
#define PROSENJIT_NATIVE_BOOT_MAGIC 0x534F5250u
#define VGA_ADDRESS 0xB8000u
#define VGA_COLUMNS 80u
#define VGA_ROWS 25u
#define IDT_ENTRIES 256u
#define USER_DATA_VA PROSENJIT_USER_TEST_VA

extern char stack_bottom[];
extern char stack_top[];

static volatile uint16_t *const VGA = (uint16_t *)VGA_ADDRESS;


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



#define BOOT_ACPI_RSDP_COPY_CAP 4096u
static uint8_t boot_acpi_rsdp_copy[BOOT_ACPI_RSDP_COPY_CAP] __attribute__((aligned(8)));
static size_t boot_acpi_rsdp_copy_size;
static int boot_acpi_rsdp_copy_status = -5;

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

static uint8_t cpl3_spawn_elf[BOOT_ELF_IMAGE_CAP] __attribute__((aligned(16)));
static uint64_t cpl3_spawn_elf_size;
static struct pros_process *cpl3_spawn_parent;
static struct pros_process *cpl3_spawn_child;
static struct pros_thread *cpl3_spawn_child_thread;
static struct pros_thread cpl3_spawn_reap_worker;
static volatile uint32_t cpl3_spawn_timer_preemption_armed;
static volatile uint32_t cpl3_spawn_timer_preemption_observed;
static volatile uint32_t cpl3_spawn_timer_preemption_stack_error;
static uint64_t cpl3_spawn_timer_preemption_last_tick;
static uint64_t cpl3_spawn_timer_spin_begin_va;
static uint64_t cpl3_spawn_timer_spin_end_va;

/*
 * The only direct local-trust admission source in this file is a kernel-
 * embedded ELF regression fixture. Production spawn callers must obtain
 * admission from the VFS/security provider path and pass its bound record.
 */
static int kernel_test_admit_image_with_metadata(
    const uint8_t *image, uint64_t image_size,
    const struct pros_file_security_metadata *metadata,
    struct pros_file_admission_record *record) {
    struct pros_file_admission_input input = {0};
    if (!image || image_size == 0u || !metadata || !record)
        return -1;
    input.data = image;
    input.length = image_size;
    input.metadata = *metadata;
    return pros_file_admission_evaluate(&input, record);
}

static int kernel_test_admit_embedded_image(
    const uint8_t *image, uint64_t image_size,
    struct pros_file_admission_record *record) {
    const struct pros_file_security_metadata metadata = {
        .format_valid = 1u,
        .local_trusted = 0u,
        .reputation = PROS_FILE_REPUTATION_CLEAN,
        .provenance_known = 1u
    };
    struct pros_file_admission_input input = {0};
    uint8_t digest[PROS_FILE_SHA256_BYTES];
    int rc;

    if (!image || image_size == 0u || !record)
        return -1;

    /*
     * This helper is only for immutable kernel-embedded boot fixtures.
     * Derive the identity from the actual bytes, grant that exact digest
     * through the kernel trust authority, evaluate, then revoke the
     * temporary grant. Production executable admission must use an
     * authenticated installer/manifest source, not this test helper.
     */
    pros_sha256(image, image_size, digest);
    if (pros_executable_trust_grant_digest(digest) != 0)
        return -2;

    input.data = image;
    input.length = image_size;
    input.metadata = metadata;
    rc = pros_file_admission_evaluate(&input, record);

    if (pros_executable_trust_revoke_digest(digest) != 0)
        return -3;
    return rc;
}
static struct pros_thread cpl3_bootstrap_thread;
static uint64_t cpl3_bootstrap_user_entry;
static uint64_t cpl3_bootstrap_user_stack_top;
static uint64_t cpl3_bootstrap_user_handle;
static uint64_t cpl3_spawn_child_pid;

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
extern void enter_user_mode(uint64_t entry, uint64_t stack_top, uint64_t initial_handle);
extern void cpu_load_tss(void);
extern int cpu_set_kernel_stack(uint64_t stack_top);
extern uint64_t cpu_get_kernel_stack(void);
extern char stack_top[];
extern void thread_start_trampoline(void);
extern void user_test_entry(void);
extern void user_spawn_lifecycle_test_entry(void);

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
extern char user_spawn_timer_spin_begin[];
extern char user_spawn_timer_spin_end[];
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

/*
 * Read-only page-table snapshot for a fatal page fault. IRQs are already
 * disabled. Avoid paging_lock: the fault may have occurred while a mapper
 * held it. Inspect the CR3 actually loaded by the CPU, not a guessed root.
 */
static void exception_page_table_diagnostic(uint64_t virtual_address)
{
    const uint64_t page_mask = 0x000FFFFFFFFFF000ULL;
    const uint64_t present = 1ULL;
    const uint64_t large = 1ULL << 7;
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3) : : "memory");
    uint64_t *pml4 = (uint64_t *)(uintptr_t)(cr3 & page_mask);
    uint64_t pml4e = pml4[(virtual_address >> 39) & 0x1FFu];

    serial_write("ProsenjitOS: PF page-table CR3=");
    serial_hex64(cr3 & page_mask);
    serial_write(" VA=");
    serial_hex64(virtual_address);
    serial_write(" PML4E=");
    serial_hex64(pml4e);
    if (!(pml4e & present)) {
        serial_write(" (not-present PML4E)\n");
        return;
    }

    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & page_mask);
    uint64_t pdpte = pdpt[(virtual_address >> 30) & 0x1FFu];
    serial_write(" PDPTE=");
    serial_hex64(pdpte);
    if (!(pdpte & present)) {
        serial_write(" (not-present PDPTE)\n");
        return;
    }
    if (pdpte & large) {
        serial_write(" (1-GiB page)\n");
        return;
    }

    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpte & page_mask);
    uint64_t pde = pd[(virtual_address >> 21) & 0x1FFu];
    serial_write(" PDE=");
    serial_hex64(pde);
    if (!(pde & present)) {
        serial_write(" (not-present PDE)\n");
        return;
    }
    if (pde & large) {
        serial_write(" (2-MiB page)\n");
        return;
    }

    uint64_t *pt = (uint64_t *)(uintptr_t)(pde & page_mask);
    uint64_t pte = pt[(virtual_address >> 12) & 0x1FFu];
    serial_write(" PTE=");
    serial_hex64(pte);
    serial_write("\n");
}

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
    if (vector == 14u)
        exception_page_table_diagnostic(cr2);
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

static void kernel_event_worker_handoff_fail(
    uint32_t step, const struct pros_event_object *event)
{
    uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
    uint32_t coordinator_outcome = PROS_WAIT_OUTCOME_NONE;
    uint32_t coordinator_winner = PROS_WAIT_WINNER_NONE;
    (void)pros_wait_coordinator_read(
        &cpl3_bootstrap_thread.wait_registration.coordinator,
        cpl3_bootstrap_thread.wait_generation, &coordinator_state,
        &coordinator_outcome, &coordinator_winner);
    serial_write("ProsenjitOS: EVENT handoff diagnostic step=");
    serial_hex64(step);
    serial_write(" current=");
    serial_hex64((uint64_t)(uintptr_t)thread_current());
    serial_write(" bootstrap_addr=");
    serial_hex64((uint64_t)(uintptr_t)&cpl3_bootstrap_thread);
    serial_write(" worker_state=");
    serial_hex64(thread_wait_worker_debug_state());
    serial_write(" worker_pending=");
    serial_hex64(thread_wait_worker_debug_pending());
    serial_write(" worker_reserved=");
    serial_hex64(thread_wait_worker_debug_reserved());
    serial_write(" worker_lock=");
    serial_hex64(thread_wait_worker_debug_lock());
    serial_write(" event_notify_error=");
    serial_hex64(object_event_debug_notify_error());
    serial_write(" reg_state=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.state);
    serial_write(" reg_links=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.link_count);
    serial_write(" reg_refs=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.references);
    serial_write(" link0=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.links[0].linked);
    serial_write(" bootstrap_state=");
    serial_hex64(thread_state(&cpl3_bootstrap_thread));
    serial_write(" waiters=");
    serial_hex64(event ? event->waiter_count : UINT64_MAX);
    serial_write(" object_refs=");
    serial_hex64(event ? event->object.refcount : UINT64_MAX);
    serial_write(" wait_pins=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration_pins);
    serial_write(" thread_refs=");
    serial_hex64(cpl3_bootstrap_thread.waitable_object.refcount);
    serial_write(" coordinator_state=");
    serial_hex64(coordinator_state);
    serial_write(" outcome=");
    serial_hex64(coordinator_outcome);
    serial_write(" winner=");
    serial_hex64(coordinator_winner);
    serial_write(" worker_ready=");
    serial_hex64((uint64_t)thread_wait_worker_is_ready());
    serial_write(" registration_idle=");
    serial_hex64((uint64_t)pros_wait_registration_idle(
        &cpl3_bootstrap_thread.wait_registration));
    serial_write("\\n");
    for (;;)
        __asm__ volatile ("cli; hlt");
}

static void kernel_event_worker_handoff_selftest(void)
{
    static struct pros_event_object signal_event;
    static struct pros_event_object revoked_event;

    if (!thread_wait_worker_is_started() ||
        !thread_wait_worker_is_ready() ||
        object_event_init(&signal_event, 0, 0) != 0)
        kernel_event_worker_handoff_fail(1u, &signal_event);

    /*
     * Exercise the public production EVENT wait entry on a real scheduler
     * thread. The deferred worker must detach the owner link and then yield
     * cooperatively so this blocked kernel continuation can resume.
     */
    if (object_event_wait_block(&signal_event) != 0)
        kernel_event_worker_handoff_fail(2u, &signal_event);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        kernel_event_worker_handoff_fail(3u, &signal_event);
    if (!cpl3_bootstrap_thread.wait_registration.coordinator_bound)
        kernel_event_worker_handoff_fail(4u, &signal_event);
    if (signal_event.waiter_count != 1u)
        kernel_event_worker_handoff_fail(5u, &signal_event);
    if (signal_event.object.refcount != 2u)
        kernel_event_worker_handoff_fail(6u, &signal_event);
    if (object_event_set(&signal_event) != 0)
        kernel_event_worker_handoff_fail(7u, &signal_event);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        kernel_event_worker_handoff_fail(8u, &signal_event);
    if (signal_event.waiter_count != 1u)
        kernel_event_worker_handoff_fail(9u, &signal_event);
    if (thread_schedule_preempt() != 0)
        kernel_event_worker_handoff_fail(10u, &signal_event);
    if (thread_current() != &cpl3_bootstrap_thread)
        kernel_event_worker_handoff_fail(11u, &signal_event);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING)
        kernel_event_worker_handoff_fail(12u, &signal_event);
    if (signal_event.waiter_count != 0u || signal_event.waiters[0] != 0)
        kernel_event_worker_handoff_fail(13u, &signal_event);
    if (signal_event.object.refcount != 1u ||
        cpl3_bootstrap_thread.wait_registration_pins != 0u ||
        cpl3_bootstrap_thread.waitable_object.refcount != 1u)
        kernel_event_worker_handoff_fail(14u, &signal_event);
    if (!pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration))
        kernel_event_worker_handoff_fail(15u, &signal_event);
    if (object_event_try_acquire(&signal_event) != 0)
        kernel_event_worker_handoff_fail(16u, &signal_event);
    if (object_release_owner(&signal_event.object) != 0)
        kernel_event_worker_handoff_fail(17u, &signal_event);

    if (object_event_init(&revoked_event, 1, 0) != 0)
        kernel_event_worker_handoff_fail(18u, &revoked_event);
    if (object_event_wait_block(&revoked_event) != 0)
        kernel_event_worker_handoff_fail(19u, &revoked_event);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        kernel_event_worker_handoff_fail(20u, &revoked_event);
    if (object_revoke_all(&revoked_event.object) != 0)
        kernel_event_worker_handoff_fail(21u, &revoked_event);
    if (thread_schedule_preempt() != 0)
        kernel_event_worker_handoff_fail(22u, &revoked_event);
    if (thread_current() != &cpl3_bootstrap_thread)
        kernel_event_worker_handoff_fail(23u, &revoked_event);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING)
        kernel_event_worker_handoff_fail(24u, &revoked_event);
    if (revoked_event.waiter_count != 0u || revoked_event.waiters[0] != 0)
        kernel_event_worker_handoff_fail(25u, &revoked_event);
    if (revoked_event.object.refcount != 1u)
        kernel_event_worker_handoff_fail(26u, &revoked_event);
    if (cpl3_bootstrap_thread.wait_registration_pins != 0u)
        kernel_event_worker_handoff_fail(27u, &revoked_event);
    if (cpl3_bootstrap_thread.waitable_object.refcount != 1u)
        kernel_event_worker_handoff_fail(28u, &revoked_event);
    if (!pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration))
        kernel_event_worker_handoff_fail(29u, &revoked_event);
    if (object_event_is_signaled(&revoked_event) != -1)
        kernel_event_worker_handoff_fail(30u, &revoked_event);

    serial_write("ProsenjitOS: coordinated EVENT production signal/revoke worker handoff passed\n");

    /*
     * Saturate every deferred queue slot with reservations, then revoke an
     * EVENT. The first revoke must leave its coordinator PENDING and the
     * waiter linked; after capacity is released, a repeated revoke must
     * publish exactly one worker token and complete the wait.
     */
    {
        static struct pros_event_object retry_event;
        static struct pros_event_object signal_retry_event;
        static struct pros_wait_deferred_reservation
            reservations[PROS_WAIT_DEFERRED_QUEUE_CAPACITY];
        uint32_t reserved_count = 0u;
        if (object_event_init(&retry_event, 1, 0) != 0 ||
            object_event_wait_block(&retry_event) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
            goto event_retry_fail;

        for (; reserved_count < PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
             ++reserved_count) {
            if (thread_wait_worker_reserve(
                    &reservations[reserved_count]) != 0)
                goto event_retry_fail;
        }

        uint32_t retry_coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (object_revoke_all(&retry_event.object) != -1 ||
            retry_event.waiter_count != 1u ||
            retry_event.object.refcount != 2u ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            !cpl3_bootstrap_thread.wait_registration.coordinator_bound ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &retry_coordinator_state, 0, 0) != 0 ||
            retry_coordinator_state != PROS_WAIT_COORDINATOR_PENDING)
            goto event_retry_fail;

        while (reserved_count != 0u) {
            uint32_t index = reserved_count - 1u;
            int cancel_rc;
            do {
                cancel_rc = thread_wait_worker_cancel_reservation(
                    &reservations[index]);
            } while (cancel_rc == -4);
            if (cancel_rc != 0)
                goto event_retry_fail;
            reserved_count = index;
        }

        if (object_revoke_all(&retry_event.object) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            retry_event.waiter_count != 0u ||
            retry_event.waiters[0] != 0 ||
            retry_event.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration))
            goto event_retry_fail;

        if (object_event_init(&signal_retry_event, 0, 0) != 0 ||
            object_event_wait_block(&signal_retry_event) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
            goto event_retry_fail;
        for (; reserved_count < PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
             ++reserved_count) {
            if (thread_wait_worker_reserve(
                    &reservations[reserved_count]) != 0)
                goto event_retry_fail;
        }
        retry_coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (object_event_set(&signal_retry_event) != -1 ||
            signal_retry_event.waiter_count != 1u ||
            signal_retry_event.wake_pending[0] != 1u ||
            signal_retry_event.signaled != 0u ||
            signal_retry_event.object.refcount != 2u ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &retry_coordinator_state, 0, 0) != 0 ||
            retry_coordinator_state != PROS_WAIT_COORDINATOR_PENDING)
            goto event_retry_fail;
        while (reserved_count != 0u) {
            uint32_t index = reserved_count - 1u;
            int cancel_rc;
            do {
                cancel_rc = thread_wait_worker_cancel_reservation(
                    &reservations[index]);
            } while (cancel_rc == -4);
            if (cancel_rc != 0)
                goto event_retry_fail;
            reserved_count = index;
        }
        if (object_event_set(&signal_retry_event) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            signal_retry_event.waiter_count != 0u ||
            signal_retry_event.waiters[0] != 0 ||
            signal_retry_event.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&signal_retry_event) != 0 ||
            object_release_owner(&signal_retry_event.object) != 0)
            goto event_retry_fail;
        goto event_retry_done;

event_retry_fail:
        while (reserved_count != 0u) {
            uint32_t index = reserved_count - 1u;
            int cancel_rc;
            do {
                cancel_rc = thread_wait_worker_cancel_reservation(
                    &reservations[index]);
            } while (cancel_rc == -4);
            if (cancel_rc != 0)
                break;
            reserved_count = index;
        }
        serial_write("ProsenjitOS: ERROR coordinated EVENT revoke queue-saturation retry failed\n");
        for (;;) __asm__ volatile ("cli; hlt");

event_retry_done:
        ;
    }
    serial_write("ProsenjitOS: coordinated EVENT revoke queue-saturation retry passed\n");
    serial_write("ProsenjitOS: coordinated EVENT signal queue-saturation retry passed\n");

    /*
     * A finite deadline is a registration-owned queue link. The worker must
     * expire it in thread context, detach it with the EVENT link, and publish
     * the blocked continuation only after both links are retired.
     */
    {
        static struct pros_event_object timeout_event;
        uint64_t now = timer_ticks();
        uint32_t timeout_outcome = PROS_WAIT_OUTCOME_NONE;
        if (now > UINT64_MAX - 2u ||
            object_event_init(&timeout_event, 0, 0) != 0 ||
            object_event_wait_block_until(&timeout_event, now + 2u) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            cpl3_bootstrap_thread.wait_deadline_active != 1u ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &timeout_outcome, 0) != 1 ||
            timeout_outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
            timeout_event.waiter_count != 0u ||
            timeout_event.waiters[0] != 0 ||
            timeout_event.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            cpl3_bootstrap_thread.wait_deadline_active != 0u ||
            cpl3_bootstrap_thread.wait_deadline_tick != 0u ||
            cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&timeout_event) != 0 ||
            object_release_owner(&timeout_event.object) != 0) {
            serial_write("ProsenjitOS: ERROR coordinated EVENT timeout worker handoff failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }

    /*
     * An initially-signaled auto-reset EVENT is reserved for the first
     * published waiter; an unrelated immediate acquire must not steal it.
     */
    {
        static struct pros_event_object presignaled_first;
        static struct pros_event_object presignaled_second;
        struct pros_event_object *presignaled_events[2] = {
            &presignaled_first, &presignaled_second
        };
        uint32_t presignaled_outcome = PROS_WAIT_OUTCOME_NONE;
        if (object_event_init(&presignaled_first, 0, 1) != 0 ||
            object_event_init(&presignaled_second, 0, 0) != 0 ||
            object_event_wait_all_block(presignaled_events, 2u) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            presignaled_first.signaled != 0u ||
            presignaled_first.waiter_count != 1u ||
            presignaled_first.wake_pending[0] != 1u ||
            object_event_try_acquire(&presignaled_first) != 0 ||
            object_event_set(&presignaled_second) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &presignaled_outcome, 0) != 1 ||
            presignaled_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            presignaled_first.waiter_count != 0u ||
            presignaled_second.waiter_count != 0u ||
            object_event_try_acquire(&presignaled_first) != 0 ||
            object_event_try_acquire(&presignaled_second) != 0 ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_release_owner(&presignaled_first.object) != 0 ||
            object_release_owner(&presignaled_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR WaitAll pre-signaled auto-reset reservation regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: WaitAll pre-signaled auto-reset reservation regression passed\n");

    /*
     * WaitAll must retain the first auto-reset signal while another EVENT is
     * pending, then consume both signals only after the shared claim succeeds.
     */
    {
        static struct pros_event_object all_first;
        static struct pros_event_object all_second;
        static struct pros_event_object manual_first;
        static struct pros_event_object manual_second;
        struct pros_event_object *all_events[2] = {
            &all_first, &all_second
        };
        uint32_t all_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t all_outcome = PROS_WAIT_OUTCOME_NONE;
        uint32_t all_winner = PROS_WAIT_WINNER_NONE;
        if (object_event_init(&all_first, 0, 0) != 0 ||
            object_event_init(&all_second, 0, 0) != 0 ||
            object_event_wait_all_block(all_events, 2u) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            all_first.waiter_count != 1u || all_second.waiter_count != 1u ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &all_state, 0, 0) != 0 ||
            all_state != PROS_WAIT_COORDINATOR_PENDING ||
            object_event_set(&all_first) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            all_first.signaled != 0u || all_first.wake_pending[0] != 1u ||
            !all_first.waiters[0] || !all_first.waiters[0]->ops ||
            !all_first.waiters[0]->ops->preflight_cancel ||
            all_first.waiters[0]->ops->preflight_cancel(
                all_first.waiters[0]) != 0 ||
            all_second.signaled != 0u || all_second.wake_pending[0] != 0u ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &all_state, 0, 0) != 0 ||
            all_state != PROS_WAIT_COORDINATOR_PENDING ||
            object_event_set(&all_second) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            all_first.wake_pending[0] != 0u ||
            all_second.wake_pending[0] != 0u ||
            all_first.signaled != 0u || all_second.signaled != 0u ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &all_state, &all_outcome, &all_winner) != 0 ||
            all_state != PROS_WAIT_COORDINATOR_COMPLETED ||
            all_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            all_winner != PROS_WAIT_WINNER_NONE ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            all_first.waiter_count != 0u || all_second.waiter_count != 0u ||
            all_first.object.refcount != 1u ||
            all_second.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&all_first) != 0 ||
            object_event_try_acquire(&all_second) != 0 ||
            object_release_owner(&all_first.object) != 0 ||
            object_release_owner(&all_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR coordinated EVENT WaitAll atomic auto-reset regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        struct pros_event_object *manual_events[2] = {
            &manual_first, &manual_second
        };
        if (object_event_init(&manual_first, 1, 1) != 0 ||
            object_event_init(&manual_second, 1, 1) != 0 ||
            object_event_wait_all_block(manual_events, 2u) != 1 ||
            object_event_is_signaled(&manual_first) != 1 ||
            object_event_is_signaled(&manual_second) != 1 ||
            object_release_owner(&manual_first.object) != 0 ||
            object_release_owner(&manual_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR coordinated EVENT WaitAll manual-reset regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: coordinated EVENT WaitAll atomic auto/manual-reset regressions passed\n");

    /*
     * A manual-reset notification is not persistent readiness after RESET.
     * WaitAll must wait until the event is signaled again.
     */
    {
        static struct pros_event_object reset_manual_first;
        static struct pros_event_object reset_manual_second;
        struct pros_event_object *reset_manual_events[2] = {
            &reset_manual_first, &reset_manual_second
        };
        uint32_t reset_manual_state = PROS_WAIT_COORDINATOR_EMPTY;
        uint32_t reset_manual_outcome = PROS_WAIT_OUTCOME_NONE;
        if (object_event_init(&reset_manual_first, 1, 0) != 0 ||
            object_event_init(&reset_manual_second, 1, 0) != 0 ||
            object_event_wait_all_block(reset_manual_events, 2u) != 0 ||
            object_event_set(&reset_manual_first) != 0 ||
            object_event_is_signaled(&reset_manual_first) != 1 ||
            object_event_reset(&reset_manual_first) != 0 ||
            object_event_is_signaled(&reset_manual_first) != 0 ||
            object_event_set(&reset_manual_second) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &reset_manual_state, 0, 0) != 0 ||
            reset_manual_state != PROS_WAIT_COORDINATOR_PENDING ||
            object_event_set(&reset_manual_first) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &reset_manual_outcome, 0) != 1 ||
            reset_manual_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            object_event_is_signaled(&reset_manual_first) != 1 ||
            object_event_is_signaled(&reset_manual_second) != 1 ||
            reset_manual_first.waiter_count != 0u ||
            reset_manual_second.waiter_count != 0u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_release_owner(&reset_manual_first.object) != 0 ||
            object_release_owner(&reset_manual_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR WaitAll manual-reset set/reset readiness regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: WaitAll manual-reset set/reset readiness regression passed\n");
    /*
     * Immediate WaitAll consumes all initially-signaled auto-reset events;
     * duplicate sets are rejected before any event state is changed.
     */
    {
        static struct pros_event_object immediate_first;
        static struct pros_event_object immediate_second;
        struct pros_event_object *immediate_events[2] = {
            &immediate_first, &immediate_second
        };
        struct pros_event_object *duplicate_events[2] = {
            &immediate_first, &immediate_first
        };
        if (object_event_init(&immediate_first, 0, 1) != 0 ||
            object_event_init(&immediate_second, 0, 1) != 0 ||
            object_event_wait_all_block(immediate_events, 2u) != 1 ||
            object_event_is_signaled(&immediate_first) != 0 ||
            object_event_is_signaled(&immediate_second) != 0 ||
            object_event_wait_all_block(duplicate_events, 2u) != -1 ||
            object_event_is_signaled(&immediate_first) != 0 ||
            object_release_owner(&immediate_first.object) != 0 ||
            object_release_owner(&immediate_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR EVENT WaitAll immediate/duplicate validation regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: coordinated EVENT WaitAll immediate/duplicate regressions passed\n");

    /*
     * Revocation wins over an incomplete WaitAll, but the earlier auto-reset
     * reservation must be returned instead of lost.
     */
    {
        static struct pros_event_object revoke_all_first;
        static struct pros_event_object revoke_all_second;
        struct pros_event_object *revoke_all_events[2] = {
            &revoke_all_first, &revoke_all_second
        };
        uint32_t revoke_outcome = PROS_WAIT_OUTCOME_NONE;
        if (object_event_init(&revoke_all_first, 0, 0) != 0 ||
            object_event_init(&revoke_all_second, 1, 0) != 0 ||
            object_event_wait_all_block(revoke_all_events, 2u) != 0 ||
            object_event_set(&revoke_all_first) != 0 ||
            revoke_all_first.wake_pending[0] != 1u ||
            object_revoke_all(&revoke_all_second.object) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &revoke_outcome, 0) != 1 ||
            revoke_outcome != PROS_WAIT_OUTCOME_REVOKED ||
            revoke_all_first.waiter_count != 0u ||
            revoke_all_second.waiter_count != 0u ||
            revoke_all_first.object.refcount != 1u ||
            revoke_all_second.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&revoke_all_first) != 1 ||
            object_release_owner(&revoke_all_first.object) != 0 ||
            object_release_owner(&revoke_all_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR EVENT WaitAll revoke/auto-reset rollback regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: coordinated EVENT WaitAll revoke rollback regression passed\n");


    /*
     * A timeout that wins after one auto-reset member is assigned must return
     * that reservation to the EVENT instead of consuming or losing it.
     */
    {
        static struct pros_event_object timeout_all_first;
        static struct pros_event_object timeout_all_second;
        struct pros_event_object *timeout_all_events[2] = {
            &timeout_all_first, &timeout_all_second
        };
        uint64_t now = timer_ticks();
        uint32_t timeout_all_outcome = PROS_WAIT_OUTCOME_NONE;
        if (now > UINT64_MAX - 2u ||
            object_event_init(&timeout_all_first, 0, 0) != 0 ||
            object_event_init(&timeout_all_second, 0, 0) != 0 ||
            object_event_wait_all_block_until(
                timeout_all_events, 2u, now + 2u) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            object_event_set(&timeout_all_first) != 0 ||
            timeout_all_first.wake_pending[0] != 1u ||
            timeout_all_second.wake_pending[0] != 0u ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &timeout_all_outcome, 0) != 1 ||
            timeout_all_outcome != PROS_WAIT_OUTCOME_TIMED_OUT ||
            timeout_all_first.waiter_count != 0u ||
            timeout_all_second.waiter_count != 0u ||
            timeout_all_first.object.refcount != 1u ||
            timeout_all_second.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            cpl3_bootstrap_thread.wait_deadline_active != 0u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&timeout_all_first) != 1 ||
            object_event_try_acquire(&timeout_all_second) != 0 ||
            object_release_owner(&timeout_all_first.object) != 0 ||
            object_release_owner(&timeout_all_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR coordinated EVENT WaitAll timeout signal-return regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: coordinated EVENT WaitAll timeout signal-return regression passed\n");

    /*
     * WaitAny publishes one shared registration across both EVENT owners,
     * preserves the winning handle index, and detaches the losing event.
     */
    {
        static struct pros_event_object any_first;
        static struct pros_event_object any_second;
        struct pros_event_object *any_events[2] = {
            &any_first, &any_second
        };
        uint32_t any_winner = PROS_WAIT_WINNER_NONE;
        uint32_t any_outcome = PROS_WAIT_OUTCOME_NONE;
        if (object_event_init(&any_first, 0, 0) != 0 ||
            object_event_init(&any_second, 0, 0) != 0 ||
            object_event_wait_any_block(any_events, 2u, &any_winner) != 0 ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            any_first.waiter_count != 1u ||
            any_second.waiter_count != 1u ||
            any_first.object.refcount != 2u ||
            any_second.object.refcount != 2u ||
            object_event_set(&any_second) != 0 ||
            object_event_set(&any_first) != 0 ||
            /* Losing signal stays reserved until its registration detaches. */
            object_event_try_acquire(&any_first) != 0 ||
            thread_schedule_preempt() != 0 ||
            thread_current() != &cpl3_bootstrap_thread ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
            pros_wait_completion_read(
                &cpl3_bootstrap_thread.wait_completion,
                &any_outcome, &any_winner) != 1 ||
            any_outcome != PROS_WAIT_OUTCOME_SIGNALED ||
            any_winner != 1u ||
            any_first.waiter_count != 0u ||
            any_second.waiter_count != 0u ||
            any_first.object.refcount != 1u ||
            any_second.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_registration_pins != 0u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            object_event_try_acquire(&any_first) != 1 ||
            object_event_try_acquire(&any_second) != 0 ||
            object_release_owner(&any_first.object) != 0 ||
            object_release_owner(&any_second.object) != 0) {
            serial_write("ProsenjitOS: ERROR coordinated EVENT WaitAny winner-index handoff failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: coordinated EVENT WaitAny winner-index handoff passed\n");
    serial_write("ProsenjitOS: coordinated timeout/deadline worker handoff passed\n");

}

/*
 * Exercise the real IPC coordinated registration/notification path after the
 * deferred worker is online. These checks intentionally reuse the channel's
 * single waiter array and the shared thread registration; no test-only queue
 * or parallel waiter bookkeeping is introduced.
 */

/*
 * Exercise the production mixed-owner wait-set dispatcher with real typed
 * PROCESS, THREAD and EVENT objects. These immediate paths intentionally
 * avoid pretending to validate deferred handoff; the blocking paths have
 * separate worker/QEMU regressions.
 */
static void kernel_mixed_owner_waitset_selftest(void)
{
    static struct pros_process process_owner;
    static struct pros_thread thread_owner;
    static struct pros_event_object event_owner;
    struct pros_object *objects[3];
    uint32_t winner = PROS_WAIT_WINNER_NONE;

    object_init(&process_owner.object, PROS_OBJECT_PROCESS);
    process_owner.state = PROS_PROCESS_READY;
    object_init(&thread_owner.waitable_object, PROS_OBJECT_THREAD);
    thread_owner.state = PROS_THREAD_DEAD;
    if (object_event_init(&event_owner, 0, 0) != 0)
        kernel_event_worker_handoff_fail(31u, &event_owner);

    objects[0] = &process_owner.object;
    objects[1] = &thread_owner.waitable_object;
    objects[2] = &event_owner.object;
    if (object_wait_set_block_internal(objects, 3u, PROS_WAIT_SET_ANY,
            0, 0u, &winner) != 1 || winner != 1u)
        kernel_event_worker_handoff_fail(32u, &event_owner);

    /* WaitAll succeeds only after every typed owner is ready. */
    process_owner.state = PROS_PROCESS_ZOMBIE;
    if (object_event_set(&event_owner) != 0 ||
        object_wait_set_block_internal(objects, 3u, PROS_WAIT_SET_ALL,
            0, 0u, &winner) != 1 ||
        event_owner.signaled != 0u)
        kernel_event_worker_handoff_fail(33u, &event_owner);

    if (object_release_owner(&event_owner.object) != 0 ||
        object_release_owner(&thread_owner.waitable_object) != 0 ||
        object_release_owner(&process_owner.object) != 0)
        kernel_event_worker_handoff_fail(34u, &event_owner);

    serial_write("ProsenjitOS: mixed EVENT/PROCESS/THREAD immediate WaitAny/WaitAll regressions passed\n");
}

/*
 * Exercise real blocking mixed-owner WaitAny/WaitAll completion. Each wait
 * publishes EVENT, PROCESS and THREAD links, then completes through the
 * production owner notification and deferred worker paths.
 */
static void kernel_mixed_owner_waitset_blocking_selftest(void)
{
    static struct pros_process process_owner;
    static struct pros_thread thread_owner;
    static struct pros_event_object event_owner;
    struct pros_object *objects[3];
    uint32_t winner = PROS_WAIT_WINNER_NONE;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;

    object_init(&process_owner.object, PROS_OBJECT_PROCESS);
    process_owner.state = PROS_PROCESS_READY;
    process_owner.wait_registration_count = 0u;
    object_init(&thread_owner.waitable_object, PROS_OBJECT_THREAD);
    thread_owner.state = PROS_THREAD_READY;
    thread_owner.waitable_waiter_count = 0u;
    if (object_event_init(&event_owner, 0, 0) != 0)
        kernel_event_worker_handoff_fail(35u, &event_owner);

    objects[0] = &event_owner.object;
    objects[1] = &process_owner.object;
    objects[2] = &thread_owner.waitable_object;

    /* PROCESS wins WaitAny while EVENT and THREAD remain unsignaled. */
    serial_write("ProsenjitOS: mixed wait setup pre state=");
    serial_hex64(thread_state(&cpl3_bootstrap_thread));
    serial_write(" wait_generation=");
    serial_hex64(cpl3_bootstrap_thread.wait_generation);
    serial_write(" resume_pending=");
    serial_hex64(cpl3_bootstrap_thread.wait_resume_pending);
    serial_write(" wait_kind=");
    serial_hex64(cpl3_bootstrap_thread.wait_kind);
    serial_write(" wait_pins=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration_pins);
    serial_write(" pin_kind=");
    serial_hex64(cpl3_bootstrap_thread.wait_pin_kind);
    serial_write(" pin_owner=");
    serial_hex64((uint64_t)(uintptr_t)cpl3_bootstrap_thread.wait_pin_owner);
    serial_write(" deadline_active=");
    serial_hex64(cpl3_bootstrap_thread.wait_deadline_active);
    serial_write(" deadline_tick=");
    serial_hex64(cpl3_bootstrap_thread.wait_deadline_tick);
    serial_write(" reg_mode=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.wait_mode);
    serial_write(" reg_objects=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.wait_object_count);
    serial_write(" owner_kind=");
    serial_hex64(cpl3_bootstrap_thread.owner_kind);
    serial_write(" process=");
    serial_hex64((uint64_t)(uintptr_t)cpl3_bootstrap_thread.process);
    serial_write(" process_state=");
    serial_hex64(cpl3_bootstrap_thread.process ? process_state(cpl3_bootstrap_thread.process) : UINT64_MAX);
    serial_write(" process_quarantined=");
    serial_hex64(cpl3_bootstrap_thread.process ? cpl3_bootstrap_thread.process->quarantined : UINT64_MAX);
    serial_write(" runnable=");
    serial_hex64(thread_has_runnable());
    serial_write(" wait_channel=");
    serial_hex64((uint64_t)(uintptr_t)cpl3_bootstrap_thread.wait_channel);
    serial_write(" wait_ops=");
    serial_hex64((uint64_t)(uintptr_t)cpl3_bootstrap_thread.wait_ops);
    serial_write(" reg_state=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.state);
    serial_write(" reg_bound=");
    serial_hex64(cpl3_bootstrap_thread.wait_registration.coordinator_bound);
    serial_write(" reg_idle=");
    serial_hex64(pros_wait_registration_idle(
        &cpl3_bootstrap_thread.wait_registration));
    serial_write("\\n");
    int wait_rc = object_wait_set_block_internal(objects, 3u,
        PROS_WAIT_SET_ANY, 0, 0u, &winner);
    serial_write("ProsenjitOS: mixed wait setup rc=");
    serial_hex64((uint64_t)(int64_t)wait_rc);
    serial_write(" state=");
    serial_hex64(thread_state(&cpl3_bootstrap_thread));
    serial_write(" resume_pending=");
    serial_hex64(cpl3_bootstrap_thread.wait_resume_pending);
    serial_write("\\n");
    if (wait_rc != 0) {
        uint32_t failure_step = wait_rc == 1 ? 3611u :
                                wait_rc == -1 ? 3612u : 3613u;
        kernel_event_worker_handoff_fail(failure_step, &event_owner);
    }
    if (thread_current() != &cpl3_bootstrap_thread)
        kernel_event_worker_handoff_fail(3602u, &event_owner);
    if (thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        kernel_event_worker_handoff_fail(3603u, &event_owner);
    if (event_owner.waiter_count != 1u)
        kernel_event_worker_handoff_fail(3604u, &event_owner);
    if (process_owner.wait_registration_count != 1u)
        kernel_event_worker_handoff_fail(3605u, &event_owner);
    if (thread_owner.waitable_waiter_count != 1u)
        kernel_event_worker_handoff_fail(3606u, &event_owner);
    if (event_owner.object.refcount != 2u)
        kernel_event_worker_handoff_fail(3607u, &event_owner);
    if (process_owner.object.refcount != 2u)
        kernel_event_worker_handoff_fail(3608u, &event_owner);
    if (thread_owner.waitable_object.refcount != 2u)
        kernel_event_worker_handoff_fail(3609u, &event_owner);

    process_owner.state = PROS_PROCESS_ZOMBIE;
    if (object_process_notify_waiters(&process_owner) != 0 ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        pros_wait_completion_read(&cpl3_bootstrap_thread.wait_completion,
            &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED || winner != 1u ||
        event_owner.waiter_count != 0u ||
        process_owner.wait_registration_count != 0u ||
        thread_owner.waitable_waiter_count != 0u ||
        event_owner.object.refcount != 1u ||
        process_owner.object.refcount != 1u ||
        thread_owner.waitable_object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration))
        kernel_event_worker_handoff_fail(37u, &event_owner);

    /* WaitAll must remain blocked until the final EVENT owner becomes ready. */
    process_owner.state = PROS_PROCESS_READY;
    thread_owner.state = PROS_THREAD_READY;
    winner = PROS_WAIT_WINNER_NONE;
    outcome = PROS_WAIT_OUTCOME_NONE;
    if (object_wait_set_block_internal(objects, 3u, PROS_WAIT_SET_ALL,
            0, 0u, &winner) != 0 ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
        event_owner.waiter_count != 1u ||
        process_owner.wait_registration_count != 1u ||
        thread_owner.waitable_waiter_count != 1u)
        kernel_event_worker_handoff_fail(38u, &event_owner);

    process_owner.state = PROS_PROCESS_ZOMBIE;
    if (object_process_notify_waiters(&process_owner) != 0 ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
        pros_wait_completion_read(&cpl3_bootstrap_thread.wait_completion,
            0, 0) != 0)
        kernel_event_worker_handoff_fail(39u, &event_owner);

    thread_owner.state = PROS_THREAD_DEAD;
    if (object_thread_notify_waiters(&thread_owner) != 0 ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
        pros_wait_completion_read(&cpl3_bootstrap_thread.wait_completion,
            0, 0) != 0)
        kernel_event_worker_handoff_fail(40u, &event_owner);

    if (object_event_set(&event_owner) != 0 ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        pros_wait_completion_read(&cpl3_bootstrap_thread.wait_completion,
            &outcome, &winner) != 1 ||
        outcome != PROS_WAIT_OUTCOME_SIGNALED ||
        winner != PROS_WAIT_WINNER_NONE ||
        event_owner.waiter_count != 0u ||
        process_owner.wait_registration_count != 0u ||
        thread_owner.waitable_waiter_count != 0u ||
        event_owner.object.refcount != 1u ||
        process_owner.object.refcount != 1u ||
        thread_owner.waitable_object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration) ||
        object_event_try_acquire(&event_owner) != 0)
        kernel_event_worker_handoff_fail(41u, &event_owner);

    if (object_release_owner(&event_owner.object) != 0 ||
        object_release_owner(&thread_owner.waitable_object) != 0 ||
        object_release_owner(&process_owner.object) != 0)
        kernel_event_worker_handoff_fail(42u, &event_owner);

    serial_write("ProsenjitOS: mixed blocking EVENT/PROCESS/THREAD WaitAny/WaitAll regressions passed\\n");
}

static void kernel_ipc_worker_handoff_selftest(void)
{
    static struct pros_ipc_channel signal_channel;
    static struct pros_ipc_channel revoke_channel;
    static struct pros_ipc_channel retry_send_channel;
    static struct pros_ipc_channel retry_revoke_channel;
    static struct pros_wait_deferred_reservation
        reservations[PROS_WAIT_DEFERRED_QUEUE_CAPACITY];
    static const uint8_t payload[] = { 0x49u, 0x50u, 0x43u, 0x21u };
    uint8_t received[sizeof(payload)] = {0};
    uint32_t received_length = 0u;
    uint32_t reserved_count = 0u;

    if (!thread_wait_worker_is_ready() ||
        ipc_channel_init(&signal_channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&signal_channel, &cpl3_bootstrap_thread) !=
            PROSENJIT_IPC_OK ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
        signal_channel.waiter_count != 1u ||
        signal_channel.object.refcount != 2u ||
        ipc_channel_send(&signal_channel, payload, sizeof(payload)) !=
            PROSENJIT_IPC_OK ||
        signal_channel.count != 1u ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        signal_channel.waiter_count != 0u ||
        signal_channel.waiters[0] != 0 ||
        signal_channel.object.refcount != 1u ||
        cpl3_bootstrap_thread.wait_registration_pins != 0u ||
        cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration) ||
        signal_channel.count != 1u ||
        ipc_channel_receive(&signal_channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(payload))
        goto ipc_handoff_fail;
    for (uint32_t i = 0u; i < sizeof(payload); ++i)
        if (received[i] != payload[i])
            goto ipc_handoff_fail;
    if (ipc_channel_destroy(&signal_channel) != PROSENJIT_IPC_OK)
        goto ipc_handoff_fail;

    if (ipc_channel_init(&revoke_channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&revoke_channel, &cpl3_bootstrap_thread) !=
            PROSENJIT_IPC_OK ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
        ipc_channel_revoke(&revoke_channel) != PROSENJIT_IPC_OK ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        revoke_channel.waiter_count != 0u ||
        revoke_channel.waiters[0] != 0 ||
        revoke_channel.object.refcount != 1u ||
        cpl3_bootstrap_thread.wait_registration_pins != 0u ||
        cpl3_bootstrap_thread.waitable_object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration) ||
        ipc_channel_destroy(&revoke_channel) != PROSENJIT_IPC_OK)
        goto ipc_handoff_fail;

    if (ipc_channel_init(&retry_send_channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&retry_send_channel, &cpl3_bootstrap_thread) !=
            PROSENJIT_IPC_OK ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        goto ipc_handoff_fail;
    for (; reserved_count < PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
         ++reserved_count) {
        if (thread_wait_worker_reserve(&reservations[reserved_count]) != 0)
            goto ipc_handoff_fail;
    }
    {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (ipc_channel_send(&retry_send_channel, payload,
                             sizeof(payload)) != PROSENJIT_IPC_EBUSY ||
            retry_send_channel.count != 0u ||
            retry_send_channel.waiter_count != 1u ||
            retry_send_channel.object.refcount != 2u ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_PENDING)
            goto ipc_handoff_fail;
    }
    while (reserved_count != 0u) {
        uint32_t index = reserved_count - 1u;
        int cancel_rc;
        do {
            cancel_rc = thread_wait_worker_cancel_reservation(
                &reservations[index]);
        } while (cancel_rc == -4);
        if (cancel_rc != 0)
            goto ipc_handoff_fail;
        reserved_count = index;
    }
    if (ipc_channel_send(&retry_send_channel, payload, sizeof(payload)) !=
            PROSENJIT_IPC_OK ||
        retry_send_channel.count != 1u ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        retry_send_channel.waiter_count != 0u ||
        retry_send_channel.object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration) ||
        ipc_channel_receive(&retry_send_channel, received, sizeof(received),
                            &received_length) != PROSENJIT_IPC_OK ||
        received_length != sizeof(payload) ||
        ipc_channel_destroy(&retry_send_channel) != PROSENJIT_IPC_OK)
        goto ipc_handoff_fail;

    if (ipc_channel_init(&retry_revoke_channel) != PROSENJIT_IPC_OK ||
        ipc_channel_wait(&retry_revoke_channel, &cpl3_bootstrap_thread) !=
            PROSENJIT_IPC_OK ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED)
        goto ipc_handoff_fail;
    for (; reserved_count < PROS_WAIT_DEFERRED_QUEUE_CAPACITY;
         ++reserved_count) {
        if (thread_wait_worker_reserve(&reservations[reserved_count]) != 0)
            goto ipc_handoff_fail;
    }
    {
        uint32_t coordinator_state = PROS_WAIT_COORDINATOR_EMPTY;
        if (ipc_channel_revoke(&retry_revoke_channel) !=
                PROSENJIT_IPC_EBUSY ||
            retry_revoke_channel.waiter_count != 1u ||
            retry_revoke_channel.object.refcount != 2u ||
            thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_BLOCKED ||
            pros_wait_coordinator_read(
                &cpl3_bootstrap_thread.wait_registration.coordinator,
                cpl3_bootstrap_thread.wait_generation,
                &coordinator_state, 0, 0) != 0 ||
            coordinator_state != PROS_WAIT_COORDINATOR_PENDING)
            goto ipc_handoff_fail;
    }
    while (reserved_count != 0u) {
        uint32_t index = reserved_count - 1u;
        int cancel_rc;
        do {
            cancel_rc = thread_wait_worker_cancel_reservation(
                &reservations[index]);
        } while (cancel_rc == -4);
        if (cancel_rc != 0)
            goto ipc_handoff_fail;
        reserved_count = index;
    }
    if (ipc_channel_revoke(&retry_revoke_channel) != PROSENJIT_IPC_OK ||
        thread_schedule_preempt() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        retry_revoke_channel.waiter_count != 0u ||
        retry_revoke_channel.object.refcount != 1u ||
        !pros_wait_registration_idle(
            &cpl3_bootstrap_thread.wait_registration) ||
        ipc_channel_destroy(&retry_revoke_channel) != PROSENJIT_IPC_OK)
        goto ipc_handoff_fail;

    {
        static struct pros_ipc_channel timeout_channel;
        if (ipc_channel_init(&timeout_channel) != PROSENJIT_IPC_OK ||
            ipc_channel_wait_until(&timeout_channel, &cpl3_bootstrap_thread,
                                   timer_ticks()) != PROSENJIT_IPC_ETIMEDOUT ||
            timeout_channel.waiter_count != 0u ||
            timeout_channel.object.refcount != 1u ||
            cpl3_bootstrap_thread.wait_deadline_active != 0u ||
            cpl3_bootstrap_thread.wait_deadline_tick != 0u ||
            !pros_wait_registration_idle(
                &cpl3_bootstrap_thread.wait_registration) ||
            ipc_channel_destroy(&timeout_channel) != PROSENJIT_IPC_OK)
            goto ipc_handoff_fail;
    }

    serial_write("ProsenjitOS: coordinated IPC production signal/revoke worker handoff passed\n");
    serial_write("ProsenjitOS: coordinated IPC send/revoke queue-saturation retry passed\n");
    serial_write("ProsenjitOS: coordinated IPC immediate timeout registration passed\n");
    return;

ipc_handoff_fail:
    while (reserved_count != 0u) {
        uint32_t index = reserved_count - 1u;
        int cancel_rc;
        do {
            cancel_rc = thread_wait_worker_cancel_reservation(
                &reservations[index]);
        } while (cancel_rc == -4);
        if (cancel_rc != 0)
            break;
        reserved_count = index;
    }
    serial_write("ProsenjitOS: ERROR coordinated IPC production worker handoff regression failed\n");
    for (;;) __asm__ volatile ("cli; hlt");
}

/*
 * Exercise the guest-facing EVENT HANDLE ABI through a CPL3-shaped syscall
 * frame while running on the real owned kernel stack. The wait path performs
 * bounded usercopy from the mapped user data page; this is not a substitute
 * for a separate real-IRET guest fixture.
 */
static int kernel_windows_event_wait_syscall_selftest(void)
{
    struct pros_process *process = process_current();
    struct pros_thread *current = thread_current();
    uint64_t cpu_frame[5] = { 0u, 0x1Bu, 0u, 0x400000u, 0x23u };
    volatile uint64_t registers[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
    uint64_t handles[4] = { 0u, 0u, 0u, 0u };
    uint32_t handle_count = 0u;
    uint64_t clean_user_words[4] = { 0u, 0u, 0u, 0u };
    const uint32_t access =
        PROS_WIN_ACCESS_SYNCHRONIZE | PROS_WIN_ACCESS_EVENT_MODIFY_STATE;

    if (!process || !current || current->process != process ||
        current->state != PROS_THREAD_RUNNING)
        return -1;

    for (uint32_t i = 0u; i < 4u; ++i) {
        registers[0] = PROSENJIT_SYS_EVENT_CREATE;
        registers[5] = 0u; /* auto-reset */
        registers[4] = i == 1u || i >= 2u ? 1u : 0u;
        registers[3] = access;
        registers[2] = 0u;
        registers[1] = 0u;
        syscall_dispatch(registers, cpu_frame);
        handles[i] = registers[0];
        if (handles[i] == PROS_WIN_HANDLE_INVALID ||
            handles[i] == PROSENJIT_SYSCALL_EINVAL ||
            handles[i] == PROSENJIT_SYSCALL_ENOMEM ||
            handles[i] == PROSENJIT_SYSCALL_EIO ||
            handles[i] == PROSENJIT_SYSCALL_EPERM)
            goto fail;
        ++handle_count;
    }

    /* WaitAny must return the original array index, not queue order. */
    if (copy_to_user(&process->address_space, PROSENJIT_USER_TEST_VA,
            handles, 2u * sizeof(handles[0])) != 0)
        goto fail;
    registers[0] = PROSENJIT_SYS_HANDLE_WAIT;
    registers[5] = PROSENJIT_USER_TEST_VA;
    registers[4] = 2u;
    registers[3] = 0u;
    registers[2] = 0u;
    registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_WIN32_WAIT_OBJECT_0 + 1u)
        goto fail;

    /* Set/reset rights and zero-timeout behavior share the same HANDLE. */
    registers[0] = PROSENJIT_SYS_EVENT_SET;
    registers[5] = handles[0];
    registers[4] = registers[3] = registers[2] = registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_SYSCALL_OK)
        goto fail;
    if (copy_to_user(&process->address_space, PROSENJIT_USER_TEST_VA,
            handles, sizeof(handles[0])) != 0)
        goto fail;
    registers[0] = PROSENJIT_SYS_HANDLE_WAIT;
    registers[5] = PROSENJIT_USER_TEST_VA;
    registers[4] = 1u;
    registers[3] = 0u;
    registers[2] = 0u;
    registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_WIN32_WAIT_OBJECT_0)
        goto fail;

    registers[0] = PROSENJIT_SYS_EVENT_RESET;
    registers[5] = handles[0];
    registers[4] = registers[3] = registers[2] = registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_SYSCALL_OK)
        goto fail;
    registers[0] = PROSENJIT_SYS_HANDLE_WAIT;
    registers[5] = PROSENJIT_USER_TEST_VA;
    registers[4] = 1u;
    registers[3] = 0u;
    registers[2] = 0u;
    registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_WIN32_WAIT_TIMEOUT)
        goto fail;

    /* WaitAll consumes both auto-reset signals atomically. */
    if (copy_to_user(&process->address_space, PROSENJIT_USER_TEST_VA,
            &handles[2], 2u * sizeof(handles[0])) != 0)
        goto fail;
    registers[0] = PROSENJIT_SYS_HANDLE_WAIT;
    registers[5] = PROSENJIT_USER_TEST_VA;
    registers[4] = 2u;
    registers[3] = 1u;
    registers[2] = 0u;
    registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_WIN32_WAIT_OBJECT_0)
        goto fail;
    registers[0] = PROSENJIT_SYS_HANDLE_WAIT;
    registers[5] = PROSENJIT_USER_TEST_VA;
    registers[4] = 2u;
    registers[3] = 0u;
    registers[2] = 0u;
    registers[1] = 0u;
    syscall_dispatch(registers, cpu_frame);
    if (registers[0] != PROSENJIT_WIN32_WAIT_TIMEOUT)
        goto fail;

    for (uint32_t i = 0u; i < handle_count; ++i) {
        registers[0] = PROSENJIT_SYS_WIN_HANDLE_CLOSE;
        registers[5] = handles[i];
        registers[4] = registers[3] = registers[2] = registers[1] = 0u;
        syscall_dispatch(registers, cpu_frame);
        if (registers[0] != PROSENJIT_SYSCALL_OK)
            return -1;
    }
    if (copy_to_user(&process->address_space, PROSENJIT_USER_TEST_VA,
            clean_user_words, sizeof(clean_user_words)) != 0)
        return -1;
    return 0;

fail:
    for (uint32_t i = 0u; i < handle_count; ++i) {
        registers[0] = PROSENJIT_SYS_WIN_HANDLE_CLOSE;
        registers[5] = handles[i];
        registers[4] = registers[3] = registers[2] = registers[1] = 0u;
        syscall_dispatch(registers, cpu_frame);
    }
    (void)copy_to_user(&process->address_space, PROSENJIT_USER_TEST_VA,
        clean_user_words, sizeof(clean_user_words));
    return -1;
}

static void cpl3_bootstrap_user_thread_entry(void) {
    uint64_t rsp = 0u;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    uint64_t stack_base =
        (uint64_t)(uintptr_t)cpl3_bootstrap_thread.kernel_stack_base;
    uint64_t stack_size = cpl3_bootstrap_thread.kernel_stack_size;
    if (thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        cpl3_bootstrap_thread.continuation_kind !=
            PROS_THREAD_CONTINUATION_COOPERATIVE ||
        process_current() != cpl3_spawn_parent ||
        !cpl3_bootstrap_thread.kernel_stack_base ||
        stack_size != PROS_THREAD_KERNEL_STACK_SIZE ||
        stack_base > UINT64_MAX - stack_size ||
        rsp < stack_base || rsp >= stack_base + stack_size ||
        cpu_get_kernel_stack() != stack_base + stack_size) {
        serial_write("ProsenjitOS: ERROR bootstrap CPL3 thread stack ownership validation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (thread_scheduler_enable_preemption() != 0) {
        serial_write("ProsenjitOS: ERROR scheduler preemption enable rejected unowned bootstrap stack\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    kernel_event_worker_handoff_selftest();
    kernel_mixed_owner_waitset_selftest();
    kernel_mixed_owner_waitset_blocking_selftest();
    kernel_ipc_worker_handoff_selftest();
    if (kernel_windows_event_wait_syscall_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR Windows EVENT HANDLE wait syscall regression failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: Windows EVENT HANDLE create/set/reset/close/WaitAny/WaitAll syscall regressions passed\n");

    enter_user_mode(cpl3_bootstrap_user_entry,
                    cpl3_bootstrap_user_stack_top,
                    cpl3_bootstrap_user_handle);
    for (;;) __asm__ volatile ("cli; hlt");
}

/*
 * Called only from IRQ0 after the saved CS has been identified as CPL3.
 * This is a narrow boot-regression allow-list, not general user preemption:
 * the sole eligible thread is the VFS-spawned CPU-bound test child.
 */
int kernel_cpl3_timer_preemption_test_allowed(void) {
    struct pros_thread *current = thread_current();

    /*
     * Keep general CPL3 preemption fail-closed, but permit the one bounded
     * kernel service handoff when a retained deferred-completion token is
     * waiting. The worker is selected only while it is READY and queued.
     */
    if (thread_wait_worker_preemption_allowed(current)) {
        if (!current || !current->kernel_stack_base ||
            current->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE ||
            cpu_get_kernel_stack() !=
                (uint64_t)(uintptr_t)current->kernel_stack_base +
                    current->kernel_stack_size)
            return 0;
        return 1;
    }

    if (!cpl3_spawn_timer_preemption_armed ||
        !cpl3_spawn_child_thread ||
        current != cpl3_spawn_child_thread)
        return 0;

    if (!current->kernel_stack_base ||
        current->kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)current->kernel_stack_base +
                current->kernel_stack_size) {
        cpl3_spawn_timer_preemption_stack_error = 1u;
        return 0;
    }
    return 1;
}

static void cpl3_spawn_observe_timer_preemption(void) {
    const struct pros_interrupt_frame *frame;
    const struct pros_thread *worker = &cpl3_spawn_reap_worker;
    if (cpl3_spawn_timer_preemption_observed >= 3u ||
        !cpl3_spawn_child_thread ||
        thread_current() != worker ||
        worker->state != PROS_THREAD_RUNNING)
        return;

    frame = cpl3_spawn_child_thread->interrupt_frame;
    if (cpl3_spawn_child_thread->state == PROS_THREAD_READY &&
        cpl3_spawn_child_thread->interrupt_frame_kind ==
            PROS_INTERRUPT_FRAME_USER &&
        frame == &cpl3_spawn_child_thread->user_interrupt_frame_storage &&
        frame->cs == 0x1Bu && frame->user_ss == 0x23u &&
        frame->user_rsp != 0u && (frame->rflags & (1ULL << 9)) != 0u &&
        frame->rip >= cpl3_spawn_timer_spin_begin_va &&
        frame->rip < cpl3_spawn_timer_spin_end_va &&
        cpu_get_kernel_stack() ==
            (uint64_t)(uintptr_t)worker->kernel_stack_base +
                worker->kernel_stack_size) {
        uint64_t tick = timer_ticks();
        /* Count one observation per distinct timer tick, not per worker poll. */
        if (tick != cpl3_spawn_timer_preemption_last_tick) {
            ++cpl3_spawn_timer_preemption_observed;
            cpl3_spawn_timer_preemption_last_tick = tick;
        }
    }
}

static void cpl3_spawn_reap_worker_entry(void) {
    int32_t exit_code = -1;
    if (!cpl3_spawn_parent || !cpl3_spawn_child_pid ||
        process_current() != 0) {
        serial_write("ProsenjitOS: ERROR native spawn reap worker context invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    int wait_rc;
    do {
        cpl3_spawn_observe_timer_preemption();
        wait_rc = process_wait(cpl3_spawn_parent, cpl3_spawn_child_pid,
                               &exit_code);
        if (wait_rc == -2)
            __asm__ volatile ("pause");
    } while (wait_rc == -2);

    cpl3_spawn_timer_preemption_armed = 0u;
    if (wait_rc != 0 || exit_code != 37 ||
        process_lookup(cpl3_spawn_child_pid) != 0 ||
        cpl3_spawn_child->object.refcount != 0u ||
        cpl3_spawn_child->address_space.root != 0 ||
        cpl3_spawn_child_thread->state != PROS_THREAD_DEAD ||
        cpl3_spawn_child_thread->process != 0 ||
        cpl3_spawn_child_thread->kernel_stack_base != 0 ||
        cpl3_spawn_timer_preemption_observed < 3u ||
        cpl3_spawn_timer_preemption_stack_error != 0u) {
        serial_write("ProsenjitOS: ERROR scheduler-created CPL3 timer-preemption/exit/wait/reap failed rc=");
        serial_hex64((uint64_t)(int64_t)wait_rc);
        serial_write(" exit=");
        serial_hex64((uint64_t)(int64_t)exit_code);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (vfs_spawn_path_scheduler_test_cleanup() != PROS_VFS_OK) {
        serial_write("ProsenjitOS: ERROR VFS path-spawn fixture mount/provider cleanup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS-backed path spawn entered CPL3 and validated argc/argv\n");
    serial_write("ProsenjitOS: CPL3 timer preemption fairness passed across 3 distinct PIT ticks; USER frame, IF, and TSS RSP0 preserved\n");
    serial_write("ProsenjitOS: CPL3 process-exit syscall returned status 37\n");
    serial_write("ProsenjitOS: Phase 1 native process exit/wait/reap lifecycle passed\n");
    vga_write("ProsenjitOS: Phase 1 native CPL3 lifecycle passed", 0x0F);
    for (;;) __asm__ volatile ("cli; hlt");
}

void user_mode_test_complete(void) {
    serial_write("ProsenjitOS: CPL3 user-mode and IPC syscall test passed\n");
    vga_write("ProsenjitOS: CPL3 user mode online", 0x0F);

    static const char *const spawn_argv[] = {
        "/phase1-spawn", "scheduler-lifecycle"
    };
    static const char *const spawn_envp[] = { "PROS_PHASE1=1" };

    if (!cpl3_spawn_parent || !cpl3_spawn_elf_size ||
        process_current() != cpl3_spawn_parent) {
        serial_write("ProsenjitOS: ERROR bootstrap process context invalid before native spawn\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    int bootstrap_terminate_rc = thread_terminate_process(cpl3_spawn_parent);
    if (bootstrap_terminate_rc != 0) {
        serial_write("ProsenjitOS: ERROR bootstrap process thread termination before native spawn failed rc=");
        serial_hex64((uint64_t)(int64_t)bootstrap_terminate_rc);
        serial_write(" reason=");
        serial_hex64(thread_termination_debug_reason_read());
        serial_write(" tid=");
        serial_hex64(thread_termination_debug_tid_read());
        serial_write(" state=");
        serial_hex64(thread_termination_debug_state_read());
        serial_write(" owner=");
        serial_hex64(thread_termination_debug_owner_kind_read());
        serial_write(" frame_kind=");
        serial_hex64(thread_termination_debug_frame_kind_read());
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    process_set_current(0);
    if (process_current() != 0 ||
        thread_reap_process(cpl3_spawn_parent) != 0 ||
        process_lookup(cpl3_spawn_parent->pid) != cpl3_spawn_parent) {
        serial_write("ProsenjitOS: ERROR bootstrap process thread reap before native spawn failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: bootstrap process threads retired; clean scheduler handoff ready\n");

    /*
     * Allocate the reaper stack before the VFS fixture records resource
     * baselines; cleanup runs while this worker is still alive.
     */
    if (thread_init_kernel(&cpl3_spawn_reap_worker, 0xD102u,
            (uint64_t)(uintptr_t)cpl3_spawn_reap_worker_entry) != 0) {
        serial_write("ProsenjitOS: ERROR native CPL3 reap worker allocation failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    int spawn_rc = vfs_spawn_path_scheduler_test_prepare(
        cpl3_spawn_parent, cpl3_spawn_elf, cpl3_spawn_elf_size,
        spawn_argv, 2u, spawn_envp, 1u, &cpl3_spawn_child_pid);
    cpl3_spawn_child = process_lookup(cpl3_spawn_child_pid);
    cpl3_spawn_child_thread =
        process_owned_thread_lookup(cpl3_spawn_child_pid);
    uint64_t expected_child_entry =
        ((const struct boot_elf_header *)(uintptr_t)cpl3_spawn_elf)->entry;
    if (spawn_rc != PROS_VFS_OK || cpl3_spawn_child_pid == 0u ||
        !cpl3_spawn_child || !cpl3_spawn_child_thread ||
        cpl3_spawn_child->user_entry != expected_child_entry ||
        cpl3_spawn_child->parent != cpl3_spawn_parent ||
        cpl3_spawn_child->state != PROS_PROCESS_READY ||
        cpl3_spawn_child_thread->process != cpl3_spawn_child ||
        cpl3_spawn_child_thread->state != PROS_THREAD_READY ||
        cpl3_spawn_child_thread->interrupt_frame_kind !=
            PROS_INTERRUPT_FRAME_USER ||
        cpl3_spawn_child_thread->interrupt_frame !=
            &cpl3_spawn_child_thread->user_interrupt_frame_storage) {
        serial_write("ProsenjitOS: ERROR VFS path-backed CPL3 scheduler spawn setup failed rc=");
        serial_hex64((uint64_t)(int64_t)spawn_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS path-spawn rejection/snapshot/read/close-retry matrix passed\n");

    if (thread_enqueue(&cpl3_spawn_reap_worker) != 0) {
        serial_write("ProsenjitOS: ERROR native CPL3 reap worker setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    {
        uint64_t stack_base = (uint64_t)(uintptr_t)cpl3_spawn_reap_worker.kernel_stack_base;
        uint64_t stack_top = stack_base + cpl3_spawn_reap_worker.kernel_stack_size;
        serial_write("ProsenjitOS: scheduler context diag child_thread=");
        serial_hex64((uint64_t)(uintptr_t)cpl3_spawn_child_thread);
        serial_write(" child_rsp=");
        serial_hex64(cpl3_spawn_child_thread->context.rsp);
        serial_write(" reap_worker=");
        serial_hex64((uint64_t)(uintptr_t)&cpl3_spawn_reap_worker);
        serial_write(" reap_rsp=");
        serial_hex64(cpl3_spawn_reap_worker.context.rsp);
        serial_write(" reap_stack_base=");
        serial_hex64(stack_base);
        serial_write(" reap_stack_top=");
        serial_hex64(stack_top);
        serial_write("\n");
        if (!cpl3_spawn_reap_worker.kernel_stack_base ||
            cpl3_spawn_reap_worker.kernel_stack_size != PROS_THREAD_KERNEL_STACK_SIZE ||
            cpl3_spawn_reap_worker.context.rsp < stack_base + 144u ||
            cpl3_spawn_reap_worker.context.rsp > stack_top - 56u ||
            (cpl3_spawn_reap_worker.context.rsp & 7u) != 0u) {
            serial_write("ProsenjitOS: ERROR native reap worker saved context outside owned stack\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }

    /*
     * IRQs are still disabled in this syscall return path. Arm the narrow
     * CPL3 allow-list only after both child and reaper are on the run queue.
     */
    cpl3_spawn_timer_preemption_observed = 0u;
    cpl3_spawn_timer_preemption_stack_error = 0u;
    cpl3_spawn_timer_preemption_last_tick = 0u;
    cpl3_spawn_timer_preemption_armed = 1u;
    serial_write("ProsenjitOS: native CPL3 CPU-bound child and kernel reaper queued; scoped timer-preemption test armed\n");
    for (;;) __asm__ volatile ("sti; hlt");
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
        const char *failed_stage = "mount";

        if (volume->filesystem != PROS_FS_PROVIDER)
            continue;

        serial_write("ProsenjitOS: USB FAT32/exFAT provider partition; start LBA = ");
        serial_hex64(volume->partition.first_lba);
        serial_write("; sectors = ");
        serial_hex64(volume->partition.sector_count);
        serial_write("\n");

        failed_stage = "initial mount";
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;

        failed_stage = "create/open";
        rc = vfs_kernel_file_open(mount, path,
            PROS_VFS_O_READ | PROS_VFS_O_WRITE | PROS_VFS_O_CREATE, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        failed_stage = "write";
        rc = vfs_file_write(&file, payload,
                            (uint32_t)(sizeof(payload) - 1u), &written);
        if (rc != PROS_VFS_OK || written != sizeof(payload) - 1u)
            goto failed;
        failed_stage = "close-after-write";
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;

        failed_stage = "unmount-after-write";
        rc = pros_storage_unmount_volume(mount);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 0u;

        failed_stage = "remount";
        rc = pros_storage_mount_volume(volume, mount, 0u);
        if (rc != PROS_STORAGE_OK)
            goto failed;
        mount_active = 1u;
        failed_stage = "open-after-remount";
        rc = vfs_kernel_file_open(mount, path, PROS_VFS_O_READ, &file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 1u;
        failed_stage = "read-after-remount";
        rc = vfs_file_read(&file, readback,
                           (uint32_t)(sizeof(payload) - 1u), &read_bytes);
        if (rc != PROS_VFS_OK || read_bytes != sizeof(payload) - 1u)
            goto failed;
        failed_stage = "close-after-read";
        rc = vfs_file_close(&file);
        if (rc != PROS_VFS_OK)
            goto failed;
        file_open = 0u;
        failed_stage = "readback-compare";
        for (uint32_t j = 0u; j < sizeof(payload) - 1u; ++j)
            if (readback[j] != (uint8_t)payload[j]) {
                rc = PROS_STORAGE_EIO;
                goto failed;
            }

        failed_stage = "final-unmount";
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
        serial_write("ProsenjitOS: USB filesystem persistence stage failed: ");
        serial_write(failed_stage);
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

void kernel_main(uint32_t boot_magic, uint32_t boot_info,
                 uint32_t max_extended_leaf, uint32_t leaf8_eax,
                 uint32_t leaf1_edx) {
    uint8_t physical_bits = 0u;
    uint64_t physical_limit = 0u;

    struct pros_cpu_features boot_cpu_features;
    serial_init();
    if (pros_cpu_features_decode_leaf1_edx(leaf1_edx, &boot_cpu_features) != 0) {
        serial_write("ProsenjitOS: ERROR boot CPU feature snapshot decode failed\\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: boot CPU features MSR=");
    serial_hex64(boot_cpu_features.has_msr);
    serial_write(" PAE=");
    serial_hex64(boot_cpu_features.has_pae);
    serial_write(" APIC=");
    serial_hex64(boot_cpu_features.has_apic);
    serial_write(" (read-only capability snapshot)\\n");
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
        serial_write("ProsenjitOS: native Boot Protocol RSDP physical=");
        serial_hex64(boot_v1_view.header->acpi_rsdp_phys);
        serial_write(" size=");
        serial_hex64(boot_v1_view.header->acpi_rsdp_size);
        serial_write("\n");
        if (boot_v1_view.header->acpi_rsdp_phys != 0u) {
            uint64_t rsdp_physical = boot_v1_view.header->acpi_rsdp_phys;
            size_t rsdp_size = boot_v1_view.header->acpi_rsdp_size;
            if (rsdp_size >= 20u && rsdp_size <= sizeof(boot_acpi_rsdp_copy) &&
                rsdp_physical < 0x40000000ULL &&
                rsdp_size <= 0x40000000ULL - rsdp_physical) {
                const uint8_t *source =
                    (const uint8_t *)(uintptr_t)rsdp_physical;
                for (size_t i = 0u; i < rsdp_size; ++i)
                    boot_acpi_rsdp_copy[i] = source[i];
                if (pros_boot_v1_validate_rsdp(
                        boot_acpi_rsdp_copy, rsdp_size) == 0) {
                    boot_acpi_rsdp_copy_size = rsdp_size;
                    boot_acpi_rsdp_copy_status = 0;
                    serial_write("ProsenjitOS: native Boot Protocol ACPI RSDP copied before paging\n");
                } else {
                    boot_acpi_rsdp_copy_status = -4;
                    serial_write("ProsenjitOS: ERROR native Boot Protocol ACPI RSDP validation failed\n");
                }
            } else {
                boot_acpi_rsdp_copy_status = -1;
                serial_write("ProsenjitOS: ERROR native Boot Protocol ACPI RSDP range rejected\n");
            }
        }
    } else if (boot_magic == PROSENJIT_NATIVE_BOOT_MAGIC) {
        serial_write("ProsenjitOS: native bootloader handoff accepted\n");
    } else {
        serial_write("ProsenjitOS: Multiboot2/GRUB handoff accepted\n");
        /*
         * Preserve the RSDP before physical_memory_init()/paging_init()
         * replace the broad bootstrap map with a RAM-only direct map.
         */
        if (boot_info == 0u || (uint64_t)boot_info >= 0x40000000ULL) {
            boot_acpi_rsdp_copy_status = -1;
        } else {
            boot_acpi_rsdp_copy_status =
                pros_acpi_extract_rsdp_from_multiboot2(
                    (const void *)(uintptr_t)boot_info,
                    (size_t)(0x40000000ULL - (uint64_t)boot_info),
                    boot_acpi_rsdp_copy, sizeof(boot_acpi_rsdp_copy),
                    &boot_acpi_rsdp_copy_size);
        }
        serial_write("ProsenjitOS: Multiboot2 ACPI RSDP capture rc=");
        serial_hex64((uint64_t)(int64_t)boot_acpi_rsdp_copy_status);
        if (boot_acpi_rsdp_copy_status == 0) {
            serial_write(" size=");
            serial_hex64(boot_acpi_rsdp_copy_size);
            serial_write(" revision=");
            serial_hex64(boot_acpi_rsdp_copy[15]);
        }
        serial_write("\n");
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
        struct pros_acpi_madt firmware_madt;
        uint64_t acpi_root_physical = 0u;
        int acpi_rc;
        if (boot_magic == MULTIBOOT2_BOOT_MAGIC) {
            if (boot_acpi_rsdp_copy_status == 0) {
                acpi_rc = pros_acpi_discover_madt_from_rsdp(
                    boot_acpi_rsdp_copy, boot_acpi_rsdp_copy_size,
                    &firmware_madt);
            } else if (boot_acpi_rsdp_copy_status == -5) {
                /* Older GRUB implementations may omit the optional ACPI tag. */
                acpi_rc = pros_acpi_discover_madt(
                    &firmware_madt, &acpi_root_physical);
            } else {
                /* A malformed present tag must not be masked by a legacy scan. */
                acpi_rc = boot_acpi_rsdp_copy_status;
            }
        } else if (boot_magic == PROSENJIT_BOOT_V1_MAGIC &&
                   boot_acpi_rsdp_copy_status == 0) {
            acpi_rc = pros_acpi_discover_madt_from_rsdp(
                boot_acpi_rsdp_copy, boot_acpi_rsdp_copy_size,
                &firmware_madt);
        } else if (boot_magic == PROSENJIT_BOOT_V1_MAGIC &&
                   boot_acpi_rsdp_copy_status != -5) {
            /* A present but malformed native RSDP must not be masked by a scan. */
            acpi_rc = boot_acpi_rsdp_copy_status;
        } else {
            acpi_rc = pros_acpi_discover_madt(
                &firmware_madt, &acpi_root_physical);
        }
        if (acpi_rc == 0) {
            serial_write("ProsenjitOS: ACPI RSDP/RSDT-XSDT/MADT discovery passed; CPUs=");
            serial_hex64(firmware_madt.cpu_count);
            serial_write(" IOAPICs=");
            serial_hex64(firmware_madt.ioapic_count);
            serial_write(" LAPIC=");
            serial_hex64(firmware_madt.lapic_address);
            serial_write("\n");
        } else {
            serial_write("ProsenjitOS: ACPI MADT discovery unavailable; APIC/SMP remains disabled rc=");
            serial_hex64((uint64_t)(int64_t)acpi_rc);
            serial_write(" root=");
            serial_hex64(acpi_root_physical);
            serial_write("\n");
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

    /*
     * Final unregister must refuse to drop a process that still owns handles,
     * and its PID must remain reserved until the registry node is removed.
     */
    {
        struct pros_process unregister_guard;
        struct pros_process duplicate_pid_guard;
        struct pros_process pid_reuse_probe;
        struct pros_object unregister_object;
        uint64_t unregister_handle = PROSENJIT_HANDLE_INVALID;
        uint32_t unregister_slot;

        object_init(&unregister_object, PROS_OBJECT_FILE);
        if (process_create(&init_process, &unregister_guard, 13,
                           PROS_SECURITY_LIMITED) != 0 ||
            process_grant_handle(&unregister_guard, &unregister_object,
                                 PROSENJIT_CAP_READ, &unregister_handle) != 0 ||
            process_exit(&unregister_guard, 24) != 0 ||
            address_space_destroy(&unregister_guard.address_space) != 0) {
            serial_write("ProsenjitOS: ERROR unregister resource-guard setup failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        unregister_guard.state = PROS_PROCESS_DEAD;
        unregister_slot = (uint32_t)(unregister_handle & 0xFFu);
        if (process_unregister(&unregister_guard) == 0 ||
            unregister_guard.object.refcount != 1u ||
            unregister_object.refcount != 2u ||
            unregister_guard.handles.entries[unregister_slot].object !=
                &unregister_object ||
            process_create(&init_process, &duplicate_pid_guard, 13,
                           PROS_SECURITY_LIMITED) == 0) {
            serial_write("ProsenjitOS: ERROR unregister dropped owned handle or reused reserved PID\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (handle_close(&unregister_guard.handles, unregister_handle) != 0 ||
            unregister_object.refcount != 1u ||
            process_unregister(&unregister_guard) != 0 ||
            unregister_guard.object.refcount != 0u ||
            process_lookup(13) != 0 ||
            process_create(&init_process, &pid_reuse_probe, 13,
                           PROS_SECURITY_LIMITED) != 0 ||
            process_exit(&pid_reuse_probe, 25) != 0 ||
            process_wait(&init_process, 13, &waited_exit) != 0 ||
            waited_exit != 25) {
            serial_write("ProsenjitOS: ERROR final unregister/PID reuse recovery failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: process unregister resource/PID ownership guard passed\n");
    }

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
        process_exit(&lifecycle_parent, 13) != 0) {
        serial_write("ProsenjitOS: ERROR process resource cleanup setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /* A malformed handle slot must reject wait before any resource is released. */
    waited_exit = 99;
    lifecycle_parent.handles.entries[1].reserved = 1u;
    if (process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != -3 ||
        waited_exit != 99 || lifecycle_object.refcount != 2u ||
        lifecycle_parent.address_space.root == 0 ||
        lifecycle_parent.state != PROS_PROCESS_ZOMBIE) {
        serial_write("ProsenjitOS: ERROR handle-table reap preflight was not retry-safe\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    lifecycle_parent.handles.entries[1].reserved = 0u;

    /* A zombie address space still loaded in CR3 must also remain untouched. */
    if (address_space_switch(&lifecycle_parent.address_space) != 0 ||
        process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != -3 ||
        waited_exit != 99 || lifecycle_object.refcount != 2u ||
        lifecycle_parent.address_space.root == 0 ||
        lifecycle_parent.state != PROS_PROCESS_ZOMBIE ||
        address_space_switch(&init_process.address_space) != 0) {
        serial_write("ProsenjitOS: ERROR address-space reap preflight was not retry-safe\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (process_wait(&init_process, lifecycle_parent.pid, &waited_exit) != 0 ||
        waited_exit != 13 || lifecycle_object.refcount != 1 ||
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
    cpl3_spawn_parent = &init_process;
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
    if (thread_manager_init() != 0) {
        serial_write("ProsenjitOS: ERROR thread manager initialization failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: thread kernel self-test entering\n");
    int thread_selftest_rc = thread_kernel_selftest();
    serial_write("ProsenjitOS: thread kernel self-test returned\n");
    if (thread_selftest_rc != 0) {
        serial_write("ProsenjitOS: ERROR thread kernel self-test failed rc=");
        serial_hex64((uint64_t)(int64_t)thread_selftest_rc);
        serial_write("\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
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

    /* Process exit must terminate every owned thread before transactional reap. */
    struct pros_process thread_lifecycle_process;
    struct pros_thread thread_lifecycle;
    struct pros_thread thread_lifecycle_alias;
    void *alias_original_stack_base;
    uint64_t alias_original_stack_size;
    uint64_t alias_original_stack_pages[4];
    uint32_t alias_original_stack_slot;
    if (process_create(&init_process, &thread_lifecycle_process, 10,
                       PROS_SECURITY_LIMITED) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: process_create\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_init(&thread_lifecycle, &thread_lifecycle_process, 10,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: first thread_init\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_init(&thread_lifecycle_alias, &thread_lifecycle_process, 1010,
                    (uint64_t)(uintptr_t)scheduler_test_worker_entry) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: alias thread_init\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_set_state(&thread_lifecycle, PROS_THREAD_READY) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: thread_set_state\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_enqueue(&thread_lifecycle) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: thread_enqueue\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (process_exit(&thread_lifecycle_process, 21) != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: process_exit\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_state(&thread_lifecycle) != PROS_THREAD_DEAD ||
        thread_state(&thread_lifecycle_alias) != PROS_THREAD_DEAD) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: threads not DEAD\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    if (thread_has_runnable() != 1) {
        serial_write("ProsenjitOS: ERROR process-thread teardown: run queue state\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    alias_original_stack_base = thread_lifecycle_alias.kernel_stack_base;
    alias_original_stack_size = thread_lifecycle_alias.kernel_stack_size;
    alias_original_stack_slot = thread_lifecycle_alias.kernel_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        alias_original_stack_pages[i] = thread_lifecycle_alias.kernel_stack_pages[i];

    {
        uint64_t saved_rsp0 = cpu_get_kernel_stack();
        uint64_t dead_stack_top =
            (uint64_t)(uintptr_t)thread_lifecycle.kernel_stack_base +
            thread_lifecycle.kernel_stack_size;
        waited_exit = 99;
        if (!thread_lifecycle.kernel_stack_base ||
            cpu_set_kernel_stack(dead_stack_top) != 0 ||
            process_wait(&init_process, thread_lifecycle_process.pid,
                         &waited_exit) != -3 ||
            waited_exit != 99 ||
            thread_lifecycle_process.state != PROS_PROCESS_ZOMBIE ||
            thread_lifecycle_process.address_space.root == 0 ||
            thread_lifecycle.kernel_stack_base == 0 ||
            thread_reap_process(&thread_lifecycle_process) == 0 ||
            cpu_set_kernel_stack(saved_rsp0) != 0) {
            serial_write("ProsenjitOS: ERROR active TSS stack was not protected from process wait/reap\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }

    /*
     * Simulate corrupted duplicate stack ownership across two dead records.
     * The process-wide preflight must reject before either registry node or
     * physical stack allocation is changed; after restoring the second
     * record's original allocation, the same zombie must be reapable.
     */
    thread_lifecycle_alias.kernel_stack_base = thread_lifecycle.kernel_stack_base;
    thread_lifecycle_alias.kernel_stack_size = thread_lifecycle.kernel_stack_size;
    thread_lifecycle_alias.kernel_stack_slot = thread_lifecycle.kernel_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        thread_lifecycle_alias.kernel_stack_pages[i] = thread_lifecycle.kernel_stack_pages[i];
    struct pros_thread *lifecycle_registry_next = thread_lifecycle.registry_next;
    struct pros_thread *alias_registry_next = thread_lifecycle_alias.registry_next;
    waited_exit = 99;
    if (process_wait(&init_process, thread_lifecycle_process.pid,
                     &waited_exit) != -3 ||
        waited_exit != 99 ||
        thread_lifecycle_process.state != PROS_PROCESS_ZOMBIE ||
        thread_lifecycle_process.address_space.root == 0 ||
        thread_lifecycle.kernel_stack_base == 0 ||
        thread_lifecycle_alias.kernel_stack_base != thread_lifecycle.kernel_stack_base ||
        thread_lifecycle.registry_next != lifecycle_registry_next ||
        thread_lifecycle_alias.registry_next != alias_registry_next ||
        thread_reap_process(&thread_lifecycle_process) == 0) {
        serial_write("ProsenjitOS: ERROR duplicate kernel-stack ownership mutated process reap\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    thread_lifecycle_alias.kernel_stack_base = alias_original_stack_base;
    thread_lifecycle_alias.kernel_stack_size = alias_original_stack_size;
    thread_lifecycle_alias.kernel_stack_slot = alias_original_stack_slot;
    for (uint32_t i = 0; i < 4u; ++i)
        thread_lifecycle_alias.kernel_stack_pages[i] = alias_original_stack_pages[i];

    if (process_wait(&init_process, thread_lifecycle_process.pid, &waited_exit) != 0 ||
        waited_exit != 21 || thread_lifecycle_process.address_space.root != 0 ||
        thread_lifecycle.kernel_stack_base != 0 ||
        thread_lifecycle.kernel_stack_size != 0 ||
        thread_lifecycle_alias.kernel_stack_base != 0 ||
        thread_lifecycle_alias.kernel_stack_size != 0 ||
        thread_lifecycle.registry_next != 0 ||
        thread_lifecycle_alias.registry_next != 0) {
        serial_write("ProsenjitOS: ERROR process-thread teardown regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process-thread stack reap regression passed\n");
    serial_write("ProsenjitOS: duplicate stack ownership reap preflight regression passed\n");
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
        if (thread_register_ipc_wait(&ipc_exit_thread,
                                     &ipc_exit_channel) != 0) {
            serial_write("ProsenjitOS: ERROR IPC waiter typed registration failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        ipc_exit_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
        ipc_exit_channel.waiters[0] =
            pros_wait_registration_find_link(
                &ipc_exit_thread.wait_registration, PROS_THREAD_WAIT_IPC,
                &ipc_exit_channel);
        ipc_exit_channel.waiter_count = 1u;

        /* Corrupt waiter bounds must reject exit without changing process/thread state. */
        ipc_exit_channel.waiter_count = PROSENJIT_IPC_CAPACITY + 1u;
        if (process_exit(&ipc_exit_process, 22) == 0 ||
            process_state(&ipc_exit_process) != PROS_PROCESS_READY ||
            thread_state(&ipc_exit_thread) != PROS_THREAD_BLOCKED ||
            ipc_exit_thread.wait_channel != &ipc_exit_channel ||
            ipc_exit_channel.waiters[0] != pros_wait_registration_find_link(
                &ipc_exit_thread.wait_registration, PROS_THREAD_WAIT_IPC,
                &ipc_exit_channel)) {
            serial_write("ProsenjitOS: ERROR invalid IPC waiter preflight mutated process state\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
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
    struct pros_ipc_channel ipc_wait_test;
    if (!init_thread.kernel_stack_base || !worker_thread.kernel_stack_base ||
        init_thread.kernel_stack_size < sizeof(struct pros_interrupt_frame) ||
        worker_thread.kernel_stack_size < sizeof(struct pros_interrupt_frame)) {
        serial_write("ProsenjitOS: ERROR scheduler self-test stacks unavailable\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    struct pros_interrupt_frame *scheduler_init_frame =
        (struct pros_interrupt_frame *)(uintptr_t)(
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size - sizeof(struct pros_interrupt_frame));
    struct pros_interrupt_frame *scheduler_worker_frame =
        (struct pros_interrupt_frame *)(uintptr_t)(
            (uint64_t)(uintptr_t)worker_thread.kernel_stack_base +
            worker_thread.kernel_stack_size - sizeof(struct pros_interrupt_frame));
    *scheduler_init_frame = (struct pros_interrupt_frame){0};
    *scheduler_worker_frame = (struct pros_interrupt_frame){0};
    scheduler_init_frame->rax = PROSENJIT_SYSCALL_INTERNAL_BLOCK;
    scheduler_init_frame->rip = 0x1002;
    scheduler_init_frame->cs = 0x1B;
    scheduler_init_frame->rflags = 0x202;
    scheduler_init_frame->user_rsp = PROSENJIT_USER_STACK_TOP;
    scheduler_init_frame->user_ss = 0x23;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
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
    init_thread.interrupt_frame = scheduler_init_frame;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR kernel-frame IPC wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    scheduler_init_frame->user_ss = 0x08;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR malformed user-frame wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame->user_ss = 0x23;
    scheduler_init_frame->rflags = 0x3202;
    if (thread_wake(&init_thread) == 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED) {
        serial_write("ProsenjitOS: ERROR privileged user RFLAGS wakeup was accepted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    scheduler_init_frame->rflags = 0x202;

    /*
     * Model a sender winning after waiter registration but before the
     * scheduler has saved this syscall's frame. The stale frame is invalidated,
     * so the first wake must leave the waiter queued for the scheduler retry.
     */
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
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

#define EARLY_WAKE_FAIL(label) do { serial_write("ProsenjitOS: ERROR IPC early-wakeup stage: " label "\n"); for (;;) __asm__ volatile ("cli; hlt"); } while (0)
    if (thread_scheduler_selftest_capture_wait_frame(
            &init_thread, scheduler_init_frame,
            PROS_INTERRUPT_FRAME_USER) != 0)
        EARLY_WAKE_FAIL("owned USER frame capture/retry failed");
    if (thread_current() != &init_thread)
        EARLY_WAKE_FAIL("self-test unexpectedly dispatched a successor");
    if (thread_state(&init_thread) != PROS_THREAD_READY)
        EARLY_WAKE_FAIL("init not READY after retry");
    if (init_thread.wait_channel != 0 ||
        init_thread.wait_kind != PROS_THREAD_WAIT_NONE ||
        init_thread.wait_ops != 0)
        EARLY_WAKE_FAIL("wait owner metadata not retired");
    if (init_thread.blocked_syscall != 0)
        EARLY_WAKE_FAIL("blocked syscall not cleared");
    if (init_thread.interrupt_frame != &init_thread.user_interrupt_frame_storage ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
        init_thread.interrupt_frame == scheduler_init_frame)
        EARLY_WAKE_FAIL("fresh USER frame not published");
    if (scheduler_init_frame->rax != PROSENJIT_SYSCALL_INTERNAL_BLOCK ||
        scheduler_init_frame->rip != 0x1002)
        EARLY_WAKE_FAIL("stale source frame modified");
    if (init_thread.interrupt_frame->rax != PROSENJIT_SYS_IPC_RECEIVE ||
        init_thread.interrupt_frame->rip != 0x1000 ||
        init_thread.interrupt_frame->user_rsp != PROSENJIT_USER_STACK_TOP ||
        init_thread.interrupt_frame->user_ss != 0x23)
        EARLY_WAKE_FAIL("fresh USER frame not repaired");
    if (ipc_wait_test.waiter_count != 0 ||
        ipc_channel_count(&ipc_wait_test) != 1)
        EARLY_WAKE_FAIL("IPC queue/message state not preserved");
    if (!thread_is_queued(&init_thread) ||
        thread_remove_queued(&init_thread) != 0)
        EARLY_WAKE_FAIL("retry-ready thread could not be removed from run queue");
    init_thread.state = PROS_THREAD_RUNNING;
    if (thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING)
        EARLY_WAKE_FAIL("bootstrap test context was not preserved");
#undef EARLY_WAKE_FAIL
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
     * Cancellation atomically detaches the channel waiter and retires its
     * typed owner metadata. The scheduler still owns the blocked-thread
     * transition, so a generic wake must now safely resume the continuation.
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
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_INTERRUPT_FRAME;
    init_thread.blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;
    if (ipc_channel_wait(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        ipc_wait_test.waiter_count != 1 ||
        ipc_channel_cancel_waiter(&ipc_wait_test, &init_thread) != PROSENJIT_IPC_OK ||
        ipc_wait_test.waiter_count != 0 ||
        thread_state(&init_thread) != PROS_THREAD_BLOCKED ||
        init_thread.wait_kind != PROS_THREAD_WAIT_NONE ||
        init_thread.wait_channel != 0 || init_thread.wait_ops != 0 ||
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
        thread_current() != &worker_thread) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation wake recovery regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    /*
     * This boot test exercises logical queue ordering, not a real restore.
     * Temporarily model the queued USER waiter as a first-run cooperative
     * candidate for the second selection, then restore its IRET ownership.
     * The dispatch filter itself is tested against both continuation classes.
     */
    struct pros_interrupt_frame *saved_user_frame = init_thread.interrupt_frame;
    uint32_t saved_user_frame_kind = init_thread.interrupt_frame_kind;
    uint32_t saved_continuation_kind = init_thread.continuation_kind;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.continuation_kind =
        PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    if (thread_schedule() != 0 ||
        thread_current() != &init_thread ||
        thread_state(&init_thread) != PROS_THREAD_RUNNING) {
        serial_write("ProsenjitOS: ERROR IPC waiter cancellation wake recovery regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    init_thread.interrupt_frame = saved_user_frame;
    init_thread.interrupt_frame_kind = saved_user_frame_kind;
    init_thread.continuation_kind = saved_continuation_kind;
    serial_write("ProsenjitOS: IPC waiter cancellation and wake recovery regression passed\n");

    /* Regression guard for owned interrupt-frame capture without bootstrap dispatch. */
    scheduler_init_frame->rax = 0x1111111111111111ULL;
    scheduler_init_frame->rip = 0xAAAAAAAAAAAAAAAAULL;
    scheduler_init_frame->cs = 0x08;
    scheduler_init_frame->rflags = 0x202;
    scheduler_worker_frame->rax = 0x2222222222222222ULL;
    scheduler_worker_frame->rip = 0xBBBBBBBBBBBBBBBBULL;
    scheduler_worker_frame->cs = 0x08;
    scheduler_worker_frame->rflags = 0x202;
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    worker_thread.interrupt_frame = 0;
    worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    worker_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    if (thread_scheduler_selftest_capture_wait_frame(
            &init_thread, scheduler_init_frame,
            PROS_INTERRUPT_FRAME_KERNEL) != 0 ||
        thread_scheduler_selftest_capture_wait_frame(
            &worker_thread, scheduler_worker_frame,
            PROS_INTERRUPT_FRAME_KERNEL) != 0 ||
        thread_current() != &init_thread ||
        init_thread.interrupt_frame != scheduler_init_frame ||
        init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        worker_thread.interrupt_frame != scheduler_worker_frame ||
        worker_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_KERNEL ||
        scheduler_init_frame->rax != 0x1111111111111111ULL ||
        scheduler_init_frame->rip != 0xAAAAAAAAAAAAAAAAULL ||
        scheduler_worker_frame->rax != 0x2222222222222222ULL ||
        scheduler_worker_frame->rip != 0xBBBBBBBBBBBBBBBBULL ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)init_thread.kernel_stack_base +
            init_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR interrupt-frame capture/ownership regression failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * These frames are synthetic fixtures, not resumable execution contexts.
     * Clear them before the live CPL3 timer-preemption test, which exercises
     * the actual IRQ scheduler handoff and TSS RSP0 transition.
     */
    init_thread.interrupt_frame = 0;
    init_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    init_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    worker_thread.interrupt_frame = 0;
    worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    worker_thread.continuation_kind = PROS_THREAD_CONTINUATION_FIRST_RUN_COOPERATIVE;
    *scheduler_init_frame = (struct pros_interrupt_frame){0};
    *scheduler_worker_frame = (struct pros_interrupt_frame){0};
    serial_write("ProsenjitOS: synthetic scheduler frame poison values cleared before live timer scheduling\n");
    serial_write("ProsenjitOS: interrupt-frame capture and ownership regression passed\n");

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
    {
        int object_test_rc = object_selftest();
        if (object_test_rc != 0) {
            serial_write("ProsenjitOS: ERROR native object/handle lifecycle self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)object_test_rc);
            serial_write("\\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: native object/handle lifecycle self-test passed\n");
    serial_write("ProsenjitOS: object-wide capability revocation self-test passed\n");
    {
        int ipc_test_rc = ipc_channel_selftest();
        if (ipc_test_rc != 0) {
            serial_write("ProsenjitOS: ERROR IPC channel owner-lifecycle self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)ipc_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: IPC channel owner-lifecycle self-test passed\n");
    serial_write("ProsenjitOS: revoked IPC channel teardown self-test passed\n");
    {
        int process_test_rc = process_selftest();
        if (process_test_rc != 0) {
            serial_write("ProsenjitOS: ERROR process lifecycle self-test failed rc=");
            serial_hex64((uint64_t)(int64_t)process_test_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: process lifecycle self-test passed\n");
    serial_write("ProsenjitOS: process lifecycle and VFS provider-close retry self-test passed\n");
    serial_write("ProsenjitOS: process capability revocation self-test passed\n");
    if (process_spawn_path_contract_selftest() != 0) {
        serial_write("ProsenjitOS: ERROR VFS path-spawn contract self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: VFS path-spawn contract self-test passed\\n");
    serial_write("ProsenjitOS: process root-mount inheritance/reap self-test passed\n");
    if (process_lookup(init_process.pid) != &init_process ||
        process_current() != &init_process ||
        process_state(&init_process) != PROS_PROCESS_RUNNING) {
        serial_write("ProsenjitOS: ERROR process self-test damaged live manager state\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: process self-test preserved live manager state\n");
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
    {
        int linux_vfs_description_rc = pros_linux_vfs_description_selftest();
        if (linux_vfs_description_rc != PROS_VFS_OK) {
            serial_write("ProsenjitOS: ERROR Linux VFS open-file-description self-test rc=");
            serial_hex64((uint64_t)(int64_t)linux_vfs_description_rc);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
    }
    serial_write("ProsenjitOS: Linux VFS open-file-description lifecycle self-test passed\n");
    serial_write("ProsenjitOS: VFS 64-bit file I/O self-test passed\n");
    if (pros_storage_selftest() != PROS_STORAGE_OK) {
        serial_write("ProsenjitOS: ERROR storage volume discovery self-test failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    serial_write("ProsenjitOS: storage volume discovery self-test passed\n");
    {
        uintptr_t bootstrap_rsp;
        uintptr_t bootstrap_bottom = (uintptr_t)stack_bottom;
        uintptr_t bootstrap_top = (uintptr_t)stack_top;
        __asm__ volatile ("mov %%rsp, %0" : "=r"(bootstrap_rsp) : : "memory");
        if (bootstrap_top <= bootstrap_bottom ||
            bootstrap_rsp < bootstrap_bottom ||
            bootstrap_rsp >= bootstrap_top ||
            bootstrap_rsp - bootstrap_bottom < 32768u) {
            serial_write("ProsenjitOS: ERROR bootstrap stack headroom below 32 KiB before ProsenjitFS self-test\n");
            serial_write("ProsenjitOS: bootstrap rsp=");
            serial_hex64((uint64_t)bootstrap_rsp);
            serial_write(" bottom=");
            serial_hex64((uint64_t)bootstrap_bottom);
            serial_write(" top=");
            serial_hex64((uint64_t)bootstrap_top);
            serial_write("\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: bootstrap stack headroom verified before ProsenjitFS self-test\n");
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
        native_rc = vfs_kernel_file_open(&native_fs.mount,
                                          "/native-persist.bin",
                                          PROS_VFS_O_WRITE | PROS_VFS_O_CREATE,
                                          &native_file);
        if (native_rc != PROS_VFS_OK) {
            int create_rc = native_rc;
            serial_write("ProsenjitOS: native persistence create returned VFS rc=");
            serial_hex64((uint64_t)(int64_t)create_rc);
            serial_write("\n");
            /* Read-only post-failure snapshot: distinguish provider metadata
             * layout/bitmap state from a transient block-device read failure. */
            serial_write("ProsenjitOS: PFS layout total=");
            serial_hex64(native_fs.sb.total_blocks);
            serial_write(" data_start=");
            serial_hex64(native_fs.sb.data_start);
            serial_write(" inode_count=");
            serial_hex64(native_fs.sb.inode_count);
            serial_write(" block_bitmap=");
            serial_hex64(native_fs.sb.block_bitmap_start);
            serial_write(" inode_bitmap=");
            serial_hex64(native_fs.sb.inode_bitmap_start);
            serial_write(" inode_table=");
            serial_hex64(native_fs.sb.inode_table_start);
            serial_write("\n");
            native_rc = block_device_read(&native_partition_view.device,
                native_fs.sb.inode_bitmap_start, 1u, sector);
            serial_write("ProsenjitOS: PFS inode bitmap read rc=");
            serial_hex64((uint64_t)(int64_t)native_rc);
            if (native_rc == PROS_BLOCK_OK) {
                serial_write(" first_byte=");
                serial_hex64(sector[0]);
            }
            serial_write("\n");
            native_rc = block_device_read(&native_partition_view.device,
                native_fs.sb.block_bitmap_start, 1u, sector);
            serial_write("ProsenjitOS: PFS block bitmap read rc=");
            serial_hex64((uint64_t)(int64_t)native_rc);
            if (native_rc == PROS_BLOCK_OK) {
                serial_write(" bytes0_8=");
                for (uint32_t i = 0u; i < 9u; ++i) {
                    serial_hex64(sector[i]);
                    serial_write(" ");
                }
            }
            serial_write("\n");
            native_rc = block_device_read(&native_partition_view.device,
                native_fs.sb.inode_table_start, 1u, sector);
            serial_write("ProsenjitOS: PFS inode table read rc=");
            serial_hex64((uint64_t)(int64_t)native_rc);
            if (native_rc == PROS_BLOCK_OK) {
                serial_write(" first_inode_type=");
                serial_hex64(sector[0]);
            }
            serial_write("\n");
            native_rc = block_device_read(&native_partition_view.device,
                native_fs.sb.data_start, 1u, sector);
            serial_write("ProsenjitOS: PFS root directory-index read rc=");
            serial_hex64((uint64_t)(int64_t)native_rc);
            if (native_rc == PROS_BLOCK_OK) {
                serial_write(" magic=");
                for (uint32_t i = 0u; i < 4u; ++i) {
                    serial_hex64(sector[i]);
                    serial_write(" ");
                }
            }
            serial_write("\n");
            (void)prosenjitfs_unmount(&native_fs);
            native_storage_fail("native persistence file create", create_rc);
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
    uint64_t spin_begin = (uint64_t)(uintptr_t)user_spawn_timer_spin_begin;
    uint64_t spin_end = (uint64_t)(uintptr_t)user_spawn_timer_spin_end;
    if (spin_begin < user_text_start || spin_end <= spin_begin ||
        spin_end > user_text_end) {
        serial_write("ProsenjitOS: ERROR CPL3 timer-preemption fixture symbol range invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    cpl3_spawn_timer_spin_begin_va = PROSENJIT_USER_CODE_VA +
                                      (spin_begin - user_text_start);
    cpl3_spawn_timer_spin_end_va = PROSENJIT_USER_CODE_VA +
                                    (spin_end - user_text_start);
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

    /* Build a second ELF view whose entry is the finite process-exit test. */
    uint64_t spawn_entry_address =
        (uint64_t)(uintptr_t)user_spawn_lifecycle_test_entry;
    if (spawn_entry_address < user_text_start ||
        spawn_entry_address - user_text_start >= user_text_size ||
        boot_elf_offset + user_text_size > sizeof(cpl3_spawn_elf)) {
        serial_write("ProsenjitOS: ERROR native spawn ELF entry/layout invalid\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    cpl3_spawn_elf_size = boot_elf_offset + user_text_size;
    for (uint64_t i = 0; i < cpl3_spawn_elf_size; ++i)
        cpl3_spawn_elf[i] = boot_user_elf[i];
    struct boot_elf_header *spawn_header =
        (struct boot_elf_header *)(uintptr_t)cpl3_spawn_elf;
    spawn_header->entry = PROSENJIT_USER_CODE_VA +
                          (spawn_entry_address - user_text_start);
    cpl3_spawn_child_pid = 0u;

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
    /*
     * Exercise native spawn prepare/publish and rollback on the same ELF
     * image, without scheduling the child yet. CPL3 execution is tested
     * separately; this verifies publication and cleanup invariants.
     */
    {
        static struct pros_process spawn_probe;
        static struct pros_thread spawn_probe_thread;
        static struct pros_process spawn_failure_probe;
        static struct pros_thread spawn_failure_thread;
        struct pros_file_admission_record spawn_admission;
        int32_t spawn_exit_code = -1;
        if (kernel_test_admit_embedded_image(
                boot_user_elf, boot_elf_offset + user_text_size,
                &spawn_admission) != 0 ||
            process_owned_spawn_selftest(
                &init_process, boot_user_elf,
                boot_elf_offset + user_text_size, &spawn_admission) != 0) {
            serial_write("ProsenjitOS: ERROR native spawn admission fixture failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        int owned_lifecycle_rc = process_owned_spawn_lifecycle_selftest(
            &init_process, boot_user_elf,
            boot_elf_offset + user_text_size, &spawn_admission,
            elf_argv, 2u, elf_envp, 1u);
        if (owned_lifecycle_rc != 0) {
            serial_write("ProsenjitOS: ERROR retained process/thread Windows HANDLE lifecycle rc=");
            serial_hex64((uint64_t)(int64_t)owned_lifecycle_rc);
            serial_write("\\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        serial_write("ProsenjitOS: retained process/thread Windows HANDLE lifecycle regression passed\n");

        if (process_spawn(&init_process, &spawn_probe, &spawn_probe_thread,
                          0xD001u, 0xD001u, PROS_SECURITY_LIMITED,
                          boot_user_elf, boot_elf_offset + user_text_size,
                          &spawn_admission, elf_argv, 2u, elf_envp, 1u) != 0 ||
            process_lookup(0xD001u) != &spawn_probe ||
            process_state(&spawn_probe) != PROS_PROCESS_READY ||
            thread_state(&spawn_probe_thread) != PROS_THREAD_READY ||
            spawn_probe_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER ||
            spawn_probe_thread.interrupt_frame !=
                &spawn_probe_thread.user_interrupt_frame_storage ||
            spawn_probe_thread.interrupt_frame->rip != spawn_probe.user_entry ||
            spawn_probe_thread.interrupt_frame->cs != 0x1Bu ||
            spawn_probe_thread.interrupt_frame->user_ss != 0x23u ||
            spawn_probe_thread.interrupt_frame->rflags != 0x202u ||
            process_exit(&spawn_probe, 42) != 0 ||
            process_wait(&init_process, 0xD001u, &spawn_exit_code) != 0 ||
            spawn_exit_code != 42 ||
            process_lookup(0xD001u) != 0 ||
            spawn_probe.address_space.root != 0 ||
            spawn_probe_thread.kernel_stack_base != 0) {
            serial_write("ProsenjitOS: ERROR native spawn prepare/publish/reap regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        static const uint8_t invalid_elf[] = { 0u };
        struct pros_file_admission_record invalid_admission;
        if (kernel_test_admit_embedded_image(
                invalid_elf, sizeof(invalid_elf), &invalid_admission) != 0 ||
            process_spawn(&init_process, &spawn_failure_probe,
                          &spawn_failure_thread, 0xD002u, 0xD002u,
                          PROS_SECURITY_LIMITED, invalid_elf,
                          sizeof(invalid_elf), &invalid_admission,
                          elf_argv, 2u, elf_envp, 1u) == 0 ||
            process_lookup(0xD002u) != 0 ||
            spawn_failure_probe.object.refcount != 0u ||
            spawn_failure_probe.address_space.root != 0 ||
            spawn_failure_probe.state != PROS_PROCESS_DEAD ||
            spawn_failure_thread.registry_next != 0 ||
            spawn_failure_thread.kernel_stack_base != 0) {
            serial_write("ProsenjitOS: ERROR native spawn rollback visibility/resource regression failed\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }

        /*
         * A valid admission record is bound to the exact image digest.
         * Reusing it for altered bytes must fail before process construction.
         */
        {
            static struct pros_process digest_probe;
            static struct pros_thread digest_probe_thread;
            struct pros_file_admission_record mismatched = spawn_admission;
            mismatched.sha256[0] ^= 0x80u;
            if (process_spawn(&init_process, &digest_probe,
                              &digest_probe_thread, 0xD003u, 0xD003u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size, &mismatched,
                              elf_argv, 2u, elf_envp, 1u) == 0 ||
                process_lookup(0xD003u) != 0 ||
                digest_probe.object.refcount != 0u ||
                digest_probe.address_space.root != 0 ||
                digest_probe_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn admission digest-binding regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }

        /*
         * Explicit local deny evidence must be enforced before ELF mapping
         * and must leave no published process or owned resources.
         */
        {
            static struct pros_process blocked_probe;
            static struct pros_thread blocked_probe_thread;
            const struct pros_file_security_metadata denied_metadata = {
                .format_valid = 1u,
                .local_denied = 1u,
                .reputation = PROS_FILE_REPUTATION_CLEAN,
                .provenance_known = 1u
            };
            struct pros_file_admission_record denied_admission;
            if (kernel_test_admit_image_with_metadata(
                    boot_user_elf, boot_elf_offset + user_text_size,
                    &denied_metadata, &denied_admission) != 0 ||
                denied_admission.security.action != PROS_FILE_BLOCK ||
                process_spawn(&init_process, &blocked_probe,
                              &blocked_probe_thread, 0xD004u, 0xD004u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &denied_admission, elf_argv, 2u, elf_envp, 1u) == 0 ||
                process_lookup(0xD004u) != 0 ||
                blocked_probe.object.refcount != 0u ||
                blocked_probe.address_space.root != 0 ||
                blocked_probe.state != PROS_PROCESS_DEAD ||
                blocked_probe_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn blocked-admission rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        /*
         * Inject a one-shot failure after each prepared ownership boundary.
         * Every attempt must roll back its address space, thread record,
         * kernel stack and (when already queued) run-queue membership.
         */
        {
            static struct pros_process fault_processes[8];
            static struct pros_thread fault_threads[8];
            for (uint32_t stage = 1u; stage <= 7u; ++stage) {
                uint64_t fault_pid = 0xD100u + stage;
                process_spawn_test_fail_once(
                    (enum pros_process_spawn_test_failpoint)stage);
                int spawn_rc = process_spawn(
                    &init_process, &fault_processes[stage],
                    &fault_threads[stage], fault_pid, fault_pid,
                    PROS_SECURITY_LIMITED, boot_user_elf,
                    boot_elf_offset + user_text_size, &spawn_admission,
                    elf_argv, 2u, elf_envp, 1u);
                if (spawn_rc == 0 || process_lookup(fault_pid) != 0 ||
                    fault_processes[stage].object.refcount != 0u ||
                    fault_processes[stage].address_space.root != 0 ||
                    fault_processes[stage].state != PROS_PROCESS_DEAD ||
                    fault_threads[stage].registry_next != 0 ||
                    fault_threads[stage].process != 0 ||
                    fault_threads[stage].kernel_stack_base != 0 ||
                    fault_threads[stage].interrupt_frame != 0 ||
                    fault_threads[stage].next != 0 ||
                    fault_threads[stage].prev != 0) {
                    serial_write("ProsenjitOS: ERROR native spawn stage-failure rollback regression failed\n");
                    for (;;) __asm__ volatile ("cli; hlt");
                }
            }
        }
        /*
         * Fail immediately after the first PT_LOAD page is mapped. This
         * exercises partial image-map rollback before user-stack creation.
         */
        {
            static struct pros_process image_map_fail_process;
            static struct pros_thread image_map_fail_thread;
            pros_elf_test_fail_after_first_image_page_once();
            if (process_spawn(&init_process, &image_map_fail_process,
                              &image_map_fail_thread, 0xD007u, 0xD007u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD007u) != 0 ||
                image_map_fail_process.object.refcount != 0u ||
                image_map_fail_process.address_space.root != 0 ||
                image_map_fail_process.state != PROS_PROCESS_DEAD ||
                image_map_fail_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn PT_LOAD partial-mapping rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: native spawn PT_LOAD partial-mapping rollback regression passed\n");

        /*
         * Force the ELF user-stack page allocation to fail after PT_LOAD
         * mappings exist. The loader must unmap/free every partial image page.
         */
        {
            static struct pros_process elf_stack_fail_process;
            static struct pros_thread elf_stack_fail_thread;
            pros_elf_test_fail_stack_allocation_once();
            if (process_spawn(&init_process, &elf_stack_fail_process,
                              &elf_stack_fail_thread, 0xD005u, 0xD005u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD005u) != 0 ||
                elf_stack_fail_process.object.refcount != 0u ||
                elf_stack_fail_process.address_space.root != 0 ||
                elf_stack_fail_process.state != PROS_PROCESS_DEAD ||
                elf_stack_fail_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn ELF stack-allocation rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }

        /*
         * Force the initial thread's guarded kernel-stack allocation to fail
         * after the ELF image and user stack have been mapped.
         */
        {
            static struct pros_process kernel_stack_fail_process;
            static struct pros_thread kernel_stack_fail_thread;
            thread_test_fail_kernel_stack_allocation_once();
            if (process_spawn(&init_process, &kernel_stack_fail_process,
                              &kernel_stack_fail_thread, 0xD006u, 0xD006u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD006u) != 0 ||
                kernel_stack_fail_process.object.refcount != 0u ||
                kernel_stack_fail_process.address_space.root != 0 ||
                kernel_stack_fail_process.state != PROS_PROCESS_DEAD ||
                kernel_stack_fail_thread.registry_next != 0 ||
                kernel_stack_fail_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn kernel-stack allocation rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        {
            static struct pros_process queue_fail_process;
            static struct pros_thread queue_fail_thread;
            thread_test_fail_enqueue_once();
            if (process_spawn(&init_process, &queue_fail_process,
                              &queue_fail_thread, 0xD008u, 0xD008u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD008u) != 0 ||
                queue_fail_process.object.refcount != 0u ||
                queue_fail_process.address_space.root != 0 ||
                queue_fail_process.state != PROS_PROCESS_DEAD ||
                queue_fail_thread.registry_next != 0 ||
                queue_fail_thread.process != 0 ||
                queue_fail_thread.kernel_stack_base != 0 ||
                queue_fail_thread.next != 0 ||
                queue_fail_thread.prev != 0) {
                serial_write("ProsenjitOS: ERROR native spawn run-queue admission failure rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: native spawn run-queue admission failure rollback regression passed\n");
        {
            static struct pros_process publication_fail_process;
            static struct pros_thread publication_fail_thread;
            process_register_test_fail_once();
            if (process_spawn(&init_process, &publication_fail_process,
                              &publication_fail_thread, 0xD009u, 0xD009u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD009u) != 0 ||
                publication_fail_process.object.refcount != 0u ||
                publication_fail_process.address_space.root != 0 ||
                publication_fail_process.state != PROS_PROCESS_DEAD ||
                publication_fail_thread.registry_next != 0 ||
                publication_fail_thread.process != 0 ||
                publication_fail_thread.kernel_stack_base != 0 ||
                publication_fail_thread.next != 0 ||
                publication_fail_thread.prev != 0) {
                serial_write("ProsenjitOS: ERROR native spawn process-register failure rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: native spawn process-register failure rollback regression passed\n");
        {
            static struct pros_process pmm_fail_process;
            static struct pros_thread pmm_fail_thread;
            /* Permit the child page-table root; fail the next PT_LOAD page. */
            physical_memory_test_fail_allocation_after(1u);
            if (process_spawn(&init_process, &pmm_fail_process,
                              &pmm_fail_thread, 0xD010u, 0xD010u,
                              PROS_SECURITY_LIMITED, boot_user_elf,
                              boot_elf_offset + user_text_size,
                              &spawn_admission, elf_argv, 2u,
                              elf_envp, 1u) == 0 ||
                process_lookup(0xD010u) != 0 ||
                pmm_fail_process.object.refcount != 0u ||
                pmm_fail_process.address_space.root != 0 ||
                pmm_fail_process.state != PROS_PROCESS_DEAD ||
                pmm_fail_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn PMM allocation failure rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: native spawn PMM allocation failure rollback regression passed\n");
        {
            static struct pros_process heap_fail_process;
            static struct pros_thread heap_fail_thread;
            heap_test_fail_after(0u);
            int heap_spawn_rc = process_spawn(
                &init_process, &heap_fail_process, &heap_fail_thread,
                0xD011u, 0xD011u, PROS_SECURITY_LIMITED,
                boot_user_elf, boot_elf_offset + user_text_size,
                &spawn_admission, elf_argv, 2u, elf_envp, 1u);
            int heap_failure_triggered = heap_test_fail_was_triggered();
            heap_test_fail_clear();
            if (heap_spawn_rc == 0 || !heap_failure_triggered ||
                process_lookup(0xD011u) != 0 ||
                heap_fail_process.object.refcount != 0u ||
                heap_fail_process.address_space.root != 0 ||
                heap_fail_process.state != PROS_PROCESS_DEAD ||
                heap_fail_thread.kernel_stack_base != 0) {
                serial_write("ProsenjitOS: ERROR native spawn heap allocation failure rollback regression failed\n");
                for (;;) __asm__ volatile ("cli; hlt");
            }
        }
        serial_write("ProsenjitOS: native spawn heap allocation failure rollback regression passed\n");
        serial_write("ProsenjitOS: native spawn deterministic allocation-failure rollback regressions passed\n");
        serial_write("ProsenjitOS: native spawn deterministic stage-failure rollback regression passed\n");
        serial_write("ProsenjitOS: native spawn hash-bound executable admission regression passed\n");
    }
    serial_write("ProsenjitOS: native spawn prepare/publish/rollback regression passed\n");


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
    cpl3_bootstrap_user_entry = elf_result.entry;
    cpl3_bootstrap_user_stack_top = elf_result.stack_top;
    cpl3_bootstrap_user_handle = user_test_handle;

    /*
     * The isolated process self-test intentionally retired every temporary
     * scheduler thread. Re-enter CPL3 only after publishing a fresh bootstrap
     * process thread and switching the actual CPU execution stack to its
     * owned kernel stack; setting TSS.RSP0 alone is not a context switch.
     */
    __asm__ volatile ("cli" ::: "memory");
    if (thread_current() != 0 || thread_has_runnable() ||
        thread_init(&cpl3_bootstrap_thread, &init_process, 0xD0C2u,
                    (uint64_t)(uintptr_t)cpl3_bootstrap_user_thread_entry) != 0 ||
        thread_enqueue(&cpl3_bootstrap_thread) != 0 ||
        thread_wait_worker_start() != 0 ||
        thread_schedule() != 0 ||
        thread_current() != &cpl3_bootstrap_thread ||
        thread_state(&cpl3_bootstrap_thread) != PROS_THREAD_RUNNING ||
        cpu_get_kernel_stack() !=
            (uint64_t)(uintptr_t)cpl3_bootstrap_thread.kernel_stack_base +
                cpl3_bootstrap_thread.kernel_stack_size) {
        serial_write("ProsenjitOS: ERROR bootstrap CPL3 scheduler handoff setup failed\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    serial_write("ProsenjitOS: entering CPL3 user-mode syscall test on owned thread stack\n");
    thread_context_switch(0, &cpl3_bootstrap_thread);
    for (;;) __asm__ volatile ("cli; hlt");
}
