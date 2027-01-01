#ifndef PROSENJIT_DIRECTORY_OBJECT_H
#define PROSENJIT_DIRECTORY_OBJECT_H

#include <stdint.h>

struct pros_process;
struct pros_directory_object;
struct pros_object;
struct pros_vfs_dir;

int pros_directory_object_create(struct pros_process *process,
                                 const char *path,
                                 struct pros_directory_object **out);
struct pros_object *pros_directory_object_base(
    struct pros_directory_object *directory);
struct pros_vfs_dir *pros_directory_object_vfs(
    struct pros_directory_object *directory);
void pros_directory_object_reap_deferred(void);
int pros_directory_object_io_enter(struct pros_directory_object *directory);
void pros_directory_object_io_leave(struct pros_directory_object *directory);

#endif
