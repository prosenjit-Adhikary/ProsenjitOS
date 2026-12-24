#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THREAD="$ROOT/kernel/thread.c"
TIMER="$ROOT/kernel/timer.c"
IPC="$ROOT/kernel/ipc.c"
EVENT="$ROOT/kernel/event.c"

grep -Fq 'void thread_wait_timeout_tick(void)' "$THREAD"
grep -Fq 'ipc_timeout_waiter(waiter, now)' "$THREAD"
grep -Fq 'event_timeout_waiter(waiter, now)' "$THREAD"
grep -Fq 'thread_wait_timeout_tick();' "$TIMER"
grep -Fq 'int timer_deadline_after_ms(uint64_t timeout_ms, uint64_t *deadline_out)' "$TIMER"
grep -Fq 'int ipc_timeout_waiter(struct pros_thread *waiter, uint64_t now)' "$IPC"
grep -Fq 'int event_timeout_waiter(struct pros_thread *waiter, uint64_t now)' "$EVENT"
grep -Fq 'timer_deadline_after_ms(timeout_ms, &deadline_tick)' "$IPC"
grep -Fq 'timer_deadline_after_ms(timeout_ms, &deadline_tick)' "$EVENT"

timer_dispatch="$(sed -n '/^void timer_dispatch(/,/^}/p' "$TIMER")"
if grep -Eq 'ipc_timeout_tick|event_timeout_tick' <<<"$timer_dispatch"; then
    echo "legacy per-subsystem timeout scan remains in timer_dispatch" >&2
    exit 1
fi

worker="$(sed -n '/^void thread_wait_timeout_tick(/,/^}/p' "$THREAD")"
grep -Fq 'waiter->state != PROS_THREAD_BLOCKED' <<<"$worker"
grep -Fq 'waiter->wait_deadline_tick > now' <<<"$worker"

ipc_expire="$(sed -n '/^int ipc_timeout_waiter(/,/^}/p' "$IPC")"
event_expire="$(sed -n '/^int event_timeout_waiter(/,/^}/p' "$EVENT")"
grep -Fq 'thread_wake_complete(waiter' <<<"$ipc_expire"
# IPC waiter reference release must detach the finalizer while channel lock
# is held and dispatch only after the lock is dropped.
grep -Fq 'object_release_deferred(&channel->object, &finalize)' <<<"$ipc_expire"
grep -Fq 'ipc_unlock(channel, irq_flags);' <<<"$ipc_expire"
grep -Fq 'object_finalize_dispatch(&finalize);' <<<"$ipc_expire"
awk '
    /object_release_deferred\(&channel->object, &finalize\)/ { release = NR; next }
    release && !unlock && /ipc_unlock\(channel, irq_flags\);/ { unlock = NR; next }
    unlock && /object_finalize_dispatch\(&finalize\);/ { dispatch = NR; exit }
    END { if (!release || !unlock || !dispatch || !(release < unlock && unlock < dispatch)) exit 1 }
' <<<"$ipc_expire" || {
    echo "IPC timeout dispatches a waiter finalizer before channel unlock" >&2
    exit 1
}
grep -Fq 'thread_wake_complete(waiter' <<<"$event_expire"
grep -Fq 'event_remove_waiter_locked(event, index)' <<<"$event_expire"

echo "ProsenjitOS: shared IPC/EVENT deadline worker invariants passed"
