#include "pic.h"
#include "ticket_lock.h"

static inline void pic_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t pic_in8(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static struct pros_ticket_lock pic_mask_lock = PROS_TICKET_LOCK_INITIALIZER;

static void pic_io_wait(void) {
    pic_out8(0x80, 0);
}

int pic_init_for_timer(void) {
    uint64_t irq_flags = pros_ticket_lock_acquire(&pic_mask_lock);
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
    pros_ticket_lock_release(&pic_mask_lock, irq_flags);
    return 0;
}

int pic_enable_irq(uint8_t irq)
{
    if (irq >= 16u)
        return -1;

    uint64_t irq_flags = pros_ticket_lock_acquire(&pic_mask_lock);
    if (irq < 8u) {
        uint8_t mask = pic_in8(0x21);
        pic_out8(0x21, (uint8_t)(mask & (uint8_t)~(1u << irq)));
    } else {
        uint8_t slave_mask = pic_in8(0xA1);
        uint8_t master_mask = pic_in8(0x21);
        slave_mask = (uint8_t)(slave_mask & (uint8_t)~(1u << (irq - 8u)));
        master_mask = (uint8_t)(master_mask & (uint8_t)~(1u << 2));
        pic_out8(0xA1, slave_mask);
        pic_out8(0x21, master_mask);
    }
    pros_ticket_lock_release(&pic_mask_lock, irq_flags);
    return 0;
}

int pic_disable_irq(uint8_t irq)
{
    if (irq >= 16u || irq == 2u)
        return -1;

    uint64_t irq_flags = pros_ticket_lock_acquire(&pic_mask_lock);
    if (irq < 8u) {
        uint8_t mask = pic_in8(0x21);
        pic_out8(0x21, (uint8_t)(mask | (uint8_t)(1u << irq)));
    } else {
        uint8_t slave_mask = pic_in8(0xA1);
        uint8_t master_mask = pic_in8(0x21);
        slave_mask = (uint8_t)(slave_mask | (uint8_t)(1u << (irq - 8u)));
        if (slave_mask == 0xFFu)
            master_mask = (uint8_t)(master_mask | (uint8_t)(1u << 2));
        else
            master_mask = (uint8_t)(master_mask & (uint8_t)~(1u << 2));
        pic_out8(0xA1, slave_mask);
        pic_out8(0x21, master_mask);
    }
    pros_ticket_lock_release(&pic_mask_lock, irq_flags);
    return 0;
}

void pic_eoi_master(void) {
    pic_out8(0x20, 0x20);
}
