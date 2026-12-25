#include "segment_state.h"
#include "cpu_local.h"
#include "thread.h"
#include "user_segment_state.h"
#include "kernel_cpu.h"

#include <stddef.h>

#define CR4_FSGSBASE (1ULL << 16)
#define RFLAGS_IF    (1ULL << 9)

static volatile uint64_t segment_user_entries;
static volatile uint64_t nmi_count;
static volatile uint32_t nmi_selftest_armed;
static volatile uint32_t nmi_selftest_seen;
static volatile uint64_t nmi_expected_kernel_gs;
static volatile uint64_t nmi_expected_user_gs;

#ifdef PROS_SEGMENT_STATE_HOST_TEST
static uint64_t test_msr_fs;
static uint64_t test_msr_gs;
static uint64_t test_msr_kernel_gs;
static uint64_t test_cr4;

void pros_segment_state_test_reset(void)
{
    test_msr_fs = 0u;
    test_msr_gs = 0u;
    test_msr_kernel_gs = 0u;
    test_cr4 = 0u;
    segment_user_entries = 0u;
    nmi_count = 0u;
    nmi_selftest_armed = 0u;
    nmi_selftest_seen = 0u;
    nmi_expected_kernel_gs = 0u;
    nmi_expected_user_gs = 0u;
}

int pros_segment_state_test_set_msr(uint32_t msr, uint64_t value)
{
    if (msr == PROS_MSR_IA32_FS_BASE) test_msr_fs = value;
    else if (msr == PROS_MSR_IA32_GS_BASE) test_msr_gs = value;
    else if (msr == PROS_MSR_IA32_KERNEL_GS_BASE) test_msr_kernel_gs = value;
    else return PROS_SEGMENT_STATE_EINVAL;
    return PROS_SEGMENT_STATE_OK;
}

uint64_t pros_segment_state_test_get_msr(uint32_t msr)
{
    if (msr == PROS_MSR_IA32_FS_BASE) return test_msr_fs;
    if (msr == PROS_MSR_IA32_GS_BASE) return test_msr_gs;
    if (msr == PROS_MSR_IA32_KERNEL_GS_BASE) return test_msr_kernel_gs;
    return UINT64_MAX;
}

void pros_segment_state_test_set_cr4(uint64_t value) { test_cr4 = value; }
uint64_t pros_segment_state_test_get_cr4(void) { return test_cr4; }
#endif

static uint64_t segment_read_msr(uint32_t msr)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    return pros_segment_state_test_get_msr(msr);
#else
    uint32_t low, high;
    __asm__ volatile ("rdmsr"
                      : "=a"(low), "=d"(high)
                      : "c"(msr)
                      : "memory");
    return ((uint64_t)high << 32) | low;
#endif
}

static void segment_write_msr(uint32_t msr, uint64_t value)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    (void)pros_segment_state_test_set_msr(msr, value);
#else
    __asm__ volatile ("wrmsr"
                      :
                      : "c"(msr), "a"((uint32_t)value),
                        "d"((uint32_t)(value >> 32))
                      : "memory");
#endif
}

static uint64_t segment_read_cr4(void)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    return pros_segment_state_test_get_cr4();
#else
    uint64_t value;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(value) : : "memory");
    return value;
#endif
}

static void segment_write_cr4(uint64_t value)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    pros_segment_state_test_set_cr4(value);
#else
    __asm__ volatile ("mov %0, %%cr4" : : "r"(value) : "memory");
#endif
}

static uint64_t segment_irq_save(void)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    return 0u;
#else
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) : : "memory");
    return flags;
#endif
}

static void segment_irq_restore(uint64_t flags)
{
#ifndef PROS_SEGMENT_STATE_HOST_TEST
    if (flags & RFLAGS_IF)
        __asm__ volatile ("sti" : : : "memory");
#else
    (void)flags;
#endif
}

/* Once a CPU is online, a merely canonical kernel GS base is not enough:
 * it must identify this exact CPU-local record, never a sibling's record. */
static int segment_kernel_gs_matches_current_cpu(uint64_t gs_base)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    return pros_kernel_segment_base_valid(gs_base);
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local();
    return cpu && cpu->self == (uint64_t)(uintptr_t)cpu &&
           gs_base == cpu->self;
#endif
}

