#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOC="$ROOT/docs/BOOT-ARCHITECTURE.md"
ABI="$ROOT/include/abi/boot.h"
PARSER="$ROOT/kernel/boot_protocol.c"
STAGE2="$ROOT/boot/native_stage2.asm"

for file in "$DOC" "$ABI" "$PARSER" "$STAGE2"; do
  [[ -s "$file" ]] || { echo "Missing boot architecture contract input: $file" >&2; exit 1; }
done

for phrase in \
  'firmware-local evidence only' \
  'must never be used directly as one' \
  '32-byte BED1 locator' \
  '60-byte EDP3 locator' \
  'exactly one match' \
  'Zero or multiple matches' \
  'does not mount ProsenjitFS'; do
  grep -Fq "$phrase" "$DOC" || { echo "Boot architecture documentation missing: $phrase" >&2; exit 1; }
done

grep -Fq '_Static_assert(sizeof(struct pros_boot_v1_header) == 128' "$ABI"
grep -Fq '_Static_assert(sizeof(struct pros_boot_v1_bios_edd_locator) == 32' "$ABI"
grep -Fq '_Static_assert(sizeof(struct pros_boot_v1_bios_edd_path_locator) == 60' "$ABI"
grep -Fq 'pros_boot_v1_decode_bios_edd_path_locator' "$PARSER"
grep -Fq 'BIOS EDD boot-device hint validated (firmware-local only; not a block-device identity)' "$ROOT/.github/workflows/build.yml"

echo "ProsenjitOS: boot architecture/documentation contract passed"
grep -Fq 'PROSENJIT_BOOT_DEVICE_UEFI_PATH_V1' "$ABI"
grep -Fq 'pros_boot_v1_decode_uefi_path_locator' "$PARSER"
grep -Fq 'UEFI device-path handoff payload' "$DOC"
