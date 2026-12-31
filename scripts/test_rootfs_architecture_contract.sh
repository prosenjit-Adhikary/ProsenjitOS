#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOC="$ROOT/docs/ROOTFS-ARCHITECTURE.md"
API="$ROOT/kernel/include/rootfs.h"
IMPL="$ROOT/kernel/rootfs.c"
VFS="$ROOT/kernel/vfs.c"

for file in "$DOC" "$API" "$IMPL" "$VFS"; do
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
dir_open_body="$(awk '/^int vfs_process_dir_open\\(/ { inside = 1 } inside { print } /^static int vfs_dir_read_impl/ { exit }' "$VFS")"
grep -Fq 'path, &vnode, &auth, 0, 1' <<<"$dir_open_body"
grep -Fq 'vfs_namespace_operation_leave(mount)' <<<"$dir_open_body"
grep -Fq 'dir->vnode = vnode' <<<"$dir_open_body"

echo "ProsenjitOS: rootfs/VFS architecture contract passed"
