#include "core/thumbnail_worker.h"
#include "core/file_icon_cache.h"
#include "core/directory_size_worker.h"
#include "core/fs_watcher.h"
#include "ops/grep_engine.h"
#include "ops/file_ops.h"
#include "ops/rename_engine.h"
#include "ops/search_engine.h"
#include "core/scan_worker.h"
#include "core/path.h"
#include "platform/file_drag_drop.h"
#include "platform/platform_actions.h"
#include "platform/thumbnail_provider.h"
#include "script/engine_lua.h"
#include "script/engine_python.h"
#include "script/engine_qjs.h"
#include "script/macro_registry.h"
#include "script/script_host.h"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>
#include <future>

namespace {

void check(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::filesystem::path make_root()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = std::filesystem::temp_directory_path()
        / ("pbfiler-advanced-" + std::to_string(stamp));
    std::filesystem::create_directories(root);
    return root;
}

void write_text(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream output(path, std::ios::binary);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void test_directory_sizes(const std::filesystem::path &root)
{
    using namespace std::chrono_literals;
    const auto tree = root / "total-sizes";
    const auto empty = root / "empty-size";
    const auto outside = root / "outside-size";
    std::filesystem::create_directories(tree / "nested" / "deep");
    std::filesystem::create_directory(empty);
    std::filesystem::create_directory(outside);
    write_text(tree / "one", "123");
    write_text(tree / ".hidden", "12345");
    write_text(tree / "nested" / "two", "1234567");
    write_text(tree / "nested" / "deep" / "three", "12345678901");
    write_text(outside / "excluded", std::string(1000, 'x'));
    std::error_code link_error;
    std::filesystem::create_directory_symlink(outside, tree / "link-out", link_error);
    std::filesystem::create_directory_symlink(tree, tree / "nested" / "loop", link_error);
    std::filesystem::create_symlink(outside / "excluded", tree / "file-link", link_error);

    pbfiler::DirectorySizeWorker worker;
    const auto generation = worker.start(0, {{10, tree}, {11, empty}, {12, root / "missing-size"}});
    std::vector<pbfiler::DirectorySizeResult> totals;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (totals.size() < 3 && std::chrono::steady_clock::now() < deadline) {
        auto batch = worker.take_results();
        totals.insert(totals.end(), batch.begin(), batch.end());
        std::this_thread::sleep_for(5ms);
    }
    check(totals.size() == 3, "directory totals timed out (possible symlink loop)");
    for (const auto &result : totals) {
        check(result.generation == generation && result.channel == 0,
              "directory total has the wrong generation or pane");
        if (result.entry_index == 10) {
            check(result.complete && result.bytes == 26,
                  "recursive total omitted hidden/nested files or followed links");
        } else if (result.entry_index == 11) {
            check(result.complete && result.bytes == 0, "empty directory size is not zero");
        } else {
            check(!result.complete, "missing directory incorrectly reported a complete zero");
        }
    }

    worker.set_paused(0, true);
    const auto paused_generation = worker.start(0, {{13, tree}});
    std::this_thread::sleep_for(75ms);
    check(worker.take_results().empty(),
          "paused directory totals still performed foreground work");
    worker.set_paused(0, false);
    const auto resumed_deadline = std::chrono::steady_clock::now() + 5s;
    bool resumed = false;
    while (!resumed && std::chrono::steady_clock::now() < resumed_deadline) {
        for (const auto &result : worker.take_results()) {
            check(result.generation == paused_generation && result.entry_index == 13
                      && result.complete && result.bytes == 26,
                  "resumed directory total returned the wrong result");
            resumed = true;
        }
        std::this_thread::sleep_for(5ms);
    }
    check(resumed, "paused directory totals did not resume");

    // Fill a result queue without draining it, then replace the request.
    // Replacement must not wait for that queue or leak stale results.
    std::vector<pbfiler::DirectorySizeJob> many;
    for (std::size_t index = 0; index < 600; ++index) many.push_back({index, empty});
    worker.start(0, std::move(many));
    std::this_thread::sleep_for(100ms);
    const auto started = std::chrono::steady_clock::now();
    const auto replacement = worker.start(0, {{42, tree}});
    check(std::chrono::steady_clock::now() - started < 250ms,
          "replacing directory totals blocked the caller");
    const auto other_pane = worker.start(1, {{43, empty}});
    std::size_t completed = 0;
    const auto replaced_deadline = std::chrono::steady_clock::now() + 5s;
    while (completed < 2 && std::chrono::steady_clock::now() < replaced_deadline) {
        for (const auto &result : worker.take_results()) {
            if (result.channel == 0) {
                check(result.generation == replacement && result.entry_index == 42,
                      "cancelled directory total escaped into the new listing");
            } else {
                check(result.generation == other_pane && result.entry_index == 43,
                      "independent panes interfered with each other's totals");
            }
            ++completed;
        }
        std::this_thread::sleep_for(5ms);
    }
    check(completed == 2, "replacement or second pane was starved by the full result queue");

    many.clear();
    for (std::size_t index = 0; index < 600; ++index) many.push_back({index, empty});
    worker.start(0, std::move(many));
    std::this_thread::sleep_for(100ms);
    const auto bounded = worker.take_results();
    check(bounded.size() <= 128, "directory total queue grew without backpressure");
    worker.cancel(0);
    std::this_thread::sleep_for(20ms);
    check(worker.take_results().empty(), "explicit cancellation delivered stale totals");

    // A slow first row must yield to a small sibling. Retarget the viewport
    // while the first row is in progress and accept only its new generation.
    const auto wide = root / "wide-size";
    std::filesystem::create_directory(wide);
    for (int i = 0; i < 300; ++i) write_text(wide / std::to_string(i), "ab");
    worker.start(2, {{0, wide}, {1, empty}}, pbfiler::ScanSpeed::Low);
    auto wait_for_row = [&] {
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < until) {
            const auto batch = worker.take_results();
            if (!batch.empty()) return batch.front();
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("fair scan timeout");
    };
    check(wait_for_row().entry_index == 1, "large first row blocked small sibling");
    const auto retained = worker.start(2, {{0, wide}}, pbfiler::ScanSpeed::Fast, true);
    const auto result = wait_for_row();
    check(result.generation == retained && result.complete && result.bytes == 600,
          "overlapping viewport lost or duplicated partial totals");

    // Files changed beneath a folder are read again by a fresh generation.
    write_text(tree / "nested" / "two", "12");
    worker.start(0, {{44, tree}});
    const auto changed_deadline = std::chrono::steady_clock::now() + 5s;
    bool changed = false;
    while (!changed && std::chrono::steady_clock::now() < changed_deadline) {
        for (const auto &result : worker.take_results()) {
            check(result.complete && result.bytes == 21,
                  "refreshed directory total reused a stale value");
            changed = true;
        }
        std::this_thread::sleep_for(5ms);
    }
    check(changed, "refreshed directory total timed out");
}

void test_rename(const std::filesystem::path &root)
{
    const auto first = root / "report-01.txt";
    const auto second = root / "report-02.txt";
    write_text(first, "one");
    write_text(second, "two");

    pbfiler::RenameRequest request;
    request.sources = {first, second};
    request.expression = R"(^report-(\d+)\.txt$)";
    request.replacement = "archive-$1.txt";
    const auto preview = pbfiler::RenameEngine::preview(request);
    check(preview.executable() && preview.ready_count() == 2,
          "bulk rename preview was not executable");
    const auto result = pbfiler::RenameEngine::execute(preview);
    check(result.success && result.completed == 2, "bulk rename execution failed");
    check(std::filesystem::exists(root / "archive-01.txt")
          && std::filesystem::exists(root / "archive-02.txt"),
          "bulk rename targets are missing");

    pbfiler::RenameRequest invalid;
    invalid.sources = {root / "archive-01.txt"};
    invalid.expression = "archive";
    invalid.replacement = "bad?name";
    check(!pbfiler::RenameEngine::preview(invalid).executable(),
          "invalid Windows name passed bulk rename preview");
}

void test_rename_pcre2(const std::filesystem::path &root)
{
    const auto directory = root / "pcre2-rename";
    std::filesystem::create_directories(directory);

    auto preview_name = [&](const std::filesystem::path &filename,
                            std::string expression, std::string replacement,
                            bool first_match_only = false,
                            bool case_sensitive = true) {
        const auto source = directory / filename;
        write_text(source, "source");
        pbfiler::RenameRequest request;
        request.sources = {source};
        request.expression = std::move(expression);
        request.replacement = std::move(replacement);
        request.first_match_only = first_match_only;
        request.case_sensitive = case_sensitive;
        return pbfiler::RenameEngine::preview(std::move(request));
    };

    const auto lookahead = preview_name(
        "look-tmp.txt", R"(tmp(?=\.txt$))", "final");
    check(lookahead.executable() && lookahead.items.front().proposed_name == "look-final.txt",
          "PCRE2 positive lookahead rename failed");

    const auto positive_lookbehind = preview_name(
        "photo-123.txt", R"((?<=photo-)\d+)", "456");
    check(positive_lookbehind.executable()
          && positive_lookbehind.items.front().proposed_name == "photo-456.txt",
          "PCRE2 positive lookbehind rename failed");

    const auto negative_lookbehind = preview_name(
        "draft-final.txt", R"((?<!approved-)final(?=\.txt$))", "release");
    check(negative_lookbehind.executable()
          && negative_lookbehind.items.front().proposed_name == "draft-release.txt",
          "PCRE2 negative lookbehind rename failed");

    const auto variable_lookbehind = preview_name(
        "item-12-name.txt", R"((?<=item-\d{1,3}-)name)", "title");
    check(variable_lookbehind.executable()
          && variable_lookbehind.items.front().proposed_name == "item-12-title.txt",
          "PCRE2 variable-length lookbehind rename failed");

    const auto japanese = preview_name(
        std::filesystem::path(u8"資料-旧.txt"),
        R"((?<=資料-)旧(?=\.txt$))", "新");
    check(japanese.executable()
          && japanese.items.front().proposed_name == "資料-新.txt",
          "PCRE2 UTF/UCP Japanese rename failed");

    const auto global = preview_name(
        "global-1-2-3.txt", R"(\d)", "n$0");
    check(global.executable()
          && global.items.front().proposed_name == "global-n1-n2-n3.txt",
          "PCRE2 global substitution failed");

    const auto first_only = preview_name(
        "first-1-2.txt", R"(\d)", "n$0", true);
    check(first_only.executable()
          && first_only.items.front().proposed_name == "first-n1-2.txt",
          "PCRE2 first-only substitution failed");

    const auto captures = preview_name(
        "capture-42.txt", R"((\d)(\d))", "$2$1");
    check(captures.executable()
          && captures.items.front().proposed_name == "capture-24.txt",
          "PCRE2 numbered capture substitution failed");

    const auto legacy_whole_match = preview_name(
        "whole-42.txt", R"(\d+)", "x$&x");
    check(legacy_whole_match.executable()
          && legacy_whole_match.items.front().proposed_name == "whole-x42x.txt",
          "legacy $& whole-match replacement was not preserved");

    const auto insensitive = preview_name(
        "Case-TXT.txt", "txt", "bin", false, false);
    check(insensitive.executable()
          && insensitive.items.front().proposed_name == "Case-bin.bin",
          "PCRE2 Unicode caseless substitution failed");

    const auto sensitive = preview_name(
        "Sensitive-TXT.txt", "txt", "bin", false, true);
    check(sensitive.executable()
          && sensitive.items.front().proposed_name == "Sensitive-TXT.bin",
          "PCRE2 case-sensitive substitution failed");

    const auto invalid_pattern = preview_name(
        "invalid-pattern.txt", "(", "value");
    check(invalid_pattern.error == "rename.regex_invalid"
          && invalid_pattern.detail.find("PCRE2 compile error") != std::string::npos,
          "PCRE2 compile failure did not include details");

    const auto invalid_substitution = preview_name(
        "invalid-replacement-x.txt", "(x)", "$99");
    check(invalid_substitution.error == "rename.regex_invalid"
          && invalid_substitution.detail.find("PCRE2 substitute error") != std::string::npos,
          "PCRE2 substitution failure did not include details");
}

void test_grep(const std::filesystem::path &root)
{
    write_text(root / "utf8.txt", "alpha need" "le omega\n");
    {
        const std::vector<unsigned char> utf16 = {
            0xff, 0xfe, 'u', 0, 't', 0, 'f', 0, '1', 0, '6', 0, ' ', 0,
            'n', 0, 'e', 0, 'e', 0, 'd', 0, 'l', 0, 'e', 0, '\n', 0};
        std::ofstream output(root / "utf16.txt", std::ios::binary);
        output.write(reinterpret_cast<const char *>(utf16.data()),
                     static_cast<std::streamsize>(utf16.size()));
    }
    {
        const std::vector<unsigned char> binary = {'n', 'e', 0, 'e', 'd', 'l', 'e'};
        std::ofstream output(root / "binary.bin", std::ios::binary);
        output.write(reinterpret_cast<const char *>(binary.data()),
                     static_cast<std::streamsize>(binary.size()));
    }

    pbfiler::GrepEngine engine;
    pbfiler::GrepRequest request;
    request.root = root;
    request.pattern = "needle";
    request.block_size = 4;
    request.batch_size = 1;

    std::mutex mutex;
    std::condition_variable completed;
    bool done = false;
    std::vector<pbfiler::GrepMatch> matches;
    pbfiler::GrepSummary summary;
    engine.start(std::move(request),
        [&](std::uint64_t, std::vector<pbfiler::GrepMatch> batch) {
            std::lock_guard lock(mutex);
            matches.insert(matches.end(), std::make_move_iterator(batch.begin()),
                           std::make_move_iterator(batch.end()));
        },
        [&](std::uint64_t, pbfiler::GrepSummary value) {
            {
                std::lock_guard lock(mutex);
                summary = std::move(value);
                done = true;
            }
            completed.notify_one();
        });
    std::unique_lock lock(mutex);
    check(completed.wait_for(lock, std::chrono::seconds(5), [&] { return done; }),
          "grep worker timed out");
    check(summary.error.empty(), "grep worker returned an error");
    check(summary.matches == 2 && matches.size() == 2,
          "grep block/BOM matching failed");
    check(summary.files_skipped_binary >= 1, "grep did not skip binary input");
}

void test_file_icon_cache()
{
    std::atomic<int> calls{0};
    pbfiler::FileIconCache icons([&](const auto &, auto, std::stop_token) {
        ++calls;
        return pbfiler::ThumbnailPixels{1, 1, {20, 40, 60, 128}};
    });
    std::vector<std::shared_ptr<const pbfiler::ThumbnailPixels>> images(8);
    std::vector<std::jthread> readers;
    for (int i = 0; i < 8; ++i)
        readers.emplace_back([&, i] { images[i] = icons.get(i % 2 ? ".TXT" : ".txt"); });
    readers.clear();
    check(calls == 1, "the same registered file type was extracted repeatedly across threads");
    for (const auto &image : images)
        check(image == images.front() && image->rgba[3] == 128,
              "file-class sharing lost native image identity or alpha");
    for (int i = 0; i < 100000; ++i) icons.get(".txt");
    check(calls == 1, "file count increased native icon extraction work");
    icons.get(".wav");
    check(calls == 2, "a different file type reused the wrong class icon");
    std::stop_source cancelled;
    cancelled.request_stop();
    check(!icons.get(".csv", cancelled.get_token()) && calls == 2,
          "cancelled file-icon requests started native work");
#if defined(_WIN32) || defined(__APPLE__)
    for (const auto *extension : {".txt", ".csv", ".wav", ""}) {
        const auto image = pbfiler::platform::load_file_type_icon(extension, {32, 32}, {});
        check(image.valid() && image.width == 32 && image.height == 32,
              "registered OS file-class icon acquisition failed");
        bool visible = false;
        for (std::size_t offset = 3; offset < image.rgba.size(); offset += 4)
            visible |= image.rgba[offset] != 0;
        check(visible, "registered file-class artwork is fully transparent");
    }
#endif
}

void test_thumbnail_worker(const std::filesystem::path &root)
{
    const auto source = root / "thumbnail-source.bin";
    write_text(source, "thumbnail source");
    std::atomic<int> provider_calls = 0;
    pbfiler::ThumbnailWorkerOptions options;
    options.physical_core_count = 2;
    options.max_workers = 2;
    options.persistent_cache_directory = root / "cache";
    pbfiler::ThumbnailWorker worker(
        [&](const std::filesystem::path &, pbfiler::ThumbnailSize size,
            std::stop_token stop) {
            ++provider_calls;
            if (stop.stop_requested()) return pbfiler::ThumbnailPixels{};
            pbfiler::ThumbnailPixels pixels;
            pixels.width = size.width;
            pixels.height = size.height;
            pixels.rgba.assign(static_cast<std::size_t>(size.width) * size.height * 4, 0x7f);
            return pixels;
        }, options);

    const auto generation = worker.begin_generation();
    auto request_and_wait = [&](pbfiler::ThumbnailStatus expected) {
        std::mutex mutex;
        std::condition_variable ready;
        bool complete = false;
        pbfiler::ThumbnailResult result;
        const auto request = worker.request(generation,
            {source, {2, 2}, pbfiler::ThumbnailPriority::Visible},
            [&](pbfiler::ThumbnailResult value) {
                {
                    std::lock_guard lock(mutex);
                    result = std::move(value);
                    complete = true;
                }
                ready.notify_one();
            });
        check(request != 0, "thumbnail request was rejected");
        std::unique_lock lock(mutex);
        check(ready.wait_for(lock, std::chrono::seconds(5), [&] { return complete; }),
              "thumbnail worker timed out");
        check(result.status == expected && result.pixels && result.pixels->valid(),
              "thumbnail result was invalid");
    };
    request_and_wait(pbfiler::ThumbnailStatus::ReadyGenerated);
    request_and_wait(pbfiler::ThumbnailStatus::ReadyMemoryCache);
    check(provider_calls == 1, "thumbnail memory cache was bypassed");
    check(worker.worker_count() == 1, "thumbnail pool did not honor physical-core limit");
}

void test_macro_registry(const std::filesystem::path &root)
{
    const auto macros = root / "macros";
    std::filesystem::create_directories(macros);
    write_text(macros / "sample.lua",
        "-- @name Sample macro\n-- @menu Tools/Sample\n"
        "-- @key Ctrl+Alt+M\n-- @desc Metadata only\nreturn true\n");
    write_text(macros / "ignored.txt", "@name Not a macro\n");
    pbfiler::script::MacroRegistry registry(
        {macros, root / "missing-macro-root"});
    const auto snapshot = registry.scan();
    check(snapshot.macros.size() == 1, "macro registry accepted an unsupported file");
    check(snapshot.diagnostics.empty(),
          "an optional missing macro root was reported as a scan failure");
    const auto &macro = snapshot.macros.front();
    check(macro.name == "Sample macro" && macro.menu == "Tools/Sample"
          && macro.key == "Ctrl+Alt+M" && macro.enabled,
          "macro metadata was not parsed without an engine");
}

void test_lua_engine()
{
    auto objects = std::make_shared<pbfiler::script::ObjectModel>(
        pbfiler::script::ObjectServices{});
    pbfiler::script::ScriptHost host(std::move(objects));
    check(host.register_engine(pbfiler::script::ScriptLanguage::Lua,
              [] { return pbfiler::script::make_lua_engine(); }),
          "Lua engine registration failed");
    check(!host.is_initialized(pbfiler::script::ScriptLanguage::Lua),
          "Lua VM was initialized before its first invocation");

    pbfiler::script::ScriptInvocation invocation;
    invocation.language = pbfiler::script::ScriptLanguage::Lua;
    invocation.source = "return { ok = true, answer = 42 }";
    invocation.timeout = std::chrono::seconds(2);
    const auto result = host.execute(invocation);
    check(result.succeeded(), "Lua source invocation failed");
    check(host.is_initialized(pbfiler::script::ScriptLanguage::Lua),
          "Lua VM was not retained after initialization");
    const auto *ok = result.value.find("ok");
    const auto *answer = result.value.find("answer");
    check(ok && std::get<bool>(ok->data), "Lua boolean result conversion failed");
    check(answer && std::get<std::int64_t>(answer->data) == 42,
          "Lua integer result conversion failed");
}

void test_quickjs_engine()
{
    auto objects = std::make_shared<pbfiler::script::ObjectModel>(
        pbfiler::script::ObjectServices{});
    pbfiler::script::ScriptHost host(std::move(objects));
    check(host.register_engine(pbfiler::script::ScriptLanguage::JavaScript,
              [] { return pbfiler::script::make_quickjs_engine(); }),
          "QuickJS engine registration failed");
    check(!host.is_initialized(pbfiler::script::ScriptLanguage::JavaScript),
          "QuickJS runtime was initialized before its first invocation");

    pbfiler::script::ScriptInvocation invocation;
    invocation.language = pbfiler::script::ScriptLanguage::JavaScript;
    invocation.source = "({ ok: true, answer: 42 })";
    invocation.timeout = std::chrono::seconds(2);
    const auto result = host.execute(invocation);
    check(result.succeeded(), "QuickJS source invocation failed");
    const auto *ok = result.value.find("ok");
    const auto *answer = result.value.find("answer");
    check(ok && std::get<bool>(ok->data), "QuickJS boolean conversion failed");
    check(answer && std::get<std::int64_t>(answer->data) == 42,
          "QuickJS integer conversion failed");

    auto python_objects = std::make_shared<pbfiler::script::ObjectModel>(
        pbfiler::script::ObjectServices{});
    pbfiler::script::ScriptHost python_host(std::move(python_objects));
    check(python_host.register_engine(pbfiler::script::ScriptLanguage::Python,
              [] { return pbfiler::script::make_python_engine(); }),
          "Python engine registration failed");
    check(!python_host.is_initialized(pbfiler::script::ScriptLanguage::Python),
          "Python was discovered or loaded during factory registration");
}

void test_fs_watcher(const std::filesystem::path &root)
{
    const auto watched = root / "watched";
    std::filesystem::create_directories(watched);
    pbfiler::FsWatcher watcher;
    std::mutex mutex;
    std::condition_variable ready;
    bool observed = false;
    const auto generation = watcher.watch(watched, {},
        [&](pbfiler::FsWatchGeneration current, std::vector<pbfiler::FsChange> changes) {
            if (current != watcher.generation()) return;
            for (const auto &change : changes) {
                if (change.path.filename() == "created.txt"
                    || change.kind == pbfiler::FsChangeKind::RescanRequired) {
                    {
                        std::lock_guard lock(mutex);
                        observed = true;
                    }
                    ready.notify_one();
                    break;
                }
            }
        });
    check(generation != 0 && watcher.watching(), "filesystem watcher did not start");
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    write_text(watched / "created.txt", "change");
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock, std::chrono::seconds(4), [&] { return observed; }),
          "filesystem watcher did not report a change");
    lock.unlock();
    watcher.cancel();
    check(!watcher.watching(), "filesystem watcher did not cancel");
}

