#!/usr/bin/env python3
"""Static contract for retryable pre-registration native-spawn cleanup."""
from pathlib import Path

source = Path("kernel/process.c").read_text(encoding="utf-8")

# The VFS boundary must reject truncated and overlong manifest files before
# reading the fixed-size canonical manifest buffer.
spawn_start = source.index("int process_spawn_path(")
manifest_open = source.index("slot->manifest_open = 1u;", spawn_start)
manifest_read = source.index("while (total < sizeof(slot->manifest_bytes))", manifest_open)
manifest_guard = source[manifest_open:manifest_read]
for fragment in (
    "!slot->manifest_file.vnode",
    "slot->manifest_file.vnode->type != PROS_VFS_NODE_FILE",
    "slot->manifest_file.vnode->size != PROS_APP_MANIFEST_BYTES",
    "goto spawn_finish;",
):
    if fragment not in manifest_guard:
        raise SystemExit(f"missing canonical manifest VFS guard: {fragment}")
if not (manifest_guard.index("slot->manifest_file.vnode->size") <
        manifest_guard.index("goto spawn_finish;")):
    raise SystemExit("manifest size is not checked before fixed-buffer read")
start = source.index("if (cleanup_mode == 3u && slot->process_initialized &&")
end = source.index("\n    rc = process_spawn_close_files(slot);", start)
body = source[start:end]

required = [
    "process_spawn_close_files(slot)",
    "process_release_resources(&slot->process)",
    "pros_ticket_lock_release(&process_registry_lock, flags)",
    "vfs_exec_snapshot_release(&slot->image_snapshot)",
    "slot->manifest_bytes",
    "object_release(&slot->process.object)",
    "flags = pros_ticket_lock_acquire(&process_registry_lock)",
    "slot->cleanup_token == token",
    "memset(slot, 0, sizeof(*slot))",
]
function_start = source.index("int process_spawn_cleanup_retry(")
if "candidate->cleanup_busy = 1u" not in source[function_start:start]:
    raise SystemExit("cleanup slot is not exclusively claimed before retry")

for fragment in required:
    if fragment not in body:
        raise SystemExit(f"missing spawn cleanup contract fragment: {fragment}")

unlock = body.index("pros_ticket_lock_release(&process_registry_lock, flags)")
snapshot = body.index("vfs_exec_snapshot_release(&slot->image_snapshot)")
wipe = body.index("slot->manifest_bytes")
finalize = body.index("object_release(&slot->process.object)")
relock = body.index("flags = pros_ticket_lock_acquire(&process_registry_lock)")
revalidate = body.index("slot->cleanup_token == token")
clear = body.index("memset(slot, 0, sizeof(*slot))")
if not (unlock < snapshot < wipe < finalize < relock < revalidate < clear):
    raise SystemExit("spawn cleanup ownership/lock ordering is invalid")

# Application spawn must use a process-bound one-shot authorization and
# the immutable snapshot loader. Keep staged process state unprivileged.
spawn_end = source.index("int process_loader_selftest(", spawn_start)
spawn_body = source[spawn_start:spawn_end]
for fragment in (
    "pros_app_manifest_authorize(&manifest, &slot->process",
    "pros_elf_load_app_authorized_with_args(",
    "pros_app_authorization_clear(&app_authorization)",
    "pros_app_authorization_clear(&app_authorization);\n    if (slot->process_registered)",
):
    if fragment not in spawn_body:
        raise SystemExit(f"missing one-shot application authorization contract: {fragment}")
if "pros_elf_load_with_args(&slot->process" in spawn_body:
    raise SystemExit("staged application spawn bypasses one-shot authorization")
if "child->application_exec_authorized = 1u;" in source:
    raise SystemExit("staged child is marked executable before manifest authorization")

print("Native spawn cleanup contract passed (retry ownership, snapshot wipe, finalizer outside registry lock).")
