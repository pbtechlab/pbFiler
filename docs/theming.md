# Themes, density, and renderer

pbFiler themes are UTF-8 JSON files. Theme tokens feed the application's Slint `Pal`/`Metrics` globals so the window, panes, dialogs, lists, and controls share one palette.

## Search locations and precedence

The theme ID `example` resolves to `example.json`. The loader searches in this order:

1. `themes/` beside the executable.
2. The per-user data directory's `themes/` folder: normally `%LOCALAPPDATA%\pbFiler\themes` on Windows and `~/Library/Application Support/pbFiler/themes` on macOS.

The first match wins. Consequently a user file cannot shadow the bundled `light`, `dark`, or `ocean` ID; give custom themes a unique ID. Search and inheritance are by file ID, while the JSON `id` field is display/configuration metadata.

The settings dialog offers the built-in light, dark, and Ocean choices. The theme-switch action cycles through them in that order. Ocean combines blue-gray chrome with a pale file list and mint/coral accents. To activate another ID, set `theme` in `settings.json` while pbFiler is closed, or call `Config.setActiveTheme("id")` from a trusted macro. `followSystemTheme` must be false for a custom ID to remain selected.

## Schema

```json
{
  "id": "custom-ocean",
  "name": "Custom Ocean",
  "author": "Example Author",
  "base": "dark",
  "appearance": "dark",
  "colors": {
    "accent": "#42BFF5",
    "accent.hover": "#75D1F8",
    "list.selected": "#176B8E"
  },
  "metrics": {
    "row.height": 30,
    "radius": 6
  },
  "fonts": {
    "ui": "Segoe UI"
  }
}
```

Top-level fields:

| Field | Type | Meaning |
| --- | --- | --- |
| `id` | string | Theme identifier; normally matches the filename stem |
| `name` | string | Human-readable name |
| `author` | string | Attribution metadata |
| `base` | string or null | Theme ID to inherit before applying this file's values |
| `appearance` | `light` or `dark` | Semantic appearance used by theme switching |
| `colors` | object of strings | Palette tokens |
| `metrics` | object of numbers | Sizes in logical pixels |
| `fonts` | object of strings | Font-family tokens |

Unknown top-level fields are discarded. Extra entries inside `colors`, `metrics`, or `fonts` remain in the corresponding generic map, but the current UI consumes only the tokens documented below. Avoid using unknown entries as extension storage.

## Inheritance and fallback

The loader resolves `base` recursively, then overwrites inherited `colors`, `metrics`, `fonts`, and metadata with values from the child. A child may therefore contain only its differences from `dark` or `light`.

- Inheritance cycles are rejected.
- A missing requested theme or missing base falls back to the bundled `light` theme.
- A parse/load failure during application selection also returns pbFiler to `light` and updates the in-memory theme setting accordingly.
- The built-in `dark` file inherits metrics, fonts, and any unspecified colors from `light`.

Keep the bundled `light.json` in every runnable/package tree: it is the terminal fallback for all themes.

## Color tokens

Use `#RRGGBB` for opaque colors or `#RRGGBBAA` when alpha is needed. The runtime parser treats the last byte as alpha. The bundled translucent `shadow` and `clear` tokens demonstrate the eight-digit form.

| Token | Current use |
| --- | --- |
| `window.bg` | Window background |
| `surface` | Panes, tabs, and dialogs |
| `surface.sunken` | Recessed surfaces and tab bars |
| `sidebar.bg` | Folder-tree/bookmark/search sidebar |
| `toolbar.bg` | Toolbars and inactive tabs |
| `input.bg` | Text inputs |
| `border` | Normal borders and pane separators |
| `border.strong` | Emphasized borders |
| `accent.line` | Opaque focus outlines, line icons, drag indicators, and marquee edges |
| `selected.border` | Outlines against selected fills, including checked controls |
| `text.primary` | Primary and active text |
| `text.secondary` | Secondary and inactive text |
| `text.muted` | De-emphasized text |
| `accent` | Focus and accent color |
| `accent.hover` | Accent hover state |
| `list.bg` | File-list background |
| `list.text` | File-list foreground |
| `file-list.bg` | File-list background override; defaults to `list.bg`, which also styles dialog list panels |
| `titlebar.bg`, `titlebar.text` | Optional Windows title-bar colors; `titlebar.bg` enables custom native chrome |
| `menubar.bg`, `menubar.hover`, `menubar.disabled` | Optional Windows menu-bar colors; default to toolbar, row-hover, and muted-text colors |
| `list.text.secondary` | File metadata text; defaults to `text.secondary` |
| `list.text.muted` | Hidden files and empty-list text; defaults to `text.muted` |
| `file-list.row.hover` | File-list hover override; defaults to `list.row.hover` |
| `list.row.alt` | Alternating row |
| `list.row.hover` | Hovered rows and tabs |
| `list.selected` | Selected row |
| `list.selected.text` | Selected-row foreground |
| `danger` | Destructive/error emphasis |
| `warning` | Warning emphasis |
| `success` | Success emphasis |
| `shadow` | Translucent shadow |
| `clear` | Fully transparent brush |

