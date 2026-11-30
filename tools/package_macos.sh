#!/bin/bash
set -euo pipefail

if [[ $(uname -s) != Darwin ]]; then
    echo 'Run this script on macOS.' >&2
    exit 1
fi
format=${PBFILER_PACKAGE_FORMAT:-pkg}
if [[ "$format" != pkg && "$format" != zip ]]; then
    echo 'PBFILER_PACKAGE_FORMAT must be pkg or zip.' >&2
    exit 1
fi
if [[ "$format" == pkg ]]; then
    : "${PBFILER_INSTALLER_IDENTITY:?Set a Developer ID Installer signing identity}"
fi
build_dir=${1:-build-mac}
output_dir=${2:-dist}
: "${PBFILER_SIGN_IDENTITY:?Set a Developer ID Application signing identity}"
if [[ ${PBFILER_ALLOW_UNNOTARIZED:-0} != 1 ]]; then
    : "${PBFILER_NOTARY_PROFILE:?Set an existing notarytool keychain profile}"
fi
source_dir=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$output_dir"
output_dir=$(cd "$output_dir" && pwd)
stage=$(mktemp -d "$output_dir/.stage.XXXXXX")
trap 'rm -rf "$stage"' EXIT
verify_pkg_owners() {
    /usr/bin/xar --dump-toc="$stage/pkg-toc.xml" -f "$1"
    local count
    count=$(/usr/bin/xmllint --xpath 'count(/xar/toc//file/user[normalize-space(.) != "root"])' "$stage/pkg-toc.xml")
    if [[ "$count" != 0 ]]; then
        echo 'Installer archive contains a non-system owner name.' >&2
        return 1
    fi
}
cmake --install "$build_dir" --prefix "$stage"
app="$stage/pbFiler.app"
version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist")
architecture=$(lipo -archs "$app/Contents/MacOS/pbFiler")
if [[ "$architecture" != arm64 ]]; then
    echo "Expected an arm64 app; received $architecture" >&2
    exit 1
fi
rm -f "$app/Contents/Resources/.pbfiler-installer" "$app/Contents/Resources/.pbfiler-portable"
if [[ "$format" == pkg ]]; then
    touch "$app/Contents/Resources/.pbfiler-installer"
else
    touch "$app/Contents/Resources/.pbfiler-portable"
fi
signing_options=(--force --options runtime --timestamp --sign "$PBFILER_SIGN_IDENTITY")
if [[ -n ${PBFILER_SIGN_KEYCHAIN:-} ]]; then
    signing_options+=(--keychain "$PBFILER_SIGN_KEYCHAIN")
fi
if [[ -f "$app/Contents/Helpers/pbFilerUpdater" ]]; then
    codesign "${signing_options[@]}" "$app/Contents/Helpers/pbFilerUpdater"
fi
if [[ -d "$app/Contents/Helpers/pbFilerFinderBridge.app" ]]; then
    codesign "${signing_options[@]}" "$app/Contents/Helpers/pbFilerFinderBridge.app"
fi
for library in "$app"/Contents/Frameworks/*.dylib; do
    codesign "${signing_options[@]}" "$library"
done
codesign "${signing_options[@]}" \
    --entitlements "$source_dir/resources/macos/entitlements.plist" "$app"
codesign --verify --deep --strict --verbose=2 "$app"
/bin/bash "$source_dir/tools/verify_macos_identity.sh" "$app"
if [[ "$format" == pkg ]]; then
    mkdir -p "$stage/payload/Applications" "$stage/installer-resources"
    mv "$app" "$stage/payload/Applications/pbFiler.app"
    app="$stage/payload/Applications/pbFiler.app"
    pkgbuild --analyze --root "$stage/payload" "$stage/components.plist"
    /usr/libexec/PlistBuddy -c 'Set :0:BundleIsRelocatable false' "$stage/components.plist"
    /usr/libexec/PlistBuddy -c 'Set :0:BundleIsVersionChecked true' "$stage/components.plist"
    /usr/libexec/PlistBuddy -c 'Set :0:BundleOverwriteAction upgrade' "$stage/components.plist"
    pkgbuild --root "$stage/payload" --component-plist "$stage/components.plist" \
        --identifier com.pbtechlab.pbFiler --version "$version" --install-location / \
        "$stage/raw-component.pkg"
    # productbuild imports the component's XAR metadata. Preserve the opaque
    # payload and bill of materials while dropping build-account owner names.
    mkdir "$stage/component"
    (
        cd "$stage/component"
        /usr/bin/xar -xf "$stage/raw-component.pkg"
        shopt -s dotglob
        /usr/bin/xar --toc-cksum=sha256 --file-cksum=sha256 --compression=none \
            --prop-exclude=user -cf "$stage/pbFiler-component.pkg" *
    )
    sed "s/@VERSION@/$version/g" "$source_dir/resources/macos/installer-distribution.xml.in" > "$stage/distribution.xml"
    cp "$source_dir/LICENSE" "$stage/installer-resources/LICENSE.txt"
    installer_options=(--sign "$PBFILER_INSTALLER_IDENTITY" --timestamp)
    if [[ -n ${PBFILER_SIGN_KEYCHAIN:-} ]]; then
        installer_options+=(--keychain "$PBFILER_SIGN_KEYCHAIN")
    fi
    submission="$stage/pbFiler.pkg"
    productbuild --distribution "$stage/distribution.xml" --package-path "$stage" \
        --resources "$stage/installer-resources" "${installer_options[@]}" "$submission"
    pkgutil --check-signature "$submission"
    verify_pkg_owners "$submission"
else
    submission="$stage/notarization.zip"
    ditto -c -k --sequesterRsrc --keepParent "$app" "$submission"
fi
unnotarized="$output_dir/pbFiler-$version-mac-arm64-signed-unnotarized.$format"
cp "$submission" "$unnotarized"
(cd "$output_dir" && shasum -a 256 "$(basename "$unnotarized")" > "$(basename "$unnotarized").sha256")
if [[ ${PBFILER_ALLOW_UNNOTARIZED:-0} == 1 ]]; then
    echo "Created signed, unnotarized preview: $unnotarized"
    exit 0
fi
notary_options=(--keychain-profile "$PBFILER_NOTARY_PROFILE" --wait)
if [[ -n ${PBFILER_NOTARY_KEYCHAIN:-} ]]; then
    notary_options+=(--keychain "$PBFILER_NOTARY_KEYCHAIN")
fi
if ! xcrun notarytool submit "$submission" "${notary_options[@]}"; then
    echo "Notarization did not complete. Signed, unnotarized artifact retained: $unnotarized" >&2
    exit 1
fi
archive="$output_dir/pbFiler-$version-mac-arm64.$format"
if [[ "$format" == pkg ]]; then
    xcrun stapler staple "$submission"
    xcrun stapler validate "$submission"
    spctl --assess --type install --verbose=2 "$submission"
    verify_pkg_owners "$submission"
    cp "$submission" "$archive"
else
    xcrun stapler staple "$app"
    xcrun stapler validate "$app"
    codesign --verify --deep --strict --verbose=2 "$app"
    spctl --assess --type execute --verbose=2 "$app"
    ditto -c -k --sequesterRsrc --keepParent "$app" "$archive"
fi
(cd "$output_dir" && shasum -a 256 "$(basename "$archive")" > "$(basename "$archive").sha256")
rm -f "$unnotarized" "$unnotarized.sha256"
echo "Created $archive"
