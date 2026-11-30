#!/bin/bash
# Verify permission continuity before any user-facing install. Read-only.
set -euo pipefail

if [[ $(uname -s) != Darwin || $# -lt 1 || $# -gt 2 ]]; then
    echo 'Usage (macOS): verify_macos_identity.sh candidate.app [installed.app]' >&2
    exit 2
fi

candidate=$1
reference=${2:-/Applications/pbFiler.app}
# Keep the distribution identity stable across rebuilds and certificate renewals.
production_requirement='identifier "com.pbtechlab.pbFiler" and anchor apple generic and certificate leaf[subject.OU] = "6GW827S8YG" and certificate leaf[field.1.2.840.113635.100.6.1.13] /* exists */'

verify_production_identity() {
    local app=$1
    local expected=${2:-$production_requirement}
    if [[ ! -d "$app" || -L "$app" ]]; then
        echo "Expected a real app bundle: $app" >&2
        return 1
    fi
    /usr/bin/codesign --verify --deep --strict -R "=$expected" "$app"
    local requirement
    requirement=$(/usr/bin/codesign --display --requirements - "$app" 2>&1 \
        | /usr/bin/awk '/^designated => / {sub(/^designated => /, ""); print; exit}')
    if [[ -z "$requirement" || "$requirement" == *cdhash* ]]; then
        echo "Refusing a missing or binary-hash-bound identity: $app" >&2
        return 1
    fi
    printf '%s\n' "$requirement"
}

candidate_requirement=$(verify_production_identity "$candidate")
if [[ -e "$reference" ]]; then
    reference_requirement=$(verify_production_identity "$reference")
    # Check both directions; same bundle name/team alone is not sufficient
    # if a custom designated requirement changes the app's privacy identity.
    /usr/bin/codesign --verify --deep --strict -R "=$reference_requirement" "$candidate"
    /usr/bin/codesign --verify --deep --strict -R "=$candidate_requirement" "$reference"
fi
helper_relative=Contents/Helpers/pbFilerFinderBridge.app
helper_identifier=$(/usr/libexec/PlistBuddy -c 'Print :PBFilerFinderBridgeBundleIdentifier' \
    "$candidate/Contents/Info.plist" 2>/dev/null || true)
if [[ -e "$reference/$helper_relative" && -z "$helper_identifier" ]]; then
    echo 'Refusing to remove the installed Desktop/Finder integration with a different build.' >&2
    exit 1
fi
if [[ -n "$helper_identifier" || -e "$candidate/$helper_relative" ]]; then
    if [[ "$helper_identifier" != 'com.pbtechlab.pbFiler.finderbridge' ]]; then
        echo 'Finder integration capability/bundle identifier mismatch.' >&2
        exit 1
    fi
    helper_requirement='identifier "com.pbtechlab.pbFiler.finderbridge" and anchor apple generic and certificate leaf[subject.OU] = "6GW827S8YG" and certificate leaf[field.1.2.840.113635.100.6.1.13] /* exists */'
    candidate_helper_requirement=$(verify_production_identity "$candidate/$helper_relative" "$helper_requirement")
    if [[ -e "$reference/$helper_relative" ]]; then
        reference_helper_requirement=$(verify_production_identity "$reference/$helper_relative" "$helper_requirement")
        /usr/bin/codesign --verify --deep --strict -R "=$reference_helper_requirement" "$candidate/$helper_relative"
        /usr/bin/codesign --verify --deep --strict -R "=$candidate_helper_requirement" "$reference/$helper_relative"
    fi
fi
echo 'Verified stable pbFiler Developer ID identity and permission continuity.'
