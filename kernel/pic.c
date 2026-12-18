#include "pic.h"

#ifdef PROSENJIT_HOST_TEST
/* Host tests inject port reads/writes to verify the actual EOI sequence. */
extern void pic_test_out8(uint16_t port, uint8_t value);
extern uint8_t pic_test_in8(uint16_t port);
static inline void pic_out8(uint16_t port, uint8_t value)
{
    pic_test_out8(port, value);
}
static inline uint8_t pic_in8(uint16_t port)
{
    return pic_test_in8(port);
}
#else
static inline void pic_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t pic_in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}
#endif

static void pic_io_wait(void) {
    pic_out8(0x80, 0);
}

int pic_init_for_timer(void) {
    /*
     * Mask both controllers before changing vector offsets or wiring.
     * Only PIT IRQ0 is unmasked after the complete ICW sequence.
     */
    pic_out8(0x21, 0xFFu);
    pic_out8(0xA1, 0xFFu);

    /*
     * Remap the 8259 PIC so hardware IRQ vectors do not overlap CPU
     * exceptions. Keep every IRQ masked except IRQ0 until a driver enables it.
     */
    pic_out8(0x20, 0x11);
    pic_io_wait();
    pic_out8(0xA0, 0x11);
    pic_io_wait();

    pic_out8(0x21, 0x20);
    pic_io_wait();
    pic_out8(0xA1, 0x28);
    pic_io_wait();

    pic_out8(0x21, 0x04);
    pic_io_wait();
    pic_out8(0xA1, 0x02);
    pic_io_wait();

    pic_out8(0x21, 0x01);
    pic_io_wait();
    pic_out8(0xA1, 0x01);
    pic_io_wait();

    /* Start from a known-safe state: only PIT IRQ0 is unmasked. */
    pic_out8(0x21, 0xFEu);
    pic_out8(0xA1, 0xFFu);
    return 0;
}

int pic_enable_irq(uint8_t irq) {
    if (irq >= 16u)
        return -1;
    if (irq < 8u) {
        uint8_t mask = pic_in8(0x21);
        pic_out8(0x21, (uint8_t)(mask & (uint8_t)~(1u << irq)));
        return 0;
    }
    {
        uint8_t slave_mask = pic_in8(0xA1);
        uint8_t master_mask = pic_in8(0x21);
        pic_out8(0xA1, (uint8_t)(slave_mask & (uint8_t)~(1u << (irq - 8u))));
        pic_out8(0x21, (uint8_t)(master_mask & (uint8_t)~(1u << 2)));
    }
    return 0;
}

int pic_disable_irq(uint8_t irq) {
    if (irq >= 16u)
        return -1;
    if (irq < 8u) {
        uint8_t mask = pic_in8(0x21);
        /* IRQ2 is the slave-PIC cascade. Never mask it while a slave
         * input remains enabled, or IRQ8-IRQ15 become undeliverable. */
        if (irq == 2u && pic_in8(0xA1) != 0xFFu)
            return -1;
        pic_out8(0x21, (uint8_t)(mask | (uint8_t)(1u << irq)));
        return 0;
    }
    {
        uint8_t slave_mask = pic_in8(0xA1);
        pic_out8(0xA1, (uint8_t)(slave_mask |
                                 (uint8_t)(1u << (irq - 8u))));
        /* Keep cascade IRQ2 enabled while any slave IRQ remains unmasked. */
        if (pic_in8(0xA1) == 0xFFu) {
            uint8_t master_mask = pic_in8(0x21);
            pic_out8(0x21, (uint8_t)(master_mask | (1u << 2)));
        }
    }
    return 0;
}

/*
 * Quiesce both legacy 8259 controllers before an APIC routing handoff.
 * The caller must execute with IF=0 and keep it clear until the replacement
 * interrupt routes and handlers are fully installed.
 */
void pic_mask_all(void)
{
    pic_out8(0x21u, 0xFFu);
    pic_out8(0xA1u, 0xFFu);
}

void pic_eoi_master(void) {
    pic_out8(0x20, 0x20);
}

/*
 * Read the in-service register (ISR), not the IRR. OCW3=0x0B selects ISR
 * reads on the command port; the next command-port read returns its bits.
 */
static uint8_t pic_read_isr(uint16_t command_port)
{
    pic_out8(command_port, 0x0Bu);
    return pic_in8(command_port);
}

/*
 * IRQ7/IRQ15 can be spurious when the request disappears before the 8259
 * acknowledges it. A spurious IRQ7 receives no EOI; a spurious IRQ15
 * receives only the master cascade EOI. Real slave IRQs receive slave then
 * master EOI. Callers must invoke this only from a PIC IRQ handler.
 */
int pic_eoi_irq(uint8_t irq) {
    enum pic_eoi_action action;

    if (irq >= 16u)
        return -1;

    if (irq == 7u) {
        action = pic_spurious_eoi_action(irq, pic_read_isr(0x20u));
    } else if (irq == 15u) {
        action = pic_spurious_eoi_action(irq, pic_read_isr(0xA0u));
    } else {
        action = PIC_EOI_ACTION_FULL;
    }

    if (action == PIC_EOI_ACTION_INVALID)
        return -1;
    if (action == PIC_EOI_ACTION_NONE)
        return 1;
    if (irq >= 8u && action == PIC_EOI_ACTION_FULL)
        pic_out8(0xA0u, 0x20u);
    pic_out8(0x20u, 0x20u);
    return action == PIC_EOI_ACTION_MASTER_ONLY ? 1 : 0;
}
