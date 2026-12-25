#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#include "cpu_local.h"
#include "pic.h"
#include "segment_state.h"
#include "timer.h"

static _Thread_local struct pros_cpu_local *test_current_cpu;
static _Atomic uint32_t start_workers;

struct timer_worker {
    struct pros_cpu_local cpu;
    uint64_t preemption_count;
};

struct pros_cpu_local *pros_segment_state_current_cpu(void) {
    return test_current_cpu;
}

int pic_init_for_timer(void) {
    return 0;
}

static void *timer_worker_main(void *opaque) {
    struct timer_worker *worker = (struct timer_worker *)opaque;
    test_current_cpu = &worker->cpu;
    while (atomic_load_explicit(&start_workers, memory_order_acquire) == 0u)
        sched_yield();

    for (uint32_t i = 0u; i < 20u; ++i) {
        timer_dispatch(0);
        if (timer_should_preempt())
            ++worker->preemption_count;
    }
    return 0;
}

int main(void) {
    struct timer_worker bsp = {0};
    struct timer_worker ap = {0};
    pthread_t bsp_thread;
    pthread_t ap_thread;

    bsp.cpu.is_bsp = 1u;
    bsp.cpu.logical_id = 0u;
    ap.cpu.is_bsp = 0u;
    ap.cpu.logical_id = 1u;
    atomic_init(&start_workers, 0u);

    if (pthread_create(&bsp_thread, 0, timer_worker_main, &bsp) != 0 ||
        pthread_create(&ap_thread, 0, timer_worker_main, &ap) != 0) {
        fprintf(stderr, "failed to create concurrent timer workers\n");
        return 1;
    }
    atomic_store_explicit(&start_workers, 1u, memory_order_release);

    if (pthread_join(bsp_thread, 0) != 0 ||
        pthread_join(ap_thread, 0) != 0) {
        fprintf(stderr, "failed to join concurrent timer workers\n");
        return 1;
    }

    if (__atomic_load_n(&bsp.cpu.timer_local_tick_count, __ATOMIC_ACQUIRE) != 20u ||
        __atomic_load_n(&ap.cpu.timer_local_tick_count, __ATOMIC_ACQUIRE) != 20u ||
        __atomic_load_n(&bsp.cpu.timer_last_preempt_tick, __ATOMIC_ACQUIRE) != 20u ||
        __atomic_load_n(&ap.cpu.timer_last_preempt_tick, __ATOMIC_ACQUIRE) != 20u ||
        bsp.preemption_count != 2u || ap.preemption_count != 2u ||
        timer_ticks() != 20u || timer_irq_count() != 40u ||
        timer_preempt_count() != 4u) {
        fprintf(stderr,
                "per-CPU timer isolation failed: bsp_ticks=%llu ap_ticks=%llu "
                "global_ticks=%llu irq=%llu preempt=%llu bsp_preempt=%llu "
                "ap_preempt=%llu\n",
                (unsigned long long)__atomic_load_n(
                    &bsp.cpu.timer_local_tick_count, __ATOMIC_ACQUIRE),
                (unsigned long long)__atomic_load_n(
                    &ap.cpu.timer_local_tick_count, __ATOMIC_ACQUIRE),
                (unsigned long long)timer_ticks(),
                (unsigned long long)timer_irq_count(),
                (unsigned long long)timer_preempt_count(),
                (unsigned long long)bsp.preemption_count,
                (unsigned long long)ap.preemption_count);
        return 1;
    }

    puts("concurrent BSP/AP timer accounting and independent preemption cadence passed");
    return 0;
}
