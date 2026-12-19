#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
cd "$ROOT"
MODE="${1:-iso}"
IMAGE="${2:-}"
PORT=1234

if [[ ! "$PORT" =~ ^[0-9]+$ ]] || (( PORT < 1024 || PORT > 65535 )); then
    echo "Usage: $0 [iso|native] [image-path]" >&2
    exit 2
fi
if [[ ! -s "$BUILD/prosenjit.elf" ]]; then
    echo "Missing $BUILD/prosenjit.elf; run ./scripts/build.sh first." >&2
    exit 1
fi
if ! command -v gdb >/dev/null 2>&1; then
    echo "gdb is required; install the free GDB package." >&2
    exit 127
fi
if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "qemu-system-x86_64 is required." >&2
    exit 127
fi

case "$MODE" in
    iso)
        IMAGE="${IMAGE:-$BUILD/prosenjitOS.iso}"
        [[ -s "$IMAGE" ]] || { echo "Missing ISO: $IMAGE" >&2; exit 1; }
        echo "QEMU is paused at reset. In another terminal run:"
        echo "  gdb -q -x scripts/prosenjit.gdb"
        exec qemu-system-x86_64 -m 1536M -boot order=d -cdrom "$IMAGE" \
            -display none -serial stdio -no-reboot -no-shutdown \
            -S -gdb "tcp:127.0.0.1:$PORT"
        ;;
    native)
        IMAGE="${IMAGE:-$BUILD/prosenjit-native-bios.img}"
        [[ -s "$IMAGE" ]] || { echo "Missing native BIOS image: $IMAGE" >&2; exit 1; }
        echo "QEMU is paused at reset. In another terminal run:"
        echo "  gdb -q -x scripts/prosenjit.gdb"
        exec qemu-system-x86_64 -m 1536M \
            -drive "format=raw,file=$IMAGE,if=ide" \
            -display none -serial stdio -debugcon "file:$BUILD/native-gdb-debugcon.log" \
            -global isa-debugcon.iobase=0xe9 -no-reboot -no-shutdown \
            -S -gdb "tcp:127.0.0.1:$PORT"
        ;;
    *)
        echo "Usage: $0 [iso|native] [image-path]" >&2
        exit 2
        ;;
esac
