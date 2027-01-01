#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PAGING="$ROOT/kernel/paging.c"
HEADER="$ROOT/kernel/include/paging.h"
ADDRESS="$ROOT/kernel/address_space.c"
ADDRESS_HEADER="$ROOT/kernel/include/address_space.h"
PROCESS="$ROOT/kernel/process.c"
MEMORY="$ROOT/kernel/memory.c"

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
require "$PAGING" 'static int paging_unmap_page_internal(uint64_t virtual_address);'
require "$PAGING" 'static int paging_unmap_page_internal(uint64_t virtual_address) {'
require "$PAGING" 'int paging_unmap_page_checked(uint64_t virtual_address)'
require "$MEMORY" 'static struct pros_ticket_lock pmm_lock = PROS_TICKET_LOCK_INITIALIZER;'
require "$MEMORY" 'int physical_page_free_checked(uint64_t physical_address)'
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
require "$PAGING" 'static int paging_reserve_shared_kernel_pml4_slots(void)'
require "$PAGING" 'PML4_INDEX(PROSENJIT_KERNEL_TEST_VA)'
require "$PAGING" 'PML4_INDEX(MMIO_VIRTUAL_BASE)'
require "$PAGING" 'PML4_INDEX(FIRMWARE_VIRTUAL_BASE)'
require "$PAGING" 'paging_reserve_shared_kernel_pml4_slots()'
require "$PAGING" 'int paging_switch_kernel(void)'
require "$HEADER" 'int paging_copy_kernel_root_entries(uint64_t *destination);'
require "$ADDRESS" 'paging_copy_kernel_root_entries(root)'
require "$ADDRESS_HEADER" 'volatile uint64_t active_cpu_mask;'
require "$ADDRESS_HEADER" 'struct pros_ticket_lock lock;'
require "$ADDRESS_HEADER" 'int address_space_cpu_enter('
require "$ADDRESS_HEADER" 'int address_space_cpu_leave('
require "$ADDRESS" 'static int address_space_map_user_page_impl('
require "$ADDRESS" 'static int address_space_map_user_page_owned_impl('
require "$ADDRESS" 'static int address_space_unmap_user_page_impl('
require "$ADDRESS" 'static int address_space_destroy_impl('
require "$ADDRESS" 'static int address_space_translate_user_impl('
require "$ADDRESS" 'static int address_space_validate_user_range_impl('
require "$ADDRESS" 'address_space_mutation_allowed_locked('
require "$ADDRESS" 'static int address_space_kernel_mapping_visible('
require "$ADDRESS" 'static int address_space_shared_kernel_root_selftest('
require "$ADDRESS" 'address_space_shared_kernel_root_selftest(&space)'
require "$ROOT/kernel/elf_loader.c" 'memset(&process, 0xA5, sizeof(process));'
require "$PROCESS" '#include <string.h>'
require "$ROOT/kernel/elf_loader.c" '#include <string.h>'
require "$ADDRESS" '__atomic_fetch_or(&space->active_cpu_mask'
require "$ADDRESS" '__atomic_fetch_and(&space->active_cpu_mask'
require "$ADDRESS" 'active_cpu_mask, __ATOMIC_ACQUIRE'
require "$PROCESS" 'memset(process, 0, sizeof(*process));'
require "$PROCESS" 'address_space_cpu_enter(&next->address_space'
require "$PROCESS" 'address_space_switch(&next->address_space)'
require "$PROCESS" 'address_space_cpu_leave(&old->address_space'
require "$PROCESS" 'old->address_space.root != next->address_space.root'

reject "$PAGING" 'uint64_t *paging_kernel_root(void)'
reject "$HEADER" 'uint64_t *paging_kernel_root(void)'
reject "$ADDRESS" 'paging_kernel_root()'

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
    "paging_unmap_page_checked": "paging_unmap_page_internal",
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


paging_boot = function_body("paging_init")
if "paging_reserve_shared_kernel_pml4_slots()" not in paging_boot:
    raise SystemExit("paging_init does not reserve shared kernel-half PML4 slots")

kernel_switch = function_body("paging_switch_kernel")
if ("pros_ticket_lock_acquire(&paging_lock)" not in kernel_switch or
        "pros_ticket_lock_release(&paging_lock" not in kernel_switch or
        "mov %0, %%cr3" not in kernel_switch):
    raise SystemExit("kernel CR3 switch is not serialized by paging_lock")