void test_parallel_search(const std::filesystem::path &root)
{
    const auto search_root = root / "parallel-search";
    std::filesystem::create_directories(search_root / "one" / "two");
    std::filesystem::create_directories(search_root / "other");
    write_text(search_root / "one" / "match.txt", "prefix exact needle suffix");
    write_text(search_root / "one" / "two" / "match-too.txt", "exact needle");
    write_text(search_root / "other" / "wrong.txt", "different content");
    write_text(search_root / "other" / "match.bin", "exact needle");

    pbfiler::SearchEngine search;
    pbfiler::SearchRequest request;
    request.root = search_root;
    request.name_filter = "match*.txt";
    request.content = "exact needle";
    request.recursive = true;
    request.include_files = true;
    request.include_directories = false;

    std::mutex mutex;
    std::condition_variable ready;
    std::vector<pbfiler::FileEntry> results;
    bool complete = false;
    std::string final_error;
    pbfiler::SearchProgress last_progress;
    std::size_t progress_count = 0;
    search.start(std::move(request),
        [&](std::uint64_t, std::vector<pbfiler::FileEntry> batch) {
            std::lock_guard lock(mutex);
            results.insert(results.end(),
                           std::make_move_iterator(batch.begin()),
                           std::make_move_iterator(batch.end()));
        },
        [&](std::uint64_t, std::string error) {
            {
                std::lock_guard lock(mutex);
                final_error = std::move(error);
                complete = true;
            }
            ready.notify_one();
        },
        [&](std::uint64_t, pbfiler::SearchProgress value) {
            std::lock_guard lock(mutex);
            check(value.scanned <= value.total && value.hits <= value.scanned,
                  "search progress counters are inconsistent");
            check(value.total >= last_progress.total && value.scanned >= last_progress.scanned,
                  "search progress moved backwards");
            last_progress = value;
            ++progress_count;
        });
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock, std::chrono::seconds(5), [&] { return complete; }),
          "parallel search did not complete");
    check(final_error.empty(), "parallel search reported an error");
    check(results.size() == 2, "parallel search returned incorrect results");
    check(progress_count > 0 && last_progress.total_known && last_progress.total == 4
        && last_progress.scanned == 4 && last_progress.hits == 2,
        "final search total/scanned/hit counts incorrect");
}

