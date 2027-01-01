/* Kernel services that this focused ProsenjitFS host test must never reach. */
#include <stdio.h>
#include <stdlib.h>
#define NEVER(n) void n(void); void n(void) { fprintf(stderr, "stub reached: " #n "\n"); abort(); }
NEVER(address_space_destroy) NEVER(handle_table_close_all) NEVER(object_release)
NEVER(partition_device_init) NEVER(process_init) NEVER(process_lookup)
NEVER(process_register) NEVER(process_set_current) NEVER(process_set_state)
NEVER(process_unregister) NEVER(pros_file_admission_evaluate)
void *process_current(void); void *process_current(void) { return 0; }
void pros_health_record(void); void pros_health_record(void) {}
void pros_health_record_filesystem(void); void pros_health_record_filesystem(void) {}
void *kmalloc(unsigned long n); void *kmalloc(unsigned long n) { return malloc(n); }
void kfree(void *p); void kfree(void *p) { free(p); }
unsigned long heap_used_bytes(void); unsigned long heap_used_bytes(void) { return 0; }
NEVER(heap_test_fail_after) NEVER(heap_test_fail_clear) NEVER(heap_test_fail_was_triggered)
