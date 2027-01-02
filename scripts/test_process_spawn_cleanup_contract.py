#!/usr/bin/env python3
"""Static contract for staged native process spawn, wait and exit safety."""
from pathlib import Path

process = Path("kernel/process.c").read_text(encoding="utf-8")
address_space = Path("kernel/address_space.c").read_text(encoding="utf-8")
thread = Path("kernel/thread.c").read_text(encoding="utf-8")
thread_header = Path("kernel/include/thread.h").read_text(encoding="utf-8")
syscall = Path("kernel/syscall.c").read_text(encoding="utf-8")
syscall_abi = Path("include/abi/syscall.h").read_text(encoding="utf-8")
process_header = Path("kernel/include/process.h").read_text(encoding="utf-8")
kernel = Path("kernel/kernel.c").read_text(encoding="utf-8")
test = Path("tests/process_reap_admission_test.c").read_text(encoding="utf-8")
app_manifest = Path("kernel/init_manifest.c").read_text(encoding="utf-8")


def require(source: str, fragment: str, label: str) -> None:
    if fragment not in source:
        raise SystemExit(f"missing {label} contract: {fragment}")


def ordered(source: str, fragments: tuple[str, ...], label: str) -> None:
    positions = [source.find(fragment) for fragment in fragments]
    if any(position < 0 for position in positions) or positions != sorted(positions):
        raise SystemExit(f"invalid {label} ordering: {fragments}")


# Spawn reads only a process-rooted executable handle, copies the complete file
# into kernel-owned storage, checks for truncation/trailing bytes, verifies the
# detached NATIVE_APP manifest and ELF before reserving a child PID.
read_file_start = process.index("static int process_spawn_read_file(")
read_file_end = process.index("static struct pros_process_spawn_slot *process_spawn_slot_reserve", read_file_start)
read_file = process[read_file_start:read_file_end]
for fragment in (
    "process_file_open(process, path, flags, &file)",
    "file.vnode->type != PROS_VFS_NODE_FILE",
    "file.vnode->size > maximum",
    "vfs_file_read(&file, bytes + done, want, &got)",
    "vfs_file_read(&file, &extra, 1u, &got)",
    "got != 0u",
    "vfs_file_close(&file)",
):
    require(read_file, fragment, "bounded process-rooted executable read")

spawn_start = process.index("int process_spawn_path(")
spawn_end = process.index("\nint process_wait_block_current(", spawn_start)
spawn = process[spawn_start:spawn_end]
ordered(spawn, (
    "process_spawn_read_file(parent, image_path",
    "process_spawn_read_file(parent, manifest_path",
    "pros_app_manifest_parse(",
    "pros_app_manifest_verify(",
    "pros_elf_validate(",
    "process_spawn_slot_reserve(parent)",
    "process_spawn_register_staged(slot, parent)",
    "process_exec_load_begin(&slot->process)",
    "pros_elf_load_with_args(",
    "process_exec_load_finish(&slot->process",
    "pros_app_manifest_admit(",
    "thread_init_user(",
    "process_thread_publish_begin(",
    "spawn_staged, 0u",
    "thread_enqueue(&slot->thread)",
), "signed staged child construction/publication")

# Unpublished children are invisible to PID lookup until the publication gate
# is committed. PID reservations also conflict with ordinary process_create.
lookup_start = process.index("static struct pros_process *process_lookup_locked(")
lookup_end = process.index("\n}", lookup_start) + 2
lookup = process[lookup_start:lookup_end]
require(lookup, "spawn_staged", "hidden staged PID")
require(process, "process_spawn_slots[i].pid == pid", "reserved PID collision")

