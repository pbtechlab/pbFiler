#include "ui/app_controller.h"
#include "platform/win/native_arguments.h"
#include "platform/win/default_filer.h"
#include "platform/platform_actions.h"

#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <string>
#include <vector>

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    // Slint sets its own process DPI awareness internally. An explicit
    // SetProcessDpiAwarenessContext call here was tried and found to make
    // window size/position requests land 1.5x off on a 150%-scaled display
    // (confirmed against a raw screen-capture ground truth, not just another
    // DPI-sensitive API) — leaving DPI awareness to Slint avoids the clash.
    OleInitialize(nullptr);
    int count = 0;
    LPWSTR *wide = CommandLineToArgvW(GetCommandLineW(), &count);
    std::vector<std::string> storage;
    std::vector<char *> arguments;
    for (int i = 0; i < count; ++i) {
        storage.push_back(pbfiler::platform::utf8_argument(wide[i]));
    }
    LocalFree(wide);
    for (auto &item : storage) {
        arguments.push_back(item.data());
    }
    int result;
    if (storage.size() == 2 && storage[1] == "--unregister-default-filer") {
        result = static_cast<int>(pbfiler::platform::default_filer::remove_owned_registration(
            HKEY_CURRENT_USER, HKEY_CLASSES_ROOT, pbfiler::platform::executable_path().wstring()));
        if (result == ERROR_SUCCESS) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    } else {
        result = pbfiler::run_application(static_cast<int>(arguments.size()), arguments.data());
    }
    OleUninitialize();
    return result;
}
