#include "apic.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "apic_ipi_test:%d: %s\\n", __LINE__, #x); return 1; \
} } while (0)

struct fake_lapic {
    uint32_t low, high, busy_reads, writes, offsets[4], values[4], pauses;
    uint8_t busy_before, stuck_after, command_written;
};
static uint32_t read32(void *p, uint32_t off) {
    struct fake_lapic *f=p;
    if (off==PROS_APIC_ICR_HIGH_OFFSET) return f->high;
    if (off!=PROS_APIC_ICR_LOW_OFFSET) return 0;
    if (f->busy_before && !f->command_written)
        return f->low | PROS_APIC_ICR_DELIVERY_STATUS;
    if (f->command_written && f->stuck_after)
        return f->low | PROS_APIC_ICR_DELIVERY_STATUS;
    if (f->command_written && f->busy_reads) {
        --f->busy_reads;
        return f->low | PROS_APIC_ICR_DELIVERY_STATUS;
    }
    return f->low;
}
static void write32(void *p, uint32_t off, uint32_t v) {
    struct fake_lapic *f=p;
    if (f->writes<4) { f->offsets[f->writes]=off; f->values[f->writes]=v; }
    ++f->writes;
    if (off==PROS_APIC_ICR_HIGH_OFFSET) f->high=v;
    if (off==PROS_APIC_ICR_LOW_OFFSET) { f->low=v; f->command_written=1; }
}
static void pause_io(void *p) { ++((struct fake_lapic *)p)->pauses; }
static void init(struct fake_lapic *f, struct pros_apic_ipi_io *io) {
    memset(f,0,sizeof(*f));
    io->context=f; io->read32=read32; io->write32=write32; io->pause=pause_io;
}

