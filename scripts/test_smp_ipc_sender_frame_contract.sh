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

if not all(positions[required[i]] < positions[required[i + 1]]
           for i in range(len(required) - 1)):
    raise SystemExit("FAIL: user entry/argument are not initialized before runqueue publication")

import re
if not re.search(r"&worker_thread_3,\s*&init_process,\s*0x101u,.*?user_smp_ipc_sender_entry,\s*smp_ipc_test_handle,\s*1ULL\s*<<\s*3\)", source, re.S):
    raise SystemExit("FAIL: sender entry/IPC capability are not pinned to AP logical CPU 3")
if not re.search(r"&worker_thread_4,\s*&init_process,\s*0x102u,.*?user_preempt_worker_entry,\s*0u,\s*1ULL\)", source, re.S):
    raise SystemExit("FAIL: spare CPL3 worker is not pinned to BSP logical CPU 0")

if "worker_thread_3.user_interrupt_frame_storage" in source:
    raise SystemExit("FAIL: post-enqueue sender-frame mutation remains")

print("PASS: CPL3 sender RIP/RDI are initialized before runqueue publication")
PY
