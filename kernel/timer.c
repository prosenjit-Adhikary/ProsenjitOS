#include "timer.h"
#include "pic.h"
#include "segment_state.h"
#include "cpu_local.h"

#define PROSENJIT_PIT_BASE_HZ 1193182u

/* Global uptime is driven only by the BSP timer source. */
static volatile uint64_t ticks;
static uint64_t last_preempt_tick; /* no-CPU host/bootstrap fallback */
static volatile uint64_t irq_count;      /* aggregate local timer IRQs */
static volatile uint64_t preempt_count;  /* aggregate scheduler handoffs */
static uint32_t timer_hz;
static uint32_t timer_divisor;
static inline void timer_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

int timer_init(uint32_t hz) {
    if (hz == 0 || hz > 1193182u) return -1;
    uint32_t divisor = PROSENJIT_PIT_BASE_HZ / hz;
    if (divisor == 0 || divisor > 65535u) return -1;
    __atomic_store_n(&ticks, 0u, __ATOMIC_RELEASE);
    timer_divisor = divisor;
    timer_hz = PROSENJIT_PIT_BASE_HZ / divisor;
    __atomic_store_n(&last_preempt_tick, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&irq_count, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&preempt_count, 0u, __ATOMIC_RELAXED);
    struct pros_cpu_local *cpu = pros_segment_state_current_cpu();
    if (cpu) {
        __atomic_store_n(&cpu->timer_local_tick_count, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->timer_last_preempt_tick, 0u, __ATOMIC_RELAXED);
    }
    timer_out8(0x43, 0x36);
    timer_out8(0x40, (uint8_t)(divisor & 0xFFu));
    timer_out8(0x40, (uint8_t)((divisor >> 8) & 0xFFu));
    return pic_init_for_timer();
}

uint64_t timer_ticks(void) {
    /* ticks is a monotonic counter; it is never reset after initialization. */
    return __atomic_load_n(&ticks, __ATOMIC_ACQUIRE);
}

uint32_t timer_frequency_hz(void) {
    return timer_hz;
}

uint64_t timer_uptime_ms(void) {
    uint64_t hz = timer_hz;
    if (hz == 0u) return 0u;
    return (timer_ticks() * 1000ULL) / hz;
}

int timer_selftest(void) {
    uint64_t first;
    uint64_t second;
    if (timer_hz == 0u || timer_divisor == 0u)
        return -1;
    first = timer_ticks();
    second = timer_ticks();
    if (second < first)
        return -1;
    if (timer_uptime_ms() == UINT64_MAX && second != UINT64_MAX)
        return -1;
    return 0;
}

void timer_dispatch(uint64_t *frame) {
    struct pros_cpu_local *cpu = pros_segment_state_current_cpu();
    (void)frame;

    /*
     * The exported monotonic timebase remains BSP-owned. AP timer interrupts
     * must not accelerate IPC deadlines or uptime as the CPU count increases.
     * Each CPU maintains an independent tick/preemption cadence.
     */
    if (!cpu || cpu->is_bsp == 1u)
        __atomic_fetch_add(&ticks, 1u, __ATOMIC_RELEASE);
    if (cpu)
        __atomic_fetch_add(&cpu->timer_local_tick_count, 1u,
                           __ATOMIC_RELEASE);
    __atomic_fetch_add(&irq_count, 1u, __ATOMIC_RELAXED);

    /*
     * The timer is the real kernel heartbeat. The health watchdog is checked
     * from this interrupt path so watchdog state cannot depend on a userspace
     * service or a periodic polling thread that may itself be unhealthy.
     * Service 1 is the kernel health monitor registered during boot.
     */
}

int timer_should_preempt(void) {
    struct pros_cpu_local *cpu = pros_segment_state_current_cpu();
    uint64_t current_tick;
    uint64_t last_tick;

    if (cpu) {
        current_tick = __atomic_load_n(&cpu->timer_local_tick_count,
                                       __ATOMIC_ACQUIRE);
        last_tick = __atomic_load_n(&cpu->timer_last_preempt_tick,
                                    __ATOMIC_RELAXED);
        if (current_tick == 0u || current_tick == last_tick)
            return 0;
        __atomic_store_n(&cpu->timer_last_preempt_tick, current_tick,
                         __ATOMIC_RELEASE);
    } else {
        current_tick = __atomic_load_n(&ticks, __ATOMIC_ACQUIRE);
        last_tick = __atomic_load_n(&last_preempt_tick, __ATOMIC_RELAXED);
        if (current_tick == 0u || current_tick == last_tick)
            return 0;
        __atomic_store_n(&last_preempt_tick, current_tick, __ATOMIC_RELEASE);
    }

    if ((current_tick % 10u) == 0u) {
        __atomic_fetch_add(&preempt_count, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

uint64_t timer_irq_count(void) {
    return __atomic_load_n(&irq_count, __ATOMIC_ACQUIRE);
}
uint64_t timer_preempt_count(void) {
    return __atomic_load_n(&preempt_count, __ATOMIC_ACQUIRE);
}
