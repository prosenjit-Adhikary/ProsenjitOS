#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOC="$ROOT/docs/BOOT-ARCHITECTURE.md"
ABI="$ROOT/include/abi/boot.h"
PARSER="$ROOT/kernel/boot_protocol.c"
STAGE2="$ROOT/boot/native_stage2.asm"
UEFI_ENTRY="$ROOT/boot/entry.asm"

for file in "$DOC" "$ABI" "$PARSER" "$STAGE2" "$UEFI_ENTRY"; do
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
grep -Fq 'clear `CR4.PCIDE` while paging is still enabled' "$DOC"

# UEFI executes in compatibility mode before leaving IA-32e paging. Intel
# requires CR4.PCIDE=0 before CR0.PG can be cleared; keep this order explicit.
awk '
  /^uefi_enter_legacy32:/ { in_transition = 1 }
  in_transition && /and eax, 0xFFFDFFFF/ { pcide_clear = NR }
  in_transition && pcide_clear && /mov cr4, eax/ && !pcide_write {
    pcide_write = NR
  }
  in_transition && /and eax, 0x7FFFFFFF/ { paging_clear = NR }
  in_transition && paging_clear && /mov cr0, eax/ { paging_write = NR }
  in_transition && /and eax, 0xFFFFEFFF/ { la57_clear = NR }
  in_transition && /^BITS 64$/ { exit }
  END {
    if (!(pcide_clear && pcide_write > pcide_clear &&
          paging_clear > pcide_write && paging_write > paging_clear &&
          la57_clear > paging_write)) {
      print "UEFI mode transition must clear PCIDE before paging, then LA57." > "/dev/stderr"
      exit 1
    }
  }
' "$UEFI_ENTRY"
