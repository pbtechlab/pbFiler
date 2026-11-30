#include "core/bookmark_exchange.h"
#include "core/path.h"
#include "platform/platform_actions.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <fstream>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#endif

namespace pbfiler::bookmarks {
namespace {
constexpr std::size_t max_items = 4096;
constexpr std::size_t max_bytes = 16 * 1024 * 1024;
[[noreturn]] void invalid() { throw std::runtime_error("bookmark.invalid_file"); }

void utf8(std::string &out, unsigned cp)
{
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) {
        out += static_cast<char>(0xc0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 63));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xe0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 63));
        out += static_cast<char>(0x80 | (cp & 63));
    } else {
        out += static_cast<char>(0xf0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 63));
        out += static_cast<char>(0x80 | ((cp >> 6) & 63));
        out += static_cast<char>(0x80 | (cp & 63));
    }
}

std::string decode(std::string_view bytes)
{
    if (bytes.size() > max_bytes) invalid();
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
    if (bytes.starts_with("\xff\xfe") || bytes.starts_with("\xfe\xff")) {
        const bool little = bytes.starts_with("\xff\xfe");
        bytes.remove_prefix(2);
        if (bytes.size() % 2) invalid();
        auto unit = [&](std::size_t i) -> unsigned {
            auto a = static_cast<unsigned char>(bytes[i]);
            auto b = static_cast<unsigned char>(bytes[i + 1]);
            return little ? a | (b << 8) : (a << 8) | b;
        };
        std::string out;
        for (std::size_t i = 0; i < bytes.size(); i += 2) {
            unsigned cp = unit(i);
            if (cp >= 0xd800 && cp <= 0xdbff) {
                if (i + 3 >= bytes.size()) invalid();
                const auto low = unit(i + 2);
                if (low < 0xdc00 || low > 0xdfff) invalid();
                cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
                i += 2;
            } else if (cp >= 0xdc00 && cp <= 0xdfff) invalid();
            if (!cp) invalid();
            utf8(out, cp);
        }
        return out;
    }
    if (bytes.find('\0') != std::string_view::npos) invalid();
#if defined(_WIN32)
    if (!bytes.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            bytes.data(), static_cast<int>(bytes.size()), nullptr, 0)) {
        const auto count = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS,
            bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
        if (!count) invalid();
        std::wstring text(count, L'\0');
        MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, bytes.data(),
            static_cast<int>(bytes.size()), text.data(), count);
        return path::to_utf8(std::filesystem::path(text));
    }
#endif
    return std::string(bytes);
}

void validate(const std::vector<BookmarkSettings> &items)
{
    if (items.size() > max_items) invalid();
    std::unordered_map<std::string, const BookmarkSettings *> ids;
    for (const auto &b : items) {
        if (b.id.empty() || !ids.emplace(b.id, &b).second
            || (b.kind != "item" && b.kind != "folder" && b.kind != "file"
                && b.kind != "group" && b.kind != "separator")
            || (b.kind != "group" && b.kind != "separator" && b.path.empty())) invalid();
        for (const auto *value : {&b.id, &b.parent_id, &b.title, &b.path, &b.icon, &b.arguments}) {
            if (value->find('\0') != std::string::npos) invalid();
        }
    }
    for (const auto &b : items) {
        auto parent = b.parent_id;
        std::unordered_set<std::string> visited{b.id};
        while (!parent.empty()) {
            const auto found = ids.find(parent);
            if (found == ids.end() || found->second->kind != "group"
                || !visited.insert(parent).second || visited.size() > 128) invalid();
            parent = found->second->parent_id;
        }
    }
}

