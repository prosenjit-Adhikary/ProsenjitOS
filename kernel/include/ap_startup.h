#ifndef PROSENJIT_AP_STARTUP_H
#define PROSENJIT_AP_STARTUP_H

#include <stdint.h>
#include "cpu_runtime.h"
#include "cpu_arch.h"

#define PROS_AP_STARTUP_OK 0
#define PROS_AP_STARTUP_EINVAL -1
#define PROS_AP_STARTUP_EFORMAT -2
#define PROS_AP_STARTUP_ERANGE -3
#define PROS_AP_STARTUP_ESTATE -4

#define PROS_AP_STARTUP_MAILBOX_MAGIC 0x315041534F5250ULL /* "PROSAP1" */
#define PROS_AP_STARTUP_MAILBOX_VERSION 1u
#define PROS_AP_STARTUP_MAILBOX_OFFSET 0xC00u
#define PROS_AP_STARTUP_FAR_POINTER_OFFSET 0x3E8u
#define PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET 0x3F0u
#define PROS_AP_STARTUP_REAL_IDTR_OFFSET 0x3F4u
#define PROS_AP_STARTUP_PM32_IDTR_OFFSET 0x3FAu
#define PROS_AP_STARTUP_REAL_IDT_OFFSET 0x400u
#define PROS_AP_STARTUP_PM32_IDT_OFFSET 0x800u
#define PROS_AP_STARTUP_HALT16_OFFSET_SLOT 0x900u
#define PROS_AP_STARTUP_REAL_IDT_ENTRIES 256u
#define PROS_AP_STARTUP_PM32_IDT_ENTRIES 32u
#define PROS_AP_STARTUP_MAILBOX_BYTES 128u
#define PROS_AP_STARTUP_PAGE_BYTES 4096u
#define PROS_AP_STARTUP_LOW_MEMORY_LIMIT 0x100000u
#define PROS_AP_STARTUP_IDENTITY_MAP_LIMIT 0x40000000u
#define PROS_AP_STARTUP_XAPIC_ID_LIMIT 0xFFu
#define PROS_AP_STARTUP_STATE_EMPTY 0u
#define PROS_AP_STARTUP_STATE_PREPARED 1u
#define PROS_AP_STARTUP_STATE_ENTERED 2u
#define PROS_AP_STARTUP_STATE_READY 3u
#define PROS_AP_STARTUP_STATE_FAILED 4u
#define PROS_AP_STARTUP_TSS_SELECTOR 0x28u
#define PROS_AP_STARTUP_GDT_LIMIT 55u
#define PROS_AP_STARTUP_IDT_LIMIT 4095u

/*
 * Versioned, fixed-offset handoff shared by the BSP and the future real-mode
 * SIPI trampoline. The mailbox is placed at offset 0xC00 in the selected
 * 4-KiB SIPI page; the trampoline image must therefore remain <= 0xC00 bytes.
 *
 * All address fields are physical only where explicitly documented:
 *   cr3: below-4-GiB physical page-table root (the current 32-bit bridge loads
 *   CR3 through EAX); lapic_physical_base: validated physical xAPIC MMIO base;
 *   entry/stack/GDT/IDT/cpu_local_base: current long-mode linear addresses in
 *   the kernel's validated [1 MiB, 1 GiB) identity map. A higher-half transition
 *   requires a new ABI version.
 *
 * The BSP page-copy and mailbox-preparation helpers are separate from this
 * ABI layout. Defining or validating the mailbox does not send INIT/SIPI,
 * execute the AP, or publish a CPU online.
 */
struct pros_ap_startup_mailbox {
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    volatile uint32_t state;
    uint32_t flags;
    uint32_t target_apic_id;
    uint32_t logical_id;
    uint64_t generation;
    uint64_t cr3;
    uint64_t entry;
    uint64_t stack_top;
    uint64_t gdt_base;
    uint16_t gdt_limit;
    uint16_t tss_selector;
    uint32_t reserved0;
    uint64_t idt_base;
    uint16_t idt_limit;
    uint16_t reserved1;
    uint32_t reserved2;
    uint64_t cpu_local_base;
    uint64_t lapic_physical_base;
    uint64_t reserved3[2];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct pros_ap_startup_mailbox) ==
               PROS_AP_STARTUP_MAILBOX_BYTES,
               "AP startup mailbox ABI size changed");
