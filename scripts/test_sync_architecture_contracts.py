#!/usr/bin/env python3
"""Source-backed architecture contract checks for the kernel ticket-lock slice."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

def read(path: str) -> str:
    p = ROOT / path
    if not p.is_file():
        raise SystemExit(f"missing architecture contract input: {path}")
    return p.read_text(encoding="utf-8")

irq = read("kernel/include/irq_state.h")
lock = read("kernel/include/ticket_lock.h")
pci = read("kernel/pci.c")
arch = read("docs/ARCHITECTURE.md")
contract = read("docs/KERNEL-SYNCHRONIZATION.md")
audit = read("docs/FOUNDATION-AUDIT.md")

required_irq = [
    'pushfq; popq %0; cli',
    'if (flags & (1ull << 9))',
    '__asm__ volatile ("sti" ::: "memory")',
    '__asm__ volatile ("cli" ::: "memory")',
    'static _Thread_local uint64_t pros_irq_test_rflags',
]
for token in required_irq:
    if token not in irq:
        raise SystemExit(f"IRQ state contract missing source invariant: {token}")

lock_contract = " ".join(re.sub(r"^\s*\*\s?", "", lock, flags=re.MULTILINE).split())
required_lock = [
    '__atomic_fetch_add(&lock->next, 1u, __ATOMIC_RELAXED)',
    '__atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE)',
    '__atomic_fetch_add(&lock->owner, 1u, __ATOMIC_RELEASE)',
    'pros_irq_restore(irq_flags)',
    'NMI handlers must not acquire',
    'Never recurse, sleep, yield',
]
for token in required_lock:
    if token not in lock_contract:
        raise SystemExit(f"ticket lock contract missing source invariant: {token}")

if 'struct pros_ticket_lock pci_config_lock_state' not in pci:
    raise SystemExit("PCI config path does not use the shared ticket lock")
if 'pros_ticket_lock_acquire(&pci_config_lock_state)' not in pci:
    raise SystemExit("PCI config lock acquisition is not routed through ticket lock")
if 'pros_ticket_lock_release(&pci_config_lock_state, flags)' not in pci:
    raise SystemExit("PCI config lock release is not routed through ticket lock")
if re.search(r'static volatile uint8_t pci_config_lock_state', pci):
    raise SystemExit("legacy private byte spinlock remains in PCI config path")

if "[KERNEL-SYNCHRONIZATION.md](KERNEL-SYNCHRONIZATION.md)" not in arch:
    raise SystemExit("architecture overview does not link the synchronization contract")
for phrase in (
    "strictly per-CPU",
    "does not establish",
    "NMI",
    "SMP-safe scheduler",
    "remote TLB shootdown",
    "not a mutex",
):
    if phrase.lower() not in contract.lower():
        raise SystemExit(f"synchronization contract missing explicit limitation: {phrase}")
if "## 2026-12-26 — ticket-lock foundation status" not in audit:
    raise SystemExit("foundation audit lacks the dated ticket-lock status entry")
for phrase in (
    "does not make the scheduler SMP-safe",
    "APs remain offline",
    "remote TLB shootdown",
    "two-live-CPL3",
):
    if phrase.lower() not in audit.lower():
        raise SystemExit(f"foundation audit missing v1.0 boundary: {phrase}")

print("Kernel synchronization architecture/source/documentation contracts: PASS")
