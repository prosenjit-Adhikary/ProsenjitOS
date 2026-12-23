#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu_local.h"
#include "process.h"
#include "segment_state.h"
#include "thread.h"
#include "user_segment_state.h"

static int expect(int condition, const char *message)
{
    if (condition) return 0;
    fprintf(stderr, "segment state test failed: %s\n", message);
    return 1;
}

int main(void)
{
    struct pros_cpu_local cpu;
    struct pros_process process_a, process_b;
    struct pros_thread thread_a, thread_b, kernel_thread;
    int failures = 0;

    memset(&cpu, 0, sizeof(cpu));
    memset(&process_a, 0, sizeof(process_a));
    memset(&process_b, 0, sizeof(process_b));
    memset(&thread_a, 0, sizeof(thread_a));
    memset(&thread_b, 0, sizeof(thread_b));
    memset(&kernel_thread, 0, sizeof(kernel_thread));

    cpu.self = 0x00200000u;
    thread_a.owner_kind = PROS_THREAD_OWNER_PROCESS;
    thread_a.process = &process_a;
    pros_user_segment_state_init(&thread_a.user_segments);
    thread_b.owner_kind = PROS_THREAD_OWNER_PROCESS;
    thread_b.process = &process_b;
    pros_user_segment_state_init(&thread_b.user_segments);
    kernel_thread.owner_kind = PROS_THREAD_OWNER_KERNEL;

    pros_segment_state_test_reset();
    pros_segment_state_test_set_cr4(1ULL << 16);
    failures += expect(pros_segment_state_init_cpu(&cpu) ==
                       PROS_SEGMENT_STATE_OK,
                       "initialize per-CPU GS and clear FSGSBASE");
    failures += expect(pros_segment_state_test_get_cr4() == 0u,
                       "FSGSBASE CR4 bit is cleared");
    failures += expect(pros_segment_state_test_get_msr(PROS_MSR_IA32_GS_BASE) ==
                       cpu.self,
                       "kernel GS base points at the CPU-local record");
    failures += expect(pros_segment_state_test_get_msr(
                           PROS_MSR_IA32_KERNEL_GS_BASE) == 0u &&
                       pros_segment_state_test_get_msr(
                           PROS_MSR_IA32_FS_BASE) == 0u,
                       "initial user segment bases are zero");

    pros_segment_state_test_set_msr(PROS_MSR_IA32_FS_BASE,
                                    PROS_USER_SEGMENT_BASE_MIN + 0x1000u);
    pros_segment_state_test_set_msr(PROS_MSR_IA32_KERNEL_GS_BASE,
                                    PROS_USER_SEGMENT_BASE_MIN + 0x2000u);
    failures += expect(pros_user_segment_state_set(
                           &thread_b.user_segments,
                           PROS_USER_SEGMENT_BASE_MIN + 0x3000u,
                           PROS_USER_SEGMENT_BASE_MIN + 0x4000u) == 0,
                       "prepare incoming process segment state");
    failures += expect(pros_segment_state_switch(&thread_a, &thread_b) ==
                       PROS_SEGMENT_STATE_OK,
                       "switch between two process threads");
    failures += expect(thread_a.user_segments.fs_base ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x1000u &&
                       thread_a.user_segments.gs_base ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x2000u,
                       "save outgoing FS and user GS from MSRs");
    failures += expect(pros_segment_state_test_get_msr(PROS_MSR_IA32_FS_BASE) ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x3000u &&
                       pros_segment_state_test_get_msr(
                           PROS_MSR_IA32_KERNEL_GS_BASE) ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x4000u,
                       "restore incoming FS and user GS to MSRs");
    failures += expect(pros_segment_state_validate_current_thread(&thread_b) ==
                       PROS_SEGMENT_STATE_OK,
                       "validate the active process thread's MSR state");
    pros_segment_state_note_user_entry();
    failures += expect(pros_segment_state_user_entry_count() == 1u,
                       "count validated CPL3 syscall entries");

    failures += expect(pros_segment_state_switch(&thread_b, &thread_a) ==
                       PROS_SEGMENT_STATE_OK,
                       "switch back to the previous process thread");
    failures += expect(thread_b.user_segments.fs_base ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x3000u &&
                       thread_b.user_segments.gs_base ==
                       PROS_USER_SEGMENT_BASE_MIN + 0x4000u,
                       "save second thread's segment state independently");
    failures += expect(pros_segment_state_test_get_msr(PROS_MSR_IA32_FS_BASE) ==
                       thread_a.user_segments.fs_base &&
                       pros_segment_state_test_get_msr(
                           PROS_MSR_IA32_KERNEL_GS_BASE) ==
                       thread_a.user_segments.gs_base,
                       "restore first thread's segment state");

    failures += expect(pros_segment_state_switch(&thread_a, &kernel_thread) ==
                       PROS_SEGMENT_STATE_OK,
                       "switch from a process thread to a kernel thread");
    failures += expect(pros_segment_state_test_get_msr(PROS_MSR_IA32_FS_BASE) ==
                       0u &&
                       pros_segment_state_test_get_msr(
                           PROS_MSR_IA32_KERNEL_GS_BASE) == 0u,
                       "kernel threads run with zero FS and user GS bases");
    failures += expect(pros_segment_state_switch(&kernel_thread, &thread_b) ==
                       PROS_SEGMENT_STATE_OK,
                       "switch from kernel thread to process thread");

    {
        uint64_t old_fs = pros_segment_state_test_get_msr(PROS_MSR_IA32_FS_BASE);
        uint64_t old_gs = pros_segment_state_test_get_msr(
            PROS_MSR_IA32_KERNEL_GS_BASE);
        struct pros_user_segment_state old_a = thread_a.user_segments;
        thread_b.user_segments.fs_base = 0x2000u;
        failures += expect(pros_segment_state_switch(&thread_a, &thread_b) ==
                           PROS_SEGMENT_STATE_EINVAL,
                           "reject invalid incoming thread segment state");
        failures += expect(pros_segment_state_test_get_msr(
                               PROS_MSR_IA32_FS_BASE) == old_fs &&
                           pros_segment_state_test_get_msr(
                               PROS_MSR_IA32_KERNEL_GS_BASE) == old_gs,
                           "invalid switch leaves both MSRs unchanged");
        failures += expect(thread_a.user_segments.fs_base == old_a.fs_base &&
                           thread_a.user_segments.gs_base == old_a.gs_base,
                           "invalid switch does not overwrite outgoing state");
        pros_user_segment_state_init(&thread_b.user_segments);
    }

    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE,
                                    PROS_USER_SEGMENT_BASE_MIN + 0x8000u);
    failures += expect(pros_segment_state_switch(&thread_b, &thread_a) ==
                       PROS_SEGMENT_STATE_ECPU,
                       "refuse scheduler switch when kernel GS is not active");
    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE, cpu.self);
    pros_segment_state_test_set_msr(PROS_MSR_IA32_FS_BASE,
                                    thread_b.user_segments.fs_base);
    pros_segment_state_test_set_msr(PROS_MSR_IA32_KERNEL_GS_BASE,
                                    thread_b.user_segments.gs_base);
    failures += expect(pros_segment_state_detach_current(&thread_b) ==
                       PROS_SEGMENT_STATE_OK,
                       "detach process thread and clear user bases");
    failures += expect(pros_segment_state_validate_kernel_context() ==
                       PROS_SEGMENT_STATE_OK,
                       "detached CPU has only kernel GS active");

    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE, 0u);
    failures += expect(pros_segment_state_paranoid_needs_swapgs() == 1,
                       "paranoid entry swaps from zero user GS base");
    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE,
                                    PROS_USER_SEGMENT_BASE_MIN);
    failures += expect(pros_segment_state_paranoid_needs_swapgs() == 1,
                       "paranoid entry swaps from bounded user GS base");
    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE, cpu.self);
    failures += expect(pros_segment_state_paranoid_needs_swapgs() == 0,
                       "paranoid entry does not swap from kernel CPU-local GS");
    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE, 0x2000u);
    failures += expect(pros_segment_state_paranoid_needs_swapgs() == -1,
                       "reject a GS base in the unmapped supervisor guard range");
    pros_segment_state_test_set_msr(PROS_MSR_IA32_GS_BASE, cpu.self);
    failures += expect(pros_segment_state_thread_switch_selftest() ==
                       PROS_SEGMENT_STATE_OK,
                       "hardware-compatible FS/GS thread-switch sequence");
    failures += expect(pros_segment_state_selftest(&cpu) ==
                       PROS_SEGMENT_STATE_ENOTSUP,
                       "privileged SWAPGS test is not run in host mode");

    if (failures) return 1;
    puts("per-thread FS/GS MSR switch and paranoid SWAPGS policy tests passed");
    return 0;
}