_Static_assert(__alignof__(struct pros_ap_startup_mailbox) >= 64u,
               "AP startup mailbox must be cache-line aligned");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, state) == 16u,
               "AP startup mailbox state offset changed");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, cr3) == 40u,
               "AP startup mailbox CR3 offset changed");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, gdt_base) == 64u,
               "AP startup mailbox GDT offset changed");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, idt_base) == 80u,
               "AP startup mailbox IDT offset changed");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, cpu_local_base) == 96u,
               "AP startup mailbox CPU-local offset changed");
_Static_assert(__builtin_offsetof(struct pros_ap_startup_mailbox, lapic_physical_base) == 104u,
               "AP startup mailbox LAPIC-base offset changed");

/* Populate an exclusively owned, identity-mapped SIPI page. This copies
 * the flat trampoline image, zeroes the remaining page (including mailbox),
 * and release-fences publication. It sends no hardware command. */
int pros_ap_startup_trampoline_page_prepare(
    void *page, uint64_t page_physical,
    const uint8_t *image, uint32_t image_bytes,
    uint64_t transition_entry,
    uint64_t kernel_text_start, uint64_t kernel_text_end);

/* Build and release-publish a fresh mailbox after moving one AP to STARTING.
 * The caller must own the selected low-memory page and provide a unique,
 * nonzero generation. No hardware command is sent by this helper. */
int pros_ap_startup_mailbox_prepare(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint32_t logical_id, uint64_t cr3, uint64_t lapic_physical_base,
    uint64_t entry, uint64_t generation);

/* Atomic startup handshake edges for one generation:
 * PREPARED->ENTERED->READY, with PREPARED/ENTERED also allowed to fail.
 * A mailbox must not be reset or reused while its AP may still read it.
 * After READY, the AP C-entry is parked and no longer reads the mailbox;
 * only then may the BSP clear this shared mailbox for a different AP and
 * publish a fresh, unique generation. State transitions within one
 * generation are never reset or replayed. */
int pros_ap_startup_mailbox_transition(
    struct pros_ap_startup_mailbox *mailbox,
    uint32_t expected_state, uint32_t desired_state);

int pros_ap_startup_mailbox_validate(
    const struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint64_t expected_entry);

/* Testable xAPIC startup protocol orchestration. Hardware callbacks must
 * enforce their own bounded ICR delivery polling; wait_us must be bounded.
 * This helper does not copy/execute the trampoline or publish the AP online. */
typedef int (*pros_ap_startup_send_init_fn)(void *context,
                                            uint32_t destination_apic_id,
                                            uint8_t asserted);
typedef int (*pros_ap_startup_send_sipi_fn)(void *context,
                                            uint32_t destination_apic_id,
                                            uint8_t startup_vector);
typedef int (*pros_ap_startup_wait_us_fn)(void *context,
                                          uint32_t microseconds);
int pros_ap_startup_issue_ipis(
    struct pros_ap_startup_mailbox *mailbox, uint64_t trampoline_page,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context);

/* Validate the complete mailbox/topology/descriptor contract immediately
 * before any INIT/SIPI callback. The caller must also guarantee that the
 * virtual mailbox pointer maps mailbox_physical and that the trampoline page
 * has already been populated and made visible to the target AP. */
int pros_ap_startup_issue_ipis_validated(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage, uint64_t expected_entry,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context);

/* Wait for the AP trampoline/C-entry handshake using bounded 200-us polls.
 * max_polls must be in [1, 1000]; success means ENTERED or READY, not online. */
int pros_ap_startup_wait_for_entry(
    struct pros_ap_startup_mailbox *mailbox,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_polls);

/* Wait until the AP C-entry has completed descriptor/LAPIC setup. READY
 * permits the BSP to reuse the single SIPI mailbox page for another AP; it
 * still does not mean online or scheduler-enabled. */
int pros_ap_startup_wait_for_ready(
    struct pros_ap_startup_mailbox *mailbox,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_polls);

/* Complete validated BSP transaction: full metadata validation, bounded
 * INIT/SIPI sequencing, then wait for C-entry READY. Any failure marks the
 * attempt/mailbox FAILED; READY never publishes the CPU online. */
int pros_ap_startup_start_validated(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage, uint64_t expected_entry,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_ready_polls);

/* Fail a PREPARED/ENTERED AP attempt and move its STARTING runtime record to
 * FAILED. READY is intentionally not rolled back by this helper. Idempotent
 * once both mailbox and runtime are FAILED. */
int pros_ap_startup_fail(
    struct pros_ap_startup_mailbox *mailbox,
    struct pros_cpu_runtime *runtime);

#endif
