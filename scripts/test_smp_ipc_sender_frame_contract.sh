#!/usr/bin/env bash
set -euo pipefail

python3 - <<'PY'
from pathlib import Path

source = Path("kernel/kernel.c").read_text()

def function_body(name):
    marker = f"static int {name}("
    start = source.find(marker)
    if start < 0:
        raise SystemExit(f"FAIL: missing {name}")
    opening = source.find("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise SystemExit(f"FAIL: unterminated {name}")

signature = "uint64_t user_stack_top, uint64_t user_entry, uint64_t user_argument, uint64_t cpu_affinity_mask)"
if signature not in source:
    raise SystemExit("FAIL: sender entry/argument parameters are missing from worker setup")
body = function_body("kernel_smp_prepare_user_worker_thread")
required = [
    "frame->rip = PROSENJIT_USER_CODE_VA + (user_entry - user_text_start);",
    "frame->rdi = user_argument;",
    "thread->cpu_affinity_mask = cpu_affinity_mask;",
    "thread->interrupt_frame = frame;",
    "thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;",
    "thread_enqueue(thread)",
]
positions = {}
for token in required:
    pos = body.find(token)
    if pos < 0:
        raise SystemExit(f"FAIL: sender-frame publication contract missing: {token}")
    positions[token] = pos

if not (positions[required[0]] < positions[required[1]] <
        positions[required[2]] < positions[required[3]] <
        positions[required[4]]):
    raise SystemExit("FAIL: user entry/argument are not initialized before runqueue publication")

worker3 = source.find("&worker_thread_3, &init_process, 0x101u,")
if worker3 < 0:
    raise SystemExit("FAIL: dedicated sender worker setup is missing")
worker3_end = source.find(") != 0)", worker3)
worker3_call = source[worker3:worker3_end if worker3_end >= 0 else worker3 + 800]
if "user_smp_ipc_sender_entry" not in worker3_call or "smp_ipc_test_handle" not in worker3_call or "1ULL << 3" not in worker3_call:
    raise SystemExit("FAIL: sender entry/IPC capability are not pinned to AP logical CPU 3")
worker4 = source.find("&worker_thread_4, &init_process, 0x102u,")
worker4_end = source.find(") != 0)", worker4)
worker4_call = source[worker4:worker4_end if worker4_end >= 0 else worker4 + 800]
if "1ULL" not in worker4_call:
    raise SystemExit("FAIL: spare CPL3 worker is not pinned to BSP logical CPU 0")

if "worker_thread_3.user_interrupt_frame_storage" in source:
    raise SystemExit("FAIL: post-enqueue sender-frame mutation remains")

print("PASS: CPL3 sender RIP/RDI are initialized before runqueue publication")
PY
