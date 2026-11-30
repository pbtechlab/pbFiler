#include "platform/mac/finder_bridge_policy.h"
#include <iostream>
#include <stdexcept>

namespace {
using namespace pbfiler::platform::finder_bridge;
void check(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
Window window(std::uint64_t id, const char *folder) { Window value; value.id = id; value.folder = folder; return value; }

void test_handoff()
{
    Policy policy;
    auto old = window(1, "/existing");
    policy.reset({old});
    check(policy.observe({old}, true).empty(), "enabling integration closed a pre-existing window");
    auto desktop = window(2, "/Users/test/Desktop/test");
    auto requests = policy.observe({old, desktop}, true);
    check(requests.size() == 1 && requests[0].folder == desktop.folder, "Desktop folder did not hand off");
    check(policy.observe({old, desktop}, true).empty(), "in-flight folder was opened repeatedly");
    auto close = policy.complete(requests[0], true);
    check(close && !close->tab_only && close->request.window == 2, "confirmed folder did not authorize its own close");
    check(!policy.complete(requests[0], true), "duplicate acknowledgement authorized a second close");
    check(policy.observe({old, desktop}, true).empty(), "acknowledged folder was opened repeatedly");
    requests = policy.observe({old, desktop}, true, 1);
    check(requests.size() == 1 && requests[0].window == 1,
          "opening an already-existing Finder window was ignored");
}

void test_failure_and_races()
{
    Policy policy;
    auto a = window(1, "/a");
    auto first = policy.observe({a}, true).at(0);
    check(!policy.complete(first, false), "failed pbFiler open authorized closing Finder");
    check(policy.observe({a}, true).empty(), "failed folder retried in a busy loop");
    auto retry = policy.observe({a}, true, 1).at(0);
    auto b = window(1, "/b");
    auto newer = policy.observe({b}, true).at(0);
    check(!policy.complete(retry, true), "stale ack closed a newly-navigated Finder folder");
    check(policy.complete(newer, true).has_value(), "current folder's ack was lost");

    policy.reset();
    auto request = policy.observe({a}, true).at(0);
    policy.observe({}, false);
    check(!policy.complete(request, true), "closed window was closed again");
    auto replacement = policy.observe({a}, true).at(0);
    check(!policy.complete(request, true) && policy.complete(replacement, true), "window ID reuse accepted stale ack");

    policy.reset(); request = policy.observe({a}, true).at(0);
    policy.reset(); newer = policy.observe({a}, true).at(0);
    check(!policy.complete(request, true) && policy.complete(newer, true), "reset reused old request tokens");
}

void test_exclusions_and_changes()
{
    Policy policy;
    auto desktop = window(1, "/Desktop"); desktop.standard = false;
    auto info = window(2, "/file"); info.standard = false;
    auto sheet = window(3, "/sheet"); sheet.has_sheet = true;
    auto minimized = window(4, "/minimized"); minimized.minimized = true;
    auto no_close = window(5, "/noclose"); no_close.closeable = false;
    auto relative = window(6, "relative");
    auto virtual_folder = window(7, "");
    check(policy.observe({desktop, info, sheet, minimized, no_close, relative, virtual_folder}, true).empty(),
          "desktop, dialog, sheet, minimized, virtual or invalid location was routed");
    auto actual = window(8, "/real");
    check(policy.observe({actual}, false).empty(), "inactive Finder stole focus");
    auto request = policy.observe({actual}, true).at(0);
    actual.has_sheet = true;
    policy.observe({actual}, false);
    check(!policy.complete(request, true), "new modal sheet was closed after old folder ack");
    actual.has_sheet = false;
    actual.folder = "/changed";
    check(policy.observe({actual}, true).size() == 1, "later valid folder was not routed");
}

void test_tabs_and_partial_initialization()
{
    Policy policy;
    auto tabbed = window(1, "/a"); tabbed.tabs = 3;
    auto request = policy.observe({tabbed}, true).at(0);
    const auto close = policy.complete(request, true);
    check(close && close->tab_only, "multi-tab Finder window authorized closing all sibling tabs");
    policy.suppress_until_focus(1);
    tabbed.folder = "/previous-tab"; tabbed.tabs = 2;
    check(policy.observe({tabbed}, true).empty(), "closing one tab cascaded into closing its siblings");
    check(policy.observe({tabbed}, true, 1).size() == 1, "explicit reopening of a remaining tab was ignored");

    policy.reset({window(1, "")});
    auto loading = window(1, "/loaded-later");
    check(policy.observe({loading}, true).empty(), "pre-existing loading window was hijacked on enable");
    policy.reset();
    check(policy.observe({window(1, "")}, true).empty(), "empty document was routed");
    check(policy.observe({loading}, true).size() == 1, "new window's delayed document was missed");

    policy.reset();
    const auto simultaneous = policy.observe({window(1, "/a"), window(2, "/b")}, true);
    check(simultaneous.size() == 2, "simultaneous independent folder opens were dropped");
    check(!policy.complete(simultaneous[0], false) && policy.complete(simultaneous[1], true),
          "one failed folder interfered with another window");
}
}
int main()
{
    try {
        test_handoff(); test_failure_and_races(); test_exclusions_and_changes(); test_tabs_and_partial_initialization();
        std::cout << "Finder bridge routing tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
