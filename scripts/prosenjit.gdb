set pagination off
set confirm off
set disassembly-flavor intel
set print pretty on
set breakpoint pending on
file build/prosenjit.elf
target remote 127.0.0.1:1234

# Break at the real CPL3 transition, test completion, and scheduler boundaries.
hbreak enter_user_mode
hbreak user_mode_exit_trampoline
hbreak user_mode_test_complete
hbreak thread_prepare_user_handoff
hbreak thread_schedule_preempt
hbreak ipc_channel_wake_one

# Human-style fault inspection: source line, symbol, registers, instructions,
# stack memory, and the complete call chain at the current stop.
define diagnose
  echo \n===== CURRENT INSTRUCTION / SOURCE =====\n
  info symbol $rip
  info line *$rip
  x/16i $rip
  echo \n===== CPU REGISTERS =====\n
  info registers
  echo \n===== STACK MEMORY =====\n
  x/24gx $rsp
  echo \n===== CALL STACK =====\n
  bt full
end

define threadstate
  echo \n===== CPL3 IPC / RSP0 STATE =====\n
  p/x scheduler_ipc_wake_channel
  p/x scheduler_ipc_wake_enabled
  p/x scheduler_ipc_wake_receiver
  p/x scheduler_ipc_wake_sender
  p/x scheduler_ipc_wake_return_thread
  p/x scheduler_worker_rsp0_verified
  p/x $rsp
  p/x $cr3
end

echo \nGDB connected. Run 'continue'; at each breakpoint run 'diagnose' and 'threadstate'.\n
