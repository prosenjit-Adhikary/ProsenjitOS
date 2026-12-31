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

eight_vcpu_count=0
if grep -Fq -- '-smp 8' "$workflow_file"; then
  eight_vcpu_count=1
fi
expected_boot_count=$((6 + eight_vcpu_count))
if [[ "${#timeout_values[@]}" -ne "$expected_boot_count" ]]; then
  echo "::error::Expected $expected_boot_count QEMU boot-test commands (five standard fixtures, one VT-d isolation fixture, plus an optional eight-vCPU UEFI fixture); found ${#timeout_values[@]}"
  exit 1
fi

thirty_second_count=0
ninety_second_count=0
one_hundred_twenty_second_count=0
for seconds in "${timeout_values[@]}"; do
  case "$seconds" in
    30) ((thirty_second_count += 1)) ;;
    90) ((ninety_second_count += 1)) ;;
    120) ((one_hundred_twenty_second_count += 1)) ;;
    *) ;;
  esac
done
expected_one_hundred_twenty_second_count="$eight_vcpu_count"
if [[ "$thirty_second_count" -ne 3 ||
      "$ninety_second_count" -ne 3 ||
      "$one_hundred_twenty_second_count" -ne "$expected_one_hundred_twenty_second_count" ]]; then
  echo "::error::Expected three 30-second fixtures, three 90-second OVMF/VT-d fixtures, and $expected_one_hundred_twenty_second_count 120-second eight-vCPU fixture(s); found 30s=$thirty_second_count, 90s=$ninety_second_count, 120s=$one_hundred_twenty_second_count"
  exit 1
fi

if [[ "$eight_vcpu_count" -eq 1 ]] &&
   { ! grep -Fq 'timeout -k 2s 120s qemu-system-x86_64' "$workflow_file" ||
     ! grep -Fq -- '-smp 8' "$workflow_file" ||
     ! grep -Fq 'UEFI/OVMF eight-vCPU validation passed:' "$workflow_file"; }; then
  echo "::error::The eight-vCPU UEFI fixture must run eight CPUs, require the runtime acceptance marker, and use a bounded 120-second timeout."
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
   ! grep -Fq 'OVMF_CODE' "$workflow_file" ||
   ! grep -Fq 'READY=0x0000000000000003, ONLINE=0x0000000000000001' "$workflow_file" ||
   ! grep -Fq 'timeout -k 2s 90s qemu-system-x86_64' "$workflow_file"; then
  echo "::error::UEFI AP-startup boot must use OVMF, four vCPUs, a 90-second bound, and require all three APs READY before the BSP publishes ONLINE."
  exit 1
fi

if ! grep -Fq -- '-device intel-iommu,intremap=off,caching-mode=off,aw-bits=48,dma-drain=on' "$workflow_file" ||
   ! grep -Fq -- '-device qemu-xhci,id=usb1' "$workflow_file" ||
   ! grep -Fq -- '-device qemu-xhci,id=usb2' "$workflow_file" ||
   ! grep -Fq 'per-controller IOMMU DMA isolation self-test passed; domains =' "$workflow_file"; then
  echo "::error::VT-d acceptance boot must enable Intel IOMMU, attach two independent xHCI controllers, and require the per-controller isolation marker."
  exit 1
fi

echo "QEMU boot timeout policy test passed (three 30-second base fixtures, two 90-second OVMF AP-startup fixtures, one 90-second two-controller VT-d fixture, native BIOS, and an optional 120-second eight-vCPU UEFI fixture)."
