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

if [[ "${#timeout_values[@]}" -ne 2 ]]; then
  echo "::error::Expected exactly two QEMU boot-test commands (ISO and native BIOS); found ${#timeout_values[@]}"
  exit 1
fi

for seconds in "${timeout_values[@]}"; do
  if (( seconds < 30 )); then
    echo "::error::QEMU boot-test timeout must be at least 30 seconds; found ${seconds}s"
    exit 1
  fi
done


# A clean QEMU boot has no "exception RIP" record. With set -euo pipefail,
# the optional diagnostic grep must not abort the boot test when no exception
# was recorded; it should simply leave fault_rip empty and continue milestones.
grep -Fq "grep -F 'exception RIP =' build/qemu-serial.log | tail -n 1 | sed -E 's/.*0x([0-9A-Fa-f]+).*/\\1/' || true" "$workflow_file" || {
  echo "::error::Optional QEMU fault-RIP diagnostic is not safe when no exception is present"
  exit 1
}

echo "QEMU boot timeout and clean-boot diagnostic policy tests passed."
