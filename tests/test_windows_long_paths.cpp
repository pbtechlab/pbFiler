#include "core/path.h"
#include "core/scan_worker.h"
#include "ops/file_ops.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace pbfiler;
using namespace pbfiler::platform;

namespace {
void require(bool ok, const std::string &message)
{
    if (!ok) throw std::runtime_error(message);
}

fs::path extended(const fs::path &p)
{
    const auto &s = p.native();
    if (s.starts_with(LR"(\\?\)")) return p;
    if (s.starts_with(LR"(\\)")) return LR"(\\?\UNC\)" + s.substr(2);
    return LR"(\\?\)" + s;
}
void exercise(const fs::path &root, std::size_t length, bool clipboard)
{
    auto deep = root / std::to_wstring(length);
    const auto suffix = fs::path(L"src") / L"sample.txt";
    const auto target = length - suffix.native().size() - 1;
    while (deep.native().size() < target) {
        const auto left = target - deep.native().size();
        const auto component = left <= 201 ? left - 1 : std::min<std::size_t>(180, left - 3);
        deep /= std::wstring(component, L'x');
    }
    const auto src = deep / L"src", dst = deep / L"dst";
    fs::create_directories(extended(src));
    fs::create_directory(extended(dst));
    const auto file = src / L"sample.txt";
    std::ofstream(extended(file), std::ios::binary) << "contents";
    auto transfer = [&](const fs::path &item, const fs::path &to, ClipboardAction action) {
        std::string error;
        OperationResult result;
        if (clipboard) {
            require(set_file_clipboard({item}, action, error), "set clipboard: " + error);
            ClipboardAction effect{};
            auto paths = get_file_clipboard(effect, error);
            require(paths == std::vector<fs::path>{item} && effect == action, "clipboard round trip");
            result = FileOps::paste(to, CollisionPolicy::Skip);
        } else {
            result = FileOps::paste({item}, action, to, CollisionPolicy::Skip, {});
        }
        require(result.succeeded == 1 && !result.failed && !result.cancelled,
                "transfer failed: " + result.message + ", succeeded=" + std::to_string(result.succeeded)
                + ", failed=" + std::to_string(result.failed) + ", cancelled=" + std::to_string(result.cancelled)
                + ", output exists=" + std::to_string(fs::exists(extended(to / item.filename()))));
    };
    require(file.native().size() == length, "fixture path length");
    transfer(file, dst, ClipboardAction::Copy);
    require(fs::file_size(extended(dst / file.filename())) == 8, "copy output");
    fs::path renamed;
    std::string error;
    const bool renamed_ok = FileOps::rename(dst / file.filename(), "renamed.txt", renamed, error);
    require(renamed_ok, "rename failed: " + error);
    transfer(renamed, src, ClipboardAction::Move);
    require(!fs::exists(extended(renamed)) && fs::file_size(extended(src / "renamed.txt")) == 8,
            "cut/paste output");
    std::error_code ec;
    require(read_file_entry(file, ec).has_value(), "read entry in deep folder");
    const auto folder = src / L"folder";
    fs::create_directories(extended(folder / "nested"));
    std::ofstream(extended(folder / "nested" / "data.txt")) << "child";
    transfer(folder, dst, ClipboardAction::Copy);
    const bool folder_renamed = FileOps::rename(dst / "folder", "renamed folder", renamed, error);
    require(folder_renamed, "folder rename failed: " + error);
    transfer(renamed, src, ClipboardAction::Move);
    std::string contents;
    std::ifstream(extended(src / "renamed folder" / "nested" / "data.txt")) >> contents;
    require(contents == "child" && !fs::exists(extended(renamed)), "moved subtree");
    const auto kept = FileOps::paste({file}, ClipboardAction::Copy, src, CollisionPolicy::KeepBoth, {});
    require(kept.succeeded == 1 && fs::exists(extended(src / "sample (2).txt")), "keep both");
    std::ofstream(extended(dst / file.filename())) << "keep";
    const auto skipped = FileOps::paste({file}, ClipboardAction::Copy, dst, CollisionPolicy::Skip, {});
    require(skipped.skipped == 1 && fs::file_size(extended(dst / file.filename())) == 4, "skip existing");
    const auto replaced = FileOps::paste({file}, ClipboardAction::Copy, dst, CollisionPolicy::Replace, {});
    require(replaced.succeeded == 1 && fs::file_size(extended(dst / file.filename())) == 8, "replace existing");
    require(path::equivalent_lexical(file, extended(file)), "extended spelling identity");
    require(path::is_same_or_descendant(extended(file), src), "extended descendant identity");
    std::cout << "Copy, rename, move and file metadata passed at "
              << file.native().size() << " UTF-16 units\n";
}

} // namespace

int main(int argc, char **argv)
{
    const bool clipboard = argc == 2 && std::string_view(argv[1]) == "--clipboard";
    if (clipboard) {
        USEROBJECTFLAGS flags{};
        DWORD size = 0;
        if (!GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), &size)
            || (flags.dwFlags & WSF_VISIBLE)) {
            std::cerr << "Clipboard tests require an isolated window station\n";
            return 1;
        }
    }
    const fs::path root = fs::temp_directory_path() / ("pbfiler-long-paths-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(root)) return 1;
    int status = 0;
    try {
        const fs::path unc = fs::path(LR"(\\server\share)") / std::wstring(220, L'a')
            / std::wstring(60, L'b');
        require(path::for_io(unc) == extended(unc) && path::for_shell(extended(unc)) == unc,
                "extended UNC spelling");
        for (auto length : {8191u, 8192u, 17000u}) exercise(root, length, clipboard);
        const auto target = root / "short-destination";
        fs::create_directory(target);
        const auto tree = FileOps::paste({root / "8192"}, ClipboardAction::Copy, target, CollisionPolicy::Skip, {});
        require(tree.succeeded == 1 && !tree.failed, "short root with long descendants");
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        status = 1;
    }
    fs::remove_all(extended(root));
    return status;
}
