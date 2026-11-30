#!/bin/bash
# Stage/sign/verify first; never replace a working app with an ad-hoc build.
set -euo pipefail

sign_candidate=false
check_only=false
restart=false
while [[ $# -gt 0 ]]; do
    case "$1" in
        --sign) sign_candidate=true; shift ;;
        --check-only) check_only=true; shift ;;
        --restart) restart=true; shift ;;
        --) shift; break ;;
        -*) echo "Unknown option: $1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [[ $(uname -s) != Darwin || $# -ne 1 ]]; then
    echo 'Usage (macOS): install_macos_local.sh [--sign] [--check-only] [--restart] candidate.app' >&2
    exit 2
fi
if $check_only && $sign_candidate; then
    echo '--check-only is read-only; use it without --sign.' >&2
    exit 2
fi

source_dir=$(cd "$(dirname "$0")/.." && pwd)
candidate=$(cd "$1" && pwd)
destination=/Applications/pbFiler.app
verifier="$source_dir/tools/verify_macos_identity.sh"
if $check_only; then
    exec /bin/bash "$verifier" "$candidate" "$destination"
fi

identity=${PBFILER_SIGN_IDENTITY:-Developer ID Application: Hiroshi Tamura (6GW827S8YG)}
if $sign_candidate && [[ "$identity" == '-' ]]; then
    echo 'Ad-hoc signing is forbidden for the installed pbFiler. Existing app retained.' >&2
    exit 1
fi
if [[ -L "$destination" ]]; then
    echo 'Refusing to replace a symlink at /Applications/pbFiler.app.' >&2
    exit 1
fi

stage=$(mktemp -d /Applications/.pbFiler-deploy.XXXXXX)
staged_app="$stage/pbFiler.app"
previous="$stage/previous.app"
committed=false
finder_service_was_running=false
finder_domain="gui/$(id -u)"
finder_service="$finder_domain/com.pbtechlab.pbFiler.finder-bridge"
finder_plist="$HOME/Library/LaunchAgents/com.pbtechlab.pbFiler.finder-bridge.plist"
restore_finder_service() {
    if $finder_service_was_running && [[ -f "$finder_plist" ]]; then
        if ! /bin/launchctl print "$finder_service" >/dev/null 2>&1; then
            /bin/launchctl bootstrap "$finder_domain" "$finder_plist" || return 1
        fi
    fi
    finder_service_was_running=false
}
cleanup() {
    local status=$?
    trap - EXIT
    if ! $committed && [[ -d "$previous" ]]; then
        # A signal or a failed post-install verification must restore the old app.
        if [[ -e "$destination" ]]; then
            mv "$destination" "$stage/rejected.app" || exit 1
        fi
        if ! mv "$previous" "$destination"; then
            echo "Rollback needs attention; original app retained at $previous" >&2
            exit 1
        fi
    fi
    if ! restore_finder_service; then
        echo 'Finder integration could not restart; open pbFiler to retry.' >&2
        if [[ $status -eq 0 ]]; then status=1; fi
    fi
    rm -rf "$stage"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

/usr/bin/ditto "$candidate" "$staged_app"
if $sign_candidate; then
    signing_options=(--force --options runtime --timestamp --sign "$identity")
    if [[ -n ${PBFILER_SIGN_KEYCHAIN:-} ]]; then
        signing_options+=(--keychain "$PBFILER_SIGN_KEYCHAIN")
    fi
    # A locked keychain/signing failure stops here, before quitting or replacing
    # the installed app. There is deliberately no `--sign -` fallback.
    if [[ -f "$staged_app/Contents/Helpers/pbFilerUpdater" ]]; then
        /usr/bin/codesign "${signing_options[@]}" "$staged_app/Contents/Helpers/pbFilerUpdater"
    fi
    if [[ -d "$staged_app/Contents/Helpers/pbFilerFinderBridge.app" ]]; then
        /usr/bin/codesign "${signing_options[@]}" "$staged_app/Contents/Helpers/pbFilerFinderBridge.app"
    fi
    for library in "$staged_app"/Contents/Frameworks/*.dylib; do
        [[ -f "$library" ]] || continue
        /usr/bin/codesign "${signing_options[@]}" "$library"
    done
    /usr/bin/codesign "${signing_options[@]}" \
        --entitlements "$source_dir/resources/macos/entitlements.plist" "$staged_app"
fi
/bin/bash "$verifier" "$staged_app" "$destination"

# A previously enabled helper must not relaunch the old app during replacement.
# Resume only a service that was already loaded, on success or rollback.
if /bin/launchctl print "$finder_service" >/dev/null 2>&1; then
    finder_service_was_running=true
    /bin/launchctl bootout "$finder_service"
fi
if [[ -d "$destination" ]]; then
    if /usr/bin/pgrep -f '^/Applications/pbFiler.app/Contents/MacOS/pbFiler([[:space:]]|$)' >/dev/null; then
        # AppKit's normal termination request avoids an AppleScript "control
        # pbFiler" Automation grant solely for installing a local update.
        /usr/bin/osascript -l JavaScript -e 'ObjC.import("AppKit");
            var apps = $.NSRunningApplication.runningApplicationsWithBundleIdentifier("com.pbtechlab.pbFiler");
            for (var i = 0; i < apps.count; ++i) {
                var app = apps.objectAtIndex(i);
                if (ObjC.unwrap(app.bundleURL.path) === "/Applications/pbFiler.app" && !app.terminate)
                    throw new Error("pbFiler refused normal termination");
            }'
        for ((attempt = 0; attempt < 50; ++attempt)); do
            if ! /usr/bin/pgrep -f '^/Applications/pbFiler.app/Contents/MacOS/pbFiler([[:space:]]|$)' >/dev/null; then
                break
            fi
            sleep 0.2
        done
        if /usr/bin/pgrep -f '^/Applications/pbFiler.app/Contents/MacOS/pbFiler([[:space:]]|$)' >/dev/null; then
            echo 'App did not quit normally; existing app retained.' >&2
            exit 1
        fi
    fi
    backup_dir="$HOME/Library/Application Support/pbFiler/installation-backups"
    mkdir -p "$backup_dir"
    backup="$backup_dir/pbFiler-$(date +%Y%m%d-%H%M%S)-$$.zip"
    /usr/bin/ditto -c -k --sequesterRsrc --keepParent "$destination" "$backup"
    /usr/bin/unzip -tq "$backup" >/dev/null
    # The installed identity may have changed while staging; recheck before swap.
    /bin/bash "$verifier" "$staged_app" "$destination"
    mv "$destination" "$previous"
fi
mv "$staged_app" "$destination"
/bin/bash "$verifier" "$destination" "$previous"
committed=true
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister \
    -f "$destination"
restore_finder_service
echo 'Installed /Applications/pbFiler.app with unchanged Developer ID identity.'
if $restart; then /usr/bin/open "$destination"; fi
