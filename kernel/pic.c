#include "pic.h"

static inline void pic_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t pic_in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void pic_io_wait(void) {
    pic_out8(0x80, 0);
}

int pic_init_for_timer(void) {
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

void pic_eoi_master(void) {
    pic_out8(0x20, 0x20);
}

/* Acknowledge a real, non-spurious 8259 IRQ. Slave IRQs require EOI to
 * the slave first and then the master cascade input. */
int pic_eoi_irq(uint8_t irq) {
    if (irq >= 16u)
        return -1;
    if (irq >= 8u)
        pic_out8(0xA0, 0x20);
    pic_out8(0x20, 0x20);
    return 0;
}
