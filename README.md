# ProsenjitOS

ProsenjitOS is an independent x86-64 operating-system project. Its long-term target is one native OS, one kernel/security authority and one desktop/session supporting three distinct application paths:

- **Native:** ELF applications using the ProsenjitOS ABI.
- **Linux/POSIX:** selected Linux ELF applications through a separate compatibility runtime.
- **Windows:** selected PE32/PE32+ applications through a ProsenjitOS-owned Win32/NT user-space runtime.

The compatibility runtimes are not separate operating systems. No Windows/Linux kernel, full VM as the normal application path, or Wine runtime dependency is part of the target. Native drivers and native services remain the preferred platform foundation; foreign driver compatibility is separately isolated and brokered.

**This README is only an entry point. It is not a roadmap or implementation-status ledger.**

## The only three authoritative project documents

Read these before planning or implementation:

1. [Master Plan](docs/MASTER-PLAN.md) — the only Phase 0–10 implementation order, dependency rules, priorities, milestones, acceptance gates and handoff protocol.
2. [Unified Architecture](docs/ARCHITECTURE.md) — the whole-OS architecture, application execution paths, kernel/user-space ownership, security boundaries, drivers, storage, desktop, AI and recovery topology.
3. [Technical Specification](docs/TECHNICAL-SPECIFICATION.md) — boot protocol, memory/process/scheduler, ABI/IPC, filesystem, device/DMA, compatibility, graphics/audio, security, packages, health, AI and test contracts.

Do not create additional subsystem roadmaps, architecture diagrams or competing specifications. Durable design changes belong in one of those three files.

## Implementation and evidence

A design requirement is not an implementation claim. Current status must be established from the current default-branch source, tests, open PRs and exact-head workflow logs.

Dated implementation history remains in:
- [Debug Log](docs/DEBUG_LOG.md)
- [Foundation Audit Log](docs/FOUNDATION-AUDIT-LOG.md)
- [Native Spawn Implementation Log](docs/NATIVE-SPAWN-IMPLEMENTATION-LOG.md)
- [Desktop Implementation Log](docs/DESKTOP-IMPLEMENTATION-LOG.md)

These logs are historical evidence, not alternate roadmaps. Revalidate their source revisions and test results before relying on them.

## Build and host tests

The repository Makefile currently provides:

```sh
make
make desktop-unit-test
make security-service-test
make clean
```

The build/boot and Security architecture workflows are separate checks. A host unit test is not a boot test; a QEMU result is not physical-hardware certification. See the Master Plan and Technical Specification for exact verification rules. Build/Boot and Security workflows run only on the configured self-hosted Linux x64 runner. If it is offline, checks remain queued/not run; there is no GitHub-hosted fallback.

## Repository boundaries

- `boot/` — firmware/bootloader entry and boot-protocol producers/adapters.
- `kernel/` — privileged kernel primitives and existing kernel-resident foundations.
- `include/`, `kernel/include/` — shared ABI and kernel interfaces.
- `user/` — user-space services, runtimes, desktop and compatibility frontends.
- `tests/`, `scripts/`, `.github/workflows/` — tests, reproducible build and CI.
- `docs/` — exactly three authoritative design documents plus dated logs.

See [AGENTS.md](AGENTS.md) for repository contribution and implementation discipline.

## License

MIT
