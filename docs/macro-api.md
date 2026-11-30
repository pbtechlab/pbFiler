# pbFiler macro API

[日本語版](macro-api.ja.md)

pbFiler runs trusted local macros in Lua 5.4, JavaScript through QuickJS-NG, or an optional CPython 3.11+ runtime. The three bindings expose the same currently callable objects: `App`, `Pane`, `Tab`, `FileList`, `Fs`, `UI`, `Config`, `Event`, and the invocation object `args`.

Python also exposes the same classes through the convenience namespace `pb` (for example, `pb.Tab.active(...)`). Method names stay in the cross-language camel-case form shown below. Notable Python keyword parameters are `split_from`, `destination_pane`, `destination_index`, `folders_first`, and `theme` for `Config.setActiveTheme`; positional calls are easiest to compare across the three languages.

## Install and run a macro

The registry recursively scans these roots:

1. The bundled macros directory. Windows uses `macros/` beside `pbFiler.exe`. macOS uses `pbFiler.app/Contents/Resources/macros/`.
2. The per-user data directory's `macros/` folder. On Windows this is normally `%LOCALAPPDATA%\pbFiler\macros`; on macOS the portable boundary uses `~/Library/Application Support/pbFiler/macros`.

Recognized extensions are `.lua`, `.js`, `.mjs`, `.cjs`, `.py`, and `.pyw`, case-insensitively. JavaScript extensions are discovery aliases: the embedded QuickJS adapter evaluates every one as a strict global script and provides neither an ESM module loader (`import`/`export`) nor CommonJS `require`/`module`. Open the manager from **Macro > Macros**, choose a macro, and run it. **Rescan** refreshes both roots. A valid `@key` shortcut can run a macro directly. Built-in application bindings take precedence over macro shortcuts; among two macros claiming a remaining shortcut, a user macro wins over a bundled macro. Only one file operation or macro is scheduled at a time.

Desktop macro-manager runs have a 30-second deadline. The operation overlay cancels the active run. The result state is reported as succeeded, cancelled, timed out, or failed; a short scalar result is included in the success notification.

The menu settings panel also lets you assign a shortcut (including F1–F24) and a multi-direction mouse gesture per macro. Record a key or enter its name; gestures accept arrows or comma-separated directions such as `up,right`. Apply saves both, empty values disable them, and an absent persisted shortcut uses `@key`. Conflicts with built-in commands, native menu accelerators, and other macros are reported before application; existing assignments are preserved. Icon settings share the bundled Material Icon Theme / OpenMoji gallery and native external image/ICO picker with bookmark properties. Built-in icons persist as `material:<id>` or `openmoji:<id>` rather than absolute asset paths.

## Header metadata

Metadata belongs in the initial comment-only header. Parsing stops at the first nonblank, non-comment line, and reads at most 256 lines or 64 KiB. Unknown tags are ignored, the first nonempty value of a known tag wins, and later nonempty duplicates or empty tags produce diagnostics. If `@name` is absent, the filename stem is used.

| Tag | Meaning |
| --- | --- |
| `@name` | Display name |
| `@menu` | Logical category/path preserved by the registry; the current manager remains a flat list |
| `@key` | Keyboard shortcut, using the same notation as application key bindings |
| `@context-parent` | Absolute parent directory for the Windows item context menu. The command appears for direct children and receives the selected paths in `args.selection`. |
| `@desc` | Description |

Lua:

```lua
-- @name Selected paths
-- @menu Tools/Examples
-- @key Ctrl+Shift+P
-- @desc Shows how many paths are selected.
```

JavaScript:

```javascript
// @name Selected paths
// @menu Tools/Examples
// @key Ctrl+Shift+P
// @desc Shows how many paths are selected.
```

Python:

```python
# @name Selected paths
# @menu Tools/Examples
# @key Ctrl+Shift+P
# @desc Shows how many paths are selected.
```

The parser also accepts `;` line comments and `/* ... */` comment headers. It reads metadata as text and does not create or discover a language VM.

## Invocation and result

For a run launched by the desktop manager, `args` is an object containing:

| Field | Type | Meaning |
| --- | --- | --- |
| `pane` | integer | Focused pane ID (1–4) |
| `tab` | integer or absent | Active tab ID |
| `directory` | UTF-8 string or absent | Active tab folder |

The underlying host can execute source text or a file. When no entry point is specified, Lua returns the chunk result, JavaScript returns the final evaluated expression, and Python returns the global variable named `result` (or null if it was not assigned). A programmatic host caller may specify a dotted entry point; after loading the source, pbFiler calls that function with the complete arguments object and uses its return value. The desktop macro manager currently runs files without an entry point.