copy_body = function_body("paging_copy_kernel_root_entries")
if ("pros_ticket_lock_acquire(&paging_lock)" not in copy_body or
        "pros_ticket_lock_release(&paging_lock" not in copy_body):
    raise SystemExit("kernel root snapshot is not protected by paging_lock")

print("Paging-tree lock source contracts passed.")
PY


python3 - "$ADDRESS" <<'PY'
import pathlib
import sys

source = pathlib.Path(sys.argv[1]).read_text()

pairs = {
    "address_space_map_user_page": ("address_space_map_user_page_impl", "space", "0u"),
    "address_space_map_user_page_owned": ("address_space_map_user_page_owned_impl", "space", "0u"),
    "address_space_unmap_user_page": ("address_space_unmap_user_page_impl", "space", "1u"),
    "address_space_translate_user": ("address_space_translate_user_impl", "mutable_space", None),
    "address_space_validate_user_range": ("address_space_validate_user_range_impl", "mutable_space", None),
}

def body(name: str) -> str:
    pos = source.find(name + "(")
    if pos < 0:
        raise SystemExit(f"missing address-space wrapper: {name}")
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

for public, (internal, lock_owner, remote_policy) in pairs.items():
    region = body(public)
    lock_expression = f"&{lock_owner}->lock"
    acquire = region.find(f"pros_ticket_lock_acquire({lock_expression})")
    call = region.find(internal + "(")
    release = region.find(f"pros_ticket_lock_release({lock_expression}")
    if min(acquire, call, release) < 0 or not (acquire < call < release):
        raise SystemExit(f"bad address-space lock boundary: {public}")
    if remote_policy is not None:
        gate = f"address_space_mutation_allowed_locked(space, {remote_policy})"
        if gate not in region:
            raise SystemExit(f"wrong residency policy for {public}: {remote_policy}")

# Destroy deliberately drops space->lock while it sends/waits for remote
# TLB acknowledgements, then reacquires it before calling destroy_impl.
destroy_public = body("address_space_destroy")
first_acquire = destroy_public.find("pros_ticket_lock_acquire(&space->lock)")
first_release = destroy_public.find("pros_ticket_lock_release(&space->lock, irq)")
reap = destroy_public.find("address_space_reap_all_pending(space)")
second_acquire = destroy_public.rfind("pros_ticket_lock_acquire(&space->lock)")
destroy_impl = destroy_public.find("address_space_destroy_impl(space)")
last_release = destroy_public.rfind("pros_ticket_lock_release(&space->lock, irq)")
if min(first_acquire, first_release, reap, second_acquire,
       destroy_impl, last_release) < 0 or not (
        first_acquire < first_release < reap < second_acquire <
        destroy_impl < last_release):
    raise SystemExit(
        "address_space_destroy must drop the address-space lock around "
        "remote TLB ACK waits and reacquire before destroying the root"
    )

switch = body("address_space_switch")
if ("active_cpu_mask" not in switch or "mov %0, %%cr3" not in switch):
    raise SystemExit("CR3 switch is not gated by active CPU residency")

destroy = body("address_space_destroy_impl")
if "active_cpu_mask" not in destroy:
    raise SystemExit("address-space destroy does not reject active CPUs")

print("Per-address-space lock/residency contracts passed.")
PY

python3 - "$MEMORY" <<'PY'
import pathlib
import sys

source = pathlib.Path(sys.argv[1]).read_text()

def body(name: str) -> str:
    pos = source.find(name + "(")
    if pos < 0:
        raise SystemExit(f"missing PMM checked wrapper: {name}")
    brace = source.find("{", pos)
    if brace < 0:
        raise SystemExit(f"missing PMM checked wrapper body: {name}")
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise SystemExit(f"unterminated PMM checked wrapper: {name}")

free = body("physical_page_free_checked")
acquire = free.find("pros_ticket_lock_acquire(&pmm_lock)")
call = free.find("physical_page_free_impl(")
release = free.find("pros_ticket_lock_release(&pmm_lock")
if min(acquire, call, release) < 0 or not (acquire < call < release):
    raise SystemExit("physical_page_free_checked must hold pmm_lock around the checked implementation")

legacy = body("physical_page_free")
if "(void)physical_page_free_checked(physical_address)" not in legacy:
    raise SystemExit("legacy physical_page_free must delegate to the checked API")

print("Checked PMM free lock contract passed.")
PY
