#!/bin/bash
set -euo pipefail
if [[ $# -ne 2 ]]; then exit 2; fi
test_app=$1
test_client=$2
fixture=$(mktemp -d "${TMPDIR:-/tmp}/pbfiler-finder-handoff.XXXXXX")
test_pid=
cleanup() {
    if [[ -n "$test_pid" ]] && kill -0 "$test_pid" 2>/dev/null; then
        kill "$test_pid"
        wait "$test_pid" 2>/dev/null || true
    fi
    rm -rf "$fixture"
}
trap cleanup EXIT
mkdir -p "$fixture/profile" "$fixture/first" "$fixture/日本語 folder"
printf 'file' > "$fixture/first/file.txt"
printf 'other' > "$fixture/日本語 folder/other.txt"
cat > "$fixture/profile/settings.json" <<'JSON'
{"singleInstance":false,"checkUpdatesOnStartup":false,"startupTabMode":"none","startupSidebarMode":"hide","driveBarVisible":false}
JSON
endpoint="com.pbtechlab.pbFiler.tests.handoff.$$.$RANDOM"
PBFILER_DATA_DIR="$fixture/profile" "$test_app" --qa-finder-bridge \
    --finder-bridge-test-endpoint "$endpoint" "$fixture/first" >"$fixture/app.log" 2>&1 &
test_pid=$!
if ! "$test_client" --controller "$endpoint" "$fixture/first" "$fixture/日本語 folder"; then
    cat "$fixture/app.log" >&2
    exit 1
fi
