// @name    pbFiler overview (JavaScript)
// @menu    Tools/Diagnostics
// @desc    Shows the version, pane count, and first pane's active path.

const panes = Pane.ids();
let activePath = null;

if (panes.length > 0) {
    const tab = Tab.active(panes[0]);
    if (tab !== null) {
        activePath = Tab.path(tab);
    }
}

const summary = `pbFiler ${App.version()} — ${panes.length} pane(s)`
    + (activePath ? ` — ${activePath}` : "");
UI.toast(summary);

({
    version: App.version(),
    paneCount: panes.length,
    activePath,
});
