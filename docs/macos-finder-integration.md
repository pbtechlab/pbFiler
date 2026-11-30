# macOS Desktop / Finder integration

Install the signed app at `/Applications/pbFiler.app`. In Settings → Program,
choose **Set as default file manager**. Folder associations and Desktop
integration have separate status rows: registering an association alone does
not redirect Finder's own Desktop double-click behavior.

Use **Open integration permission settings** and enable **pbFiler Finder
Integration** in System Settings → Privacy & Security → Accessibility. Its
stable helper bundle is inside
`/Applications/pbFiler.app/Contents/Helpers/pbFilerFinderBridge.app`. This is a
separate permission from access to Desktop files, network volumes, or Full Disk
Access. The helper checks consent silently and requests it only after this
explicit button action. It does not request permission on each launch.

After the status becomes active, opening a normal filesystem folder from the
Desktop or Finder hands it to pbFiler. A Finder window can appear briefly: the
helper observes its document URL, asks pbFiler to open that folder, waits for
successful enumeration, closes the corresponding Finder tab, and activates
pbFiler. Other tabs remain open. The background helper can start pbFiler when
the main app is closed. Unsetting the default file manager stops and removes
the user's integration LaunchAgent and restores the previous associations.

The helper leaves Finder open if pbFiler cannot read the folder, times out, or
the user changes the target/focus during handoff. It excludes Finder's Desktop
window, information panels, modal sheets, minimized windows, and virtual
locations without a filesystem URL (such as Recents and saved searches). It
does not replace Finder's Desktop process, Open/Save dialogs, or system UI.
There is no global mouse/keyboard monitor. While another app is active it does
not enumerate Finder's accessibility windows.

## Updates and permissions

Production app identity remains `com.pbtechlab.pbFiler`; helper identity remains
`com.pbtechlab.pbFiler.finderbridge`. Both use Developer ID team `6GW827S8YG`.
Local deployment and packaging verify their designated requirements, reject
ad-hoc identities, and stop before replacing the installed app when signing
fails. Keep these identities stable when rebuilding. The deployment checks
also prevent accidentally removing an installed integration helper.

pbFiler does not edit or reset macOS privacy records. Consent tied to a previous
ad-hoc build cannot be migrated by the app. A revoked permission, a distinct
protected location, or an OS policy change can still require user approval.

## Acceptance checks

Run CTest first. Policy, IPC, controller, and deployment tests use isolated
profiles and endpoints; they do not manipulate the real Desktop or permissions.
Then use the signed installed app in a logged-in GUI session:

1. Enable default-file-manager registration and grant the helper Accessibility.
   Check that both settings rows report the actual enabled state.
2. Double-click a temporary Desktop folder, including a Japanese/spaced name.
   Confirm its contents in pbFiler and that only its Finder tab closes.
3. Repeat with pbFiler closed, an existing Finder window, and a multi-tab Finder
   window. Verify unrelated tabs remain open and the target becomes foreground.
4. Change focus or navigate during a slow open. Verify the changed Finder tab
   is preserved. Unreadable/unavailable folders must also leave Finder open.
5. Unset the default, verify Desktop folders remain in Finder, and re-enable.
6. Install a subsequent build with the same designated requirements and check
   that existing file-access and helper Accessibility grants remain valid.

Release notes must distinguish automated checks from these real GUI checks.
