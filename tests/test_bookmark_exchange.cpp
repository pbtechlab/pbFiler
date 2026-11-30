#include "core/bookmark_exchange.h"
#include "core/latest_task_worker.h"
#include <atomic>
#include <future>
#include "core/path.h"
#include "platform/thumbnail_provider.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#endif

namespace {
using namespace pbfiler;
void check(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
template<class F> void rejects(F &&fn)
{
    bool rejected = false;
    try { fn(); } catch (const std::runtime_error &) { rejected = true; }
    check(rejected, "invalid input was accepted");
}
std::string read(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void exchange(const std::filesystem::path &root)
{
    BookmarkSettings group; group.id = "g"; group.title = "日本語, Group"; group.kind = "group";
    BookmarkSettings nested = group; nested.id = "nested"; nested.parent_id = "g";
    BookmarkSettings item; item.id = "a"; item.title = "画像"; item.parent_id = "nested";
    item.path = "C:\\Example\\folder"; item.kind = "file"; item.icon = "icon.png";
    item.arguments = "\"one two\" & three"; item.run_as_administrator = true; item.show_name = false;
    BookmarkSettings separator; separator.id = "s"; separator.kind = "separator"; separator.parent_id = "g";
    const std::vector<BookmarkSettings> items{group, nested, item, separator};
    const auto text = bookmarks::serialize(items);
    auto parsed = bookmarks::parse(text, false).items;
    check(bookmarks::serialize(parsed) == text, "round trip lost bookmark fields or order");
    auto legacy = nlohmann::json::parse(text)["bookmarks"];
    legacy[2].erase("showName");
    check(bookmarks::parse(legacy.dump(), false).items[2].show_name, "legacy showName default");
    const auto merged = bookmarks::append(items, parsed);
    check(merged.size() == 8 && merged[0].id == "g" && merged[2].icon == "icon.png", "append changed existing entries");
    check(merged[4].id != "g" && merged[5].parent_id == merged[4].id
        && merged[6].parent_id == merged[5].id && !merged[6].show_name, "append lost hierarchy/properties");
    check(bookmarks::append(merged, parsed).size() == 12, "repeated import ID collision");
    auto bad = nlohmann::json::parse(text);
    bad["bookmarks"][0]["parentId"] = "nested";
    rejects([&] { bookmarks::parse(bad.dump(), false); });
    bad = nlohmann::json::parse(text); bad["bookmarks"][2]["parentId"] = "missing";
    rejects([&] { bookmarks::parse(bad.dump(), false); });
    bad["bookmarks"][2]["parentId"] = "s";
    rejects([&] { bookmarks::parse(bad.dump(), false); });
    bad = nlohmann::json::parse(text); bad["bookmarks"][2]["id"] = "g";
    rejects([&] { bookmarks::parse(bad.dump(), false); });
    bad = nlohmann::json::parse(text); bad["version"] = 2;
    rejects([&] { bookmarks::parse(bad.dump(), false); });
    rejects([&] { bookmarks::parse("{}", false); });
    rejects([&] { bookmarks::parse("[{\"id\":\"x\",\"path\":4}]", false); });
    std::string error;
    auto file = root / path::from_utf8("日本語, bookmarks.json");
    check(bookmarks::save(file, items, error), "export to Unicode filename");
    check(bookmarks::serialize(bookmarks::load(file).items) == text, "file round trip");
    check(bookmarks::save(file, parsed, error), "atomic overwrite");
    // A failed replacement must not remove an existing destination.
    const auto directory = root / "occupied";
    std::filesystem::create_directory(directory);
    std::ofstream(directory / "keep.txt") << "keep";
    check(!bookmarks::save(directory, items, error) && read(directory / "keep.txt") == "keep", "failed export damaged destination");
    for (const auto &entry : std::filesystem::directory_iterator(root))
        check(entry.path().filename().string().find(".tmp-") == std::string::npos, "temporary export file leaked");

    std::string hfc = "\"Group, one\",group,expand\r\n\t\"Nested\",group\r\n"
        "\t\t\"C:\\Example\\one,two\",name=\"日本語, \"\"quoted\"\"\"\r\n"
        "\t\"\",separator\r\n\"C:\\Example\\root\",name=\"Root\"\r\n";
    auto h = bookmarks::parse(hfc, true);
    check(h.items.size() == 5 && h.items[2].title == "日本語, \"quoted\""
        && h.items[2].path == "C:\\Example\\one,two"
        && h.items[2].parent_id == h.items[1].id && h.items[1].parent_id == h.items[0].id
        && h.items[4].parent_id.empty() && h.items[3].kind == "separator", "Hidemaru hierarchy/quoting");
    // UTF-16 LE/BE with a non-BMP character exercises surrogate handling.
    for (const bool little : {true, false}) {
        const std::u16string unicode = u"\"C:\\Example\",name=\"日本語\U0001f4c1\"\r\n";
        std::string bytes = little ? "\xff\xfe" : "\xfe\xff";
        for (auto c : unicode) {
            bytes += static_cast<char>(little ? c & 255 : c >> 8);
            bytes += static_cast<char>(little ? c >> 8 : c & 255);
        }
        check(bookmarks::parse(bytes, true).items[0].title == "日本語📁", "UTF16 decoding");
    }
    rejects([] { bookmarks::parse("\xff\xfe\x00", true); });
    rejects([] { bookmarks::parse("\"unfinished", true); });
    rejects([] { bookmarks::parse("\t\"C:\\Example\"", true); });
    rejects([] { bookmarks::parse("\"C:\\Example\"\n\t\"C:\\Child\"", true); });
    check(bookmarks::parse("\"\",name=\"unresolved\",idlist=\"ZZ\"", true).skipped == 1, "unresolved PIDL handling");
}

void worker_cancellation()
{
    using namespace std::chrono_literals;
    auto gate = std::make_shared<std::promise<void>>();
    auto release = gate->get_future().share();
    auto started = std::make_shared<std::promise<void>>();
    auto entered = started->get_future();
    auto latest = std::make_shared<std::promise<void>>();
    auto complete = latest->get_future();
    auto obsolete_ran = std::make_shared<std::atomic_bool>(false);
    auto stopped = std::make_shared<std::atomic_bool>(false);
    {
        LatestTaskWorker worker;
        worker.submit([started, release, stopped](std::stop_token stop) {
            started->set_value(); release.wait(); stopped->store(stop.stop_requested());
        });
        check(entered.wait_for(2s) == std::future_status::ready, "worker did not start");
        worker.submit([obsolete_ran](std::stop_token) { obsolete_ran->store(true); });
        worker.submit([latest](std::stop_token stop) { if (!stop.stop_requested()) latest->set_value(); });
        gate->set_value();
        check(complete.wait_for(2s) == std::future_status::ready && stopped->load()
            && !obsolete_ran->load(), "worker did not replace/cancel stale tasks");
    }
    gate = std::make_shared<std::promise<void>>(); release = gate->get_future().share();
    started = std::make_shared<std::promise<void>>(); entered = started->get_future();
    auto finished = std::make_shared<std::promise<void>>(); auto exited = finished->get_future();
    auto worker = std::make_unique<LatestTaskWorker>();
    worker->submit([started, release, finished](std::stop_token) {
        started->set_value(); release.wait(); finished->set_value();
    });
    check(entered.wait_for(2s) == std::future_status::ready, "blocked provider did not start");
    const auto begin = std::chrono::steady_clock::now(); worker.reset();
    check(std::chrono::steady_clock::now() - begin < 100ms, "shutdown waited for an unresponsive provider");
    gate->set_value();
    check(exited.wait_for(2s) == std::future_status::ready, "provider state did not survive facade destruction");
}

void shared_settings(const std::filesystem::path &root)
{
    SettingsStore store(root / "settings", root / "fallback");
    Settings initial;
    initial.pane_count = 2;
    PaneSettings pane;
    pane.tabs.push_back({"C:\\Primary"}); initial.panes.push_back(pane);
    std::string error;
    check(store.save(initial, error), "initial shared settings");
    auto secondary = initial;
    secondary.pane_count = 1; secondary.panes[0].tabs[0].path = "C:\\Detached";
    secondary.window_width = 999;
    auto primary = initial;
    primary.bookmarks.push_back({"New bookmark", "C:\\New", "new-id"});
    primary.panes[0].tabs[0].path = "C:\\PrimaryUpdated";
    check(store.save(primary, error), "primary update");
    check(store.save_changes(initial, secondary, false, error), "secondary autosave");
    std::string warning;
    auto latest = store.load(warning);
    check(latest.bookmarks.size() == 1 && latest.panes[0].tabs[0].path == "C:\\PrimaryUpdated"
        && latest.pane_count == 2 && latest.window_width == initial.window_width, "detached autosave overwrote primary state");
    secondary.theme = "dark";
    check(store.save_changes(initial, secondary, false, error), "secondary preference edit");
    latest = store.load(warning);
    check(latest.theme == "dark" && latest.bookmarks.size() == 1
        && latest.panes[0].tabs[0].path == "C:\\PrimaryUpdated", "preference merge lost primary changes");
    primary.scroll_speed = 125;
    check(store.save_changes(initial, primary, true, error), "primary preference merge");
    latest = store.load(warning);
    check(latest.theme == "dark" && latest.scroll_speed == 125, "primary reverted detached preference");
}

#if defined(_WIN32)
template<class T> struct Com {
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T **put() { return &p; }
    T *operator->() { return p; }
};
void write_png(const std::filesystem::path &file, const std::vector<unsigned char> &pixels)
{
    Com<IWICImagingFactory> factory;
    check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.put()))), "WIC factory");
    Com<IWICStream> stream; check(SUCCEEDED(factory->CreateStream(stream.put())), "WIC stream");
    check(SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)), "PNG output");
    Com<IWICBitmapEncoder> encoder;
    check(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put()))
        && SUCCEEDED(encoder->Initialize(stream.p, WICBitmapEncoderNoCache)), "PNG encoder");
    Com<IWICBitmapFrameEncode> frame;
    check(SUCCEEDED(encoder->CreateNewFrame(frame.put(), nullptr)) && SUCCEEDED(frame->Initialize(nullptr))
        && SUCCEEDED(frame->SetSize(2, 2)), "PNG frame");
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    check(SUCCEEDED(frame->SetPixelFormat(&format)) && IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA), "BGRA PNG");
    auto bgra = pixels;
    for (std::size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i + 2]);
    check(SUCCEEDED(frame->WritePixels(2, 8, static_cast<UINT>(bgra.size()), bgra.data()))
        && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit()), "PNG pixels");
}
void icons(const std::filesystem::path &root)
{
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    check(SUCCEEDED(com), "COM apartment");
    try {
        const auto png = root / path::from_utf8("半透明.png");
        const std::vector<unsigned char> pixels{240,80,40,128, 0,0,0,0, 20,180,80,255, 80,40,200,64};
        write_png(png, pixels);
        std::stop_source stop;
        auto decoded = platform::load_bookmark_icon(png, {2, 2}, stop.get_token());
        check(decoded.valid() && decoded.rgba[3] == 128 && decoded.rgba[7] == 0
            && decoded.rgba[11] == 255 && decoded.rgba[15] == 64, "PNG alpha lost");
        check(std::abs(int(decoded.rgba[0]) - 240) <= 2, "PNG alpha applied twice");
        decoded = platform::load_bookmark_icon(png, {20, 20}, stop.get_token());
        check(decoded.valid(), "icon resize");
        bool transparent = false, partial = false;
        for (std::size_t i = 3; i < decoded.rgba.size(); i += 4) {
            transparent |= decoded.rgba[i] == 0; partial |= decoded.rgba[i] > 0 && decoded.rgba[i] < 255;
        }
        check(transparent && partial, "scaled alpha lost");
        // ICO containing a PNG frame retains the same alpha channel.
        const auto bytes = read(png);
        std::ofstream ico(root / "alpha.ico", std::ios::binary);
        const unsigned char header[]{0,0,1,0,1,0,2,2,0,0,1,0,32,0};
        ico.write(reinterpret_cast<const char *>(header), sizeof(header));
        const auto length = static_cast<unsigned>(bytes.size()); const unsigned offset = 22;
        ico.write(reinterpret_cast<const char *>(&length), 4); ico.write(reinterpret_cast<const char *>(&offset), 4);
        ico.write(bytes.data(), bytes.size()); ico.close();
        decoded = platform::load_bookmark_icon(root / "alpha.ico", {2, 2}, stop.get_token());
        check(decoded.valid() && decoded.rgba[3] == 128 && decoded.rgba[7] == 0, "ICO alpha lost");
        write_png(root / "invisible.png", std::vector<unsigned char>(16, 0));
        decoded = platform::load_bookmark_icon(root / "invisible.png", {2, 2}, stop.get_token());
        check(decoded.valid() && decoded.rgba[3] == 0 && decoded.rgba[15] == 0, "fully transparent image became opaque");
        std::ofstream(root / "invalid.ico") << "invalid";
        check(!platform::load_bookmark_icon(root / "invalid.ico", {20, 20}, stop.get_token()).valid(), "invalid image accepted");
        stop.request_stop();
        check(!platform::load_bookmark_icon(png, {20, 20}, stop.get_token()).valid(), "image cancellation");
    } catch (...) { CoUninitialize(); throw; }
    CoUninitialize();
}
#endif
} // namespace

