// @name    Selected-file summary (JavaScript)
// @menu    Tools/Diagnostics
// @desc    Uses macro arguments and returns the selected paths.

const pane = args.pane ?? Pane.focused();
let tab = null;
let paths = [];

if (pane !== null) {
    tab = Tab.active(pane);
    paths = tab === null ? [] : FileList.selection(tab);
}

if (args.notify !== false) {
    UI.toast(`${paths.length} selected item(s)`);
}

({ pane, tab, paths });
