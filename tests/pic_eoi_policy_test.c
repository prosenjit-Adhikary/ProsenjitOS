#include <stdint.h>
#include <stdio.h>
#include "pic.h"

struct port_write { uint16_t port; uint8_t value; };
static struct port_write writes[128];
static uint32_t write_count;
static uint16_t read_ports[32];
static uint32_t read_count;
static uint8_t master_isr, slave_isr, master_mask, slave_mask;

void pic_test_out8(uint16_t port, uint8_t value) {
    if (write_count < 128u) {
        writes[write_count].port = port;
        writes[write_count].value = value;
    }
    ++write_count;
    if (port == 0x21u) master_mask = value;
    if (port == 0xA1u) slave_mask = value;
}

uint8_t pic_test_in8(uint16_t port) {
    if (read_count < 32u) read_ports[read_count] = port;
    ++read_count;
    if (port == 0x20u) return master_isr;
    if (port == 0xA0u) return slave_isr;
    if (port == 0x21u) return master_mask;
    if (port == 0xA1u) return slave_mask;
    return 0u;
}

static void reset_ports(uint8_t m, uint8_t s) {
    write_count = 0u;
    read_count = 0u;
    master_isr = m;
    slave_isr = s;
    master_mask = 0xFFu;
    slave_mask = 0xFFu;
}

static int expect_write(uint32_t i, uint16_t p, uint8_t v, const char *n) {
    if (i < write_count && i < 128u &&
        writes[i].port == p && writes[i].value == v) return 0;
    fprintf(stderr, "PIC I/O: %s failed at write %u\n", n, i);
    return 1;
}

static int expect_writes(const char *n, const struct port_write *e,
                         uint32_t count) {
    if (write_count == count) {
        uint32_t i;
        for (i = 0; i < count; ++i) {
            if (writes[i].port != e[i].port ||
                writes[i].value != e[i].value) break;
        }
        if (i == count) return 0;
    }
    fprintf(stderr, "PIC EOI I/O: %s got %u writes expected %u\n",
            n, write_count, count);
    return 1;
}

static int expect_reads(const char *name, const uint16_t *expected,
                         uint32_t count) {
    uint32_t i;
    if (read_count != count) {
        fprintf(stderr, "PIC I/O: %s got %u reads expected %u\\n",
                name, read_count, count);
        return 1;
    }
    for (i = 0; i < count; ++i) {
        if (read_ports[i] != expected[i]) {
            fprintf(stderr, "PIC I/O: %s read %u used port %#x expected %#x\\n",
                    name, i, read_ports[i], expected[i]);
            return 1;
        }
    }
    return 0;
}

static int test_init(void) {
    int f = 0;
    reset_ports(0, 0);
    f += pic_init_for_timer() != 0;
    f += expect_write(0, 0x21, 0xFF, "mask master first");
    f += expect_write(1, 0xA1, 0xFF, "mask slave second");
    f += expect_write(2, 0x20, 0x11, "master ICW1");
    f += expect_write(4, 0xA0, 0x11, "slave ICW1");
    f += expect_write(write_count - 2, 0x21, 0xFE, "only PIT unmasked");
    f += expect_write(write_count - 1, 0xA1, 0xFF, "slave remains masked");
    f += master_mask != 0xFEu;
    f += slave_mask != 0xFFu;
    return f;
}

static int test_masks(void) {
    int f = 0;
    reset_ports(0, 0);
    master_mask = 0xFE;
    slave_mask = 0xFF;
    f += pic_enable_irq(10) != 0;
    f += slave_mask != (uint8_t)(0xFFu & ~(1u << 2));
    f += master_mask != (uint8_t)(0xFEu & ~(1u << 2));
    f += pic_disable_irq(2) != -1;
    f += master_mask != (uint8_t)(0xFEu & ~(1u << 2));
    f += pic_disable_irq(10) != 0;
    f += slave_mask != 0xFFu;
    f += master_mask != (uint8_t)(0xFEu | (1u << 2));
    f += pic_enable_irq(1) != 0;
    f += master_mask != (uint8_t)((0xFEu | (1u << 2)) & ~(1u << 1));
    f += pic_disable_irq(1) != 0;
    f += (master_mask & (1u << 1)) == 0u;
    f += pic_enable_irq(16) != -1;
    f += pic_disable_irq(16) != -1;
    return f;
}

static int test_eoi(void) {
    int f = 0;
    static const struct port_write s7[] = {{0x20, 0x0B}};
    static const struct port_write r7[] = {{0x20, 0x0B}, {0x20, 0x20}};
    static const struct port_write s15[] = {{0xA0, 0x0B}, {0x20, 0x20}};
    static const struct port_write r15[] = {
        {0xA0, 0x0B}, {0xA0, 0x20}, {0x20, 0x20}
    };
    static const struct port_write r8[] = {{0xA0, 0x20}, {0x20, 0x20}};
    static const struct port_write r0[] = {{0x20, 0x20}};
    static const uint16_t master_read[] = {0x20};
    static const uint16_t slave_read[] = {0xA0};

    reset_ports(0, 0);
    f += pic_eoi_irq(7) != 1;
    f += expect_writes("spurious IRQ7", s7, 1);
    f += expect_reads("spurious IRQ7 ISR", master_read, 1);
    reset_ports(0x80, 0);
    f += pic_eoi_irq(7) != 0;
    f += expect_writes("real IRQ7", r7, 2);
    f += expect_reads("real IRQ7 ISR", master_read, 1);
    reset_ports(0, 0);
    f += pic_eoi_irq(15) != 1;
    f += expect_writes("spurious IRQ15", s15, 2);
    f += expect_reads("spurious IRQ15 ISR", slave_read, 1);
    reset_ports(0, 0x80);
    f += pic_eoi_irq(15) != 0;
    f += expect_writes("real IRQ15", r15, 3);
    f += expect_reads("real IRQ15 ISR", slave_read, 1);
    reset_ports(0, 0);
    f += pic_eoi_irq(8) != 0;
    f += expect_writes("real IRQ8", r8, 2);
    f += expect_reads("real IRQ8 has no ISR probe", NULL, 0);
    reset_ports(0, 0);
    f += pic_eoi_irq(0) != 0;
    f += expect_writes("real IRQ0", r0, 1);
    f += expect_reads("real IRQ0 has no ISR probe", NULL, 0);
    reset_ports(0, 0);
    f += pic_eoi_irq(16) != -1;
    f += expect_writes("invalid IRQ", NULL, 0);
    f += expect_reads("invalid IRQ has no ISR probe", NULL, 0);
    return f;
}

int main(void) {
    int f = test_init() + test_masks() + test_eoi();
    if (f) return 1;
    puts("ProsenjitOS: PIC initialization, mask lifecycle and EOI I/O tests passed");
    return 0;
}
