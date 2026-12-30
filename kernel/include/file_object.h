#ifndef PROSENJIT_FILE_OBJECT_H
#define PROSENJIT_FILE_OBJECT_H

#include <stdint.h>

struct pros_process;
struct pros_file_object;
struct pros_object;
struct pros_vfs_file;

/* Allocate and open an existing file in the supplied current process context. */
int pros_file_object_create(struct pros_process *process, const char *path,
                             uint32_t flags, struct pros_file_object **out);
/* Return the embedded VFS handle while the caller owns an object reference. */
struct pros_vfs_file *pros_file_object_vfs(struct pros_file_object *file);
struct pros_object *pros_file_object_base(struct pros_file_object *file);
int pros_file_object_close(struct pros_file_object *file);
int pros_file_object_io_enter(struct pros_file_object *file);
void pros_file_object_io_leave(struct pros_file_object *file);
/* Retry one deferred provider close; safe to call from ordinary syscall context. */
void pros_file_object_reap_deferred(void);

#endif
