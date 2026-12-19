#!/bin/bash
# Fast pre-PR checks. Runs on macOS and on Linux cloud sessions from a fresh clone.
# Linux runs the portable checks. macOS also runs the swiftc unit tests, and the block-level
# engine tests (make test, about 90 seconds cold) when core, host, devices or tests changed
# since CHECK_BASE, or always with HENGE_FULL=1.
set -uo pipefail
cd "$(dirname "$0")/.."

FAILED=()
run() { local name="$1"; shift; echo "== $name"; "$@" || FAILED+=("$name"); }
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

run "JIT script protocol tests (node)" node tests/test_henge_jit_script.js
dt_fixup() {
  "${CC:-cc}" -std=gnu11 -O1 -pthread -Ihost tests/test_dt_fixup.c host/dt_fixup.c -o "$TMP/test_dt_fixup" && "$TMP/test_dt_fixup" > "$TMP/dt.log" 2>&1 || { tail -20 "$TMP/dt.log"; return 1; }
}
run "device tree identity rewrite" dt_fixup
run "JSON files parse" python3 -c 'import json,subprocess,sys; [json.load(open(f)) for f in subprocess.check_output(["git","ls-files","*.json"],text=True).split()]'
run "plists parse" python3 -c 'import plistlib,subprocess; [plistlib.load(open(f,"rb")) for f in subprocess.check_output(["git","ls-files","*.plist"],text=True).split()]'

if [ "$(uname)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
  run "swiftc unit tests" make -s test-retina-size test-display-routing test-jit-advice test-remote-pairing-choice test-disk-growth test-download-storage test-identity
  run "JIT script signal handling (JavaScriptCore)" /System/Library/Frameworks/JavaScriptCore.framework/Versions/Current/Helpers/jsc tests/test_jit_script.js
  CHANGED="$( { git diff --name-only "${CHECK_BASE:-HEAD}" -- 2>/dev/null; git ls-files --others --exclude-standard; } )"
  if [ "${HENGE_FULL:-}" = "1" ] || printf '%s\n' "$CHANGED" | grep -qE '^(core|host|devices|tests)/|^Makefile$'; then
    run "block-level engine tests" make -s test
  else
    echo "== block-level engine tests: skipped, no engine changes since ${CHECK_BASE:-HEAD} (HENGE_FULL=1 runs them)"
  fi
else
  echo "== swiftc unit tests, JavaScriptCore tests and block-level engine tests: skipped on Linux (need macOS frameworks)"
fi

if [ ${#FAILED[@]} -gt 0 ]; then
  printf 'Failed checks:\n'; printf '  - %s\n' "${FAILED[@]}"; exit 1
fi
echo "All checks passed"
