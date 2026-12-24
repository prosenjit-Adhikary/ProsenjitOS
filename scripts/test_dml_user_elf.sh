#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
LD_BIN="${LD:-ld}"
READELF_BIN="${READELF:-readelf}"
NM_BIN="${NM:-nm}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
mkdir -p "$TMP_DIR"

ENTRY_ASM="$ROOT/user/desktop/dml_user_smoke_entry.S"
if grep -Eq '^[[:space:]]*(cli|hlt)([[:space:]]|$)' "$ENTRY_ASM"; then
  echo "DML CPL3 entry contains a privileged fallback instruction" >&2
  exit 1
fi

CFLAGS=(
  -std=c11 -Wall -Wextra -Werror -pedantic -O2
  -m64 -march=x86-64 -mtune=generic -mcmodel=large
  -ffreestanding -fno-builtin -fno-pie -fno-stack-protector
  -fno-asynchronous-unwind-tables -fno-unwind-tables
  -Wframe-larger-than=2048
  -DPROS_DML_NATIVE_STOP_POLL_LIMIT=8
  -mno-red-zone -mno-sse -mno-mmx
  -I"$ROOT/user/desktop" -I"$ROOT/include"
)

for source in \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/user/desktop/dml_runtime.c" \
  "$ROOT/user/desktop/dml_session_group.c" \
  "$ROOT/user/desktop/dml_native_backend.c" \
  "$ROOT/user/desktop/dml_session_control.c" \
  "$ROOT/tests/dml_cpl3_runtime_smoke.c"; do
  object="$TMP_DIR/$(basename "${source%.c}").o"
  "$CC_BIN" "${CFLAGS[@]}" -c "$source" -o "$object"
done

"$CC_BIN" -m64 -ffreestanding -fno-pie -fno-stack-protector \
  -mno-red-zone -mno-sse -mno-mmx -mcmodel=large -c \
  "$ROOT/user/desktop/dml_user_smoke_entry.S" \
  -o "$TMP_DIR/dml_user_smoke_entry.o"

"$LD_BIN" -m elf_x86_64 -static -nostdlib -z max-page-size=0x1000 \
  -T "$ROOT/user/desktop/dml_user.ld" \
  "$TMP_DIR/dml_user_smoke_entry.o" \
  "$TMP_DIR/desktop_manager.o" \
  "$TMP_DIR/dml_runtime.o" \
  "$TMP_DIR/dml_session_group.o" \
  "$TMP_DIR/dml_native_backend.o" \
  "$TMP_DIR/dml_session_control.o" \
  "$TMP_DIR/dml_cpl3_runtime_smoke.o" \
  -o "$TMP_DIR/dml-runtime-smoke.elf"

"$NM_BIN" -u "$TMP_DIR/dml-runtime-smoke.elf" > "$TMP_DIR/undefined.txt"
if [[ -s "$TMP_DIR/undefined.txt" ]]; then
  echo "DML user ELF contains unresolved symbols:" >&2
  cat "$TMP_DIR/undefined.txt" >&2
  exit 1
fi

"$READELF_BIN" -hW "$TMP_DIR/dml-runtime-smoke.elf" > "$TMP_DIR/header.txt"
grep -Eq 'Type: *EXEC' "$TMP_DIR/header.txt"
grep -Eq 'Machine: *Advanced Micro Devices X86-64' "$TMP_DIR/header.txt"
"$READELF_BIN" -lW "$TMP_DIR/dml-runtime-smoke.elf" > "$TMP_DIR/program-headers.txt"

python3 - "$TMP_DIR/dml-runtime-smoke.elf" <<'PY'
import struct
import sys

image = open(sys.argv[1], "rb").read()
if len(image) < 64 or len(image) > 0x02000000:
    raise SystemExit("DML ELF file size is outside the kernel loader limit")
eh = struct.unpack_from("<16sHHIQQQIHHHHHH", image, 0)
ident, elf_type, machine, version, entry, phoff, shoff, flags, ehsize, phentsize, phnum, shentsize, shnum, shstrndx = eh
if ident[:4] != b"\x7fELF" or ident[4:7] != bytes((2, 1, 1)) or ident[7] not in (0, 3):
    raise SystemExit("DML artifact is not supported little-endian ELF64")