int main(int argc, char **argv)
{
    const auto root = std::filesystem::temp_directory_path() / ("pbfiler-bookmarks-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        std::filesystem::create_directories(root);
        exchange(root);
        shared_settings(root);
        worker_cancellation();
#if defined(_WIN32)
        icons(root);
#endif
        if (argc > 1) {
            const auto sample = pbfiler::bookmarks::load(pbfiler::path::from_utf8(argv[1]));
            check(sample.items.size() == 13 && sample.skipped == 0, "sample item count");
            check(sample.items[9].kind == "group" && sample.items[10].parent_id == sample.items[9].id
                && sample.items[11].parent_id == sample.items[9].id, "sample group hierarchy");
            check(pbfiler::path::is_shell_namespace(pbfiler::path::from_utf8(sample.items[0].path)), "sample PC PIDL");
            check(sample.items[7].path.starts_with("\\\\") && sample.items[8].path.starts_with("\\\\"), "sample network PIDL");
            std::cout << "User sample: 13 items, 0 skipped; PC/network PIDLs and group hierarchy PASS\n";
        }
        std::filesystem::remove_all(root);
        std::cout << "Bookmark exchange and image alpha PASS\n"; return 0;
    } catch (const std::exception &e) {
        std::error_code ignored; std::filesystem::remove_all(root, ignored);
        std::cerr << e.what() << '\n'; return 1;
    }
}