std::string pidl_path(const std::string &hex, std::chrono::milliseconds timeout)
{
#if defined(_WIN32)
    if (hex.size() < 4 || hex.size() % 2 || hex.size() > 131072) return {};
    std::vector<unsigned char> bytes;
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const auto a = digit(hex[i]), b = digit(hex[i + 1]);
        if (a < 0 || b < 0) return {};
        bytes.push_back(static_cast<unsigned char>((a << 4) | b));
    }
    std::size_t offset = 0;
    for (;;) {
        if (offset + 2 > bytes.size()) return {};
        const unsigned length = bytes[offset] | (bytes[offset + 1] << 8);
        if (!length) { if (offset + 2 != bytes.size()) return {}; break; }
        if (length < 2 || length > bytes.size() - offset) return {};
        offset += length;
    }
    if (timeout <= std::chrono::milliseconds::zero()) return {};
    // A foreign Shell extension/network provider can block inside name lookup.
    // Keep at most one such native call alive, and never wait for it indefinitely.
    static const auto busy = std::make_shared<std::atomic_bool>(false);
    if (busy->exchange(true)) return {};
    struct Resolution {
        std::mutex mutex;
        std::condition_variable ready;
        bool done = false;
        std::string path;
    };
    const auto resolution = std::make_shared<Resolution>();
    try {
        std::thread([bytes = std::move(bytes), resolution, slot = busy] {
            const auto apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            PWSTR name = nullptr;
            std::string result;
            try {
                if (SUCCEEDED(SHGetNameFromIDList(reinterpret_cast<PCIDLIST_ABSOLUTE>(bytes.data()),
                        SIGDN_DESKTOPABSOLUTEPARSING, &name)))
                    result = path::to_utf8(std::filesystem::path(name));
            } catch (...) { }
            CoTaskMemFree(name);
            if (SUCCEEDED(apartment)) CoUninitialize();
            {
                std::lock_guard lock(resolution->mutex);
                resolution->path = std::move(result);
                resolution->done = true;
            }
            slot->store(false);
            resolution->ready.notify_one();
        }).detach();
    } catch (...) { busy->store(false); return {}; }
    std::unique_lock lock(resolution->mutex);
    if (!resolution->ready.wait_for(lock, timeout, [&] { return resolution->done; })) return {};
    return resolution->path;
#else
    (void)hex; (void)timeout;
    return {};
#endif
}

std::string trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r");
    if (first == value.npos) return {};
    const auto last = value.find_last_not_of(" \t\r");
    return std::string(value.substr(first, last - first + 1));
}

// Commas inside quoted paths/names are data. Backslashes remain literal;
// doubled quotes are the text format's quote escape.
std::vector<std::string> fields(std::string_view line)
{
    std::vector<std::string> out;
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                field += '"'; ++i;
            } else quoted = !quoted;
        } else if (c == ',' && !quoted) {
            out.push_back(trim(field)); field.clear();
        } else field += c;
    }
    if (quoted) invalid();
    out.push_back(trim(field));
    return out;
}

ImportResult parse_hidemaru(const std::string &text)
{
    ImportResult result;
    const auto resolve_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::istringstream input(text);
    std::string line;
    std::vector<std::string> groups;
    std::size_t previous_depth = 0;
    bool previous_group = false;
    while (std::getline(input, line)) {
        if (trim(line).empty()) continue;
        std::size_t depth = 0;
        while (depth < line.size() && line[depth] == '\t') ++depth;
        if (depth > 127 || depth > groups.size()
            || (depth > previous_depth && !previous_group)) invalid();
        groups.resize(depth);
        auto values = fields(std::string_view(line).substr(depth));
        if (values.empty()) invalid();
        BookmarkSettings b;
        b.id = "hfc-" + std::to_string(result.items.size() + 1);
        b.path = values[0];
        b.title = b.path;
        b.parent_id = groups.empty() ? "" : groups.back();
        std::string idlist;
        for (std::size_t i = 1; i < values.size(); ++i) {
            const auto &field = values[i];
            const auto eq = field.find('=');
            const auto key = trim(field.substr(0, eq));
            const auto value = eq == field.npos ? "" : field.substr(eq + 1);
            if (key == "name") b.title = value;
            else if (key == "path" && !value.empty()) b.path = value;
            else if (key == "idlist") idlist = value;
            else if (key == "group") b.kind = "group";
            else if (key == "separator") b.kind = "separator";
        }
        if (b.kind == "group") { b.path.clear(); groups.push_back(b.id); }
        else if (b.kind != "separator" && b.path.empty() && !idlist.empty()) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                resolve_deadline - std::chrono::steady_clock::now());
            b.path = pidl_path(idlist, std::min(remaining, std::chrono::milliseconds(750)));
        }
        previous_depth = depth;
        previous_group = b.kind == "group";
        if (b.kind != "group" && b.kind != "separator" && b.path.empty()) {
            ++result.skipped; continue;
        }
        if (b.kind == "item" && (b.path.starts_with("js:") || b.path.starts_with("vbs:")
                || b.path.starts_with("command:"))) { ++result.skipped; continue; }
        result.items.push_back(std::move(b));
        if (result.items.size() > max_items) invalid();
    }
    if (result.items.empty() && result.skipped == 0) invalid();
    validate(result.items);
    return result;
}
} // namespace

