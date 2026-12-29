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
    uint8_t mask;

    if (irq >= 16u)
        return -1;
    if (irq < 8u) {
        mask = pic_in8(0x21);
        pic_out8(0x21, (uint8_t)(mask | (uint8_t)(1u << irq)));
        return 0;
    }

    {
        uint8_t slave_mask = pic_in8(0xA1);
        uint8_t master_mask;

        slave_mask = (uint8_t)(slave_mask |
                               (uint8_t)(1u << (irq - 8u)));
        pic_out8(0xA1, slave_mask);
        master_mask = pic_in8(0x21);
        if (slave_mask == 0xFFu)
            master_mask = (uint8_t)(master_mask | (uint8_t)(1u << 2));
        else
            master_mask = (uint8_t)(master_mask & (uint8_t)~(1u << 2));
        pic_out8(0x21, master_mask);
    }
    return 0;
}


void pic_eoi_master(void) {
    pic_out8(0x20, 0x20);
}
