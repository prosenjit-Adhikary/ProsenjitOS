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

echo "ProsenjitOS: rootfs/VFS architecture contract passed"
