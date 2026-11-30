-- @name    pbFiler overview
-- @menu    Tools/Diagnostics
-- @key     Ctrl+Shift+I
-- @desc    Shows the current pbFiler version, pane count, and active tab path.

local panes = Pane.ids()
local active_path = nil

if #panes > 0 then
    local tab = Tab.active(panes[1])
    if tab ~= nil then
        active_path = Tab.path(tab)
    end
end

local summary = string.format(
    "pbFiler %s — %d pane(s)%s",
    App.version(),
    #panes,
    active_path and (" — " .. active_path) or ""
)

UI.toast(summary)

return {
    version = App.version(),
    paneCount = #panes,
    activePath = active_path,
}
