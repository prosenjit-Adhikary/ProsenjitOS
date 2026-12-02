#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ACPICA="$ROOT/third_party/acpica"
EXPECTED="dee9a9e3c7979750d377995e6d58ffcc30c0d55d"
PATCH="$ROOT/patches/acpica/prosenjitos-platform.patch"

if [[ ! -f "$ACPICA/source/include/platform/acenv.h" ]]; then
    echo "ACPICA submodule is missing; initialize recursive submodules first" >&2
    exit 2
fi

actual="$(git -C "$ACPICA" rev-parse HEAD)"
if [[ "$actual" != "$EXPECTED" ]]; then
    echo "ACPICA pin mismatch: expected $EXPECTED, got $actual" >&2
    exit 2
fi

platform_header="$ACPICA/source/include/platform/acprosenjitos.h"
platform_config="$ACPICA/source/include/platform/acenv.h"
if [[ -f "$platform_header" ]] &&
   grep -q 'PROSENJITOS_ACPICA_PLATFORM 1' "$platform_header" &&
   grep -q 'defined(__PROSENJITOS__)' "$platform_config"; then
    exit 0
fi

if [[ -e "$platform_header" ]] ||
   grep -q 'defined(__PROSENJITOS__)' "$platform_config"; then
    echo "ACPICA platform patch is only partially applied; restore the pinned submodule and retry" >&2
    exit 2
fi

git -C "$ACPICA" apply --check "$PATCH"
git -C "$ACPICA" apply "$PATCH"
grep -q 'PROSENJITOS_ACPICA_PLATFORM 1' "$platform_header"
