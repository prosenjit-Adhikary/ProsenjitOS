#!/usr/bin/env python3
"""Regression contract for hostile pointer-free native process SPAWN requests.

This complements the lifecycle runtime test: it verifies the syscall boundary's
validation order and exercises the half-open span/string boundary cases.
"""
from pathlib import Path

syscall = Path("kernel/syscall.c").read_text(encoding="utf-8")
abi = Path("include/abi/process.h").read_text(encoding="utf-8")
syscall_abi = Path("include/abi/syscall.h").read_text(encoding="utf-8")


def require(source: str, fragment: str, label: str) -> None:
    if fragment not in source:
        raise SystemExit(f"missing {label} contract: {fragment}")


def ordered(source: str, fragments: tuple[str, ...], label: str) -> None:
    positions = [source.find(fragment) for fragment in fragments]
    if any(pos < 0 for pos in positions) or positions != sorted(positions):
        raise SystemExit(f"invalid {label} ordering: {fragments}")


def span_valid(offset: int, size: int, total: int, header_size: int) -> bool:
    """Mirror the kernel's overflow-safe half-open range predicate."""
    return offset >= header_size and offset <= total and size <= total - offset


def string_valid(data: bytes, offset: int, length: int, maximum: int,
                 nonempty: bool, header_size: int) -> bool:
    total = len(data)
    if (not data or length > maximum or (nonempty and length == 0) or
            not span_valid(offset, length + 1, total, header_size)):
        return False
    if data[offset + length] != 0:
        return False
    return 0 not in data[offset:offset + length]


HEADER = 48
MAX_REQUEST = 16384
MAX_STRING = 4096
MAX_ARGS = 64
MAX_ENVS = 64

# ABI layout and policy limits must stay in sync with the kernel validator.
for fragment in (
    "#define PROSENJIT_PROCESS_SPAWN_VERSION 1u",
    "#define PROSENJIT_PROCESS_SPAWN_REQUEST_MAX 16384u",
    "#define PROSENJIT_PROCESS_SPAWN_MAX_ARGS 64u",
    "#define PROSENJIT_PROCESS_SPAWN_MAX_ENVS 64u",
    "#define PROSENJIT_PROCESS_SPAWN_MAX_STRING 4096u",
    "_Static_assert(sizeof(struct pros_process_spawn_request_v1) == 48u",
):
    require(abi, fragment, "stable SPAWN ABI")

span_start = syscall.index("static int syscall_spawn_span_valid(")
span_end = syscall.index("\n}", span_start) + 2
span = syscall[span_start:span_end]
ordered(span, (
    "offset >= sizeof(struct pros_process_spawn_request_v1)",
    "offset <= total",
    "bytes <= total - offset",
), "overflow-safe half-open span predicate")
if "offset + bytes" in span:
    raise SystemExit("span predicate must not use overflow-prone offset + bytes")

string_start = syscall.index("static int syscall_spawn_string_valid(")
string_end = syscall.index("\n}", string_start) + 2
string = syscall[string_start:string_end]
ordered(string, (
    "length > maximum",
    "syscall_spawn_span_valid(offset, length + 1u, total)",
    "copy[offset + length] != 0u",
    "if (copy[offset + i] == 0u)",
), "bounded NUL-terminated string validation")

request_start = syscall.index("static int syscall_spawn_request(")
request_end = syscall.index("\nvoid syscall_dispatch(", request_start)
request = syscall[request_start:request_end]
ordered(request, (
    "if (pid_out) *pid_out = 0u",
    "if (cleanup_out) *cleanup_out = 0u",
    "address_space_validate_user_range",
    "copy_from_user(&process->address_space, &header, user_request",
    "header.version != PROSENJIT_PROCESS_SPAWN_VERSION",
    "total < sizeof(header) || total > PROSENJIT_PROCESS_SPAWN_REQUEST_MAX",
    "header.flags != 0u || header.reserved != 0u",
    "header.argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS",
    "header.envc > PROSENJIT_PROCESS_SPAWN_MAX_ENVS",
    "copy_from_user(&process->address_space, allocation, user_request",
    "request->size != total",
    "syscall_spawn_string_valid(allocation, total",
    "process_spawn_path(process,",
), "fail-closed request validation before process creation")

