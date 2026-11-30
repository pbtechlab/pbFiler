# pbFiler sample macros

This directory is copied beside the executable and is one of pbFiler's two recursively scanned macro roots. Put personal macros in the per-user data directory's `macros/` folder so an application update does not replace them. That location is normally `%LOCALAPPDATA%\pbFiler\macros` on Windows or `~/Library/Application Support/pbFiler/macros` on macOS.

Open the manager with the **Macros** toolbar button, select a macro, and choose **Run**. **Rescan** finds files added or edited after startup. A macro's valid `@key` can execute it without opening the manager. Built-in application bindings take precedence; on a collision between macros, a user macro takes precedence over a bundled macro.

## Included examples

- `copy_selected_names.py` — copies selected names without file extensions to the Windows clipboard.
- `copy_selected_filenames.py` — copies selected names including file extensions to the Windows clipboard.
- `copy_selected_full_paths.py` — copies the full paths of selected files and folders on Windows and macOS, one path per line. These three macros require a compatible Python runtime.
- `pbfiler_overview.lua` — reads the application version, pane IDs, and an active tab path, displays a toast, and returns an object.
- `pbfiler_overview.js` — the same basic object-model tour in JavaScript.
- `pbfiler_overview.py` — the same tour in Python and demonstrates the global `result` convention.
- `pbfiler_selected_files.js` — reads `args`, the focused pane/active tab, and selected paths.

The examples are intentionally read-only. Lua and QuickJS-NG are bundled; Python 3.11+ is optional and dynamically discovered only when a Python macro first runs.

## Metadata

Place metadata in the initial comment-only header:

```lua
-- @name My Lua macro
-- @menu Tools/Examples
-- @key Ctrl+Shift+M
-- @desc A short description.
```

Use `//` for JavaScript or `#` for Python. The recognized tags are `@name`, `@menu`, `@key`, and `@desc`. Parsing stops at the first nonblank, non-comment source line and never starts a VM. Supported file extensions are `.lua`, `.js`, `.mjs`, `.cjs`, `.py`, and `.pyw`. All three JavaScript extensions run as strict global scripts; the embedded adapter supplies neither ESM `import`/`export` nor CommonJS `require`/`module`.

## Runtime behavior

The manager supplies `args.pane` and, when available, `args.tab` and `args.directory`. Every language receives `App`, `Pane`, `Tab`, `FileList`, `Fs`, `UI`, `Config`, and `Event`. Desktop runs have a 30-second timeout and can be cooperatively cancelled from the operation overlay.

Engine initialization is genuinely lazy: scanning this directory does not create a Lua state, QuickJS runtime/context, or CPython interpreter. The first macro in a language initializes only that language's adapter.

Macros are trusted local code, not a sandbox. Review a macro before installing it. Lua and QuickJS have reduced host access, but Python keeps its normal builtins and imports and can bypass pbFiler's `Fs` operation service. `Fs.move` and `Fs.remove` require `options.confirmed = true` (or `confirm = true`); this is separate from collision policy.

Read the complete [macro API](../docs/macro-api.html) or [日本語版](../docs/macro-api.ja.html) for metadata limits, value conversion, every callable signature, failure behavior, destructive-operation confirmation, cancellation, and Python discovery.
