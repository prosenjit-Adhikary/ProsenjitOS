#!/usr/bin/env bash
# Focused host regression against the real ProsenjitFS, VFS and block layer.
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/prosenjitfs-truncate
mkdir -p "$out"
cc="${CC:-gcc}"
inc=(-Ikernel/include -Iinclude)
flags=(-std=gnu11 -O2 -g -fno-builtin -ffunction-sections -fdata-sections)

for source in kernel/vfs.c kernel/block.c kernel/security_file.c tests/prosenjitfs_truncate_stubs.c; do
    object="$out/$(basename "${source%.c}").o"
    "$cc" "${flags[@]}" "${inc[@]}" -c "$source" -o "$object"
done

"$cc" "${flags[@]}" -w -ffunction-sections -fdata-sections "${inc[@]}" \
    tests/prosenjitfs_truncate_test.c \
    "$out/vfs.o" "$out/block.o" "$out/security_file.o" "$out/prosenjitfs_truncate_stubs.o" \
    -Wl,--gc-sections -o "$out/test"
"$out/test"
