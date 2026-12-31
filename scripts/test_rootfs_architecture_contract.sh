#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOC="$ROOT/docs/ROOTFS-ARCHITECTURE.md"
API="$ROOT/kernel/include/rootfs.h"
IMPL="$ROOT/kernel/rootfs.c"
VFS="$ROOT/kernel/vfs.c"
PROCESS="$ROOT/kernel/process.c"
SYSCALL="$ROOT/kernel/syscall.c"
USER_ABI="$ROOT/include/abi/syscall.h"
ENTRY="$ROOT/boot/entry.asm"
KERNEL="$ROOT/kernel/kernel.c"

for file in "$DOC" "$API" "$IMPL" "$VFS" "$PROCESS" "$SYSCALL" "$USER_ABI" "$ENTRY" "$KERNEL"; do
  [[ -s "$file" ]] || { echo "Missing rootfs architecture contract input: $file" >&2; exit 1; }
done

for phrase in \
  'additional root-vnode reference' \
  'Each acquired root snapshot owns a vnode reference' \
  'draining state' \
  'does not discover a boot device' \
  'not substitutes for the external storage lifetime'; do
  grep -Fq "$phrase" "$DOC" || { echo "RootFS architecture documentation missing: $phrase" >&2; exit 1; }
done

grep -Fq 'pros_rootfs_snapshot_acquire' "$API"
grep -Fq 'pros_rootfs_snapshot_release' "$API"
grep -Fq 'pros_rootfs_unpublish' "$API"
grep -Fq 'pros_rootfs_complete_unmount' "$API"
grep -Fq 'vfs_mount_pin' "$VFS"
grep -Fq 'vfs_mount_unpin' "$VFS"
grep -Fq 'draining_mount' "$IMPL"

# Process DIR_OPEN must keep the mount namespace transaction from its
# root-bounded path lookup through publication of the owned directory handle.
# This prevents rename/unlink from moving the target outside process_root
# in the lookup-to-open window. Every post-lookup path must release the gate.
dir_open_body="$(awk '/^int vfs_process_dir_open\(/ { inside = 1 } inside { print } /^static int vfs_dir_read_impl/ { exit }' "$VFS")"
grep -Fq 'path, &vnode, &auth, 0, 1' <<<"$dir_open_body"
grep -Fq 'vfs_namespace_operation_leave(mount)' <<<"$dir_open_body"
grep -Fq 'dir->vnode = vnode' <<<"$dir_open_body"

grep -Fq 'vfs_process_namespace_mutate' "$VFS"
grep -Fq 'vfs_process_path_lookup_ctx(mount, process_root, process_cwd' "$VFS"
grep -Fq 'vfs_vnode_within_root(target, process_cwd)' "$VFS"
grep -Fq 'vfs_vnode_same_object' "$VFS"
grep -Fq 'same_node' "$ROOT/kernel/include/vfs.h"
grep -Fq '.same_node = pfs_vnode_same_node' "$ROOT/kernel/prosenjitfs.c"
grep -Fq 'a->inode_number == b->inode_number' "$ROOT/kernel/prosenjitfs.c"
grep -Fq 'a->generation == b->generation' "$ROOT/kernel/prosenjitfs.c"
grep -Fq 'parent->ops->mkdir' "$VFS"
grep -Fq 'parent->ops->unlink' "$VFS"
grep -Fq 'parent->ops->rmdir' "$VFS"
grep -Fq 'process_rooted_namespace_mutate' "$PROCESS"
grep -Fq 'vfs_process_mkdir' "$PROCESS"
grep -Fq 'vfs_process_unlink' "$PROCESS"
grep -Fq 'vfs_process_rmdir' "$PROCESS"
grep -Fq 'vfs_process_stat' "$VFS"
grep -Fq 'get_metadata_fresh' "$VFS"
grep -Fq '.get_metadata_fresh = pfs_vnode_get_metadata_fresh' "$ROOT/kernel/prosenjitfs.c"
grep -Fq 'if (!force_refresh && data->metadata_cache_valid)' "$ROOT/kernel/prosenjitfs.c"
grep -Fq 'vfs_process_rename' "$VFS"
grep -Fq 'process_stat' "$PROCESS"
grep -Fq 'process_rename' "$PROCESS"
grep -Fq 'vfs_vnode_within_root(source, new_parent)' "$VFS"
grep -Fq 'old_parent->ops->rename' "$VFS"
grep -Fq 'pfs_vnode_same_node(old_parent, new_parent)' "$ROOT/kernel/prosenjitfs.c"
grep -Fq "path[last_slash] = '\\0'" "$VFS"
grep -Fq 'const char *old_parent_path = 0' "$VFS"

