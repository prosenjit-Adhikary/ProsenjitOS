# Native v1 handover snapshot — 2026-12-24

Source: GitHub metadata and exact-head workflow runs. This is a snapshot, not a merge authorization. Main at inspection: e4037b9aa4d0e5100256e7f3222ed590411c4d27. Recheck all heads before integration.

| PR | Head | Status / exact-head evidence |
| --- | --- | --- |
| #831 | e1b952e2a7eb1c2059f956438e8bc699d31e904a | Open, not draft; build 51513360359 success (completed on recheck); security 51513360348 success |
| #828 | 18585cd0d3784edc3b68eb10ddf6bea066c17abe | Draft; build 51070321301 and security 51070321330 success |
| #827 | 7ed2e822fb9ef32d6e2f81344b941a9f18d796c3 | Draft; overlaps #828; do not merge independently |
| #843 | 7263dadd8a833b2b1f67a352e3a23348c76f51f2 | Draft; runs 51375314330, 51375314362 success |
| #790 | 803c4d4c4516c52b14f474dbb829bbe8c47f0ced | Draft; runs 51350714813, 51350714770 success |
| #794 | a0c964004191df1a9ebe77d9d310d0d7cc17ee35 | Draft; runs 51505236976, 51505237057 success |
| #787 | bf6ff07bde1add32e193408e7305a47dfeddb323 | Draft; GitHub reports not mergeable |
| #789 | 87175cad5bdbedf0c8f5fa37bf4c5b3d93ac0333 | Draft; runs 51379137239, 51379137266 success |
| #849 | 6d169b9ee95de3cca465596f34a907fa3ecdec17 | Draft; security 51489203200, build 51489203388 success |
| #851 | c3d666288c0baad215a991d828e9b81441d7d14c | Draft; security 51510545537, build 51510545508 success |
| #809 | 01874834507df602a13e2b4ff43efc1f60bd7d33 | Draft; security 50985056062, build 50985055876 success |

## Integration boundaries

- #831 is 7 ahead and 2 behind main at inspection; recheck divergence before integration.
- #828 and #827 diverge (28 ahead, 1 behind comparing #828 to #827). Do not overlay both.
- #851 is stacked on #848; its CI is not proof of integrated APIC delivery or SMP.
- #790 is stacked on #789; #789 is stacked on #787. #849 is stacked on #790.
- #794 changes IDT, scheduler, IPC and boot files also touched by other lines. Reconcile selectively, not by whole-file replacement.
- #843 is an existing CI/MCFG workstream; check it before starting overlapping changes.
- No PR is declared merge-ready by this snapshot. Exact-head CI alone is insufficient; integrated runtime acceptance and review remain required.

No local build or QEMU execution is claimed here. Workflow conclusions are GitHub-reported results, not independent runtime verification. No PR was merged.