/*
 * NMI-safe current CPU resolution. The local APIC ID selects a validated
 * candidate record even before the AP online bit is published; GS_BASE must
 * independently match that record. This keeps privileged FS/GS MSR access
 * inside the segment-state owner and rejects stale/sibling CPU-local bases.
 */
struct pros_cpu_local *pros_segment_state_current_cpu(void)
{
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    return 0;
#else
    struct pros_cpu_local *cpu = kernel_cpu_current_local_candidate();
    uint64_t gs_base;
    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu)
        return 0;
    gs_base = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    if (!pros_kernel_segment_base_valid(gs_base) || gs_base != cpu->self)
        return 0;
    return cpu;
#endif
}

static int segment_thread_kind_valid(const struct pros_thread *thread)
{
    if (!thread) return 0;
    if (thread->owner_kind == PROS_THREAD_OWNER_PROCESS)
        return thread->process != 0 &&
               pros_user_segment_state_validate(&thread->user_segments);
    if (thread->owner_kind == PROS_THREAD_OWNER_KERNEL)
        return thread->process == 0;
    return 0;
}

int pros_segment_state_init_cpu(struct pros_cpu_local *cpu)
{
    uint64_t kernel_gs;

    if (!cpu || !cpu->self)
        return PROS_SEGMENT_STATE_EINVAL;
    kernel_gs = cpu->self;
#ifdef PROS_SEGMENT_STATE_HOST_TEST
    if (!segment_kernel_gs_matches_current_cpu(kernel_gs))
        return PROS_SEGMENT_STATE_ECPU;
#else
    /* The AP is deliberately offline until its READY/online handshake.
     * Validate it against the LAPIC ID and full candidate registry instead
     * of the normal online-only scheduler accessor. */
    if (kernel_cpu_current_local_candidate() != cpu)
        return PROS_SEGMENT_STATE_ECPU;
#endif
#ifndef PROS_SEGMENT_STATE_HOST_TEST
    if (cpu->self != (uint64_t)(uintptr_t)cpu)
        return PROS_SEGMENT_STATE_EINVAL;
#endif

    /* FSGSBASE must stay disabled: userspace may not bypass kernel validation. */
    segment_write_cr4(segment_read_cr4() & ~CR4_FSGSBASE);
    if (segment_read_cr4() & CR4_FSGSBASE)
        return PROS_SEGMENT_STATE_EIO;

    /* Publish kernel GS first so an intervening NMI never sees a half-pair. */
    segment_write_msr(PROS_MSR_IA32_GS_BASE, kernel_gs);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE, 0u);
    segment_write_msr(PROS_MSR_IA32_FS_BASE, 0u);

    if (segment_read_msr(PROS_MSR_IA32_GS_BASE) != kernel_gs ||
        segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE) != 0u ||
        segment_read_msr(PROS_MSR_IA32_FS_BASE) != 0u)
        return PROS_SEGMENT_STATE_EIO;
    return PROS_SEGMENT_STATE_OK;
}

int pros_segment_state_switch(struct pros_thread *prev,
                              struct pros_thread *next)
{
    uint64_t current_fs, current_user_gs, next_fs, next_user_gs;
    uint64_t flags = segment_irq_save();
    int result = PROS_SEGMENT_STATE_OK;

    if (!next || !segment_thread_kind_valid(next)) {
        result = PROS_SEGMENT_STATE_EINVAL;
        goto out;
    }
    if (prev == next) {
        result = pros_segment_state_validate_current_thread(prev);
        goto out;
    }
    if (prev && !segment_thread_kind_valid(prev)) {
        result = PROS_SEGMENT_STATE_EINVAL;
        goto out;
    }

    if (!segment_kernel_gs_matches_current_cpu(
            segment_read_msr(PROS_MSR_IA32_GS_BASE))) {
        result = PROS_SEGMENT_STATE_ECPU;
        goto out;
    }

