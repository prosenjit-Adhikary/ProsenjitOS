#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
bash -n "$ROOT/scripts/test_usercopy_percpu_contract.sh"
python3 - "$ROOT" <<'PY'
from pathlib import Path
import re
import sys
root = Path(sys.argv[1])
asm = (root / "kernel/usercopy.asm").read_text()
inc = (root / "kernel/include/cpu_local_offsets.inc").read_text()
ch = (root / "kernel/include/cpu_local_offsets.h").read_text()
c = (root / "kernel/cpu_local.c").read_text()
h = (root / "kernel/include/cpu_local.h").read_text()
u = (root / "kernel/usercopy.c").read_text()
k = (root / "kernel/kernel.c").read_text()

for symbol in ("usercopy_fault_active_state", "usercopy_fault_rip_state"):
    if symbol in asm or symbol in u:
        raise SystemExit(f"global usercopy fault storage remains referenced: {symbol}")
for token in ("[gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET]",
              "[gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET]"):
    if asm.count(token) != 6:
        raise SystemExit(f"expected six GS-local stores for every fault path: {token}")
if '%include "kernel/include/cpu_local_offsets.inc"' not in asm:
    raise SystemExit("NASM must consume the shared CPU-local offset include")
for name, value in (("PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET", 144),
                    ("PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET", 152)):
    if not re.search(rf"#define {name} {value}u", ch):
        raise SystemExit(f"C offset declaration mismatch: {name}")
    if not re.search(rf"%define {name} {value}$", inc, re.M):
        raise SystemExit(f"NASM offset declaration mismatch: {name}")
if c.count("__builtin_offsetof(struct pros_cpu_local,") < 2:
    raise SystemExit("CPU-local layout needs compile-time offset assertions")
for field in ("usercopy_fault_active", "usercopy_fault_rip"):
    if field not in h:
        raise SystemExit(f"per-CPU field missing: {field}")
if "kernel_cpu_current_local()" not in u or "usercopy_current_cpu()" not in u:
    raise SystemExit("C accessors and copy entry points must resolve the executing CPU")
early_call = k.find("percpu_init()")
gs_init = k.find("pros_segment_state_init_cpu(boot_cpu_current_local_record)")
if early_call < 0 or gs_init < 0 or early_call < gs_init:
    raise SystemExit("percpu_init must run only after BSP GS_BASE initialization")
print("Per-CPU usercopy assembly, offset and boot-order contracts passed.")
PY