void test_parallel_grep(const std::filesystem::path &root)
{
    const auto folder = root / "parallel-grep";
    std::filesystem::create_directory(folder);
    for (int i=0;i<130;++i)
        write_text(folder / ("match-" + std::to_string(i) + ".txt"), "日本語 needle\nneedle\nend needle");
    write_text(folder / "exclude.txt", "needle");
    pbfiler::GrepEngine grep;
    for (unsigned workers : {1u, 8u}) {
        pbfiler::GrepRequest request;
        request.root=folder;request.pattern="needle";request.name_filter="*.txt !exclude*";
        request.block_size=7;request.batch_size=2;request.worker_limit=workers;
        std::mutex mutex;
        std::condition_variable ready;
        std::size_t count=0;
        std::set<std::string> identities;
        bool done=false;
        pbfiler::GrepSummary summary;
        std::atomic<int> in_callback{0};
        std::atomic<bool> overlapped{false};
        grep.start(request, [&](auto, auto matches) {
            if (in_callback.fetch_add(1) != 0) overlapped=true;
            std::lock_guard lock(mutex);
            for (const auto &match : matches) {
                ++count;
                identities.insert(pbfiler::path::to_utf8(match.path) + ':' + std::to_string(match.line));
            }
            in_callback.fetch_sub(1);
        }, [&](auto, auto result) {
            { std::lock_guard lock(mutex);summary=std::move(result);done=true; }
            ready.notify_one();
        });
        std::unique_lock lock(mutex);
        check(ready.wait_for(lock,std::chrono::seconds(10),[&]{return done;}),"parallel grep timed out");
        check(!overlapped && count==390 && identities.size()==390,"parallel grep lost/duplicated matches or overlapped callbacks");
        check(summary.error.empty() && summary.files_scanned==130 && summary.files_matched==130 && summary.matches==390,
              "parallel grep summary differs from its results");
    }
    pbfiler::SearchEngine search;
    pbfiler::SearchRequest request;
    request.root=folder;request.name_filter=R"(^match-[0-9]*[02468]\.txt$)";
    request.content=R"(日本語\s+needle)";request.name_regular_expression=true;
    request.content_regular_expression=true;request.include_directories=false;
    std::mutex mutex;
    std::condition_variable ready;
    bool done=false;
    std::size_t hits=0;
    std::string failure;
    search.start(request,[&](auto,auto batch){std::lock_guard lock(mutex);hits+=batch.size();},
        [&](auto,auto error){ {std::lock_guard lock(mutex);failure=std::move(error);done=true;}ready.notify_one(); });
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock,std::chrono::seconds(10),[&]{return done;}),"reused regex matchers timed out");
    check(failure.empty() && hits==65,"reused regex matchers returned incorrect results");
}