int main(void) {
    uint32_t low=0xDEADBEEFu;
    struct fake_lapic fake;
    struct pros_apic_ipi_io io;
    uint32_t timer_lvt = 0u;
    uint32_t timer_divide = 0u;

    CHECK(pros_apic_encode_lapic_timer(
              PROS_APIC_VECTOR_LAPIC_TIMER, 250000u,
              &timer_lvt, &timer_divide) == PROS_APIC_OK);
    CHECK(timer_lvt == PROS_APIC_VECTOR_LAPIC_TIMER);
    CHECK(timer_divide == 0x3u);
    CHECK(pros_apic_encode_lapic_timer_periodic(
              PROS_APIC_VECTOR_LAPIC_TIMER, 250000u,
              &timer_lvt, &timer_divide) == PROS_APIC_OK);
    CHECK(timer_lvt == (PROS_APIC_VECTOR_LAPIC_TIMER | (1u << 17)));
    CHECK(timer_divide == 0x3u);
    timer_lvt = 0xDEADBEEFu;
    timer_divide = 0xDEADBEEFu;
    CHECK(pros_apic_encode_lapic_timer_periodic(0x41u, 250000u,
              &timer_lvt, &timer_divide) == PROS_APIC_EINVAL);
    CHECK(timer_lvt == 0xDEADBEEFu && timer_divide == 0xDEADBEEFu);
    CHECK(pros_apic_encode_lapic_timer_periodic(
              PROS_APIC_VECTOR_LAPIC_TIMER, 0u,
              &timer_lvt, &timer_divide) == PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_lapic_timer_periodic(
              PROS_APIC_VECTOR_LAPIC_TIMER, 1u,
              NULL, &timer_divide) == PROS_APIC_EINVAL);
    timer_lvt = 0xDEADBEEFu;
    timer_divide = 0xDEADBEEFu;
    CHECK(pros_apic_encode_lapic_timer(0x41u, 250000u,
              &timer_lvt, &timer_divide) == PROS_APIC_EINVAL);
    CHECK(timer_lvt == 0xDEADBEEFu && timer_divide == 0xDEADBEEFu);
    CHECK(pros_apic_encode_lapic_timer(PROS_APIC_VECTOR_LAPIC_TIMER, 0u,
              &timer_lvt, &timer_divide) == PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_lapic_timer(PROS_APIC_VECTOR_LAPIC_TIMER, 1u,
              NULL, &timer_divide) == PROS_APIC_EINVAL);

    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_TLB_SHOOTDOWN,1,0,&low)==PROS_APIC_OK);
    CHECK(low==(PROS_APIC_VECTOR_TLB_SHOOTDOWN|(1u<<14)));
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_RESCHEDULE,1,0,&low)==PROS_APIC_OK);
    CHECK(low==(PROS_APIC_VECTOR_RESCHEDULE|(1u<<14)));
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,1,1,&low)==PROS_APIC_OK);
    CHECK(low==((PROS_APIC_IPI_INIT<<8)|(1u<<14)|(1u<<15)));
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,0,1,&low)==PROS_APIC_OK);
    CHECK(low==((PROS_APIC_IPI_INIT<<8)|(1u<<15)));
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_STARTUP,8,1,0,&low)==PROS_APIC_OK);
    CHECK(low==(8u|(PROS_APIC_IPI_STARTUP<<8)|(1u<<14)));

    low=0xDEADBEEFu;
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_FIXED,0x50,1,0,&low)==PROS_APIC_EINVAL);
    CHECK(low==0xDEADBEEFu);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_FIXED,PROS_APIC_VECTOR_TLB_SHOOTDOWN,0,0,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_FIXED,PROS_APIC_VECTOR_TLB_SHOOTDOWN,1,1,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,1,1,1,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,1,0,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_STARTUP,0,1,0,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(4,0,1,0,&low)==PROS_APIC_EUNSUPPORTED);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,2,1,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,1,2,&low)==PROS_APIC_EINVAL);
    CHECK(pros_apic_encode_icr_low(PROS_APIC_IPI_INIT,0,1,1,NULL)==PROS_APIC_EINVAL);

    init(&fake,&io); fake.busy_reads=2;
    CHECK(pros_apic_send_ipi_with_ops(&io,7,PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_TLB_SHOOTDOWN,1,0,8)==PROS_APIC_OK);
    CHECK(fake.writes==2 && fake.offsets[0]==PROS_APIC_ICR_HIGH_OFFSET);
    CHECK(fake.values[0]==(7u<<24));
    CHECK(fake.offsets[1]==PROS_APIC_ICR_LOW_OFFSET);
    CHECK(fake.values[1]==(PROS_APIC_VECTOR_TLB_SHOOTDOWN|(1u<<14)));
    CHECK(fake.pauses==2);

    init(&fake,&io); fake.busy_before=1;
    CHECK(pros_apic_send_ipi_with_ops(&io,2,PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_RESCHEDULE,1,0,3)==PROS_APIC_EBUSY);
    CHECK(fake.writes==0 && fake.pauses==3);

    init(&fake,&io); fake.stuck_after=1;
    CHECK(pros_apic_send_ipi_with_ops(&io,3,PROS_APIC_IPI_STARTUP,8,1,0,4)==PROS_APIC_EAMBIGUOUS);
    CHECK(fake.writes==2 && fake.offsets[0]==PROS_APIC_ICR_HIGH_OFFSET);
    CHECK(fake.offsets[1]==PROS_APIC_ICR_LOW_OFFSET && fake.pauses==4);

    init(&fake,&io);
    CHECK(pros_apic_send_ipi_with_ops(&io,0xFF,PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_RESCHEDULE,1,0,4)==PROS_APIC_EINVAL);
    CHECK(fake.writes==0);
    CHECK(pros_apic_send_ipi_with_ops(&io,3,PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_RESCHEDULE,1,0,0)==PROS_APIC_EINVAL);
    CHECK(pros_apic_send_ipi_with_ops(NULL,3,PROS_APIC_IPI_FIXED,
        PROS_APIC_VECTOR_RESCHEDULE,1,0,4)==PROS_APIC_EINVAL);

    puts("APIC ICR encode, ordering, busy/timeout and unicast tests passed.");
    return 0;
}