# Failed construction must either release its private slot or retain an
# explicit retry token. A successful no-thread unregister clears the slot.
cleanup_start = process.index("static int process_spawn_cleanup_slot(")
cleanup_end = process.index("\nint process_spawn_cleanup_retry(", cleanup_start)
cleanup = process[cleanup_start:cleanup_end]
# Check the no-thread registered-child branch independently from the
# earlier never-registered branch, which legitimately frees its slot directly.
last_resource_release = cleanup.rindex("rc = process_release_resources(child);")
unregister_call = cleanup.index("rc = process_unregister_internal(child, 0);")
registered_release_tail = cleanup[unregister_call:]
if not (last_resource_release < unregister_call and
        "if (rc == 0)" in registered_release_tail and
        "process_spawn_slot_release_unregistered(slot)" in registered_release_tail):
    raise SystemExit("registered spawn slot is not released after successful unregister")
retry_start = process.index("int process_spawn_cleanup_retry(")
retry_end = process.index("\nstatic int process_spawn_mark_cleanup_pending(", retry_start)
retry = process[retry_start:retry_end]
require(retry, "candidate->cleanup_busy = 1u", "exclusive cleanup retry")
require(retry, "candidate->cleanup_token == token", "unforgeable retry-token match")

# Slot ownership is serialized: failed pre-init construction must release its
# reservation, and a retry caller must never clear a slot after cleanup returns
# because another spawn may already have reused that storage.
release_start = process.index("static void process_spawn_slot_release_unregistered(")
release_end = process.index("\n}", release_start) + 2
release = process[release_start:release_end]
ordered(release, (
    "pros_ticket_lock_acquire(&process_registry_lock)",
    "*slot = (struct pros_process_spawn_slot){0}",
    "pros_ticket_lock_release(&process_registry_lock, flags)",
), "serialized spawn-slot release")
cleanup_unregistered = process[cleanup_start:cleanup_end]
require(cleanup_unregistered,
        "if (!slot->initialized) {\n            /* process_init failed before the slot acquired an object. */\n            process_spawn_slot_release_unregistered(slot);",
        "release reservation after process_init failure")
retry_tail = process[retry_start:retry_end]
require(retry_tail,
        "/* Successful cleanup owns and releases the slot inside the helper or\n     * process_wait(); do not touch this address again because another spawn\n     * may already have reused the slot. */",
        "no post-cleanup slot reuse race")
if "*slot = (struct pros_process_spawn_slot){0};" in retry_tail:
    raise SystemExit("cleanup retry must not clear a possibly reused slot")

# Child WAIT uses a typed wait target. The scheduler must never cast a child
# process pointer into an IPC channel.
for fragment in (
    "PROS_THREAD_WAIT_NONE = 0",
    "PROS_THREAD_WAIT_IPC = 1",
    "PROS_THREAD_WAIT_CHILD = 2",
    "blocked_wait_kind",
):
    require(thread_header, fragment, "typed thread wait")
require(process, "PROS_THREAD_WAIT_CHILD", "child waiter registration")
require(thread, "wait_kind == PROS_THREAD_WAIT_CHILD", "child waiter cancellation")
require(thread, "wait_kind == PROS_THREAD_WAIT_IPC", "IPC-only wake retry")
require(thread, "ipc_channel_wake_one(", "IPC wake path")
require(thread, "process_cancel_child_wait(prev)", "stale child waiter cancellation")
cancel_wait_start = process.index("void process_cancel_child_wait(")
cancel_wait_end = process.index("\nint process_terminate_child(", cancel_wait_start)
cancel_wait = process[cancel_wait_start:cancel_wait_end]
ordered(cancel_wait, (
    "it->waiter_thread = 0",
    "thread->wait_channel = 0",
    "PROS_THREAD_WAIT_NONE",
    "wait_wake_pending",
), "cancelled child WAIT clears process wait target")
require(test, "process_cancel_child_wait(&cancelled_waiter)",
        "cancelled child WAIT host regression")
require(thread, "thread_unblock_current(void)", "self-exit enqueue rollback")

# Parent wait registration and child ZOMBIE publication are synchronized; an
# early completion is deferred until a safe CPL3 frame exists.
wait_start = process.index("int process_wait_block_current(")
wait_end = process.index("\nvoid process_cancel_child_wait(", wait_start)
wait = process[wait_start:wait_end]
ordered(wait, (
    "child->waiter_thread = thread",
    "thread->blocked_syscall = PROSENJIT_SYS_PROCESS_WAIT",
    "thread_block(child)",
    "PROS_THREAD_WAIT_CHILD",
), "child wait registration")
require(process, "waiter_thread = 0", "waiter detachment on child exit/reap")
require(thread, "wait_wake_pending", "deferred user-frame wake")