void test_search_text_encodings(const std::filesystem::path &root)
{
    const auto folder = root / "content-encodings";
    std::filesystem::create_directory(folder);
    write_text(folder / "utf8.txt", "prefix 日本語 suffix");
    write_text(folder / "utf8-boundary.txt", std::string(65534, 'x') + "日本語");
    std::string little, big;
    for (int i = 0; i < 32765; ++i) { little += std::string("x\0", 2); big += std::string("\0x", 2); }
    little += std::string("\xe5\x65\x2c\x67\x9e\x8a", 6);
    big += std::string("\x65\xe5\x67\x2c\x8a\x9e", 6);
    write_text(folder / "utf16le.txt", std::string("\xff\xfe", 2) + little);
    write_text(folder / "utf16be.txt", std::string("\xfe\xff", 2) + big);
#if defined(_WIN32)
    write_text(folder / "shift-jis.txt", std::string(65534, 'x') + "\x93\xfa\x96\x7b\x8c\xea");
#endif
    write_text(folder / "unmatched.txt", "different text");
    pbfiler::SearchEngine search;
    pbfiler::SearchRequest request;
    request.root = folder; request.name_filter = "*.txt"; request.content = "日本語";
    std::mutex mutex; std::condition_variable ready; bool done = false;
    std::size_t count = 0; std::string final_error;
    search.start(request, [&](std::uint64_t, std::vector<pbfiler::FileEntry> entries) {
        std::lock_guard lock(mutex); count += entries.size();
    }, [&](std::uint64_t, std::string error) {
        { std::lock_guard lock(mutex); final_error = std::move(error); done = true; }
        ready.notify_one();
    });
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock, std::chrono::seconds(5), [&] { return done; }), "encoded text search timed out");
    check(final_error.empty(), "encoded text search returned an error");
