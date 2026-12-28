#!/usr/bin/env bash
set -euo pipefail

workflow_file="${1:-.github/workflows/build.yml}"
if [[ ! -f "$workflow_file" ]]; then
  echo "::error::Build workflow not found: $workflow_file"
  exit 1
fi

mapfile -t timeout_values < <(
  grep -Eo 'timeout (-k [0-9]+s )?[0-9]+s qemu-system-x86_64' "$workflow_file" |
    sed -E 's/timeout (-k [0-9]+s )?([0-9]+)s.*/\2/'
)

if [[ "${#timeout_values[@]}" -ne 5 ]]; then
  echo "::error::Expected exactly five QEMU boot-test commands (BIOS ISO, no-APIC ISO, UEFI/OVMF four-vCPU SMP ISO, UEFI/OVMF eight-vCPU SMP ISO, and native BIOS); found ${#timeout_values[@]}"
  exit 1
fi

if [[ "${timeout_values[2]}" -ne 90 || "${timeout_values[3]}" -ne 120 ]]; then
  echo "::error::UEFI/OVMF four-vCPU and eight-vCPU runtime bounds must be 90s and 120s; found ${timeout_values[2]}s/${timeout_values[3]}s"
  exit 1
fi

for seconds in "${timeout_values[@]}"; do
  if (( seconds < 30 )); then
    echo "::error::QEMU boot-test timeout must be at least 30 seconds; found ${seconds}s"
    exit 1
  fi
done

if ! grep -Fq -- '-machine q35,accel=tcg' "$workflow_file" ||
   ! grep -Fq -- '-cpu max' "$workflow_file" ||
   ! grep -Fq -- '-smp 4' "$workflow_file" ||
   ! grep -Fq -- '-smp 8' "$workflow_file" ||
   ! grep -Fq 'timeout -k 2s 120s qemu-system-x86_64' "$workflow_file" ||
   ! grep -Fq 'OVMF_CODE' "$workflow_file" ||
   ! grep -Fq 'READY=0x0000000000000003, ONLINE=0x0000000000000001' "$workflow_file" ||
   ! grep -Fq 'timeout -k 2s 90s qemu-system-x86_64' "$workflow_file"; then
  echo "::error::UEFI AP-startup boot must use OVMF, four vCPUs, a 90-second bound, and require all three APs READY before the BSP publishes ONLINE."
  exit 1
fi

echo "QEMU boot timeout policy test passed (BIOS ISO, no-APIC ISO, UEFI/OVMF four-vCPU and eight-vCPU SMP startup, and native BIOS each have bounded timeouts)."