# The single exit worker must preserve a failed requeue even if producers
# refill the bounded ring; its reserved retry slot is drained first.
queue_pop_start = process.index("static int process_exit_queue_pop(")
queue_pop_end = process.index("\n}", queue_pop_start) + 2
queue_pop = process[queue_pop_start:queue_pop_end]
ordered(queue_pop, (
    "if (process_exit_retry_job.process)",
    "*job = process_exit_retry_job",
    "process_exit_retry_job = (struct pros_process_exit_job){0}",
    "if (process_exit_queue_count == 0u)",
), "reserved process-exit retry slot priority")
worker_start = process.index("static void process_exit_worker_entry(void)")
worker_end = process.index("\n#endif", worker_start)
worker = process[worker_start:worker_end]
require(worker, "process_exit_retry_job = job", "process-exit retry survives a full queue")
require(worker, "process_spawn_queue_exit(job.process, job.exit_code) != 0",
        "bounded exit queue overflow branch")

# A user's own exit parks before the worker can start teardown. The worker is
# initialized on the production boot path before the signed /init is started.
exit_start = process.index("int process_request_user_exit(")
exit_body = process[exit_start:]
ordered(exit_body, (
    "thread_block_current()",
    "process_spawn_queue_exit(process, exit_code)",
    "thread_unblock_current()",
), "user exit queue/block ordering")
require(process_header, "process_loader_worker_init(void)", "exit worker API")
require(kernel, "process_loader_worker_init()", "production exit worker bootstrap")
ordered(kernel, (
    "process_loader_worker_init()",
    "pros_init_start(&native_init_process",
), "worker before native /init")

# The syscall ABI is append-only and every new process syscall has a kernel
# dispatch case with a bounded, copied spawn request.
for number, name in (
    (20, "PROCESS_SPAWN"),
    (21, "PROCESS_WAIT"),
    (22, "PROCESS_TERMINATE"),
    (23, "PROCESS_SPAWN_CLEANUP_RETRY"),
    (24, "PROCESS_EXIT"),
):
    require(syscall_abi, f"PROSENJIT_SYS_{name} = {number}", "stable process syscall number")
    require(syscall, f"case PROSENJIT_SYS_{name}:", "process syscall dispatch")
for fragment in (
    "address_space_validate_user_range",
    "copy_from_user(&process->address_space, allocation, user_request",
    "PROSENJIT_PROCESS_SPAWN_REQUEST_MAX",
    "syscall_spawn_string_valid",
    "process_spawn_path(process,",
):
    require(syscall, fragment, "bounded pointer-free spawn request")
require(app_manifest, "application_trust_key_lookup", "separate application trust domain")

# WAIT/reap performs a complete read-only admission pass before resource teardown.
# The thread reaper validates stack slots/mappings/pages, active TSS RSP0, current
# RSP, CPU activity and queue state before releasing any stack.
wait_reap_start = process.index("int process_wait(")
wait_reap_end = process.index("\n/*\n * Resolve a process-relative", wait_reap_start)
wait_reap = process[wait_reap_start:wait_reap_end]
ordered(wait_reap, (
    "process_reap_claim(parent, child)",
    "handle_table_validate(&child->handles",
    "process_address_space_reapable(&child->address_space)",
    "thread_process_reapable(child)",
    "thread_reap_process(child)",
    "process_release_resources(child)",
    "PROS_PROCESS_DEAD",
    "process_unregister_internal(child, 1)",
), "WAIT preflight-before-teardown ordering")

address_reap_start = process.index("static int process_address_space_reapable(")
address_reap_end = process.index("\nstatic int process_release_resources(", address_reap_start)
address_reap = process[address_reap_start:address_reap_end]
ordered(address_reap, (
    "if (space->root)",
    "address_space_can_reap(space)",
    "space->owned_pages || space->pending_unmaps",
    "space->active_cpu_mask",
    "space->destroying",
    "space->user_range_pins",
), "already-destroyed address-space retry admission")

