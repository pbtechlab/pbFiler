#!/bin/bash
set -euo pipefail
source_dir=$(cd "$(dirname "$0")/.." && pwd)
verifier="$source_dir/tools/verify_macos_identity.sh"
installer="$source_dir/tools/install_macos_local.sh"
fixture=$(mktemp -d "${TMPDIR:-/tmp}/pbfiler-identity-test.XXXXXX")
trap 'rm -rf "$fixture"' EXIT

# No app is launched or registered, no private signing key is used, and no
# permission records are read or changed by these tests.
app="$fixture/pbFiler.app"
mkdir -p "$app/Contents/MacOS"
printf 'int main(void) { return 0; }\n' > "$fixture/main.c"
/usr/bin/clang "$fixture/main.c" -o "$app/Contents/MacOS/pbFiler"
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>com.pbtechlab.pbFiler</string>
<key>CFBundleExecutable</key><string>pbFiler</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>0.0.0</string>
</dict></plist>
PLIST
/usr/bin/codesign --force --sign - "$app"
if /bin/bash "$verifier" "$app" "$app" >"$fixture/adhoc.log" 2>&1; then
    echo 'FAIL: accepted ad-hoc identity even though candidate/reference matched' >&2
    exit 1
fi
if /bin/bash "$installer" --check-only "$app" >"$fixture/install.log" 2>&1; then
    echo 'FAIL: install preflight accepted an ad-hoc app' >&2
    exit 1
fi
if PBFILER_SIGN_IDENTITY=- /bin/bash "$installer" --sign "$app" >"$fixture/fallback.log" 2>&1; then
    echo 'FAIL: installer accepted an ad-hoc signing fallback' >&2
    exit 1
fi

# Exercise the positive and tampered cases if a production app is available;
# CI can run the rejection cases without a Developer ID private key.
reference=${PBFILER_IDENTITY_TEST_REFERENCE:-/Applications/pbFiler.app}
if /bin/bash "$verifier" "$reference" "$reference" >"$fixture/reference.log" 2>&1; then
    /bin/bash "$installer" --check-only "$reference"
    tampered="$fixture/tampered.app"
    /usr/bin/ditto "$reference" "$tampered"
    printf '\n' >> "$tampered/Contents/Info.plist"
    if /bin/bash "$verifier" "$tampered" "$reference" >"$fixture/tampered.log" 2>&1; then
        echo 'FAIL: accepted a tampered production app' >&2
        exit 1
    fi
else
    echo 'No installed production app; skipped production/tamper checks.'
fi
echo 'PASS: macOS deployment identity guard'
