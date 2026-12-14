#ifndef PROSENJIT_TIMER_H
#define PROSENJIT_TIMER_H
#include <stdint.h>
int timer_init(uint32_t hz);
uint64_t timer_ticks(void);
/* Actual PIT-derived tick rate used by the monotonic uptime source. */
uint32_t timer_frequency_hz(void);
/* Monotonic uptime derived from timer_ticks(), rounded down and saturated on overflow. */
uint64_t timer_uptime_ms(void);
/* Convert a finite millisecond duration to PIT ticks, rounding up. */
int timer_ms_to_ticks_ceil(uint64_t milliseconds, uint64_t *ticks_out);
/* Build a checked absolute deadline from the current monotonic tick count. */
int timer_deadline_after_ms(uint64_t milliseconds, uint64_t *deadline_out);
/*
 * Convert a Win32 DWORD timeout: 0 is an immediate deadline, INFINITE
 * (UINT32_MAX) returns 1 without writing deadline_out, finite values return 0.
 * Invalid arguments or an unrepresentable finite deadline return -1.
 */
int timer_win32_timeout_deadline(uint32_t timeout_ms,
                                 uint64_t *deadline_out);
/* Validate the monotonic time source contract after timer initialization. */
int timer_selftest(void);
void timer_dispatch(uint64_t *frame);

/* Request an interrupt-dispatch handoff on the next PIT tick. */
void timer_request_preemption(void);
/* Return non-zero when a scheduler tick should request a context switch. */
int timer_should_preempt(void);
uint64_t timer_irq_count(void);
uint64_t timer_preempt_count(void);
#endif
