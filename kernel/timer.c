#include "timer.h"
#include "pic.h"
#include "wait_worker.h"

#define PROSENJIT_PIT_BASE_HZ 1193182u

static int timer_preempt_policy(uint64_t now, uint64_t last,
                                int requested);

static volatile uint64_t ticks;
static uint64_t last_preempt_tick;
static volatile uint64_t irq_count;
static volatile uint64_t preempt_count;
static volatile uint32_t preempt_requested;
static uint32_t timer_hz;
static uint32_t timer_divisor;

/*
 * Convert a monotonic tick count without overflowing the intermediate
 * ticks*1000 multiplication. Saturation preserves monotonicity at the
 * uint64_t millisecond boundary.
 */
static uint64_t timer_ticks_to_ms(uint64_t value, uint32_t hz) {
    if (hz == 0u) return 0u;
    uint64_t seconds = value / hz;
    uint64_t remainder = value % hz;
    if (seconds > UINT64_MAX / 1000ULL)
        return UINT64_MAX;
    uint64_t whole_ms = seconds * 1000ULL;
    uint64_t fractional_ms = (remainder * 1000ULL) / hz;
    if (whole_ms > UINT64_MAX - fractional_ms)
        return UINT64_MAX;
    return whole_ms + fractional_ms;
}
/*
 * Convert a finite millisecond duration to absolute-clock units. Rounding
 * upward ensures a non-zero timeout never expires before its requested
 * duration. The caller separately checks deadline addition for overflow.
 */
int timer_ms_to_ticks_ceil(uint64_t milliseconds, uint64_t *ticks_out) {
    uint64_t seconds;
    uint64_t remainder;
    uint64_t whole_ticks;
    uint64_t fractional_ticks;
    uint32_t hz = timer_hz;

    if (!ticks_out || hz == 0u)
        return -1;

    seconds = milliseconds / 1000ULL;
    remainder = milliseconds % 1000ULL;
    if (seconds > UINT64_MAX / hz)
        return -1;
    whole_ticks = seconds * hz;

    /* remainder < 1000 and PIT frequency is bounded by timer_init(). */
    fractional_ticks = (remainder * (uint64_t)hz + 999ULL) / 1000ULL;
    if (whole_ticks > UINT64_MAX - fractional_ticks)
        return -1;

    *ticks_out = whole_ticks + fractional_ticks;
    return 0;
}

/*
 * Pure checked deadline arithmetic kept separate so overflow at the uint64_t
 * clock boundary can be tested without changing the live monotonic counter.
 */
static int timer_deadline_from_ticks(uint64_t now, uint64_t delta,
                                     uint64_t *deadline_out) {
    if (!deadline_out || now > UINT64_MAX - delta)
        return -1;
    *deadline_out = now + delta;
    return 0;
}

int timer_deadline_after_ms(uint64_t milliseconds, uint64_t *deadline_out) {
    uint64_t delta;
    if (!deadline_out ||
        timer_ms_to_ticks_ceil(milliseconds, &delta) != 0)
        return -1;
    return timer_deadline_from_ticks(timer_ticks(), delta, deadline_out);
}

/*
 * Win32 waits use a 32-bit millisecond timeout. INFINITE is a sentinel,
 * not a very long finite duration: preserve the caller's output and let the
 * wait coordinator omit deadline-queue membership for that case.
 */
int timer_win32_timeout_deadline(uint32_t timeout_ms,
                                 uint64_t *deadline_out) {
    if (!deadline_out)
        return -1;
    if (timeout_ms == UINT32_MAX)
        return 1;
    return timer_deadline_after_ms((uint64_t)timeout_ms, deadline_out);
}