```lua
local pane = args.pane or Pane.focused()
local tab = pane and Tab.active(pane) or nil
local paths = tab and FileList.selection(tab) or {}
UI.toast(string.format("%d selected", #paths))
return { count = #paths, paths = paths }
```

```javascript
const pane = args.pane ?? Pane.focused();
const tab = pane === null ? null : Tab.active(pane);
const paths = tab === null ? [] : FileList.selection(tab);
UI.toast(`${paths.length} selected`);
({ count: paths.length, paths });
```

```python
pane = args.get("pane") or Pane.focused()
tab = Tab.active(pane) if pane is not None else None
paths = FileList.selection(tab) if tab is not None else []
UI.toast(f"{len(paths)} selected")
result = {"count": len(paths), "paths": paths}
```

## Value model and errors

Values crossing the host boundary are null, Boolean, signed 64-bit integer, finite double, UTF-8 string, array, or an object with string keys. Conversion nesting is limited to 64 levels.

- Lua maps null to `nil`, arrays to dense 1-based tables, and objects to string-keyed tables. Cyclic, sparse, or mixed array/object tables are rejected. Action methods return `value, nil` on success (`true, nil` when there is no value), or `nil, error` on a service failure. Conversion and execution errors still raise a Lua error.
- JavaScript maps both `undefined` and `null` to null. Signed integers outside `Number.MAX_SAFE_INTEGER` use `BigInt`; an input `BigInt` must fit in signed 64 bits. Cycles, non-finite numbers, functions, symbols, and collections over 1,000,000 entries are rejected. Action failures throw `Error`.
- Python maps null to `None`, arrays to lists (tuples are accepted on input), and objects to dictionaries with string keys. Integers must fit in signed 64 bits. Unsupported objects and excessive nesting are rejected. Action failures raise `RuntimeError`.

Object and tab IDs are opaque nonnegative integers. Do not derive paths from them or save them for use by a later application process. Paths and all other strings are UTF-8 at the object-model boundary.

## Callable objects

Signatures below use `?` for an optional argument and `null` for a missing result. Unless noted above for Lua, action methods return their value, return `true` when the action has no value, and fail through the language's error mechanism.

### `App`

| Signature | Result and behavior |
| --- | --- |
| `App.version()` | pbFiler version string |
| `App.command(command, arguments?)` | Dispatch an application command; `arguments.pane` can select a pane |
| `App.exit()` | Requests event-loop exit and returns `true` |

Command IDs currently include `navigation.back`, `navigation.forward`, `navigation.up`, `selection.up`, `selection.down`, `selection.home`, `selection.end`, `selection.open`, `selection.all`, `bookmark.add`, `tab.new`, and `tab.close`. File commands are `file.context`, `file.copy`, `file.cut`, `file.paste`, `file.delete`, `file.new-folder`, `file.new-file`, `file.rename`, `file.bulk-rename`, `file.search`, `file.grep`, `file.properties`, `file.reveal`, and `file.refresh`. Application commands are `app.theme`, `app.language`, `app.settings`, `app.macros`, and `app.about`. Unknown IDs fail.

### `Pane`

| Signature | Result and behavior |
| --- | --- |
| `Pane.ids()` | Visible pane IDs |
| `Pane.focused()` | Focused pane ID or null |
| `Pane.create(splitFrom?, split="none")` | Creates the next pane and returns its ID; `split` accepts `none`, `horizontal`, or `vertical` |
| `Pane.close(pane)` | Closes a pane; at least one remains, and the current desktop host can close only the last visible pane |
| `Pane.focus(pane)` | Focuses and activates the pane |

The current host uses its standard 1–4 pane layout when creating a pane; the split hint is retained in the portable API for a later arbitrary-layout adapter.

### `Tab`

| Signature | Result and behavior |
| --- | --- |
| `Tab.ids(pane)` | Tab IDs in pane order |
| `Tab.active(pane)` | Active tab ID or null |
| `Tab.open(pane, path, activate=true)` | Opens an existing directory and returns the new tab ID |
| `Tab.close(tab)` | Closes a tab; the last tab and pinned tabs are protected |
| `Tab.activate(tab)` | Activates the tab and its pane |
| `Tab.move(tab, destinationPane, destinationIndex)` | Reorders a tab; the current host requires the destination to be the same pane |
| `Tab.path(tab)` | Current directory or null |
| `Tab.navigate(tab, path)` | Navigates the tab to an existing directory |

`destinationIndex` is zero-based and is clamped to the last valid position.

### `FileList`

The bundled full-path copy macro uses `FileList.selection(tab)`. Run it from the Macro menu to copy the full paths of the selected files and folders, one per line, on Windows or macOS. An empty selection preserves the clipboard. [Python source](../macros/copy_selected_full_paths.py)

