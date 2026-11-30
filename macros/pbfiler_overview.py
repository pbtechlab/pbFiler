# @name    pbFiler overview (Python)
# @menu    Tools/Diagnostics
# @desc    Shows the current version, pane count, and active tab path.

panes = Pane.ids()
active_path = None

if panes:
    active_tab = Tab.active(panes[0])
    if active_tab is not None:
        active_path = Tab.path(active_tab)

summary = f"pbFiler {App.version()} — {len(panes)} pane(s)"
if active_path:
    summary += f" — {active_path}"
UI.toast(summary)

# A source/file invocation returns the global named `result`.  When an
# entry_point is supplied, that function's return value is used instead.
result = {
    "version": App.version(),
    "paneCount": len(panes),
    "activePath": active_path,
}
