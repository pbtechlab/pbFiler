#include "core/icon_library.h"
#include <chrono>
#include <fstream>
#include <iostream>

using namespace pbfiler;
namespace {
void check(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
template<class Work> void fails(Work work, std::string_view expected) {
    try { work(); } catch (const std::exception &error) {
        check(error.what() == expected, "Unexpected download error"); return;
    }
    throw std::runtime_error("Invalid or cancelled download was accepted");
}
}
int main(int argc, char **argv) {
    const auto source = std::filesystem::u8path(argv[1]);
    const auto temp = std::filesystem::temp_directory_path() / ("pbfiler-library-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        std::filesystem::create_directories(temp);
        const auto invalid = temp / "invalid.tgz";
        std::ofstream(invalid, std::ios::binary) << "Not the upstream archive";
        for (auto collection : {IconCollection::Material, IconCollection::OpenMoji}) {
            const auto &spec = icon_library_spec(collection);
            const auto metadata = source / "resources" / spec.directory;
            const auto destination = temp / spec.directory / spec.version;
            BundledIconCatalog catalog(collection);
            catalog.load(metadata, {}, false);
            check(catalog.entries().size() == (collection == IconCollection::Material ? 1251 : 8990), "Catalog incomplete");
            std::filesystem::create_directories(destination);
            std::ofstream(destination / "previous.txt") << "Keep the existing installation";
            std::stop_source stop;
            fails([&] { install_icon_library_archive(collection, invalid, metadata, destination, stop.get_token()); }, "icons.integrity_failed");
            check(std::filesystem::exists(destination / "previous.txt"), "Integrity failure changed existing files");
            stop.request_stop();
            fails([&] { install_icon_library(collection, metadata, destination, stop.get_token()); }, "icons.download_cancelled");
            check(std::filesystem::exists(destination / "previous.txt"), "Cancel changed existing files");
            for (const auto &entry : std::filesystem::directory_iterator(destination.parent_path()))
                check(entry.path() == destination, "Failed installation left temporary files");
            if (argc > 2 && std::string_view(argv[2]) == "--online") {
                std::stop_source online;
                install_icon_library(collection, metadata, destination, online.get_token(),
                    [](std::string_view stage) { std::cout << stage << '\n'; });
                check(!std::filesystem::exists(destination / "previous.txt"), "Complete install did not replace old files");
                catalog.load(destination);
                std::cout << spec.directory << ": " << catalog.entries().size() << " verified icons\n";
            }
        }
        std::filesystem::remove_all(temp);
        std::cout << "Icon library checks passed\n"; return 0;
    } catch (const std::exception &error) {
        std::filesystem::remove_all(temp);
        std::cerr << error.what() << '\n'; return 1;
    }
}
