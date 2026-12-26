#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PAGING="$ROOT/kernel/paging.c"
HEADER="$ROOT/kernel/include/paging.h"
ADDRESS="$ROOT/kernel/address_space.c"

require() {
  local file="$1" needle="$2"
  if ! grep -Fq "$needle" "$file"; then
    echo "::error::Missing paging-lock contract in $file: $needle" >&2
    exit 1
  fi
}

reject() {
  local file="$1" needle="$2"
  if grep -Fq "$needle" "$file"; then
    echo "::error::Forbidden paging-lock contract in $file: $needle" >&2
    exit 1
  fi
}

require "$PAGING" 'static struct pros_ticket_lock paging_lock = PROS_TICKET_LOCK_INITIALIZER;'
require "$PAGING" 'paging_lock -> pmm_lock'
require "$PAGING" 'static void paging_unmap_page_internal(uint64_t virtual_address);'
require "$PAGING" 'static void paging_unmap_page_internal(uint64_t virtual_address) {'
require "$PAGING" 'pros_ticket_lock_acquire(&paging_lock)'
require "$PAGING" 'pros_ticket_lock_release(&paging_lock, irq)'
require "$PAGING" 'static int paging_map_page_impl('
require "$PAGING" 'static int paging_map_mmio_region_impl('
require "$PAGING" 'static int paging_map_ram_region_impl('
require "$PAGING" 'static int paging_map_firmware_reserved_region_impl('
require "$PAGING" 'static void paging_unmap_mmio_region_impl('
require "$PAGING" 'static void paging_unmap_ram_region_impl('
require "$PAGING" 'paging_unmap_page_internal(virtual_base +'
require "$PAGING" 'int paging_copy_kernel_root_entries(uint64_t *destination)'
require "$HEADER" 'int paging_copy_kernel_root_entries(uint64_t *destination);'
require "$ADDRESS" 'paging_copy_kernel_root_entries(root)'
reject "$PAGING" 'uint64_t *paging_kernel_root(void)'
reject "$HEADER" 'uint64_t *paging_kernel_root(void)'
reject "$ADDRESS" 'paging_kernel_root()'

# Public wrappers must enter the lock before calling their corresponding
# lock-held implementation; this checks the exact transaction boundary.
python3 - "$PAGING" <<'PY'
import pathlib
import sys

source = pathlib.Path(sys.argv[1]).read_text()

pairs = {
    "paging_set_physical_limit": "paging_set_physical_limit_impl",
    "paging_map_page": "paging_map_page_impl",
    "paging_map_mmio_region": "paging_map_mmio_region_impl",
    "paging_map_ram_region": "paging_map_ram_region_impl",
    "paging_map_firmware_reserved_region": "paging_map_firmware_reserved_region_impl",
    "paging_translate": "paging_translate_impl",
    "paging_query_page": "paging_query_page_impl",
}

def function_body(name: str) -> str:
    marker = name + "("
    pos = source.find(marker)
    if pos < 0:
        raise SystemExit(f"missing public wrapper: {name}")
    brace = source.find("{", pos)
    if brace < 0:
        raise SystemExit(f"missing function body: {name}")
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise SystemExit(f"unterminated function: {name}")

for public, internal in pairs.items():
    body = function_body(public)
    acquire = body.find("pros_ticket_lock_acquire(&paging_lock)")
    call = body.find(internal + "(")
    release = body.find("pros_ticket_lock_release(&paging_lock")
    if min(acquire, call, release) < 0 or not (acquire < call < release):
        raise SystemExit(
            f"incorrect paging lock boundary: {public} must acquire, call "
            f"{internal}, then release"
        )

for name in ("paging_map_mmio_region_impl", "paging_map_ram_region_impl",
             "paging_unmap_mmio_region_impl", "paging_unmap_ram_region_impl",
             "paging_map_firmware_reserved_region_impl"):
    body = function_body(name)
    if "paging_unmap_page(" in body:
        raise SystemExit(
            f"{name} calls the public unmap wrapper while already locked"
        )
    if "paging_unmap_page_internal(" not in body and "map_" in name:
        raise SystemExit(f"{name} is missing lock-held rollback/unmap helper")

copy_body = function_body("paging_copy_kernel_root_entries")
if ("pros_ticket_lock_acquire(&paging_lock)" not in copy_body or
        "pros_ticket_lock_release(&paging_lock" not in copy_body):
    raise SystemExit("kernel root snapshot is not protected by paging_lock")

print("Paging-tree lock source contracts passed.")
PY
