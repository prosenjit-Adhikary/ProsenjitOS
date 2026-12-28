# Native networking foundation

**Scope:** native ProsenjitOS only. This milestone adds bounded Ethernet-header, ARP, IPv4-header/checksum, a small ARP cache, and a generic network-device lifecycle abstraction. It does not provide a production NIC driver, receive/interrupt/DMA path, DHCP, routing, TCP/UDP sockets, TLS, or Internet connectivity.

## Components

- `kernel/netproto.c`: byte-order-safe Ethernet, ARP and IPv4 header parsing/building; IPv4 checksum; bounded ARP cache.
- `kernel/netdev.c`: bounded registry and start/stop/transmit lifecycle for future native network-device drivers.
- `kernel/network.c`: existing native socket/network service foundation; this protocol layer does not replace it.
- Native boot self-tests validate the generic device lifecycle, ARP parsing/cache, and IPv4 header/checksum path.

The network-device registry is currently a single-kernel-context foundation. It has no hardware NIC binding or SMP locking contract yet. A registered device's name and operations table must remain valid for the lifetime of its registration. Do not describe this milestone as a working Ethernet adapter.

## Verification

- `scripts/build.sh` compiles the protocol/device sources into the kernel and runs the host-side `network_foundation_test`.
- ISO and native BIOS QEMU boot workflows execute the kernel self-tests and require their serial success markers.
- Parser inputs are length-checked; malformed ARP/IPv4 headers and zero IPv4 TTL are rejected.

## Deferred native work

Implement a concrete NIC driver and bounded RX path, device interrupt/DMA ownership, protocol dispatch, ARP request/reply integration, IPv4 packet delivery, then UDP/TCP and socket end-to-end tests. Each step requires QEMU or hardware tests and security review before claiming usable networking.
