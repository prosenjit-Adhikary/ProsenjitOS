#include "ap_startup.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static struct pros_ap_startup_mailbox mailbox __attribute__((aligned(64)));

static void mailbox_valid(void)
{
    memset(&mailbox, 0, sizeof(mailbox));
    mailbox.magic = PROS_AP_STARTUP_MAILBOX_MAGIC;
    mailbox.version = PROS_AP_STARTUP_MAILBOX_VERSION;
    mailbox.size = sizeof(mailbox);
    mailbox.state = PROS_AP_STARTUP_STATE_PREPARED;
    mailbox.target_apic_id = 2u;
    mailbox.logical_id = 1u;
    mailbox.generation = 1u;
    mailbox.cr3 = 0x600000u;
    mailbox.entry = 0x200000u;
    mailbox.stack_top = 0x300000u;
    mailbox.gdt_base = 0x400000u;
    mailbox.gdt_limit = PROS_AP_STARTUP_GDT_LIMIT;
    mailbox.tss_selector = PROS_AP_STARTUP_TSS_SELECTOR;
    mailbox.idt_base = 0x500000u;
    mailbox.idt_limit = PROS_AP_STARTUP_IDT_LIMIT;
}

int main(void)
{
    const uint64_t page = 0x18000u;
    const uint64_t physical = page + PROS_AP_STARTUP_MAILBOX_OFFSET;

    mailbox_valid();
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_OK);

    CHECK(pros_ap_startup_mailbox_validate(0, physical, page) ==
          PROS_AP_STARTUP_EINVAL);
    {
        uint8_t unaligned_storage[sizeof(mailbox) + 64u]
            __attribute__((aligned(64)));
        const struct pros_ap_startup_mailbox *unaligned =
            (const struct pros_ap_startup_mailbox *)(unaligned_storage + 1u);
        CHECK(pros_ap_startup_mailbox_validate(unaligned, physical, page) ==
              PROS_AP_STARTUP_EINVAL);
    }
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, 0x17000u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, 0x100000u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical + 64u, page) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page + 1u) ==
          PROS_AP_STARTUP_ERANGE);

    mailbox.state = PROS_AP_STARTUP_STATE_EMPTY;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ESTATE);
    mailbox_valid();
    mailbox.version++;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.flags = 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved0 = 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved1 = 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved2 = 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    mailbox_valid();
    mailbox.target_apic_id = 0xFFu;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.logical_id = PROS_CPU_TOPOLOGY_MAX_CPUS;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.generation = 0u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);

    mailbox_valid();
    mailbox.cr3 |= 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.cr3 = 0x0010000000000000ULL;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.entry = 0x0000800000000000ULL;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.stack_top |= 8u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.gdt_base |= 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.idt_base |= 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);

    mailbox_valid();
    mailbox.gdt_limit--;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.tss_selector = 0x30u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.idt_limit--;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    mailbox_valid();
    mailbox.reserved3[3] = 1u;
    CHECK(pros_ap_startup_mailbox_validate(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    puts("ap_startup_mailbox_test: PASS");
    return 0;
}