    current_fs = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    current_user_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);

    if (prev && prev->owner_kind == PROS_THREAD_OWNER_PROCESS) {
        if (!pros_user_segment_base_valid(current_fs) ||
            !pros_user_segment_base_valid(current_user_gs)) {
            result = PROS_SEGMENT_STATE_EBASE;
            goto out;
        }
    } else if (current_fs != 0u || current_user_gs != 0u) {
        /* Kernel threads and the bootstrap context own no user segment bases. */
        result = PROS_SEGMENT_STATE_EBASE;
        goto out;
    }

    if (next->owner_kind == PROS_THREAD_OWNER_PROCESS) {
        next_fs = next->user_segments.fs_base;
        next_user_gs = next->user_segments.gs_base;
    } else {
        next_fs = 0u;
        next_user_gs = 0u;
    }

    /* All inputs are validated before either privileged MSR is changed. */
    if (prev && prev->owner_kind == PROS_THREAD_OWNER_PROCESS) {
        if (pros_user_segment_state_set(&prev->user_segments,
                                        current_fs, current_user_gs) != 0) {
            result = PROS_SEGMENT_STATE_EBASE;
            goto out;
        }
    }
    segment_write_msr(PROS_MSR_IA32_FS_BASE, next_fs);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE, next_user_gs);

out:
    segment_irq_restore(flags);
    return result;
}

int pros_segment_state_detach_current(struct pros_thread *prev)
{
    uint64_t current_fs, current_user_gs;
    uint64_t flags = segment_irq_save();
    int result = PROS_SEGMENT_STATE_OK;

    if (!segment_kernel_gs_matches_current_cpu(
            segment_read_msr(PROS_MSR_IA32_GS_BASE))) {
        result = PROS_SEGMENT_STATE_ECPU;
        goto out;
    }

    current_fs = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    current_user_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    if (prev) {
        if (!segment_thread_kind_valid(prev)) {
            result = PROS_SEGMENT_STATE_EINVAL;
            goto out;
        }
        if (prev->owner_kind == PROS_THREAD_OWNER_PROCESS) {
            if (!pros_user_segment_base_valid(current_fs) ||
                !pros_user_segment_base_valid(current_user_gs) ||
                pros_user_segment_state_set(&prev->user_segments,
                                            current_fs, current_user_gs) != 0) {
                result = PROS_SEGMENT_STATE_EBASE;
                goto out;
            }
        } else if (current_fs != 0u || current_user_gs != 0u) {
            result = PROS_SEGMENT_STATE_EBASE;
            goto out;
        }
    } else if (current_fs != 0u || current_user_gs != 0u) {
        result = PROS_SEGMENT_STATE_EBASE;
        goto out;
    }

    segment_write_msr(PROS_MSR_IA32_FS_BASE, 0u);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE, 0u);

out:
    segment_irq_restore(flags);
    return result;
}

int pros_segment_state_validate_current_thread(const struct pros_thread *thread)
{
    uint64_t kernel_gs, fs_base, user_gs;
    uint64_t flags = segment_irq_save();
    int result = PROS_SEGMENT_STATE_OK;

    if (!segment_thread_kind_valid(thread)) {
        result = PROS_SEGMENT_STATE_EINVAL;
        goto out;
    }
    kernel_gs = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    if (!segment_kernel_gs_matches_current_cpu(kernel_gs)) {
        result = PROS_SEGMENT_STATE_ECPU;
        goto out;
    }

    fs_base = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    user_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    if (thread->owner_kind == PROS_THREAD_OWNER_PROCESS) {
        if (fs_base != thread->user_segments.fs_base ||
            user_gs != thread->user_segments.gs_base)
            result = PROS_SEGMENT_STATE_EBASE;
    } else if (fs_base != 0u || user_gs != 0u) {
        result = PROS_SEGMENT_STATE_EBASE;
    }

out:
    segment_irq_restore(flags);
    return result;
}

void pros_segment_state_read_bases(uint64_t *gs_base, uint64_t *fs_base,
                                   uint64_t *kernel_gs_base)
{
    uint64_t flags = segment_irq_save();
    if (gs_base) *gs_base = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    if (fs_base) *fs_base = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    if (kernel_gs_base)
        *kernel_gs_base = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    segment_irq_restore(flags);
}

int pros_segment_state_validate_kernel_context(void)
{
    uint64_t kernel_gs, fs_base, user_gs;
    uint64_t flags = segment_irq_save();
    int result = PROS_SEGMENT_STATE_OK;

    kernel_gs = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    fs_base = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    user_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    if (!segment_kernel_gs_matches_current_cpu(kernel_gs))
        result = PROS_SEGMENT_STATE_ECPU;
    else if (fs_base != 0u || user_gs != 0u)
        result = PROS_SEGMENT_STATE_EBASE;

    segment_irq_restore(flags);
    return result;
}