for fragment in (
    "header.image_path_length + 1u",
    "header.manifest_path_length + 1u",
    "header.argc * (uint32_t)sizeof(uint32_t)",
    "header.envc * (uint32_t)sizeof(uint32_t)",
    "(!header.argc && header.argv_offsets_offset != 0u)",
    "(!header.envc && header.envp_offsets_offset != 0u)",
    "(uint64_t)total + 15u + vector_bytes > UINT32_MAX",
    "if (!syscall_spawn_span_valid(pos, sizeof(uint32_t), total))",
    "if (offset < sizeof(*request) || offset >= total)",
    "length >= total - offset",
    "request->image_path_offset != header.image_path_offset",
    "request->argv_offsets_offset != header.argv_offsets_offset",
    "request->envp_offsets_offset != header.envp_offsets_offset",
    "out:\n    kfree(allocation);",
):
    require(request, fragment, "SPAWN request boundary/revalidation")

# Executable model cases for the exact boundary semantics required by the C
# source contract. These catch off-by-one mistakes in future edits.
assert span_valid(HEADER, 0, HEADER, HEADER)
assert span_valid(HEADER, 1, HEADER + 1, HEADER)
assert span_valid(HEADER, 4, HEADER + 4, HEADER)
assert not span_valid(HEADER - 1, 1, HEADER + 1, HEADER)
assert not span_valid(HEADER + 1, 1, HEADER, HEADER)
assert not span_valid(HEADER, 2, HEADER + 1, HEADER)
assert not span_valid(0xFFFFFFF0, 0x40, 0xFFFFFFFF, HEADER)
assert not span_valid(HEADER, 0, HEADER - 1, HEADER)

sample = bytearray(HEADER + 5)
sample[HEADER:HEADER + 4] = b"/bin"
sample[HEADER + 4] = 0
assert string_valid(bytes(sample), HEADER, 4, MAX_STRING, True, HEADER)
assert not string_valid(bytes(sample), HEADER, 0, MAX_STRING, True, HEADER)
assert not string_valid(bytes(sample), HEADER, 4, 3, True, HEADER)
assert not string_valid(bytes(sample[:-1]), HEADER, 4, MAX_STRING, True, HEADER)
embedded = bytearray(sample)
embedded[HEADER + 2] = 0
assert not string_valid(bytes(embedded), HEADER, 4, MAX_STRING, True, HEADER)
unterminated = bytearray(sample)
unterminated[HEADER + 4] = ord("x")
assert not string_valid(bytes(unterminated), HEADER, 4, MAX_STRING, True, HEADER)

# Count ceilings and exact ABI values are independently checked above; keep
# representative boundary assertions here so accidental test edits are caught.
assert MAX_ARGS == 64 and MAX_ENVS == 64
assert MAX_REQUEST >= HEADER and MAX_STRING < MAX_REQUEST

# The embedded CPL3 QEMU fixture invokes the public SPAWN syscall with a
# canonical-but-unmapped request range. The test process grants only this
# syscall for the fixture; production process policy remains unchanged.
boot_entry = Path("boot/entry.asm").read_text(encoding="utf-8")
kernel_source = Path("kernel/kernel.c").read_text(encoding="utf-8")
require(boot_entry, "mov rax, 20                  ; PROSENJIT_SYS_PROCESS_SPAWN",
        "CPL3 public SPAWN runtime fixture")
require(boot_entry, "mov rdi, 0x00007FFFFFFFFFF0",
        "unmapped SPAWN request pointer")
require(boot_entry, "cmp rax, -15                 ; PROSENJIT_SYSCALL_EACCES",
        "fail-closed SPAWN range rejection")

# Keep the negative SPAWN probe on the successful path to the subsequent
# timer-preemption acceptance loop; a wrong errno must fail this contract
# before it can strand the CPL3 harness in .user_halt.
ordered(boot_entry, (
    "mov rax, 20                  ; PROSENJIT_SYS_PROCESS_SPAWN",
    "mov rdi, 0x00007FFFFFFFFFF0",
    "int 0x80\n    cmp rax, -15                 ; PROSENJIT_SYSCALL_EACCES",
    "jne .user_halt",
    "; Exercise the shared user/kernel ABI and verify the return value.",
    "; AP user workers can publish the shared marker before this BSP",
    ".wait_for_user_preemption:",
), "CPL3 SPAWN probe must reach timer-preemption acceptance")
require(syscall_abi, "#define PROSENJIT_SYSCALL_EACCES     0xFFFFFFFFFFFFFFF1ULL",
        "EACCES ABI errno value")
require(syscall, "registers[0] = PROSENJIT_SYSCALL_EACCES;",
        "SPAWN invalid-range errno mapping")
require(kernel_source,
        "init_process.syscall_policy |=\n        PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN);",
        "test-only SPAWN syscall admission")
require(kernel_source,
        "CPL3 public PROCESS_SPAWN rejects unmapped request pointer; fail-closed boundary passed",
        "CPL3 SPAWN QEMU acceptance marker")

print("Native process SPAWN ABI boundary contract passed (hostile spans, strings, vectors, header revalidation, and fail-closed outputs).")
