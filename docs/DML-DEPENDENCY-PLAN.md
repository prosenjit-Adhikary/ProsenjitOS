# DML Dependency Plan Contract

## Scope

The dependency planner is a pure userspace DML planning primitive. It converts one registered desktop profile's dependency graph into a deterministic dependency-first list.

## Contract

- Each registered profile appears at most once in the result.
- Dependencies precede the profile that requires them.
- Shared dependencies are emitted once.
- Missing dependencies, cycles, invalid manager state, and insufficient output capacity fail closed.
- The output array is staged internally and copied only after the complete plan succeeds. On failure, `out_count` is zero and the caller's output array is unchanged.
- The planner does not read package files, install/update/remove packages, authenticate signatures, launch processes, supervise services, or change the selected profile.
- Calls inherit the DML manager's existing single-control-plane-owner serialization requirement.

## Validation

The host regression suite covers dependency ordering, shared dependency de-duplication, missing profiles, cycle rejection, invalid output arguments, and no-partial-output behavior when capacity is insufficient.

Exact-head CI and runtime integration remain pending. This primitive does not claim desktop installability or session support.