reap_admission_start = address_space.index("int address_space_can_reap(")
reap_admission_end = address_space.index("\nint address_space_destroy(", reap_admission_start)
reap_admission = address_space[reap_admission_start:reap_admission_end]
ordered(reap_admission, (
    "space->root",
    "space->destroying",
    "space->user_range_pins",
    "space->active_cpu_mask",
), "process-reap address-space residency preflight")
if "space->pending_unmaps" in reap_admission:
    raise SystemExit("process-reap preflight must allow address_space_destroy to drain pending TLB unmaps")
destroy_start = address_space.index("int address_space_destroy(")
destroy_end = address_space.index("\nint address_space_translate_user(", destroy_start)
require(address_space[destroy_start:destroy_end],
        "address_space_reap_all_pending(space)",
        "address-space destroy drains pending TLB acknowledgements")

release_start = process.index("static int process_release_resources(")
release_end = process.index("\nint process_init(", release_start)
release = process[release_start:release_end]
ordered(release, (
    "handle_table_close_all(&process->handles)",
    "vfs_vnode_put(vnode)",
    "process->cwd_vnode = 0",
    "process->root_vnode = 0",
    "process->root_mount = 0",
    "if (process->address_space.root)",
    "address_space_destroy(&process->address_space)",
    "process_address_space_reapable(&process->address_space)",
), "idempotent staged resource release")

require(process, "void process_test_fail_next_unregister(void)",
        "post-release unregister fault injection")
require(test, "fail_vnode_put_after_successes", "partial vnode-put retry fault injection")
require(test, "fail_next_address_space_destroy", "address-space retry fault injection")
require(test, "process_test_fail_next_unregister()", "post-release retry fault injection")
require(test, "destroyed_before + 1u", "no double address-space destruction on retry")
require(process, "((child->root_vnode || child->cwd_vnode) && !child->root_mount)",
        "partial vnode teardown retry admission")
if "((child->root_vnode == NULL) != (child->cwd_vnode == NULL))" in wait_reap:
    raise SystemExit("WAIT must admit a valid partially released root/cwd pair for retry")
require(test, "staged_child.cwd_vnode || !staged_child.address_space.root",
        "successful first vnode put is preserved across retry")

thread_reap_start = thread.index("int thread_reap_process(")
thread_reap_end = thread.index("\nint thread_reap_kernel(", thread_reap_start)
thread_reap = thread[thread_reap_start:thread_reap_end]
ordered(thread_reap, (
    "thread_process_reapable(process)",
    "thread_registry_lock_acquire()",
    "thread_runq_lock_acquire()",
    "thread_stack_active_on_any_cpu(thread)",
    "active_tss_stack == stack_top",
    "(rsp >= stack_base && rsp < stack_top)",
    "!thread_kernel_stack_valid(thread)",
    "thread_kernel_stack_release(thread)",
), "complete thread-stack preflight before release")

# The kernel QEMU acceptance must exercise the real stack/TSS release path:
# active RSP0 blocks the first reap, then public WAIT succeeds after restoring
# the actual active stack and verifies the stack/address-space ownership clears.
qemu_stack_start = kernel.index("/* Process exit must terminate its threads and remove them from the run queue. */")
qemu_stack_end = kernel.index("/*\n     * Process teardown must unregister a blocked thread", qemu_stack_start)
qemu_stack = kernel[qemu_stack_start:qemu_stack_end]
ordered(qemu_stack, (
    "thread_init(&thread_lifecycle",
    "thread_enqueue(&thread_lifecycle)",
    "process_exit(&thread_lifecycle_process, 21)",
    "kernel_cpu_set_kernel_stack(dead_stack_top)",
    "thread_reap_process(&thread_lifecycle_process) == 0",
    "kernel_cpu_set_kernel_stack(saved_rsp0)",
    "process_wait(&init_process, thread_lifecycle_process.pid",
    "thread_lifecycle.kernel_stack_base != 0",
), "QEMU process stack/TSS reap acceptance")
require(kernel, "process_wait(&init_process, ipc_exit_process.pid, &waited_exit)",
        "QEMU process IPC-waiter teardown/reap acceptance")

