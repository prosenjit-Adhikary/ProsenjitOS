#include <stdint.h>
#include <stdio.h>
#include "pic.h"

struct port_write { uint16_t port; uint8_t value; };
static struct port_write writes[16];
static uint32_t write_count;
static uint8_t master_isr, slave_isr;

void pic_test_out8(uint16_t port, uint8_t value)
{
    if (write_count < 16u) {
        writes[write_count].port = port;
        writes[write_count].value = value;
    }
    ++write_count;
}

uint8_t pic_test_in8(uint16_t port)
{
    if (port == 0x20u) return master_isr;
    if (port == 0xA0u) return slave_isr;
    return 0u;
}

static void reset_ports(uint8_t master, uint8_t slave)
{
    write_count = 0u;
    master_isr = master;
    slave_isr = slave;
}

static int expect_writes(const char *name,
                         const struct port_write *expected,
                         uint32_t count)
{
    if (write_count == count) {
        uint32_t i;
        for (i = 0u; i < count; ++i)
            if (writes[i].port != expected[i].port ||
                writes[i].value != expected[i].value)
                break;
        if (i == count) return 0;
    }
    fprintf(stderr, "PIC EOI I/O: %s: got %u writes, expected %u\n",
            name, write_count, count);
    return 1;
}

int main(void)
{
    int failures = 0;
    static const struct port_write s7[] = {{0x20u,0x0Bu}};
    static const struct port_write r7[] = {{0x20u,0x0Bu},{0x20u,0x20u}};
    static const struct port_write s15[] = {{0xA0u,0x0Bu},{0x20u,0x20u}};
    static const struct port_write r15[] = {
        {0xA0u,0x0Bu},{0xA0u,0x20u},{0x20u,0x20u}
    };
    static const struct port_write r8[] = {{0xA0u,0x20u},{0x20u,0x20u}};
    static const struct port_write r0[] = {{0x20u,0x20u}};

    reset_ports(0x00u,0x00u);
    failures += pic_eoi_irq(7u) != 1;
    failures += expect_writes("spurious IRQ7",s7,1u);
    reset_ports(0x80u,0x00u);
    failures += pic_eoi_irq(7u) != 0;
    failures += expect_writes("real IRQ7",r7,2u);
    reset_ports(0x00u,0x00u);
    failures += pic_eoi_irq(15u) != 1;
    failures += expect_writes("spurious IRQ15",s15,2u);
    reset_ports(0x00u,0x80u);
    failures += pic_eoi_irq(15u) != 0;
    failures += expect_writes("real IRQ15",r15,3u);
    reset_ports(0x00u,0x00u);
    failures += pic_eoi_irq(8u) != 0;
    failures += expect_writes("real IRQ8",r8,2u);
    reset_ports(0x00u,0x00u);
    failures += pic_eoi_irq(0u) != 0;
    failures += expect_writes("real IRQ0",r0,1u);
    reset_ports(0x00u,0x00u);
    failures += pic_eoi_irq(16u) != -1;
    failures += expect_writes("invalid IRQ",0,0u);
    if (failures) return 1;
    puts("ProsenjitOS: PIC EOI hardware-I/O sequence tests passed");
    return 0;
}
