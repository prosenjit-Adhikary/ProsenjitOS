set pagination off
set confirm off
set disassembly-flavor intel
file build/prosenjit.elf
target remote 127.0.0.1:1234

# High-value lifecycle boundaries for the live CPL3 scheduler/IPC path.
hbreak enter_user_mode
hbreak user_mode_test_complete
hbreak thread_prepare_user_handoff
hbreak thread_schedule_interrupt

define regs
  info registers
  x/12i $rip
  bt
end

define threadstate
  p/x scheduler_ipc_wake_receiver
  p/x scheduler_ipc_wake_sender
  p/x scheduler_ipc_wake_return_thread
  p/x scheduler_worker_rsp0_verified
  p/x $rsp
  p/x $cr3
end

echo \nGDB connected. Use 'continue', then 'regs' at a breakpoint.\n