pbFiler calculates the WCAG contrast ratio for these opaque `#RRGGBB` pairs:

- `text.primary` on `window.bg`
- `list.text`, and optional `list.text.secondary` / `list.text.muted`, on `file-list.bg` (or `list.bg` when absent)
- `list.selected.text` on `list.selected`

A ratio below 4.5, or an invalid color in those pairs, adds a warning to `ThemeData`; it does not prevent loading. The current settings UI does not display that internal warning list, so theme authors should verify contrast independently as part of review. The contrast checker does not accept alpha colors.

The built-in themes use restrained, opaque outlines. Normal and emphasized borders share the same colour; focus outlines use `accent.line` independently of the `accent` fill. Selection outlines use `selected.border` to stay visible against selected fills. Structural borders, separators, and drawn icon strokes use the shared `border.width` metric (1 logical pixel by default). Shared panel and tab boundaries are drawn once rather than stacking neighboring frames. Translucent highlight fills remain separate from opaque outline strokes.

Custom themes should define both new line tokens. If either is absent, the UI uses the corresponding built-in line colour for the theme's `appearance`. Settings controls retain the standard widgets' input handling with opaque theme outlines.

## Metric tokens

| Token | Bundled default | Current use |
| --- | ---: | --- |
| `font.size` | 13 | UI font size |
| `row.height` | 28 | File-list row height before density adjustment |
| `toolbar.height` | 42 | Toolbar height |
| `tab.height` | 32 | File-tab height |
| `status.height` | 26 | Status bar height |
| `sidebar.width` | 220 | Sidebar width |
| `radius` | 7 | Corner radius |
| `spacing` | 8 | Standard spacing |
| `border.width` | 1 | Standard border width |

The effective font size is the maximum of 13 px, the active theme's `font.size`, and the user's `fontSize` setting. This enforces the product's 13 px minimum. Density changes only the row-height calculation: compact adds −2 px, standard adds 0, and relaxed adds +6 px, with an absolute minimum row height of 24 px. Other theme metrics are not density-scaled.

Metrics should be finite, nonnegative values appropriate for logical pixels. The JSON loader accepts numeric values; it does not provide a general range validator for custom themes.

## Font tokens

The loader recognizes string entries in `fonts`. The bundled schema defines:

| Token | Bundled value | Current status |
| --- | --- | --- |
| `ui` | `Segoe UI` | Applied to `Metrics.font-family` |
| `list` | `Segoe UI` | Parsed and inherited; the current Slint view does not bind it separately |
| `mono` | `Cascadia Mono` | Parsed and inherited; reserved for a future dedicated monospace surface |

If the named UI family is unavailable, text rendering follows Slint/platform font fallback. Fonts are not bundled by the current package.

## Hot reload

Once per second, pbFiler compares the modification time of the active theme's resolved source file. When it changes, the theme is loaded again and applied to the main view. No restart is needed for palette, metric, or font changes.

Only the active child file's timestamp is watched. If `ocean.json` inherits `dark.json`, editing `dark.json` alone does not trigger a reload while `ocean` is active; touch/save `ocean.json`, switch themes, or restart. Creating a previously missing theme also requires reselection or restart.

## Light, dark, and system following

The settings values are:

- `theme`: the selected theme ID.
- `followSystemTheme`: when true, pbFiler selects built-in `dark` or `light` from the platform appearance instead of the custom ID.

On Windows, the native platform adapter reads the user's application-theme preference. The Apple native adapter queries effective Aqua/Dark Aqua appearance when that target is built. A platform fallback that cannot query appearance returns light. System-following is sampled when pbFiler loads the theme; the current watcher monitors theme files, not an operating-system appearance-change notification.

## Renderer selection

Renderer is a settings choice rather than a theme token:

| Setting | `SLINT_BACKEND` selected before window creation |
| --- | --- |
| `auto` | pbFiler does not override the environment; Slint chooses |
| `gpu` | `winit-skia` |
| `software` | `winit-software` |

The renderer is chosen before the first Slint component/window is created, so a change in the settings dialog takes effect after restart. `auto` intentionally preserves an externally supplied `SLINT_BACKEND` value.

## Troubleshooting

- **Custom theme is ignored:** use a unique filename/ID; the executable theme directory has precedence over the user directory.
- **Theme returns to light:** inspect JSON syntax, inheritance cycles, the `base` ID, and color formats. A missing or failed selection falls back safely.
- **Base edit does not appear:** save/touch the active child file or reselect the theme; only that file is watched.
- **Text remains 13 px or larger:** 13 px is a hard minimum, and the effective value is the maximum of theme and user settings.
- **Renderer does not change immediately:** restart pbFiler; Slint selects its backend before creating the first window.
- **A font is unchanged:** only `fonts.ui` is currently applied as a dedicated token; `list` and `mono` are reserved.