object_source = Path("kernel/object.c").read_text(encoding="utf-8")
close_all_start = object_source.index("int handle_table_close_all(")
close_all_end = object_source.index("\nuint64_t handle_duplicate(", close_all_start)
close_all = object_source[close_all_start:close_all_end]
ordered(close_all, (
    "handle_table_validate_locked(table, PROSENJIT_CAP_RIGHTS_ALL)",
    "released[count++] = entry->object",
    "table_unlock(table, flags);\n    int rc = 0;",
    "object_release(released[i])",
), "handle close-all validation and unlocked release")
require(process, "return address_space_destroy(&process->address_space);",
        "address-space destruction after handle and vnode release")


# EXIT admission and staged spawn registration share the registry lock:
# once exit_work_queued is published, an in-flight spawn must not publish a child.
spawn_start = process.index("int process_spawn_path(")
spawn_end = process.index("\nint process_wait_block_current(", spawn_start)
require(process[spawn_start:spawn_end],
        "__atomic_load_n(&parent->exit_work_queued, __ATOMIC_ACQUIRE) == 0u",
        "spawn rejects a parent with queued exit")

stage_start = process.index("static int process_spawn_register_staged(")
stage_end = process.index("\nstatic int process_spawn_queue_exit(", stage_start)
require(process[stage_start:stage_end],
        "__atomic_load_n(&parent->exit_work_queued, __ATOMIC_ACQUIRE) == 0u",
        "staged registration rejects a parent with queued exit")

# Child processes inherit ordinary file/wait/exit access, but not authority to
# spawn or terminate descendants or retry another process's cleanup token.
spawn_register_start = process.index("static int process_spawn_register_staged(")
spawn_register_end = process.index("\nstatic int process_spawn_queue_exit(", spawn_register_start)
spawn_register = process[spawn_register_start:spawn_register_end]
for syscall_name in ("SPAWN", "TERMINATE", "SPAWN_CLEANUP_RETRY"):
    require(spawn_register,
            f"PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_{syscall_name})",
            f"child authority attenuation for {syscall_name}")

for signature, end_signature, syscall_name in (
    ("int process_spawn_path(", "\nint process_wait_block_current(", "SPAWN"),
    ("int process_terminate_child(", "\nint process_request_user_exit(", "TERMINATE"),
    ("int process_wait_block_current(", "\nvoid process_cancel_child_wait(", "WAIT"),
    ("int process_spawn_cleanup_retry(", "\nstatic int process_spawn_mark_cleanup_pending(", "SPAWN_CLEANUP_RETRY"),
):
    start = process.index(signature)
    end = process.index(end_signature, start)
    require(process[start:end],
            f"PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_{syscall_name})",
            f"direct {syscall_name} policy check")

exit_start = process.index("int process_request_user_exit(")
require(process[exit_start:],
        "PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_EXIT)",
        "direct EXIT policy check")
require(process[process.index("int process_spawn_cleanup_retry("):
               process.index("static int process_spawn_mark_cleanup_pending(")],
        "process_current() != parent",
        "cleanup retry caller ownership")

wait_start = process.index("int process_wait_block_current(")
wait_end = process.index("\nvoid process_cancel_child_wait(", wait_start)
require(process[wait_start:wait_end],
        "__atomic_load_n(&thread->blocked_object, __ATOMIC_ACQUIRE) != 0",
        "child wait excludes outstanding blocked-object ownership")
ordered(kernel, (
    "thread_manager_init()",
    "process_loader_worker_init()",
    "pros_init_start(&native_init_process",
), "exit worker bootstrap")

print("Native process lifecycle contract passed (signed spawn, staged publication, typed WAIT, cleanup, policy attenuation, and syscall ABI).")