if elf_type != 2 or machine != 62 or version != 1:
    raise SystemExit("DML artifact is not x86-64 ET_EXEC")
if ehsize != 64 or phentsize != 56 or phnum == 0 or phnum > 128:
    raise SystemExit("DML ELF header/program-header layout is invalid")
if phoff < ehsize or phoff % 8 != 0:
    raise SystemExit("DML ELF program-header table overlaps the ELF header or is misaligned")
if phoff > len(image) or phnum * phentsize > len(image) - phoff:
    raise SystemExit("DML ELF program-header table is out of bounds")

loads = []
for index in range(phnum):
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
        "<IIQQQQQQ", image, phoff + index * phentsize
    )
    if p_type in (2, 3, 7):
        raise SystemExit("DML ELF unexpectedly requires DYNAMIC, INTERP, or TLS")
    if p_type != 1:
        continue
    if p_filesz > p_memsz or p_offset > len(image) or p_filesz > len(image) - p_offset:
        raise SystemExit("DML PT_LOAD file range is invalid")
    if p_memsz == 0 or p_vaddr < 0x0000008000000000 or p_vaddr + p_memsz >= 0x0000800000000000:
        raise SystemExit("DML PT_LOAD virtual range is invalid")
    if (p_flags & ~7) != 0:
        raise SystemExit("DML PT_LOAD has unsupported permission bits")
    if (p_flags & 3) == 3:
        raise SystemExit("DML PT_LOAD is writable and executable")
    if p_vaddr < 0x0000008000003000 and p_vaddr + p_memsz > 0x0000008000002000:
        raise SystemExit("DML PT_LOAD overlaps the kernel-defined user stack")
    if p_align > 0x10000000:
        raise SystemExit("DML PT_LOAD alignment exceeds the kernel loader limit")
    if (p_vaddr & 0xfff) != (p_offset & 0xfff):
        raise SystemExit("DML PT_LOAD violates 4 KiB ELF congruence")
    if p_align > 1 and (p_vaddr & (p_align - 1)) != (p_offset & (p_align - 1)):
        raise SystemExit("DML PT_LOAD violates p_align congruence")
    if p_align not in (0, 1) and (p_align & (p_align - 1)):
        raise SystemExit("DML PT_LOAD alignment is not a power of two")
    loads.append((p_vaddr, p_vaddr + p_memsz, p_flags))

if not loads:
    raise SystemExit("DML ELF has no loadable segments")
if not any(start <= entry < end and (flags & 1) for start, end, flags in loads):
    raise SystemExit("DML ELF entry is not inside an executable PT_LOAD")

# The kernel loader iterates every page in the complete [min,max) image span.
# Bound sparse segments and BSS here too, so static validation cannot approve
# an artifact that would trigger unbounded mapping work at process launch.
image_start = min(start & ~0xfff for start, _, _ in loads)
image_end = max((end + 0xfff) & ~0xfff for _, end, _ in loads)
if image_end <= image_start or image_end - image_start > 0x02000000:
    raise SystemExit("DML ELF virtual image span exceeds the 32-MiB loader limit")

# Distinct byte ranges may share a 4-KiB page; the kernel cannot assign two
# different permission sets to that one leaf mapping.
page_loads = [
    (start & ~0xfff, (end + 0xfff) & ~0xfff, flags)
    for start, end, flags in loads
]
for index, current in enumerate(page_loads):
    for previous in page_loads[:index]:
        if (current[0] < previous[1] and previous[0] < current[1]
                and current[2] != previous[2]):
            raise SystemExit("DML ELF shared PT_LOAD page has conflicting permissions")
print("DML static CPL3 ELF artifact validation passed.")
PY

if [[ -n "${DML_ELF_OUTPUT:-}" ]]; then
  mkdir -p "$(dirname "$DML_ELF_OUTPUT")"
  cp "$TMP_DIR/dml-runtime-smoke.elf" "$DML_ELF_OUTPUT"
fi

echo "DML runtime CPL3 smoke ELF linked and validated."
