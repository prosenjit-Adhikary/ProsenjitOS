#ifndef PROSENJIT_SEGMENT_STATE_H
#define PROSENJIT_SEGMENT_STATE_H

#include <stdint.h>

struct pros_cpu_local;
struct pros_thread;

#define PROS_SEGMENT_STATE_OK       0
#define PROS_SEGMENT_STATE_EINVAL  -1
#define PROS_SEGMENT_STATE_ECPU    -2
#define PROS_SEGMENT_STATE_EBASE   -3
#define PROS_SEGMENT_STATE_EIO     -4
#define PROS_SEGMENT_STATE_ENOTSUP -5

#define PROS_MSR_IA32_FS_BASE          0xC0000100u
#define PROS_MSR_IA32_GS_BASE          0xC0000101u
#define PROS_MSR_IA32_KERNEL_GS_BASE   0xC0000102u

/* Resolve current GS_BASE to the matching validated CPU-local record. */
struct pros_cpu_local *pros_segment_state_current_cpu(void);

/* Install the per-CPU kernel GS base and clear user-controlled FSGSBASE. */
int pros_segment_state_init_cpu(struct pros_cpu_local *cpu);

/* Real privileged SWAPGS + vector-2 paranoid-entry round-trip test. */
int pros_segment_state_selftest(struct pros_cpu_local *cpu);
int pros_segment_state_thread_switch_selftest(void);

/* Save outgoing process FS/GS and load the incoming thread's segment state. */
int pros_segment_state_switch(struct pros_thread *prev,
                              struct pros_thread *next);

/* Save the outgoing process state and return the CPU to kernel-thread bases. */
int pros_segment_state_detach_current(struct pros_thread *prev);

/* Validate that a CPL3 syscall entered with kernel GS and the right thread bases. */
int pros_segment_state_validate_current_thread(const struct pros_thread *thread);
int pros_segment_state_validate_kernel_context(void);
void pros_segment_state_read_bases(uint64_t *gs_base, uint64_t *fs_base,
                                   uint64_t *kernel_gs_base);
void pros_segment_state_note_user_entry(void);
uint64_t pros_segment_state_user_entry_count(void);

/* Shared decision policy used by tests; 1 means paranoid entry must SWAPGS. */
int pros_segment_state_paranoid_needs_swapgs(void);

/* Called by the single kernel NMI dispatcher; only reads GS MSRs while the
 * controlled segment self-test is armed. Never locks, allocates or blocks. */
void pros_segment_state_nmi_observe(void);

#ifdef PROS_SEGMENT_STATE_HOST_TEST
void pros_segment_state_test_reset(void);
int pros_segment_state_test_set_msr(uint32_t msr, uint64_t value);
uint64_t pros_segment_state_test_get_msr(uint32_t msr);
void pros_segment_state_test_set_cr4(uint64_t value);
uint64_t pros_segment_state_test_get_cr4(void);
#endif

#endif
