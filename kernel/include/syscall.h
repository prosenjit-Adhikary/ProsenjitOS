#ifndef PROSENJIT_SYSCALL_H
#define PROSENJIT_SYSCALL_H

#include <stdint.h>

struct pros_process;
struct pros_interrupt_frame;

/*
 * These buffers are shared with the assembly interrupt return path.
 * Volatile prevents the compiler from removing stores that IRETQ consumes.
 */
struct pros_interrupt_frame *syscall_schedule_debug(
    struct pros_interrupt_frame *current_frame, uint32_t frame_kind);
void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame);
int syscall_selftest(struct pros_process *process);

#endif