for syscall in \
  'PROSENJIT_SYS_FILE_SEEK = 15' \
  'PROSENJIT_SYS_FILE_TRUNCATE = 16' \
  'PROSENJIT_SYS_MKDIR = 17' \
  'PROSENJIT_SYS_UNLINK = 18' \
  'PROSENJIT_SYS_RMDIR = 19' \
  'PROSENJIT_SYS_STAT = 20' \
  'PROSENJIT_SYS_RENAME = 21'; do
  grep -Fq "$syscall" "$USER_ABI" || {
    echo "RootFS syscall ABI is missing: $syscall" >&2
    exit 1
  }
done
grep -Fq 'case PROSENJIT_SYS_FILE_SEEK' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_FILE_TRUNCATE' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_MKDIR' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_UNLINK' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_RMDIR' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_STAT' "$SYSCALL"
grep -Fq 'case PROSENJIT_SYS_RENAME' "$SYSCALL"
grep -Fq 'thread_syscall_path_buffer(thread, 0u)' "$SYSCALL"
grep -Fq 'thread_syscall_path_buffer(thread, 1u)' "$SYSCALL"
grep -Fq 'thread_syscall_path_storage[PROS_THREAD_STACK_SLOT_COUNT]' "$ROOT/kernel/thread.c"
grep -Fq 'vfs_file_seek(file, value)' "$SYSCALL"
grep -Fq 'vfs_file_truncate(file, value)' "$SYSCALL"
grep -Fq 'PROSENJIT_SYSCALL_EEXIST' "$SYSCALL"
grep -Fq 'PROSENJIT_SYSCALL_ENOTEMPTY' "$SYSCALL"
grep -Fq 'PROSENJIT_SYSCALL_ENOTSUP' "$USER_ABI"
grep -Fq 'case PROS_VFS_ENOTSUP: return PROSENJIT_SYSCALL_ENOTSUP;' "$SYSCALL"
grep -Fq 'syscall_number <= PROSENJIT_SYS_RENAME' "$SYSCALL"
grep -Fq 'PROSENJIT_SYS_STAT' "$SYSCALL"
grep -Fq 'PROSENJIT_SYS_RENAME' "$SYSCALL"
grep -Fq 'rooted_extension_syscalls' "$SYSCALL"

# The native persistent-root CPL3 acceptance fixture must exercise all new
# calls, including process-relative paths and cwd removal protection.
for marker in 'mov rax, 15' 'mov rax, 16' 'mov rax, 17' \
              'mov rax, 18' 'mov rax, 19' 'mov rax, 20' 'mov rax, 21' \
              'cmp rax, -39' 'cmp rax, -16' 'cmp rax, -22' 'cmp rax, -95'; do
  grep -Fq "$marker" "$ENTRY" || {
    echo "RootFS CPL3 fixture is missing: $marker" >&2
    exit 1
  }
done
grep -Fq 'syscall_mutation_dir' "$KERNEL"
grep -Fq 'syscall_mutation_rel_file' "$KERNEL"
grep -Fq 'syscall_mutation_renamed_file' "$KERNEL"
grep -Fq 'syscall_mutation_moved_dir' "$KERNEL"
grep -Fq 'syscall_mutation_moved_file' "$KERNEL"
grep -Fq 'syscall_mutation_cycle_dir' "$KERNEL"
grep -Fq 'syscall_mutation_cycle_child' "$KERNEL"
grep -Fq 'syscall_mutation_cycle_dest' "$KERNEL"

echo "ProsenjitOS: rootfs/VFS architecture contract passed"