#if defined(_WIN32)
    check(count == 5, "UTF8/UTF16/Shift-JIS or chunk-boundary content search failed");
#else
    check(count == 4, "UTF8/UTF16 or chunk-boundary content search failed");
#endif
}

void test_search_regular_expressions(const std::filesystem::path &root)
{
    const auto folder = root / "regex-search";
    std::filesystem::create_directory(folder);
    write_text(folder / "AAA_1.txt", "start\ncode=123\nend");
    write_text(folder / "AAA_11.TXT", std::string(65530, 'x') + "code=987654\n日本語");
    write_text(folder / "AAA_x.txt", "code=123");
    write_text(folder / "BBB_2.txt", "code=123");
    pbfiler::SearchEngine engine;
    pbfiler::SearchRequest request;
    request.root = folder; request.name_filter = R"(^AAA_\d+\.txt$)";
    request.content = R"(code=\d{3,6}$)";
    request.name_regular_expression = request.content_regular_expression = true;
    std::mutex mutex; std::condition_variable ready;
    const auto run = [&](const pbfiler::SearchRequest &query) {
        bool done = false; std::string error; std::size_t count = 0;
        engine.start(query, [&](std::uint64_t, std::vector<pbfiler::FileEntry> batch) {
            std::lock_guard lock(mutex); count += batch.size();
        }, [&](std::uint64_t, std::string value) {
            { std::lock_guard lock(mutex); done = true; error = std::move(value); } ready.notify_one();
        });
        std::unique_lock lock(mutex);
        check(ready.wait_for(lock, std::chrono::seconds(5), [&] { return done; }), "regex search timed out");
        return std::pair{count, error};
    };
    auto result = run(request);
    check(result.first == 2 && result.second.empty(), "name/content regex or chunk boundary search failed");
    request.content = R"(987654\n日本語)";
    result = run(request);
    check(result.first == 1 && result.second.empty(), "multiline unicode regex failed");
    request.name_filter = "[";
    check(!pbfiler::SearchEngine::validate(request).empty(), "invalid regex accepted");
    result = run(request);
    check(result.first == 0 && !result.second.empty(), "invalid regex failed to report an error");
    // Reuse the encoding fixture: regex must operate on decoded text.
    request.root = root / "content-encodings"; request.name_filter = R"(\.txt$)";
    request.content = "日.語";
    result = run(request);
#if defined(_WIN32)
    check(result.first == 5 && result.second.empty(), "regex UTF16/Shift-JIS decoding failed");
#else
    check(result.first == 4 && result.second.empty(), "regex UTF16 decoding failed");
#endif
    write_text(folder / "costly.txt", std::string(20000, 'a') + '!');
    request.root = folder; request.name_filter = "costly"; request.content = "^(a|aa)+$";
    result = run(request);
    check(result.first == 0 && result.second == "search.regex_limit", "pathological regex was not bounded");
}

