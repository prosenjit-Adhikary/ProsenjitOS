# Native process image trust

The v1 native process launcher never treats user-supplied metadata or a userspace package-manager callback as execution authority.

Each executable is opened through the caller's process-root/cwd VFS view. The kernel reads the exact executable snapshot and an adjacent `.manifest` sidecar, validates the bounded ELF image, hashes the snapshot, and verifies an Ed25519 signature over a domain-separated `ProsenjitOS:process-image:v1` message. The sidecar is fixed-size (160 bytes), uses the `PROSAPP1` magic, and is separate from the signed `PROSINIT` init manifest domain.

The kernel trust store has one owner-provisioned immutable public key. Its policy explicitly grants that key two distinct purposes: `INIT_IMAGE` and `PROCESS_IMAGE`. This does not place private signing material in the kernel or repository. The owner must keep the matching private key outside GitHub and use it to sign each native application image. Unknown keys, wrong purposes, invalid signatures, image digest mismatches, ABI mismatches, and malformed manifests fail closed.

Only a manifest-authenticated root `/init` process receives the v1 `PROCESS_SPAWN` syscall and spawn authority. New children inherit neither spawn authority nor process-management syscalls in their default syscall policy. V1 does not permit child-to-grandchild spawning or user-selected UID/GID, root mount, executable trust keys, or arbitrary syscall-policy grants.

The manifest authorizes the exact copied byte snapshot read by the kernel; a userspace verifier callback is advisory and cannot authorize execution.