void pros_segment_state_note_user_entry(void)
{
    __atomic_fetch_add(&segment_user_entries, 1u, __ATOMIC_RELAXED);
}

uint64_t pros_segment_state_user_entry_count(void)
{
    return __atomic_load_n(&segment_user_entries, __ATOMIC_ACQUIRE);
}

int pros_segment_state_paranoid_needs_swapgs(void)
{
    uint64_t gs_base = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    if (pros_user_segment_base_valid(gs_base)) return 1;
    if (pros_kernel_segment_base_valid(gs_base)) return 0;
    return -1;
}

void pros_segment_state_nmi_observe(void)
{
    __atomic_fetch_add(&nmi_count, 1u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&nmi_selftest_armed, __ATOMIC_ACQUIRE)) {
        uint64_t gs = segment_read_msr(PROS_MSR_IA32_GS_BASE);
        uint64_t kernel_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
        uint32_t seen = (gs == nmi_expected_kernel_gs &&
                         kernel_gs == nmi_expected_user_gs) ? 1u : 2u;
        __atomic_store_n(&nmi_selftest_seen, seen, __ATOMIC_RELEASE);
    }
}

#ifdef PROS_SEGMENT_STATE_HOST_TEST
int pros_segment_state_selftest(struct pros_cpu_local *cpu)
{
    (void)cpu;
    return PROS_SEGMENT_STATE_ENOTSUP;
}
#else
int pros_segment_state_selftest(struct pros_cpu_local *cpu)
{
    uint64_t flags, saved_fs, saved_gs, saved_kernel_gs;
    const uint64_t test_fs = PROS_USER_SEGMENT_BASE_MIN + 0x1000u;
    const uint64_t test_user_gs = PROS_USER_SEGMENT_BASE_MIN + 0x2000u;
    uint64_t observed_gs, observed_kernel_gs;
    int result = PROS_SEGMENT_STATE_OK;

    if (!cpu || cpu->self != (uint64_t)(uintptr_t)cpu)
        return PROS_SEGMENT_STATE_EINVAL;

    __asm__ volatile ("pushfq; popq %0; cli"
                      : "=r"(flags) : : "memory");
    saved_fs = segment_read_msr(PROS_MSR_IA32_FS_BASE);
    saved_gs = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    saved_kernel_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    if (saved_gs != cpu->self ||
        saved_kernel_gs != 0u || saved_fs != 0u) {
        result = PROS_SEGMENT_STATE_ECPU;
        goto restore;
    }

    segment_write_msr(PROS_MSR_IA32_FS_BASE, test_fs);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE, test_user_gs);
    __asm__ volatile ("swapgs" : : : "memory");
    observed_gs = segment_read_msr(PROS_MSR_IA32_GS_BASE);
    observed_kernel_gs = segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE);
    __asm__ volatile ("swapgs" : : : "memory");
    if (observed_gs != test_user_gs ||
        observed_kernel_gs != cpu->self ||
        segment_read_msr(PROS_MSR_IA32_GS_BASE) !=
            cpu->self ||
        segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE) != test_user_gs ||
        segment_read_msr(PROS_MSR_IA32_FS_BASE) != test_fs) {
        result = PROS_SEGMENT_STATE_EIO;
        goto restore;
    }

    /* Exercise the same paranoid vector-2 entry used by hardware NMI. */
    nmi_expected_kernel_gs = cpu->self;
    nmi_expected_user_gs = test_user_gs;
    nmi_selftest_seen = 0u;
    __atomic_store_n(&nmi_selftest_armed, 1u, __ATOMIC_RELEASE);
    segment_write_msr(PROS_MSR_IA32_GS_BASE, test_user_gs);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE,
                      cpu->self);
    __asm__ volatile ("int $2" : : : "memory");
    __atomic_store_n(&nmi_selftest_armed, 0u, __ATOMIC_RELEASE);

    if (__atomic_load_n(&nmi_selftest_seen, __ATOMIC_ACQUIRE) != 1u ||
        segment_read_msr(PROS_MSR_IA32_GS_BASE) != test_user_gs ||
        segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE) !=
            cpu->self)
        result = PROS_SEGMENT_STATE_EIO;