| Signature | Result and behavior |
| --- | --- |
| `FileList.entries(tab)` | Visible (already filtered) entries |
| `FileList.selection(tab)` | Selected paths |
| `FileList.select(tab, paths, replace=true)` | Selects matching visible paths and returns the resulting count |
| `FileList.sort(tab)` | `{column, direction, foldersFirst}` |
| `FileList.setSort(tab, column, direction="ascending", foldersFirst=true)` | Sets sort order |
| `FileList.filter(tab)` | Current filter string |
| `FileList.setFilter(tab, value)` | Applies the normal instant-filter grammar |

Columns are `name`, `type`/`extension`, `size`, and `modified`/`date`; direction is `ascending`/`asc` or `descending`/`desc`. The current view always keeps folders first, so `foldersFirst` is accepted for API compatibility but does not disable that behavior.

Each entry is:

```text
{
  path: string, name: string, extension: string, directory: boolean,
  size: integer|double, modifiedUnixMs: integer, attributes: object
}
```

`attributes` normally has `symlink`, `hidden`, and `readOnly`. A grep result can also contain `line`, `column`, and `excerpt`.

### `Fs`

| Signature | Result and behavior |
| --- | --- |
| `Fs.exists(path)` | Whether the path exists |
| `Fs.stat(path)` | File entry object or null |
| `Fs.copy(sources, destination, options?)` | Shell copy; returns an operation summary |
| `Fs.move(sources, destination, options?)` | Shell move; returns an operation summary |
| `Fs.remove(paths, options?)` | Moves paths to the Recycle Bin/Trash service |
| `Fs.createDirectory(path)` | Creates missing parent directories and returns the path |
| `Fs.writeText(path, text, overwrite=false)` | Writes UTF-8 bytes and returns the byte count |
| `Fs.setAttributes(path, attributes?)` | Changes supported portable attributes |

`copy` and `move` recognize `options.collision` values `ask` (the default for a missing or unknown value), `replace`, `keepBoth`/`keep-both`, and `skip`. A successful result has `succeeded`, `failed`, `skipped`, `total`, `cancelled`, and, when available, `completedBytes` and `totalBytes`. A cancelled operation or any failed item fails through the language's normal action-error mechanism instead of returning the partial summary; skipped items alone do not make the action fail. Because move and removal are destructive, `Fs.move` and `Fs.remove` are deliberately rejected unless `options.confirmed` or `options.confirm` is exactly `true`. `setAttributes` currently supports only `{readOnly: boolean}`. `writeText` refuses an existing target unless `overwrite` is true and does not create its parent directory.

On Windows, copy/move/remove route through the native operation services, including `IFileOperation` conflict UI for `ask`, progress, and cooperative cancellation. On macOS, copy/move use `NSFileManager` and remove uses `trashItemAtURL`, with collision policies, item-level progress, and cooperative cancellation between items. Because this Apple adapter has no Finder conflict dialog, `ask` counts an existing destination as skipped in the returned summary; use `replace`, `keepBoth`, or `skip` when the macro must choose a deterministic policy.

### `UI`

| Signature | Result and behavior |
| --- | --- |
| `UI.message(title, text)` | Shows a pbFiler message dialog |
| `UI.toast(text)` | Shows a transient notification |
| `UI.status(text)` | Updates the macro/operation status text |

All three currently return `true`.

### `Config`

| Signature | Result and behavior |
| --- | --- |
| `Config.get(key)` | Setting value, or null for an unknown key |
| `Config.set(key, value)` | Validates and applies a setting |
| `Config.erase(key)` | Resets a known key to its default |
| `Config.save()` | Requests an atomic settings write and returns the active settings path |
| `Config.activeTheme()` | Selected/configured theme ID; system following or a missing-ID fallback may make it differ from the currently rendered theme ID |
| `Config.setActiveTheme(theme)` | Disables system following and selects a theme ID; normal missing/invalid-theme fallback rules apply |

Supported keys and types are `theme: string`, `language: string`, `density: "compact"|"standard"|"relaxed"`, `renderer: "auto"|"gpu"|"software"`, `editorCommand: string`, `pythonRuntime: string`, `fontSize: number` (13–72), `paneCount: integer` (1–4), and `followSystemTheme: boolean`. `Config.set` updates the current in-memory settings; call `Config.save()` to perform an immediate persistent write. The settings store writes through a temporary file and atomic replacement. `Config.save()` returns the active path on success and reports a write failure to the script. A renderer selection changes the backend only after restart. Changing `pythonRuntime` can replace the lazy factory only before Python has initialized; otherwise it applies on the next application start.

### `Event`