ImportResult parse(std::string_view bytes, bool hidemaru)
{
    const auto text = decode(bytes);
    if (hidemaru) return parse_hidemaru(text);
    try {
        auto document = nlohmann::json::parse(text);
        if (document.is_object()) {
            if (document.value("format", "") != "pbFiler.bookmarks"
                || document.at("version") != 1) invalid();
            document = document.at("bookmarks");
        }
        if (!document.is_array() || document.size() > max_items) invalid();
        ImportResult result;
        for (const auto &item : document) {
            if (!item.is_object()) invalid();
            BookmarkSettings b;
            b.id = item.value("id", ""); b.title = item.value("title", "");
            b.path = item.value("path", ""); b.parent_id = item.value("parentId", "");
            b.kind = item.value("kind", "item"); b.icon = item.value("icon", "");
            b.arguments = item.value("arguments", "");
            b.run_as_administrator = item.value("runAsAdministrator", false);
            b.show_name = item.value("showName", true);
            result.items.push_back(std::move(b));
        }
        validate(result.items);
        return result;
    } catch (const nlohmann::json::exception &) { invalid(); }
}

ImportResult load(const std::filesystem::path &file)
{
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("bookmark.read_failed");
    const auto size = input.tellg();
    if (size < 0 || size > static_cast<std::streamoff>(max_bytes)) invalid();
    std::string bytes(static_cast<std::size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(bytes.data(), size)) throw std::runtime_error("bookmark.read_failed");
    auto extension = path::to_utf8(file.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return parse(bytes, extension == ".hfcbook");
}

std::string serialize(const std::vector<BookmarkSettings> &items)
{
    validate(items);
    nlohmann::json list = nlohmann::json::array();
    for (const auto &b : items) list.push_back({{"id", b.id}, {"title", b.title},
        {"path", b.path}, {"parentId", b.parent_id}, {"kind", b.kind}, {"icon", b.icon},
        {"arguments", b.arguments}, {"runAsAdministrator", b.run_as_administrator},
        {"showName", b.show_name}});
    return nlohmann::json({{"format", "pbFiler.bookmarks"}, {"version", 1},
        {"bookmarks", list}}).dump(2) + "\n";
}

bool save(const std::filesystem::path &file,
          const std::vector<BookmarkSettings> &items, std::string &error)
{
    std::filesystem::path temporary;
    try {
        const auto text = serialize(items);
        static std::atomic<unsigned> sequence{0};
        temporary = file;
        temporary += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
            + "-" + std::to_string(++sequence);
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(text.data(), static_cast<std::streamsize>(text.size()));
            output.close();
            if (!output) throw std::runtime_error("bookmark.write_failed");
        }
        if (!platform::atomic_replace(temporary, file, error)) {
            throw std::runtime_error("bookmark.write_failed");
        }
        error.clear(); return true;
    } catch (const std::exception &exception) {
        if (!temporary.empty()) { std::error_code ignored; std::filesystem::remove(temporary, ignored); }
        error = exception.what(); return false;
    }
}

std::vector<BookmarkSettings> append(const std::vector<BookmarkSettings> &existing,
                                    const std::vector<BookmarkSettings> &imported)
{
    validate(imported);
    if (existing.size() + imported.size() > max_items) invalid();
    std::unordered_set<std::string> used;
    for (const auto &b : existing) used.insert(b.id);
    std::unordered_map<std::string, std::string> remap;
    std::size_t sequence = 0;
    for (const auto &b : imported) {
        std::string id;
        do { id = "imported-" + std::to_string(++sequence); } while (used.contains(id));
        used.insert(id); remap.emplace(b.id, id);
    }
    auto result = existing;
    for (auto b : imported) {
        b.id = remap.at(b.id);
        if (!b.parent_id.empty()) b.parent_id = remap.at(b.parent_id);
        result.push_back(std::move(b));
    }
    return result;
}
} // namespace pbfiler::bookmarks
