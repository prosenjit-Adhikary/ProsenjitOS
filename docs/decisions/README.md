# Architecture Decision Records

This directory stores concise, accepted or proposed decisions with rationale, alternatives and verification consequences.

## Index

| ID | Decision | Status | Canonical impact |
|---|---|---|---|
| [ADR-0001](ADR-0001-filesystem-and-driver-compatibility.md) | User-space VFS/ProsenjitFS target ownership and UMDF-first driver compatibility | Accepted target decision; implementation pending | ARCHITECTURE.md §4; MASTER-PLAN.md Phase 3, 9 and 10; TECHNICAL-SPECIFICATION.md §5 and §6 |

## Governance

- ADRs record why a durable architectural decision was made; they do not replace the three canonical documents.
- Status must distinguish accepted target design from implementation completion.
- A decision that changes requirements must update ARCHITECTURE.md, MASTER-PLAN.md and TECHNICAL-SPECIFICATION.md in the same documentation change.
- Superseded decisions remain in history with a link to the replacing ADR; do not silently rewrite historical rationale.
- Every accepted decision lists consequences and verification still required.