struct DelayedDirectoryCallback {
    std::promise<void> entered;
    std::mutex mutex;
    std::condition_variable wake;
    bool released = false;
    std::atomic<bool> finished{false};
    void block() {
        entered.set_value();
        std::unique_lock lock(mutex);
        wake.wait_for(lock, std::chrono::seconds(3), [&] { return released; });
        finished.store(true);
    }
    void release() {
        { std::lock_guard lock(mutex); released = true; }
        wake.notify_all();
    }
};

void test_slow_scan_replacement(const std::filesystem::path &root)
{
    const auto slow = root / "slow-scan", next = root / "responsive-scan";
    std::filesystem::create_directories(slow);
    std::filesystem::create_directories(next);
    write_text(slow / "old.txt", "old");
    write_text(next / "current.txt", "current");
    auto gate = std::make_shared<DelayedDirectoryCallback>();
    auto started = gate->entered.get_future();
    auto obsolete_done = std::make_shared<std::atomic<bool>>(false);
    auto scanner = std::make_unique<pbfiler::ScanWorker>();
    scanner->scan(slow, {}, [gate](auto, auto) { gate->block(); },
        [obsolete_done](auto, auto) { obsolete_done->store(true); });
    check(started.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
        "slow scan did not start");
    auto completed = std::make_shared<std::promise<void>>();
    auto ready = completed->get_future();
    auto count = std::make_shared<std::atomic<std::size_t>>(0);
    scanner->scan(next, {}, [count](auto, auto entries) { count->fetch_add(entries.size()); },
        [completed](auto, auto) { completed->set_value(); });
    const bool replaced = ready.wait_for(std::chrono::milliseconds(800)) == std::future_status::ready;
    const auto before = std::chrono::steady_clock::now();
    scanner.reset();
    const auto elapsed = std::chrono::steady_clock::now() - before;
    gate->release();
    for (int i = 0; i < 100 && !gate->finished.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    check(replaced && count->load() == 1, "new scan waited for a blocked old directory");
    check(elapsed < std::chrono::milliseconds(500), "scan destruction waited for blocked I/O");
    check(!obsolete_done->load(), "obsolete scan reported completion after replacement");
}

void test_slow_watch_replacement(const std::filesystem::path &root)
{
    const auto slow = root / "slow-watch", next = root / "responsive-watch";
    std::filesystem::create_directories(slow);
    std::filesystem::create_directories(next);
    auto gate = std::make_shared<DelayedDirectoryCallback>();
    auto started = gate->entered.get_future();
    auto first = std::make_shared<std::atomic<bool>>(true);
    auto watcher = std::make_unique<pbfiler::FsWatcher>();
    pbfiler::FsWatchOptions options;
    options.polling_interval = std::chrono::milliseconds(50);
    watcher->watch(slow, options, [gate, first](auto, auto) {
        if (first->exchange(false)) gate->block();
    });
    for (int i = 0; i < 40 && started.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready; ++i) {
        write_text(slow / (std::to_string(i) + ".txt"), "event");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    check(started.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready,
        "delayed watcher callback did not start");
    auto delivered = std::make_shared<std::atomic<bool>>(false);
    const auto before = std::chrono::steady_clock::now();
    watcher->watch(next, options, [delivered](auto, auto) { delivered->store(true); });
    const auto elapsed = std::chrono::steady_clock::now() - before;
    for (int i = 0; i < 40 && !delivered->load(); ++i) {
        write_text(next / (std::to_string(i) + ".txt"), "new event");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    const auto closing = std::chrono::steady_clock::now();
    watcher.reset();
    const auto close_elapsed = std::chrono::steady_clock::now() - closing;
    gate->release();
    for (int i = 0; i < 100 && !gate->finished.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    check(elapsed < std::chrono::milliseconds(500), "watch switch joined a stalled session");
    check(delivered->load(), "new watch waited for the old directory");
    check(close_elapsed < std::chrono::milliseconds(500), "watch destruction waited for I/O");
}

void test_native_scan_metadata(const std::filesystem::path &root)
{
    const auto folder = root / "native-scan";
    std::filesystem::create_directory(folder);
    write_text(folder / "data.txt", "12345");
    std::filesystem::create_directory(folder / "child");
    std::error_code error;
    const auto entry = pbfiler::read_file_entry(folder / "data.txt", error);
    check(entry && !error && entry->size == 5 && !entry->directory, "native file metadata incorrect");
    check(entry->modified == std::filesystem::last_write_time(entry->path), "native timestamp epoch incorrect");
    pbfiler::ScanWorker scan; std::mutex mutex; std::condition_variable ready;
    bool done = false; std::string failure; std::vector<pbfiler::FileEntry> entries;
    scan.scan(folder, {}, [&](std::uint64_t, std::vector<pbfiler::FileEntry> batch) {
        std::lock_guard lock(mutex); entries.insert(entries.end(), batch.begin(), batch.end());
    }, [&](std::uint64_t, std::string value) {
        { std::lock_guard lock(mutex); failure = std::move(value); done = true; } ready.notify_one();
    });
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock, std::chrono::seconds(5), [&] { return done; }), "native scan timed out");
    check(failure.empty() && entries.size() == 2, "native scan lost files or folders");
    std::filesystem::path renamed;
    std::string rename_error;
    check(!pbfiler::FileOps::rename(folder / "data.txt", "child", renamed, rename_error)
        && rename_error == "file.exists", "inline rename collision was accepted");
#if defined(_WIN32)
    check(pbfiler::FileOps::rename(folder / "data.txt", "DATA.txt", renamed, rename_error)
        && std::filesystem::exists(renamed), "case-only rename failed");
#endif
}

void test_file_drop_decode(const std::filesystem::path &root)
{
    const auto source = std::filesystem::absolute(root / "drag-source");
    const auto destination = std::filesystem::absolute(root / "drag-destination");
    std::filesystem::create_directories(source);
    std::filesystem::create_directories(destination);

    pbfiler::platform::SlintFileDropInput input;
    input.native_paths = {source};
    input.destination = destination;
    input.proposed_effect = pbfiler::platform::FileDragEffect::Copy;
    input.allowed_effects = pbfiler::platform::FileDragEffect::Copy
        | pbfiler::platform::FileDragEffect::Move;
    const auto decoded = pbfiler::platform::decode_slint_file_drop(input);
    check(decoded.accepted() && decoded.paths.size() == 1
          && decoded.effect == pbfiler::platform::FileDragEffect::Copy,
          "native Slint file drop was not decoded");

    std::string error;
    check(!pbfiler::platform::validate_file_drop_destination(
              {source}, source / "nested", error)
          && !error.empty(),
          "recursive file drop was accepted");

    pbfiler::platform::SlintFileDropInput link_inside_source;
    link_inside_source.native_paths = {source};
    link_inside_source.destination = source / "nested";
    link_inside_source.proposed_effect =
        pbfiler::platform::FileDragEffect::Link;
    link_inside_source.allowed_effects =
        pbfiler::platform::FileDragEffect::Link;
    check(pbfiler::platform::decode_slint_file_drop(link_inside_source).accepted(),
          "safe shortcut drop inside a source folder was rejected");

    pbfiler::platform::SlintFileDropInput invalid;
    invalid.plain_text_utf8 = "relative-file.txt";
    invalid.destination = destination;
    invalid.fallback_effect = pbfiler::platform::FileDragEffect::Copy;
    check(!pbfiler::platform::decode_slint_file_drop(invalid).accepted(),
          "relative text drop was accepted");
}

void test_file_link_creation(const std::filesystem::path &root)
{
#if defined(_WIN32) || defined(__APPLE__)
    const auto source = root / "link-source.txt";
    const auto destination = root / "links";
    write_text(source, "link target");
    std::filesystem::create_directories(destination);
    const auto first = pbfiler::platform::create_file_links(
        {source}, destination);
    check(first.succeeded == 1 && first.failed == 0,
          "file link creation failed");
#if defined(_WIN32)
    check(std::filesystem::exists(destination / "link-source.txt.lnk"),
          "Windows shortcut was not created");
#else
    check(std::filesystem::is_symlink(destination / "link-source.txt.alias"),
          "macOS file link was not created");
#endif
    const auto second = pbfiler::platform::create_file_links(
        {source}, destination);
    check(second.succeeded == 1 && second.failed == 0,
          "colliding file link was not kept with a unique name");
#endif
}

void test_file_transfer_operations(const std::filesystem::path &root)
{
#if defined(_WIN32) || defined(__APPLE__)
    const auto copy_source = root / "copy-source.txt";
    const auto copy_destination = root / "copy-destination";
    write_text(copy_source, "copy");
    std::filesystem::create_directories(copy_destination);
    const auto copied = pbfiler::platform::shell_copy_or_move(
        {copy_source}, copy_destination,
        pbfiler::platform::ClipboardAction::Copy,
        pbfiler::platform::CollisionPolicy::KeepBoth);
    check(copied.succeeded == 1 && copied.failed == 0
          && std::filesystem::exists(copy_destination / copy_source.filename()),
          "native file copy failed");

    const auto kept = pbfiler::platform::shell_copy_or_move(
        {copy_source}, copy_destination,
        pbfiler::platform::ClipboardAction::Copy,
        pbfiler::platform::CollisionPolicy::KeepBoth);
    check(kept.succeeded == 1 && kept.failed == 0,
          "keep-both file copy failed");

    const auto in_place_source = root / "in-place-copy.txt";
    write_text(in_place_source, "duplicate me");
    const auto in_place = pbfiler::platform::shell_copy_or_move(
        {in_place_source}, root,
        pbfiler::platform::ClipboardAction::Copy,
        pbfiler::platform::CollisionPolicy::KeepBoth);
    std::size_t matching_copies = 0;
    bool explorer_style_copy_name = false;
    for (const auto &entry : std::filesystem::directory_iterator(root)) {
        const auto name = entry.path().filename().wstring();
        if (name.starts_with(L"in-place-copy")
            && entry.path().extension() == L".txt") {
            ++matching_copies;
            if (entry.path() != in_place_source
                && name.find(L" - ") != std::wstring::npos) {
                explorer_style_copy_name = true;
            }
        }
    }
    check(in_place.succeeded == 1 && in_place.failed == 0
          && matching_copies == 2,
          "same-folder keep-both copy did not create a Shell-named duplicate");
#if defined(_WIN32)
    check(explorer_style_copy_name,
          "same-folder copy did not use Explorer's localized copy-name form");
#endif

    const auto move_source = root / "move-source.txt";
    const auto move_destination = root / "move-destination";
    write_text(move_source, "move");
    std::filesystem::create_directories(move_destination);
    const auto moved = pbfiler::platform::shell_copy_or_move(
        {move_source}, move_destination,
        pbfiler::platform::ClipboardAction::Move,
        pbfiler::platform::CollisionPolicy::KeepBoth);
    check(moved.succeeded == 1 && moved.failed == 0
          && !std::filesystem::exists(move_source)
          && std::filesystem::exists(move_destination / move_source.filename()),
          "native file move failed");

    // Include a folder child with a matching leaf name: recursive callbacks
    // must not count it as a separately requested top-level file.
    const auto batch_root = root / "batch-transfer";
    const auto batch_destination = root / "batch-destination";
    std::filesystem::create_directories(batch_destination);
    std::filesystem::create_directories(batch_root / "nested");
    std::vector<std::filesystem::path> batch;
    for (int i = 0; i < 64; ++i) {
        const auto item = batch_root / (std::to_string(i) + ".txt");
        write_text(item, "batch");
        batch.push_back(item);
    }
    write_text(batch_root / "nested" / "0.txt", "nested");
    batch.push_back(batch_root / "nested");
    pbfiler::platform::OperationProgress final_progress;
    const auto batch_result = pbfiler::platform::shell_copy_or_move(
        batch, batch_destination, pbfiler::platform::ClipboardAction::Copy,
        pbfiler::platform::CollisionPolicy::KeepBoth,
        {{}, [&](const auto &value) { final_progress = value; }});
    check(batch_result.succeeded == batch.size() && batch_result.failed == 0,
          "batch transfer counted recursive children as top-level items");
    check(final_progress.total_items == batch.size()
          && final_progress.completed_items == batch.size(),
          "throttled progress lost final batch counters");
    check(std::filesystem::exists(batch_destination / "nested" / "0.txt"),
          "batch transfer lost recursive content");

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto stopped = pbfiler::platform::shell_copy_or_move(
        {copy_source}, move_destination,
        pbfiler::platform::ClipboardAction::Copy,
        pbfiler::platform::CollisionPolicy::KeepBoth,
        {cancelled.get_token(), {}});
    check(stopped.cancelled && stopped.succeeded == 0,
          "pre-cancelled file transfer was executed");
#endif
}

} // namespace

int main()
{
    const auto root = make_root();
    try {
        test_directory_sizes(root);
        test_rename(root);
        test_rename_pcre2(root);
        test_grep(root);
        test_thumbnail_worker(root);
        test_file_icon_cache();
        test_macro_registry(root);
        test_lua_engine();
        test_quickjs_engine();
        test_parallel_search(root);
        test_parallel_grep(root);
        test_search_text_encodings(root);
        test_search_regular_expressions(root);
        test_native_scan_metadata(root);
        test_slow_scan_replacement(root);
        test_slow_watch_replacement(root);
        test_fs_watcher(root);
        test_file_drop_decode(root);
        test_file_link_creation(root);
        test_file_transfer_operations(root);
        std::error_code error;
        std::filesystem::remove_all(root, error);
        std::cout << "All pbFiler advanced tests passed\n";
        return 0;
    } catch (const std::exception &exception) {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        std::cerr << "Advanced test failure: " << exception.what() << '\n';
        return 1;
    }
}