static inline void timer_out8(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

int timer_init(uint32_t hz) {
    if (hz == 0 || hz > 1193182u) return -1;
    uint32_t divisor = PROSENJIT_PIT_BASE_HZ / hz;
    if (divisor == 0 || divisor > 65535u) return -1;
    ticks = 0;
    timer_divisor = divisor;
    timer_hz = PROSENJIT_PIT_BASE_HZ / divisor;
    last_preempt_tick = 0;
    irq_count = 0;
    preempt_count = 0;
    preempt_requested = 0u;
    timer_out8(0x43, 0x36);
    timer_out8(0x40, (uint8_t)(divisor & 0xFFu));
    timer_out8(0x40, (uint8_t)((divisor >> 8) & 0xFFu));
    return pic_init_for_timer();
}

uint64_t timer_ticks(void) {
    /* ticks is a monotonic counter; it is never reset after initialization. */
    return ticks;
}

uint32_t timer_frequency_hz(void) {
    return timer_hz;
}

uint64_t timer_uptime_ms(void) {
    return timer_ticks_to_ms(timer_ticks(), timer_hz);
}

int timer_selftest(void) {
    uint64_t first;
    uint64_t second;
    uint64_t deadline_before;
    uint64_t deadline_after;
    uint64_t one_ms_ticks;
    if (timer_hz == 0u || timer_divisor == 0u)
        return -1;
    if (timer_preempt_policy(11u, 10u, 1) != 1 ||
        timer_preempt_policy(11u, 10u, 0) != 0 ||
        timer_preempt_policy(20u, 19u, 0) != 1 ||
        timer_preempt_policy(10u, 10u, 1) != 0)
        return -2;
    first = timer_ticks();
    second = timer_ticks();
    if (second < first)
        return -1;
    uint64_t converted = UINT64_MAX;
    /* INFINITE is a sentinel; conversion must not mutate the deadline slot. */
    converted = 0xA55AA55AA55AA55AULL;
    if (timer_win32_timeout_deadline(UINT32_MAX, &converted) != 1 ||
        converted != 0xA55AA55AA55AA55AULL ||
        timer_win32_timeout_deadline(UINT32_MAX, 0) != -1 ||
        timer_win32_timeout_deadline(0u, 0) != -1)
        return -1;

    /*
     * PIT IRQs may advance between the call and the assertion. Bound the
     * returned absolute deadline by sampled ticks instead of assuming the
     * clock cannot move while this self-test is executing.
     */
    deadline_before = timer_ticks();
    if (timer_win32_timeout_deadline(0u, &converted) != 0)
        return -1;
    deadline_after = timer_ticks();
    if (converted < deadline_before || converted > deadline_after)
        return -1;

    if (timer_ms_to_ticks_ceil(1u, &one_ms_ticks) != 0 ||
        deadline_before > UINT64_MAX - one_ms_ticks)
        return -1;
    deadline_before = timer_ticks();
    if (timer_win32_timeout_deadline(1u, &converted) != 0)
        return -1;
    deadline_after = timer_ticks();
    if (deadline_after > UINT64_MAX - one_ms_ticks ||
        converted < deadline_before + one_ms_ticks ||
        converted > deadline_after + one_ms_ticks)
        return -1;
    if (timer_ticks_to_ms(0u, timer_hz) != 0u ||
        timer_ticks_to_ms(timer_hz, timer_hz) != 1000u ||
        timer_ticks_to_ms((uint64_t)timer_hz - 1u, timer_hz) !=
            (((uint64_t)timer_hz - 1u) * 1000ULL) / timer_hz ||
        timer_ticks_to_ms(UINT64_MAX, 1u) != UINT64_MAX ||
        timer_ms_to_ticks_ceil(0u, &converted) != 0 || converted != 0u ||
        timer_ms_to_ticks_ceil(1u, &converted) != 0 ||
        converted == 0u ||
        timer_ms_to_ticks_ceil(1000u, &converted) != 0 ||
        converted != timer_hz ||
        /*
         * UINT64_MAX milliseconds fit at <=1000 Hz (exactly UINT64_MAX
         * ticks at 1000 Hz); above 1000 Hz the result must overflow.
         */
        (timer_hz > 1000u
             ? timer_ms_to_ticks_ceil(UINT64_MAX, &converted) == 0
             : (timer_ms_to_ticks_ceil(UINT64_MAX, &converted) != 0 ||
                converted !=
                    (UINT64_MAX / 1000ULL) * (uint64_t)timer_hz +
                    (((UINT64_MAX % 1000ULL) * (uint64_t)timer_hz +
                      999ULL) / 1000ULL))) ||
        timer_ms_to_ticks_ceil(1u, 0) == 0 ||
        timer_deadline_from_ticks(7u, 0u, &converted) != 0 ||
        converted != 7u ||
        timer_deadline_from_ticks(UINT64_MAX - 1u, 1u, &converted) != 0 ||
        converted != UINT64_MAX ||
        timer_deadline_from_ticks(UINT64_MAX, 1u, &converted) == 0 ||
        timer_deadline_from_ticks(0u, 1u, 0) == 0 ||
        timer_deadline_after_ms(0u, &converted) != 0 ||
        converted > timer_ticks() ||
        timer_uptime_ms() < timer_ticks_to_ms(first, timer_hz))
        return -1;
    return 0;
}

void timer_dispatch(uint64_t *frame) {
    (void)frame;
    ++ticks;
    ++irq_count;
    /* Wake only the deferred worker gate when a finite wait deadline is due. */
    thread_wait_worker_deadline_tick();

    /*
     * The timer is the real kernel heartbeat. The health watchdog is checked
     * from this interrupt path so watchdog state cannot depend on a userspace
     * service or a periodic polling thread that may itself be unhealthy.
     * Service 1 is the kernel health monitor registered during boot.
     */
}

static int timer_preempt_policy(uint64_t now, uint64_t last,
                                int requested) {
    if (now == 0u || now == last)
        return 0;
    return requested || (now % 10u) == 0u;
}

void timer_request_preemption(void) {
    __atomic_store_n(&preempt_requested, 1u, __ATOMIC_RELEASE);
}

int timer_should_preempt(void) {
    uint64_t now = ticks;
    if (now == 0u || now == last_preempt_tick)
        return 0;
    uint32_t requested = __atomic_exchange_n(&preempt_requested, 0u,
                                               __ATOMIC_ACQ_REL);
    int should_preempt = timer_preempt_policy(
        now, last_preempt_tick, requested != 0u);
    last_preempt_tick = now;
    if (should_preempt) {
        ++preempt_count;
        return 1;
    }
    return 0;
}

uint64_t timer_irq_count(void) { return irq_count; }
uint64_t timer_preempt_count(void) { return preempt_count; }