restore:
    __atomic_store_n(&nmi_selftest_armed, 0u, __ATOMIC_RELEASE);
    segment_write_msr(PROS_MSR_IA32_FS_BASE, saved_fs);
    segment_write_msr(PROS_MSR_IA32_KERNEL_GS_BASE, saved_kernel_gs);
    segment_write_msr(PROS_MSR_IA32_GS_BASE, saved_gs);
    if (flags & RFLAGS_IF)
        __asm__ volatile ("sti" : : : "memory");
    return result;
}
#endif


/*
 * Exercise the real FS_BASE/KERNEL_GS_BASE scheduler path with two synthetic
 * process threads. This is a hardware MSR test, not a live CPL3 scheduling
 * test; the latter remains a separate acceptance gate.
 */
int pros_segment_state_thread_switch_selftest(void)
{
    static struct pros_process process_a;
    static struct pros_process process_b;
    static struct pros_thread thread_a;
    static struct pros_thread thread_b;
    const uint64_t a_fs = PROS_USER_SEGMENT_BASE_MIN + 0x1000u;
    const uint64_t a_gs = PROS_USER_SEGMENT_BASE_MIN + 0x2000u;
    const uint64_t b_fs = PROS_USER_SEGMENT_BASE_MIN + 0x3000u;
    const uint64_t b_gs = PROS_USER_SEGMENT_BASE_MIN + 0x4000u;
    struct pros_thread *active = 0;
    uint64_t expected_kernel_gs, kernel_gs, fs_base, user_gs;

    if (pros_segment_state_validate_kernel_context() != PROS_SEGMENT_STATE_OK)
        return PROS_SEGMENT_STATE_ECPU;

    thread_a.owner_kind = PROS_THREAD_OWNER_PROCESS;
    thread_a.process = &process_a;
    pros_user_segment_state_init(&thread_a.user_segments);
    thread_b.owner_kind = PROS_THREAD_OWNER_PROCESS;
    thread_b.process = &process_b;
    pros_user_segment_state_init(&thread_b.user_segments);

    if (pros_user_segment_state_set(&thread_a.user_segments, a_fs, a_gs) != 0 ||
        pros_user_segment_state_set(&thread_b.user_segments, b_fs, b_gs) != 0)
        return PROS_SEGMENT_STATE_EBASE;

    pros_segment_state_read_bases(&expected_kernel_gs, &fs_base, &user_gs);
    if (fs_base != 0u || user_gs != 0u)
        return PROS_SEGMENT_STATE_EBASE;

    if (pros_segment_state_switch(0, &thread_a) != PROS_SEGMENT_STATE_OK)
        return PROS_SEGMENT_STATE_EIO;
    active = &thread_a;
    if (pros_segment_state_validate_current_thread(active) !=
        PROS_SEGMENT_STATE_OK)
        goto fail;

    if (pros_segment_state_switch(&thread_a, &thread_b) !=
        PROS_SEGMENT_STATE_OK)
        goto fail;
    active = &thread_b;
    if (pros_segment_state_validate_current_thread(active) !=
        PROS_SEGMENT_STATE_OK)
        goto fail;
    pros_segment_state_read_bases(&kernel_gs, &fs_base, &user_gs);
    if (kernel_gs != expected_kernel_gs || fs_base != b_fs ||
        user_gs != b_gs || thread_a.user_segments.fs_base != a_fs ||
        thread_a.user_segments.gs_base != a_gs)
        goto fail;

    if (pros_segment_state_switch(&thread_b, &thread_a) !=
        PROS_SEGMENT_STATE_OK)
        goto fail;
    active = &thread_a;
    if (pros_segment_state_validate_current_thread(active) !=
        PROS_SEGMENT_STATE_OK ||
        thread_b.user_segments.fs_base != b_fs ||
        thread_b.user_segments.gs_base != b_gs ||
        segment_read_msr(PROS_MSR_IA32_FS_BASE) != a_fs ||
        segment_read_msr(PROS_MSR_IA32_KERNEL_GS_BASE) != a_gs)
        goto fail;

    if (pros_segment_state_detach_current(active) != PROS_SEGMENT_STATE_OK)
        goto fail;
    active = 0;
    if (pros_segment_state_validate_kernel_context() != PROS_SEGMENT_STATE_OK)
        return PROS_SEGMENT_STATE_EIO;
    return PROS_SEGMENT_STATE_OK;

fail:
    if (active)
        (void)pros_segment_state_detach_current(active);
    return PROS_SEGMENT_STATE_EIO;
}
