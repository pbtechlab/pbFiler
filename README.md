# pbFiler

![pbFiler icon](resources/app_icon/pbfiler.png)

pbFiler is a fast, keyboard-oriented file manager built with C++20 and Slint.

Builds target **Windows 11 x64** and **macOS 13+ on Apple Silicon (arm64)**. See [Releases](https://github.com/pbtechlab/pbFiler/releases) for currently available packages and their notarization status. Install the Windows setup EXE for the current user, or open the Mac PKG to install `pbFiler.app` in Applications. The Mac distribution workflow uses Developer ID signing and notarization; each release states its notarization status. Portable Windows ZIPs remain supported. The Mac build is tested on macOS 26.1; Intel Macs and older macOS versions have not been acceptance-tested. See [build and packaging instructions](docs/build.md) and [performance measurements](docs/performance.md).

[日本語 README](README.ja.md)

Version 0.1.52

Right-clicking selected text while renaming a file or folder now opens the editing menu without committing the name. Use Undo, Redo, Cut, Copy, Paste or Select All. Press Esc to dismiss the menu and continue editing.

Version 0.1.51

- Folder listings now update after extraction, copying, renaming and deletion even when the folder path ends in a separator.
- Leaving the address bar without pressing Enter restores the current path by default. Turn off **Reset address on focus loss** in General settings to keep your edits.
- **Macro → Manage Macros** now shows the selected macro’s full file path and a Copy button.

Version 0.1.50

Startup update checks are now off by default. Existing preferences are preserved. To enable checks, open Settings → Program → Check for updates on startup.

Version 0.1.49

When a rename, move, or deletion encounters an access conflict, pbFiler shows the name, process ID, and executable path of each app it can identify. Open the executable’s folder or force quit the selected app from the dialog. On Windows, pbFiler searches local subfolders and displays results as it finds them. Ctrl+double-click or Ctrl+Enter opens a folder in a new tab.

Version 0.1.48

Drag a selection rectangle to the left or right edge of the file list to scroll horizontally. Holding at an edge keeps scrolling and preserves the selection as filenames move out of view. Pressing another item immediately moves the focus outline to that item.

Version 0.1.47

Windows now displays each folder’s system icon, including custom icons. Directory symbolic links appear green with the Windows link arrow in both the file list and sidebar tree.

Version 0.1.46

On Windows, a macro can specify a folder in its header to appear in the context menu for items directly inside it. The macro receives all selected paths.

Version 0.1.45 adds **Help → Macro Help**. The offline reference opens in the app language and shows the installed version. Windows also supports copying, cutting and pasting, and renaming files and folders on long paths. Transfers involving long paths use Win32 filesystem APIs and do not create Explorer undo records. These operations are tested on local NTFS with full paths of 8,191, 8,192 and 17,000 UTF-16 code units.

Version 0.1.44 separates file size and folder totals into two columns. Returning to a recently visited folder reuses completed totals while change monitoring remains active.

Version 0.1.43 adds macOS support to the full-path copy macro. Select files and folders together to copy one path per line on Windows or macOS. The release also includes English and Japanese HTML macro API references.

Version 0.1.42 protects existing items during concurrent creation and renaming. Clicks and drags track the pressed item through a list refresh. Windows distinguishes network authentication failures from missing paths. macOS reports unreadable folders and tracks changes through directory aliases.

Version 0.1.41 prevents the Windows native menu bar from leaving pbFiler unresponsive. Slint/Muda rebuilt the complete Win32 menu when a dynamic menu property changed; if that happened while a menu was open, its popup could disappear while the thread remained in menu mode with mouse capture. Menu-dependent drive, macro, pane, and visibility state now uses an isolated snapshot that stays stable during the native menu loop and publishes pending changes only after the menu closes. File-list hover is also retained by stable entry identity across virtual-row refreshes so it no longer flickers while the pointer remains on an item, and an ordinary click now paints the pressed item as selected immediately instead of waiting for button release.

Version 0.1.40 fixes an empty file list after opening a folder by double-click. The directory scan could finish and update the item count while the list model remained permanently deferred because navigation replaced the pressed row before its pointer-release event. Double-click activation now ends the old pointer session before opening the folder, while ordinary held-pointer and drag protection remains unchanged.

Version 0.1.39 fixes delayed click-to-rename and file/folder drag-and-drop while a NAS/SMB folder is still being enumerated. Visible network rows can now enter inline rename before the scan completes, rename follows the same item through the final sort, and streamed model refreshes are deferred while a file row owns the pointer so native drag initiation is not cancelled.

Version 0.1.38 fixes delayed click-to-rename in network folders. Slow metadata and view refreshes from NAS/SMB locations no longer cancel a pending rename when the selected item and viewport intent are unchanged, while an actual mouse-wheel, touchpad, or scrollbar action still cancels it.

Version 0.1.37 refreshes the This PC / Volumes overview with clear full-width drive rows, compact drive-type labels, right-aligned capacity summaries, and usage warning colors. Volumes sort by drive letter in name order, so `C:` is shown before `P:` regardless of their display labels.

Version 0.1.36 adds an immediate modern startup splash that reports the real initialization phase, progress, and estimated time until the main window is ready. It uses release-specific artwork, stays centered in the primary display's usable area on multi-monitor systems, and can be disabled under **Settings → Program → Show startup splash screen**; the default is on. Update checking still begins in the background only after the main window is usable.

Version 0.1.35 adds Explorer/Finder-style edge auto-scroll while rubber-band selecting files. Holding the pointer near the top or bottom of the list scrolls in that direction with proximity-based speed, keeps the original content-space anchor and already covered offscreen rows selected, and stops immediately on release or at the scroll limit.

Version 0.1.34 gives This PC—and the equivalent Volumes location on macOS—a compact graphical storage view with each volume's available and total capacity plus a used-space bar. Capacity work stays off the UI thread; Windows publishes each drive as soon as its query finishes so a slow mapped volume does not hold back local drives. macOS secondary windows now synchronize both Slint widget colors and the native window appearance after the AppKit window exists, keeping settings text, combo boxes, switches, buttons, and other dialogs legible in light and dark modes.

Version 0.1.33 delegates copy, move, Trash, collision/error UI, and file-operation undo records to the operating system instead of maintaining a second private file history. This removes the pre-transfer deep hashing and backup-copy pass that delayed the visible start of large or multi-item operations. Windows submits each selection as one `IFileOperation` batch and uses Explorer's progress, confirmation, and session undo facilities. macOS submits grouped items through `NSWorkspace` file operations. The address field now opens a native Win32/AppKit editing menu on right-click with Undo, Redo, Cut, Copy, Paste, and Select All.

Version 0.1.32 is a responsiveness hotfix. Windows default-file-manager status is cached and refreshed at low frequency off the UI thread instead of synchronously polling registry associations every 100 ms. Recursive folder totals now wait for foreground navigation to become idle and use shorter I/O bursts with longer pauses. Recursive filesystem notifications are accumulated before one bounded UI dispatch per pane, preventing a busy subtree from flooding the event loop.

Version 0.1.31 shows recursive folder totals in the normal **Size** column by default. A shared low-priority worker limits routine work to visible rows, avoids a persistent size cache, and refreshes affected totals when watched contents change. On Windows, Tools now provides the operating system's Safely Remove Hardware, Map Network Drive, Disconnect Network Drive, and Explorer Options interfaces. The same folder-total behavior is available on macOS; Windows-only drive commands remain hidden there.

Version 0.1.30 added the optional **Size (all)** column, Desktop/Finder folder handoff on macOS, and guarded local installation that preserves the production signing identity. [Desktop integration setup and behavior](docs/macos-finder-integration.md).

Version 0.1.29 added non-blocking startup update checks through the pbTechLab relay, with verified same-format installer or portable updates. Native network-share authentication now uses the standard Windows credential prompt for UNC/SMB locations and the standard macOS mount UI for SMB/AFP/NFS addresses; mounted Mac volumes also appear in the drive bar. The settings dialog no longer scrolls past its actual final row or clips controls at the right edge. Network and update failures leave the application usable, while downloaded updates require the reported size and SHA-256 plus applicable platform signature checks. Windows and Mac releases include installers and portable ZIPs with SHA-256 checksums; Mac packages are signed and notarized.

## Highlights

- Ctrl+double-click a folder or press Ctrl+Enter on the focused folder to open it in a new tab. If a rename, move, or deletion encounters an access conflict, the dialog lists each identified app, its process ID, and its full executable path. On Windows, if a worker has a windowed parent running the same executable, the dialog also shows the parent’s process ID. **Force quit app** ends that app and its file-holding worker. Use **Show in folder** to locate its executable. **Force quit** checks that the selected process has exited and refreshes the list of apps using the item. Unsaved changes may be lost.
- **Switch tabs while dragging files.** Hold files or folders over another tab for 450 ms to activate it, then drop into its file list or a folder inside it. Dropping directly on a tab copies or moves into that tab's folder. Ctrl copies and Shift moves; tab reordering and detaching remain separate. Variable-width, scrolled, and wrapped tabs use their visible hit areas.
- **Create Windows shortcuts outside the app.** Alt-drag files or folders onto the Desktop or another Explorer folder to create `.lnk` shortcuts. Dragged selections include Shell item identifiers as well as Unicode file paths, including selections spanning folders.

### Panes, tabs, and navigation

- **Editable address bar.** The first click into an unfocused address selects the complete path; further clicks place the caret normally. Folder navigation and tab changes update the displayed path after editing. By default, leaving the field without pressing Enter restores the current path. Turn off **Reset address on focus loss** in General settings to keep the draft. Reload/F5 discards an unsubmitted path and restores the current location, including while the editor has focus. Hold Shift while hovering the address to show individually outlined folder buttons, with the current folder filled and bold; releasing Shift restores the text editor. Long breadcrumb paths can scroll horizontally.
- **Responsive folder access.** Folder-type checks, sidebar tree enumeration, and Windows Shell location resolution run in the background. Replacing a scan or directory watch does not wait for an old filesystem call to finish; late results cannot replace the current view. Escape cancels a pending address lookup. Saved tabs retain temporarily unavailable folder paths and report access errors after the window opens.
- **Keyboard confirmation.** Confirmation dialogs accept Enter for OK and Escape to cancel. Input dialogs focus and select their initial text; Enter moves to the next field when present and otherwise confirms.

- **One to four file panes.** A single setting switches the normal fixed layout between one full pane, two side-by-side panes, a three-pane left-plus-right-stack arrangement, and a four-pane 2×2 grid. Every pane keeps its own tabs, history, selection, filter, sort order, and sidebar.
- **Macro → Manage Macros.** Select a macro to view its file path. Copy places the entire path on the clipboard.
- **Standard menu bar.** File, Edit, View, Macro, Tools, and Help menus collect file operations, navigation, pane-count switching, macro management, searches, settings, and About. Windows uses a native window menu and macOS places the same structure in the system menu bar.
- **Up to 255 tabs per pane.** Each tab owns its folder, back/forward history, filter, sort, selection, scan result, pin state, and color. Tabs wrap into multiple rows; two rows remain visible and further rows scroll. Pinned tabs cannot be closed accidentally and stay grouped before ordinary tabs. Saved sessions restore tab paths, filters, pin/color state, order, and the active tab.
- **Tab button placement.** Settings → Tabs can swap the pin and close buttons or hide the pin button. Hidden pins retain their state; show the button again to change it. Both settings are saved.
- **Optional folder tab reuse.** Settings → Tabs → Do not open the same folder in multiple tabs (off by default) reuses folder tabs across visible panes when opening or navigating to an already-open folder, including external launches and macros. Search/grep results use the current tab and return to the original folder without adding tabs. Existing tabs and saved-session restoration retain their state. Explicit new-tab actions (+, Ctrl+T, and a double-click on empty tab-bar space) remain available when folder-tab reuse is enabled. With single-instance mode enabled, a path sent by another launch opens in the existing application and restores/activates that window.
- **Fast tab interaction.** Create, close, activate, pin, color, and drag-reorder tabs without moving focus into a separate control. Desktop tab drag and the current macro host reorder within the same pane; the language-neutral object-model boundary retains a destination-pane parameter for a future cross-pane adapter.
- **Address bar and breadcrumbs.** Enter a path directly, use the clickable breadcrumb trail, move to the parent, or travel through per-tab history. On Windows, the address field uses a Japanese font to display path separators as yen signs while preserving backslashes in the path data used for editing, copying, and file operations.
- **Drive bar and bar visibility.** Recognized drives appear above the bookmark bar with system icons and links that open the drive in that pane. The drive list refreshes when mounted drives change. View → Bookmark bar / Drive bar toggles each bar across all panes and remembers the choice.
- **Native network-share login.** On Windows, enter a UNC path or `smb://server/share`; when credentials are required, pbFiler opens the standard Windows network credential prompt and reports failures with a native system dialog. On macOS, mounted volumes such as `/Volumes/share` appear in the drive bar, and entering an `smb://`, `afp://`, `nfs://`, or UNC address uses the standard macOS network-mount login UI. Passwords remain with the operating system and are never stored by pbFiler. Saved UNC bookmarks use the same Windows authentication path.
- **Native Windows drive actions.** On Windows, Tools includes Safely Remove Hardware with the currently removable drives, plus the standard Map Network Drive and Disconnect Network Drive dialogs. The menu and drive bar refresh after an operation.
- **Folder options.** On Windows, Tools → Folder options opens the operating system's Explorer Options dialog and synchronizes its hidden-item and file-extension choices into pbFiler. On macOS, pbFiler's dialog controls hidden items, file extensions, and folders-first ordering across panes and future tabs.
- **Bookmark name tooltips.** Hover a bookmark for 0.3 seconds to see its full name, including icon-only items and entries inside groups. Moving away or starting a click/drag hides the tooltip; separators have no tooltip.
- **Bookmark import and export.** Open the bookmark bar's context menu → Organize bookmarks → Import or Export. Import accepts Hidemaru Filer Classic `.hfcbook` (UTF-16 LE/BE, UTF-8, and Windows CP932) and pbFiler `.json` files. Folder/file paths, names, tab-indented groups, separators, and resolvable Windows Shell PIDLs are imported; `path=` is preferred when available. Unsupported scripts/commands and unresolved entries are skipped with a count. Imports run in the background and can be cancelled. Existing filesystem paths are retained without checking availability on the UI thread; native icon/type lookup runs separately. Shell-only identifiers have bounded resolution and unresolved items are counted as skipped. Imports append to existing entries with fresh IDs and preserve hierarchy; click OK to save or Cancel to undo the entire organizer session. Export writes a versioned UTF-8 pbFiler JSON file and preserves order, group membership, custom icon paths, arguments, administrator flags, and name visibility. Legacy pbFiler JSON arrays remain readable. Invalid IDs, cycles, malformed files, and more than 4096 total items are rejected before changing bookmarks. Export confirms overwrites and replaces files atomically. Icon images are referenced by path, so copy the image files separately when transferring bookmarks between PCs.
- **Clear file hover feedback.** File and folder names and sidebar items use a normal arrow cursor. Light, dark, and ocean themes use stronger hover colors and a visible outline; selection colors stay distinct.
- **Bookmark organization by dragging.** Drag an item or group in Organize bookmarks. The insertion line places it before/after a row; the center of a group moves it inside. Groups retain their children, scrolling near the list edges is automatic, and Escape or releasing outside cancels. Cyclic moves are rejected. Up/Down reorders siblings. Cancel restores the entire organizer session. Group contents no longer leave gaps on the bar; unnamed entries and separators have visible labels in the organizer.
- **Optional Material Icon Theme.** Bookmark Properties and each macro's menu settings provide a shared gallery of all 1,251 SVGs from Material Icon Theme 5.39.0 (MIT). Browse file/folder categories and standard/light/open-folder/clone variants; search names and sort A–Z or Z–A. Double-click or select and confirm. Library selections use portable `material:` identifiers and survive settings reload and bookmark import/export without copying icon files. The external image/ICO picker remains available with transparency preserved, and Default restores the OS or macro default icon. Download it explicitly in **Tools → Settings → Icon libraries**. Artwork is excluded from the source tree and application ZIP; the gallery works offline after download. [Asset details and licensing](docs/material-icons.md).
- **OpenMoji icons.** Download OpenMoji in **Tools → Settings → Icon libraries**, then use the same **Icon libraries** picker. OpenMoji 17.0.0: all 4,495 designs in color and black (8,990 SVGs). Choose the icon collection, browse twelve categories, search names/tags/Unicode codes, and sort by name. Downloads show their stage and can be cancelled; failures leave existing installations unchanged and allow retry. Official pinned npm archives are checked with SHA-512 before extraction, then stored in the per-user data directory (`icon-libraries/<collection>/<version>`). Existing portable installations remain usable, and missing library references remain saved until installed. Portable `openmoji:` references work in bookmarks and macros, with transparency preserved. Help → About pbFiler credits OpenMoji and links to its CC BY-SA 4.0 license. [Artwork details and attribution](docs/openmoji.md).
- **Measured bookmark spacing.** Bookmark widths follow the actual font and name width, keeping Japanese labels compact. Native drag/drop hit positions use the same measured widths. Up handles paths with trailing separators, including drive and UNC paths.
- **Choose bookmark icons.** In an item's Properties, click Open beside the icon path to select PNG, ICO, JPEG, BMP, GIF, or TIFF images. The selected image appears in the preview and is applied with OK; Cancel discards the edit. Windows decodes image pixels directly and preserves transparent and semitransparent alpha in both the preview and bookmark bar, including fully transparent images. Groups retain their dedicated icon.
- **Detach tabs into another window (Windows).** Drag a tab outside the application window and release to open its folder in a separate pbFiler process, even with single-instance mode enabled. After the new window starts successfully, the original tab is removed. Moving the last tab out of a single-pane window closes that source window; an emptied split pane opens Home instead (This PC when Home itself was moved). Pinned tabs can also be moved. Escape or startup failure preserves the source tab. Outside the window, an arrow cursor and a translucent ghost labeled “Open in a new window” indicate the action. Tab reordering and bookmark registration remain available; tab references do not create Explorer file copies or shortcuts. The extra window starts with one pane and the requested folder, and preserves the main window's remaining tabs, pane layout, and geometry. `pbFiler.exe --new-window "C:\Example"` explicitly requests the same behavior without changing the single-instance setting.
- **Bookmark drag registration.** Drag a folder-tree item or a tab onto the bookmark bar to register its path. Drop onto a group to add it inside that group, or beside an existing item to choose the insertion position. A dragged tab uses its own folder, including inactive tabs. Drag feedback shows the source name and destination; registration leaves the source in place and prevents duplicates within the same group.
- **Bookmark reordering.** Drag horizontally on the bar or vertically inside a group to reorder bookmarks. Reordering inside a group preserves membership, and a line marks the insertion position. Drop in the center of a group item to move inside it, or near its edges to insert before or after it. Drag ghosts are translucent and offset from the mouse pointer.
- **Bookmark name visibility.** Bookmark Properties has a Show name checkbox directly below Name. Turn it off to show only that item's icon on the bar; the choice is saved per item. Group menus and the sidebar keep names visible. Bookmark and drive links use compact horizontal padding.
- **Pane-local sidebar.** Switch among an expandable folder tree, bookmarks, and search. `Ctrl+F` opens search and focuses the file-name input, including when search is already open. The active tab supplies the search location; file-name/content, recursive, hidden-item, and file/folder controls remain in the pane. Known folders and filesystem roots are discovered by the platform layer. `Ctrl+D` adds the active folder; a bookmark's context action removes it. Sidebar visibility and mode are saved per pane.
- **Windows Shell folders.** This PC and Control Panel appear in sidebar Quick Access and open inside pbFiler tabs. This PC lists real drives; Control Panel lists native applets. Double-click an applet to open its Windows settings screen. Virtual folder tabs support history, filtering, sorting, session restoration, and optional tab reuse. Address entry also accepts `shell:MyComputerFolder` and `shell:ControlPanelFolder`. Virtual identifiers are preserved separately from filesystem paths; filesystem-only actions are rejected for virtual items.

### File list, filtering, and discovery

- **Folder sizes.** Size shows files only. Enable **Size (dir)** in the column header menu to see file sizes and recursive folder totals. Settings → General provides separate scan delays and speeds for local and network locations. Each pane keeps up to three recently visited folders under observation. Returning reuses completed totals for unchanged rows. Dropped notifications or a stopped watch invalidate those totals. Visible rows take priority. Sorting by Size (dir) scans the filtered list. Pending totals display … and partial totals display ≥. Totals include hidden files and skip symbolic links and Windows directory reparse points.
- **Tab view state on Windows and macOS.** Switching tabs preserves each tab's selected items, keyboard focus, and horizontal/vertical scroll position, including tabs showing the same folder. Returning refreshes the contents without clearing that state.
- **Type to select and Enter to open.** Type the beginning of a name to select and reveal a matching file or folder. Quick typing extends the prefix; repeating a letter cycles through matching names and wraps at the end. Names with spaces, punctuation, and Japanese text are supported. Enter opens the focused item; text editors keep their own key handling.
- **Folder navigation state.** Back, Forward, and revisiting a folder restore its selection, keyboard focus, and horizontal and vertical scroll positions within that tab. Up selects and reveals the child folder just left, including in a parent that has not been visited before.
- **Create and name in place.** New folders and text files appear at the bottom and immediately enter inline rename, including when created from the Windows background context menu. The file extension remains outside the initial name selection. Clicking another item or the address bar commits the name and keeps focus at the clicked destination. The created item stays in place after renaming, watcher updates, and tab switches; explicit refresh or column sorting applies the normal order.
- **Deletion confirmation.** Windows uses the Shell's confirmation policy, including warnings for permanent deletion, without an additional application prompt. macOS asks once before moving the selection to the Trash.

- **Virtualized details view** with Name, Type, Size, and Modified columns and no horizontal row rules. Only the actual icon-and-name extent is clickable and highlighted; selection and focus outlines have square corners. Dragging blank space draws a translucent dotted marquee and selects only names whose visible text intersects it, excluding full rows and trailing blank space. Shrinking the rectangle removes names outside it; Ctrl retains the selection from before the drag. Blank-space right-click opens the Windows Shell folder-background menu. Sorting is stable and case-insensitive; by default, folders stay first even in descending order. Folder Options can disable this grouping.
- **Name order.** Settings → General switches between text order (`AAA_1`, `AAA_11`, `AAA_2`) and natural numeric order (`AAA_1`, `AAA_2`, `AAA_11`). Both ascending and descending orders work, with numeric runs of arbitrary length and deterministic handling of leading zeroes.
- **Inline rename.** In the focused file list, click the text of a single selected item to edit it in place. As in Windows label editing, editing starts after the button is released and the system double-click interval has elapsed; there is no maximum time since selecting the item, and keyboard selections work too. A normal double-click opens the item. Icon clicks, Ctrl/Shift clicks, multiple selections, dragging, scrolling, and intervening keyboard or navigation actions cancel click-to-rename. F2 starts editing directly. The editor fits the name and grows as you type; the initial selection excludes a file extension. Enter or clicking another item, blank list space, or the address field commits. The item chosen by the click stays selected. Reloading, sorting a column, navigating, and switching tabs also commit the edit first. Escape cancels. Invalid names and collisions keep the editor available for correction without overwriting an existing item.
- **External file selection on Windows.** When pbFiler is the default filer, it registers its displayed folders with the Windows Shell and accepts item selection requests from applications using Open Containing Folder. The requested file is selected, focused, and scrolled into view after asynchronous loading and sorting. A file-name filter is cleared when necessary to reveal it. Selection is also supported through `pbFiler --select "<file-path>"` and Explorer-style `/select,"<file-path>"`, including forwarding to an existing instance. An explicit launch folder takes precedence over restored tabs while keeping the rest of the session.
- **Incremental asynchronous enumeration.** A persistent worker enumerates a folder away from the UI thread and publishes 512-entry batches. Generation IDs prevent results from an old tab, refresh, or path from entering the current view; the final sorted order is applied after enumeration. Windows reads attributes, size, and modification time together through native enumeration. Display rows are formatted on demand with a bounded cache, and sidebar updates reuse the active scan instead of enumerating the same directory again.
- **Live directory monitoring.** Windows uses `ReadDirectoryChangesW` on a worker thread, pairs rename-old/rename-new records, cancels with `CancelIoEx`, and requests a full rescan after an overflow or ambiguous event. macOS uses file-level FSEvents and requests a rescan for renames or lost/ambiguous event history, for which FSEvents cannot provide the same old/new pair. The controller coalesces bursts, reads metadata off the UI thread, updates changed items, and rejects stale generations on both platforms. **Settings → General → New item placement** chooses automatic sorted insertion or arrival order at the bottom, including new folders. Bottom placement keeps existing rows in place until reopening/reloading the folder or sorting a column; filter changes and overflow recovery preserve that order.
- **Instant filters.** Space-separated terms are ANDed, `!term` and `-term` exclude matches, and `*` / `?` provide case-insensitive wildcards. Filtering changes only the view and does not rescan the folder.
- **Parallel streaming search.** Search status shows discovered/total items, items searched, and hits, with an explicit discovery indicator until the total is known. Enumeration feeds a bounded 4,096-item queue to the matching workers, so totals become exact without a separate counting pass. Directory enumeration runs outside the UI thread and applies the name filter before queuing content reads. Content matching uses up to eight workers; simple name searches default to a smaller pool to avoid scheduling overhead. Windows reuses the attributes, size, and timestamps returned by native enumeration rather than reopening every matching file. Conditions and per-worker matching buffers are reused, and matches stream into the current tab. Return to folder or Back restores the original folder and filter; saved sessions retain the original folder while results are displayed. Literal content search supports UTF-8, UTF-16 LE/BE, and Windows Shift-JIS (CP932), including matches spanning read-buffer boundaries. File-name filters support Unicode-aware case-insensitive substrings, `*`/`?`, whitespace AND, and `!`/`-` exclusions; content matching is case-sensitive. Independent switches enable PCRE2 regular expressions for file names and contents, including Unicode and multiline matches. Invalid expressions are reported before search starts; execution limits and cancellation bound expensive patterns. Content search checks files up to 64 MiB; regex content search decodes the supported encodings and can match across read boundaries. Superseded or cancelled searches cannot leak stale batches.
- **Recursive grep.** A bounded queue feeds up to eight workers, merges line results into serialized batches, and supports cancellation. Search UTF-8, UTF-16LE, or UTF-16BE text by literal text or ECMAScript regular expression, restrict filenames with the same wildcard/exclusion grammar, skip detected binary files, and open a result at its line/byte column through a configurable external-editor command.
- **PCRE2 bulk rename.** Preview every target before touching the filesystem. UTF/UCP expressions support lookarounds and bounded variable-length lookbehind; replacements accept `$0`, `$1`... and the legacy whole-match spelling `$&`. Duplicate sources, nesting, invalid names, and collisions are rejected, the preview is rebuilt immediately before execution, and a failed sequence is rolled back where possible.

### File operations and drag and drop

- **Concurrent transfers on Windows and macOS.** Start another clipboard paste or drag-and-drop copy/move while earlier transfers are still running. Each operation captures its own sources and destination and runs independently. Windows uses native Shell progress windows; macOS shows separate progress and cancel controls for each transfer in a non-modal window. Cancelling one transfer leaves the others running. Completion preserves the current tab's selection, scroll position, and active name editor.
- **Windows desktop folder activation.** When pbFiler is the default file manager, the desktop This PC, Recycle Bin, Network, and Control Panel icons open their corresponding Shell folders in pbFiler. Existing pbFiler folder associations are upgraded on startup. Disabling the association restores previous per-user values and preserves unrelated verbs such as Empty Recycle Bin.

- On Windows, Explorer-compatible Copy/Cut/Paste uses Unicode `CF_HDROP` plus the preferred copy/move effect. Cut items are dimmed in both the details view and folder tree until the move completes or another application replaces the clipboard.
- Right-click empty space in a Windows folder to paste into that folder. The background menu supplies Paste independently of installed Shell extensions and enables it when the clipboard contains supported files or folders. It uses the same asynchronous transfer and collision handling as Ctrl+V.
- **File-operation Undo/Redo.** Edit → Undo/Redo, the folder background menu, and Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z reverse and replay copies, moves, deletion, renaming (including bulk rename), new files/folders, and shortcuts made by pbFiler. On macOS, Command also operates the file-list shortcuts. Menu labels identify the operation and unavailable commands are disabled. Naming a newly created item is grouped with its creation, so one Undo removes that item. Text editors keep their own Undo/Redo shortcuts.
- **History lifetime and recovery.** Each window keeps up to 100 operations for its current session. A new completed operation clears Redo; a cancelled or skipped operation with no changes does not. Partial operations record the changes that actually occurred. Same-folder copies keep the actual name supplied by the OS. Overwritten items and deleted contents are backed up in the application's user-data `undo` directory; this uses additional disk space and preparation time. Undo/Redo runs on a worker and is unavailable while other operations are active. Paths, contents, sizes, modification times, and folder contents are checked before destructive replay; a changed item, missing parent, or occupied restore path stops replay without silently overwriting it. Renames use shallow checks and move the existing item back, preserving its contents. Deletion restores the actual Trash/Recycle Bin item when available and can use the retained backup if it has been emptied. If replay fails, completed steps are rolled back; unresolved recovery data and its path manifest are retained. Normal session caches are removed when history is discarded or the window closes. History is not shared with Explorer/Finder, other windows, or external programs. Operations delegated to a Shell extension, executable, or archive provider are outside this history and clear it; ordinary file-list and clipboard transfers are recorded.
- Windows paste and host-performed copy/move/Recycle Bin transfers use `IFileOperation`, retaining the native conflict UI for the `Ask` policy. Desktop transfers show a single Windows progress window; expand its details for transfer speed, a speed graph, estimated remaining time, current filename, and remaining items/bytes when available. Folder browsing remains available during transfers. Other tasks use a modeless application progress window with cancellation. Progress notifications are limited to 20 updates per second while preserving the final counters and cancellation checks.
- Windows can create folders and text files, rename one item, show Shell properties, reveal an item in Explorer, open files through their association, and display the native Shell context menu. `Shift+F10` requests the extended context menu.
- File rows and folder-tree rows start a native outbound drag after the pointer crosses the movement threshold. Dragging an already selected row preserves the complete multi-selection. Windows publishes absolute paths through Shell `IDataObject`/`IDropSource` and `SHDoDragDrop`; Apple builds use file-URL `NSDraggingSource` sessions.
- On Windows, dropping onto EXE, COM, BAT, CMD, shortcuts, or other files with a registered Shell drop handler forwards the original data object to that handler. Programs receive the dropped paths as arguments; folder shortcuts accept file transfers. Unsupported files reject the drop instead of treating it as a drop onto their parent folder. Hovering or cancelling never launches a program.
- File-list drops target an item only while the pointer overlaps its visible name. The remaining row space, icons, metadata columns, and gaps target the pane's current folder. Target outlines follow the name bounds, column order, and horizontal/vertical scrolling.
- Windows accepts archive extraction drags from WinRAR: relative names during hover are treated only as previews, and the extracted absolute paths are validated again at Drop. The original data object is passed to the destination's Windows Shell handler so temporary extracted files remain available throughout the copy. Archive extraction uses Copy; hovering or cancelling does not copy files, and temporary archive items cannot become bookmarks.
- Native drop hit-testing distinguishes all visible panes, folder rows, tree folders, and list background. Targets highlight under the pointer, long-hovered collapsed tree folders expand, and the tree/list auto-scroll near their edges. Folder drops on the same volume default to Move and cross-volume folder drops to Copy; Ctrl requests Copy, Shift requests Move, and Alt or Ctrl+Shift requests Link. Windows right-drag opens Copy here / Move here / Create shortcuts here / Cancel. Link creates `.lnk` shortcuts on Windows and alias-named symbolic links on macOS.
- The desktop receiver validates and de-duplicates paths, rejects recursive copy/move and no-op same-folder moves, and queues the normal asynchronous operation with conflict handling, progress, and cancellation. Copying or pasting into the source folder uses the Windows Shell's localized Explorer keep-both names (` - Copy`, ` - Copy (2)`, or their system-language equivalents) while preserving the extension. Drops from Explorer and between pbFiler panes use the same path.

### Thumbnails

- **Native file icons before previews.** Directory scan workers resolve registered OS icons by file type before publishing rows. A bounded cache shares each type across files and folders; ordinary icons do not wait for per-file thumbnail extraction. Windows uses Shell file-class artwork, and macOS uses NSWorkspace content-type icons. Per-item artwork and previews continue loading on the thumbnail pool. Renames, extension changes, live directory updates, and sorting request refreshed images even when the visible row range stays unchanged. No colored placeholder artwork is drawn.
- Thumbnails are requested for visible rows plus a ten-row lookahead and are produced outside the UI thread. Visible work has priority over lookahead prefetch. Rapid scrolling pauses work for 130 ms; a new visible-set generation cancels obsolete requests.
- On Windows, `IShellItemImageFactory` asks the installed Shell thumbnail handler first and falls back to the registered file icon. Supported formats therefore follow the handlers installed on the machine rather than a hard-coded extension list.
- The desktop configuration uses at most eight workers, a 4-second item timeout, a 192 MiB memory cache, and a 1 GiB persistent cache under `cache/thumbnails`. Cache keys include normalized path, modification time, size, and requested resolution. pbFiler never writes `Thumbs.db` into browsed folders.

### Keyboard and mouse

The settings dialog can rebind 24 commands, detects shortcut conflicts, and persists overrides. Enter `F8` or `Ctrl+F8`, or click **Record key** and press a key; F1–F24 and Ctrl/Shift/Alt combinations are supported. On macOS, Slint maps Command to the shared Ctrl bindings; `Cmd`, `Command`, and `⌘` are also accepted in typed assignments. macOS keyboards configured for media controls require Fn with a function key. Defaults include arrows/Home/End, Enter, Backspace, `Alt+Left/Right`, `F2`, `F5`, Delete, `Shift+F10`, `Ctrl+A/C/F/X/V/T/W/D`, `Ctrl+Shift+G/R`, plus incremental type-to-select.

Right-button mouse gestures are also configurable. The settings dialog edits the four single-stroke defaults: down = new tab, left = back, right = forward, and up = parent. The recognizer also accepts comma-separated multi-segment paths such as `down,right`; with pbFiler closed, add those mappings directly to `mouseGestures` in `settings.json`. A right click without a stroke remains the native context-menu action.

While making a gesture in blank list space, a thin blue trail follows the pointer, with rounded ends and joins. Release the right button to perform the gesture; Esc cancels it and clears the trail.

## Macros and automation

pbFiler includes Lua 5.4.8, QuickJS-NG 0.15.1, and an optional CPython 3.11+ adapter. The macro manager scans the executable and per-user `macros/` trees recursively, reads `@name`, `@menu`, `@key`, and `@desc` metadata without starting a VM, and supports rescan, keyboard shortcuts, execution status, cancellation, and timeout reporting. Each macro also has editable shortcut and mouse-gesture assignments in its menu settings. Type a shortcut or record a key (F1–F24 and Ctrl/Shift/Alt combinations), enter arrow directions such as `↑→` or `up,right`, then Apply. Empty fields unassign the trigger; an unset persisted shortcut continues to use the script's `@key`. Conflicts with application settings, native menu shortcuts, or another macro are shown and rejected without replacing existing assignments. Multi-direction gestures run on release in blank file-list space. Icon, description, and trigger controls remain reachable in the scrollable settings panel.

- **Actually lazy:** registering an engine factory and scanning metadata allocate no VM. Lua state, QuickJS runtime/context, and CPython discovery/dynamic loading first occur when a macro in that language runs.
- **Shared API:** all three languages receive `App`, `Pane`, `Tab`, `FileList`, `Fs`, `UI`, `Config`, and `Event`, plus the invocation `args` object. Values recursively cross the boundary as null, Boolean, signed 64-bit integer, double, UTF-8 string, array, or string-keyed object.
- **Cooperative interruption:** the host tracks queued/initializing/running/succeeded/cancelled/timed-out/failed states. Lua hooks, the QuickJS interrupt handler, and a CPython trace hook observe cancellation and deadlines; exceptions are caught at every engine boundary.
- **Python stays optional:** it is neither linked nor bundled. On first Python use, pbFiler probes an explicit setting or `PBFILER_PYTHON`, then the Windows launcher, PATH, and Python registry entries. Missing Python does not affect Lua, JavaScript, or the file manager.

Macros are trusted local code, not a security sandbox. Lua removes `io`, `debug`, destructive `os` calls, and native C-module loading; QuickJS is embedded without its libc module and has memory/stack limits. Python intentionally exposes normal CPython builtins and imports. `Fs.copy` and explicitly confirmed `Fs.move`/`Fs.remove` use pbFiler's operation services, while trusted macros can also call direct APIs such as `Fs.writeText`; Python can additionally use its own libraries outside the host API.

Choose **Help → Macro Help** to open the bundled reference in your browser. It opens in the app language, shows the app version, and links to the other language. See the [macro API reference](docs/macro-api.html), [日本語版](docs/macro-api.ja.html), and [sample macro notes](macros/README.md).

## Themes, languages, and settings

- Bundled light, dark, and Ocean JSON themes support inheritance through `base`; missing values inherit and ultimately fall back to the bundled light theme. User theme files can be placed in the per-user `themes/` directory.
- The light palette uses soft gray backgrounds and the dark palette uses lighter charcoal backgrounds. Text colors are softened while keeping file names, controls, and sliders readable.
- Select Ocean in Settings → Appearance → Theme for blue-gray panels, including the Windows title and menu bars, mint accents, coral focus outlines, and a pale file list. Light and dark palettes retain their existing colors. Theme switching cycles light → dark → Ocean.
- Windows taskbar recreation after sleep or Explorer reconnection is handled outside the UI backend lock to prevent reentrant window notifications from freezing the app.
- On Windows, Settings → Program → Default file manager registers pbFiler as the default operation for filesystem folders and drives. Disabling it restores previous registry values; virtual Shell folders retain Explorer's handlers.
- Settings → Program → Show startup splash screen is enabled by default. The splash appears before the main window, reports actual initialization phases with progress and an estimated remaining time, uses artwork tied to the application version, and is centered in the primary display's usable area. Disable it to retain direct startup without the splash.
- Settings → Program → Check for updates on startup is off by default. When enabled, pbFiler opens its window and then queries the pbTechLab update relay in the background; an up-to-date result or network failure stays silent and never blocks normal use. Only a newer release prompts with the current and new versions. No leaves the installation unchanged. Yes downloads the matching installer or portable format, verifies its size, SHA-256, and available OS signature, then hands off to a separate updater. Failed portable replacement is rolled back where possible, and user settings are never part of the update payload.
- Theme tokens drive pbFiler's `Pal`/`Metrics` globals for the complete main view. The active file is checked once per second and hot-reloaded.
- The settings dialog exposes light/dark/Ocean themes and system-following appearance, Japanese/English, compact/standard/relaxed density, font size (hard minimum 13 px), pane count, editor command, renderer, key bindings, and mouse gestures.
- Appearance settings include drag ghost opacity (0–100%, default 85%). On Windows, General settings include mouse wheel speed (25–400%, default 100%). Both offer a slider and numeric input; OK applies and saves the values, and Cancel discards changes.
- Renderer choices are `auto`, GPU (`winit-skia`), and software (`winit-software`). Windows automatic selection prefers Skia to avoid the black strip below native menus observed with FemtoVG/OpenGL. A renderer change takes effect after restart.
- Japanese is the application default. JSON language packs use stable keys and positional `{0}`, `{1}` arguments; a missing string falls back to English and then to its key. The active language file hot-reloads and language changes do not require restart.
- Windows settings prefer `settings.json` beside the executable, falling back to the OS per-user application-data directory. macOS stores settings, caches, user macros, and downloaded libraries under `~/Library/Application Support/pbFiler/`, keeping the signed application bundle unchanged. An explicit `PBFILER_DATA_DIR` overrides the Mac data directory and creates an independent profile. Saves use a temporary file and atomic replacement; malformed input is backed up as `settings.json.bak` and defaults are loaded. Windows folder associations and their restoration backups use the current user's registry.

See the [theme guide](docs/theming.md).

## Performance and reliability model

The window and pane shell are created before the first directory scan. Scanning, search, grep, file operations, filesystem watches, and thumbnail generation use worker threads; callbacks are marshalled to the Slint event loop. Generation IDs and stop tokens suppress obsolete work. Script VMs and the thumbnail pool are not initialized during startup, while macro metadata is parsed as plain text only.

`--startup-trace` writes timing milestones to stderr and `startup-trace.log`; `--startup-trace-file <path>` chooses another log. `--shot <file.bmp>` opens the real application, waits for initial content, captures the rendered window, and exits. The headless regression suite includes a 100,000-entry list/sort/filter workload.

## Build

The supported build uses Windows 11 x64, Visual Studio 2022/MSVC v143, and CMake 3.24 or newer. Untracked dependencies must be placed under `third_party/` before configuring:

- Slint C++ SDK 1.18.1 for Windows and macOS
- JSON for Modern C++ 3.11.3
- PCRE2 10.47
- Lua 5.4.8
- QuickJS-NG 0.15.1, commit `fd0a0210b7be00957751871e7e01b8291268fc29`

Python is not a build dependency. Full acquisition, verification, Release, CTest, and CPack instructions are in the [build guide](docs/build.md).

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
cmake --build build --config Release --target package
```

The runnable tree is `build/bin/Release/`. `tools/package_windows.ps1` creates `build/dist/pbFiler-0.1.52-win-x64-setup.exe`; the CPack package target also supports a portable ZIP. Mac packaging creates a signed PKG for Applications. See [packaging instructions](docs/build.md#package).

## Portable layout

```text
pbFiler.exe
slint_cpp.dll
concrt140.dll
msvcp140*.dll
vcruntime140*.dll
themes/
  light.json
  dark.json
lang/
  ja.json
  en.json
macros/
licenses/
docs/
resources/app_icon/pbfiler.png
README.md
README.ja.md
LICENSE
THIRD-PARTY-LICENSES.md
```

`settings.json` and `cache/` are created at runtime and are intentionally absent from the ZIP.

## Platform status

Windows 11 x64 is the packaged and acceptance-tested product target. Its Shell actions and context menu, file clipboard, Recycle Bin, `ReadDirectoryChangesW` watcher, system-theme query, Shell thumbnails, CPython discovery, OLE drag source, and OLE drop target are native implementations.

The macOS arm64 release uses native application/Edit menus, known folders and mounted volumes, NSWorkspace open/reveal and grouped file operations, Finder information windows, NSPasteboard file copy/cut/paste, Quick Look thumbnails, system appearance, FSEvents, optional CPython loading, and AppKit file drag source/destination. Finder “Open With” requests and command-line `--select` requests open the containing folder and select, focus, and reveal the file. Duplicate-instance prevention forwards paths to the running app; explicit `--new-window` and detached tabs bypass it. Delayed click-to-rename uses the macOS double-click preference.

Verification includes Mac CTest suites, the real controller/generated UI with pointer/key dispatch, function-key recording and macro execution, Unicode rename, filename/content regex and progress, native open/drop callbacks and restoration, transparent icons, actual icon-library downloads, a 100,000-file directory, standalone installed-bundle startup/normal exit, and Developer ID signature checks. Notarization and Gatekeeper approval are a final distribution step; consult the release notes for its status. Physical cross-application dragging and Finder Automation permission dialogs still require manual acceptance. macOS uses a native pbFiler context menu for open, copy/cut/paste, rename, Trash, new items, sorting, refresh, reveal, and information; Windows Shell extensions are platform-specific. Settings → General includes a saved hidden-files/folders switch shared with Folder Options, covering dot names, UF_HIDDEN, and Finder invisible attributes in file lists and folder trees. Search and grep honor their own include-hidden options. Command-key equivalents work for the configured Control-key file-list shortcuts.

Settings → Program can register pbFiler as the folder handler and default file viewer, requesting macOS consent asynchronously and verifying the result. Unsetting restores the previous handler and file viewer without overwriting a subsequent user choice. Desktop and explicit Finder folder opens additionally use the bundled Finder Integration helper after its Accessibility permission is enabled. The helper confirms that pbFiler opened the filesystem folder before closing the corresponding Finder tab; failures, dialogs, and virtual Finder locations stay in Finder. See [setup and behavior](docs/macos-finder-integration.md). Application/document packages open through their associated app. Desktop copy/move collisions now offer Keep Both, Replace, Skip, and Cancel; noninteractive macros must supply a resolver or an explicit collision policy. Failed replacements retain/restore the original destination. Copies report byte progress inside individual files and can be cancelled during recursive copies; incomplete staged data is removed before restoring the previous destination. Bookmark launches support quoted arguments and an administrator authentication prompt for applications/executables.

The two additional regression suites exercise registration/restore/rejection with an isolated workspace/preferences adapter, native hidden attributes, search/grep exclusion, collision policies/rollback, quoted executable arguments, context-menu dispatch, and actual controller/generated-UI settings apply/cancel/persistence, selection, Command+A, filter/sort, tabs, navigation, and pane layouts. System consent, administrator authentication, Finder Automation permissions, physical cross-app dragging, and Windows-specific Shell namespaces/extensions require platform acceptance checks; passing the automated suites does not certify every such interaction.

## Repository layout

```text
src/core/      paths, scans, watches, settings, themes, i18n, thumbnails
src/model/     file-list and pane/tab state
src/ops/       file operations, search, grep, and rename
src/script/    macro registry, host, object model, and three engines
src/platform/  Windows and macOS native adapters and portable boundaries
src/ui/        C++ controller and Slint bridge
ui/            declarative Slint views
themes/        bundled theme files
lang/          bundled language files
macros/        bundled sample macros
tests/         headless core and advanced integration tests
```

Slint renders state and forwards intent; C++ owns file data, histories, panes/tabs, operations, scripting services, and persistence. Operating-system APIs stay in the platform layer.

## License

pbFiler is distributed under the MIT License. Slint 1.18.1 (Windows) and 1.18.1 (macOS) are used under the Slint Royalty-free License 2.0, and the About view contains the required “Made with Slint” attribution. Dependency versions and notices are listed in [THIRD-PARTY-LICENSES.md](THIRD-PARTY-LICENSES.md); complete selected texts are distributed in `licenses/`.
