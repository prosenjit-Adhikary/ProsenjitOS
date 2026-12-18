#include <stdint.h>
#include <stdio.h>
#include "pic.h"

struct port_write { uint16_t port; uint8_t value; };
struct io_event { char kind; uint16_t port; uint8_t value; };
static struct io_event events[128];
static uint32_t event_count;
static struct port_write writes[128];
static uint32_t write_count;
static uint16_t read_ports[32];
static uint32_t read_count;
static uint8_t master_isr, slave_isr, master_mask, slave_mask;

void pic_test_out8(uint16_t port, uint8_t value) {
    if (event_count < 128u) { events[event_count].kind = 'W'; events[event_count].port = port; events[event_count].value = value; }
    ++event_count;
    if (write_count < 128u) {
        writes[write_count].port = port;
        writes[write_count].value = value;
    }
    ++write_count;
    if (port == 0x21u) master_mask = value;
    if (port == 0xA1u) slave_mask = value;
}

uint8_t pic_test_in8(uint16_t port) {
    uint8_t value;
    if (port == 0x20u) value = master_isr;
    else if (port == 0xA0u) value = slave_isr;
    else if (port == 0x21u) value = master_mask;
    else if (port == 0xA1u) value = slave_mask;
    else value = 0u;
    if (event_count < 128u) { events[event_count].kind = 'R'; events[event_count].port = port; events[event_count].value = value; }
    ++event_count;
    if (read_count < 32u) read_ports[read_count] = port;
    ++read_count;
    return value;
}

static void reset_ports(uint8_t m, uint8_t s) {
    write_count = 0u;
    read_count = 0u;
    event_count = 0u;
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


static int expect_events(const char *name, const struct io_event *expected,
                        uint32_t count) {
    uint32_t i;
    if (event_count != count) {
        fprintf(stderr, "PIC I/O: %s got %u events expected %u\n",
                name, event_count, count);
        return 1;
    }
    for (i = 0; i < count; ++i) {
        if (events[i].kind != expected[i].kind ||
            events[i].port != expected[i].port ||
            events[i].value != expected[i].value) {
            fprintf(stderr, "PIC I/O: %s event %u mismatch\n", name, i);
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
    static const struct io_event spurious7[] = {
        {'W',0x20,0x0B}, {'R',0x20,0}
    };
    static const struct io_event real7[] = {
        {'W',0x20,0x0B}, {'R',0x20,0x80}, {'W',0x20,0x20}
    };
    static const struct io_event spurious15[] = {
        {'W',0xA0,0x0B}, {'R',0xA0,0}, {'W',0x20,0x20}
    };
    static const struct io_event real15[] = {
        {'W',0xA0,0x0B}, {'R',0xA0,0x80},
        {'W',0xA0,0x20}, {'W',0x20,0x20}
    };
    static const struct io_event real8[] = {
        {'W',0xA0,0x20}, {'W',0x20,0x20}
    };
    static const struct io_event real0[] = {{'W',0x20,0x20}};

    reset_ports(0, 0);
    f += pic_eoi_irq(7) != 1;
    f += expect_events("spurious IRQ7 ordered ISR probe", spurious7, 2);
    reset_ports(0x80, 0);
    f += pic_eoi_irq(7) != 0;
    f += expect_events("real IRQ7 ordered ISR probe and EOI", real7, 3);
    reset_ports(0, 0);
    f += pic_eoi_irq(15) != 1;
    f += expect_events("spurious IRQ15 ordered ISR probe and master EOI",
                       spurious15, 3);
    reset_ports(0, 0x80);
    f += pic_eoi_irq(15) != 0;
    f += expect_events("real IRQ15 ordered ISR probe and slave/master EOI",
                       real15, 4);
    reset_ports(0, 0);
    f += pic_eoi_irq(8) != 0;
    f += expect_events("real IRQ8 slave then master EOI", real8, 2);
    reset_ports(0, 0);
    f += pic_eoi_irq(0) != 0;
    f += expect_events("real IRQ0 master EOI only", real0, 1);
    reset_ports(0, 0);
    f += pic_eoi_irq(16) != -1;
    f += expect_events("invalid IRQ has no I/O", NULL, 0);
    return f;
}

int main(void) {
    int f = test_init() + test_masks() + test_eoi();
    if (f) return 1;
    puts("ProsenjitOS: PIC initialization, mask lifecycle and EOI I/O tests passed");
    return 0;
}
