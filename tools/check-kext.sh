#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
bundle=${1:-build/kext-readonly/H200Probe.kext}
test -f "$bundle/Contents/Info.plist"
/usr/bin/plutil -lint "$bundle/Contents/Info.plist"
report=$(mktemp "${TMPDIR:-/private/tmp}/h200-diagnostics.XXXXXX")
trap 'rm -f "$report"' EXIT
# Do not stage, authorize or load the extension.
/usr/bin/kmutil print-diagnostics --arch x86_64 --bundle-path "$bundle" \
    --diagnose-dependencies >"$report" 2>&1 || true
cat "$report"
# kmutil can return success even when diagnostics contain errors.
if /usr/bin/grep -Eq '(^|[[:space:]])(Error:|Filesystem error:|Authenticating extension failed:)' "$report"; then
    echo "KEXT diagnostics reported errors." >&2
    exit 1
fi
echo "No KEXT diagnostic errors reported. Hardware operation remains untested."
