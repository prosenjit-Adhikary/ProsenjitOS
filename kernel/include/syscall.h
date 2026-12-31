#ifndef PROSENJIT_SYSCALL_H
#define PROSENJIT_SYSCALL_H

#include <stdint.h>

struct pros_process;
struct pros_interrupt_frame;

/*
 * These buffers are shared with the assembly interrupt return path.
 * Volatile prevents the compiler from removing stores that IRETQ consumes.
 */
void syscall_debug_selected_frame(struct pros_interrupt_frame *next_frame);
void syscall_dispatch(volatile uint64_t *registers, volatile uint64_t *cpu_frame);
int syscall_selftest(struct pros_process *process);
int syscall_capture_user_test_results(struct pros_process *process);

#endif