| Signature | Result and behavior |
| --- | --- |
| `Event.available()` | Whether the host event service exists |
| `Event.Kind.AppStarted` | `"app-started"` |
| `Event.Kind.AppExiting` | `"app-exiting"` |
| `Event.Kind.FolderChanged` | `"folder-changed"` |
| `Event.Kind.SelectionChanged` | `"selection-changed"` |
| `Event.Kind.ActiveTabChanged` | `"active-tab-changed"` |

Subscription callbacks are present in the language-neutral C++ object-model boundary but are not exposed to Lua, JavaScript, or Python yet. `Event.available()` therefore reports service availability, not language-level subscription support.

## Reserved host interfaces

The canonical C++ interfaces also define the following methods. They are intentionally **not callable from the three language bindings in this release**:

```cpp
ActionResult FileListObject::add_custom_column(const CustomColumn &column)
ActionResult FileListObject::set_custom_column_values(
    ObjectId tab, std::string_view column,
    const std::map<std::string, Value, std::less<>> &values_by_path)

std::optional<std::string> UIObject::input(
    std::string_view title, std::string_view prompt, std::string_view initial)
std::optional<std::size_t> UIObject::choose(
    std::string_view title, const std::vector<std::string> &items,
    std::optional<std::size_t> initial)
ObjectId UIObject::begin_progress(std::string_view title, bool cancellable)
bool UIObject::update_progress(ObjectId progress, const FsProgress &value)
void UIObject::end_progress(ObjectId progress)

ObjectId EventObject::subscribe(EventKind kind, EventCallback callback)
void EventObject::unsubscribe(ObjectId subscription)
```

`CustomColumn` carries `id`, `title`, `value_type`, and `preferred_width`. `FsProgress` carries completed/total items and bytes plus the current path. `EventCallback` receives `{kind, pane?, tab?, data}`. The desktop host currently rejects custom columns. Its C++ service implements blocking `input`/`choose` dialogs on a macro worker, progress-overlay updates, and event subscriptions with exception-contained callbacks, but the three language bindings do not publish those methods yet. These declarations reserve a stable integration boundary; they are not callable macro syntax in this release.

## Lazy engines, cancellation, and safety

Registering factories and scanning metadata creates no language runtime. On the first macro of each language, that engine is initialized immediately before execution:

- Lua creates `lua_State`, opens standard libraries, installs restrictions and bindings, and checks cancellation/deadlines every 1,000 VM instructions.
- QuickJS creates its runtime/context with a default 64 MiB memory limit and 1 MiB stack limit. An interrupt handler observes cancellation and deadlines. A fresh context is used for later invocations.
- Python discovers and dynamically loads CPython, initializes or attaches to it, and installs a trace hook plus `PyErr_SetInterrupt` support.

The host records queued, initializing, running, succeeded, cancelled, timed-out, and failed states. Exceptions, panics, callbacks, VM allocation failures, and conversion errors are caught at C++ boundaries. Cancellation is cooperative: CPU-bound interpreted code and host file operations check it, but arbitrary blocking code inside a trusted Python import may not return immediately.

Macros are **trusted code, not a sandbox**. Lua removes `io`, `debug`, `os.execute`, `os.exit`, `os.remove`, `os.rename`, `os.tmpname`, `package.loadlib`, C-module search paths, and C loaders. QuickJS embeds no libc module and exposes only its language builtins plus pbFiler objects. Python deliberately retains normal builtins and imports, so it can access files, processes, and the network outside `Fs`. Review macros before installing them. Use `Fs.copy` or explicitly confirmed `Fs.move`/`Fs.remove` when you want pbFiler's operation progress and cancellation behavior; `writeText` and attribute/directory calls are direct host operations.

## Python runtime discovery

Python is optional and is neither linked nor included in the package. Discovery and loading occur only on the first Python macro.

Windows candidate order:

1. The `pythonRuntime` setting, or `PBFILER_PYTHON` when no explicit setting is present. This may name an interpreter executable or a CPython DLL.
2. The Python launcher command `py -3`.
3. PATH commands `python3`, then `python`.
4. PEP 514-style Python registry entries from current-user and local-machine hives in both 64-bit and 32-bit views, sorted by version from newest to oldest. Equal-version entries retain current-user 64-bit, current-user 32-bit, local-machine 64-bit, then local-machine 32-bit discovery order.

macOS candidate order:

1. The explicit setting or `PBFILER_PYTHON`.
2. PATH commands `python3`, then `python`.
3. `/opt/homebrew/bin/python3`, `/usr/local/bin/python3`, the current Python framework, then `/usr/bin/python3`.

Every candidate must identify CPython 3.11 or newer, provide a loadable shared library, and have a usable adjacent standard library. Detection failures include attempted-candidate diagnostics and do not affect Lua, JavaScript, or normal file-manager use.

See the runnable examples in [`macros/`](../macros/README.md).
