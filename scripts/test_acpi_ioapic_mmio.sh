#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

cd "$root"
"${CC:-gcc}" -std=c11 -Wall -Wextra -Werror \
  -Ikernel/include \
  kernel/acpi_ioapic.c kernel/apic_irq.c tests/acpi_ioapic_mmio_test.c \
  -o "$tmp/acpi_ioapic_mmio_test"
"$tmp/acpi_ioapic_mmio_test"
