#ifndef PROSENJIT_THREAD_LIFETIME_H
#define PROSENJIT_THREAD_LIFETIME_H

#include <stdint.h>

#define PROS_THREAD_LIFETIME_RETIRING (1ULL << 63)
#define PROS_THREAD_LIFETIME_COUNT_MASK 0xFFFFFFFFULL

/*
 * The low 32 bits count references; bit 63 seals the object against new
 * references while the sole creator reference is being reclaimed.
 */
static inline void pros_thread_lifetime_init(volatile uint64_t *word) {
    if (word)
        __atomic_store_n(word, 1u, __ATOMIC_RELEASE);
}

static inline int pros_thread_lifetime_get(volatile uint64_t *word) {
    if (!word) return -1;
    uint64_t value = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    for (;;) {
        uint64_t count = value & PROS_THREAD_LIFETIME_COUNT_MASK;
        if ((value & ~(PROS_THREAD_LIFETIME_RETIRING |
                       PROS_THREAD_LIFETIME_COUNT_MASK)) != 0u ||
            (value & PROS_THREAD_LIFETIME_RETIRING) || count == 0u ||
            count == PROS_THREAD_LIFETIME_COUNT_MASK)
            return -1;
        uint64_t desired = value + 1u;
        if (__atomic_compare_exchange_n(word, &value, desired, 0,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 0;
    }
}

static inline int pros_thread_lifetime_put(volatile uint64_t *word) {
    if (!word) return -1;
    uint64_t value = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    for (;;) {
        uint64_t count = value & PROS_THREAD_LIFETIME_COUNT_MASK;
        if ((value & ~(PROS_THREAD_LIFETIME_RETIRING |
                       PROS_THREAD_LIFETIME_COUNT_MASK)) != 0u ||
            count <= 1u || (value & PROS_THREAD_LIFETIME_RETIRING))
            return -1;
        uint64_t desired = value - 1u;
        if (__atomic_compare_exchange_n(word, &value, desired, 0,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return 0;
    }
}

static inline uint32_t pros_thread_lifetime_count(
    const volatile uint64_t *word) {
    if (!word) return 0u;
    return (uint32_t)(__atomic_load_n(word, __ATOMIC_ACQUIRE) &
                      PROS_THREAD_LIFETIME_COUNT_MASK);
}

static inline int pros_thread_lifetime_seal(volatile uint64_t *word) {
    uint64_t expected = 1u;
    return word && __atomic_compare_exchange_n(
        word, &expected, PROS_THREAD_LIFETIME_RETIRING | 1u, 0,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline void pros_thread_lifetime_unseal(volatile uint64_t *word) {
    uint64_t expected = PROS_THREAD_LIFETIME_RETIRING | 1u;
    if (word)
        (void)__atomic_compare_exchange_n(word, &expected, 1u, 0,
                                          __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED);
}

static inline int pros_thread_lifetime_is_unreferenced(
    const volatile uint64_t *word) {
    return word &&
        __atomic_load_n(word, __ATOMIC_ACQUIRE) == 1u;
}

#endif
