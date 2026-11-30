#include "core/bundled_icon_catalog.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace pbfiler {
namespace {
std::string lower(std::string_view value)
{
    std::string result(value);
    for (auto &ch : result) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return result;
}
}
void BundledIconCatalog::load(const std::filesystem::path &directory,
    const std::filesystem::path &images_directory, bool require_files)
{
    const auto file = directory / "catalog.json";
    if (std::filesystem::file_size(file) > 8 * 1024 * 1024)
        throw std::runtime_error("Icon catalog is too large");
    std::ifstream input(file, std::ios::binary);
    const auto data = nlohmann::json::parse(input);
    const auto &icons = data.at("icons");
    if (!icons.is_array() || icons.empty() || icons.size() > 32768)
        throw std::runtime_error("Invalid icon catalog");
    std::vector<BundledIconEntry> entries;
    std::unordered_set<std::string> seen;
    for (const auto &icon : icons) {
        BundledIconEntry entry;
        entry.id = icon.at("id").get<std::string>();
        if (entry.id.empty() || !std::all_of(entry.id.begin(), entry.id.end(), [](unsigned char ch) {
                return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
            }) || entry.id == "." || entry.id == ".." || !seen.insert(entry.id).second)
            throw std::runtime_error("Invalid icon identifier");
        entry.name = icon.at("name").get<std::string>();
        entry.category = icon.at("category").get<std::string>();
        entry.variant = icon.at("variant").get<std::string>();
        entry.search_terms = icon.value("search", std::string{});
        const auto relative = "icons/" + entry.id + ".svg";
        const bool valid_metadata = collection_ == IconCollection::Material
            ? (entry.category == "files" || entry.category == "folders")
                && (entry.variant == "standard" || entry.variant == "light"
                    || entry.variant == "open" || entry.variant == "clone")
            : (entry.variant == "color" || entry.variant == "black")
                && !entry.category.empty()
                && std::all_of(entry.category.begin(), entry.category.end(), [](unsigned char ch) {
                    return (ch >= 'a' && ch <= 'z') || ch == '-';
                });
        if (icon.at("file") != relative || !valid_metadata)
            throw std::runtime_error("Invalid icon metadata");
        entry.file = (images_directory.empty() ? directory : images_directory) / std::filesystem::u8path(relative);
        if (require_files && !std::filesystem::is_regular_file(entry.file))
            throw std::runtime_error("An icon library image is missing");
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return a.name == b.name ? a.id < b.id : a.name < b.name;
    });
    entries_ = std::move(entries);
}
const BundledIconEntry *BundledIconCatalog::find(std::string_view reference) const
{
    if (!reference.starts_with(prefix())) return nullptr;
    reference.remove_prefix(prefix().size());
    const auto found = std::find_if(entries_.begin(), entries_.end(), [&](const auto &entry) {
        return entry.id == reference;
    });
    return found == entries_.end() ? nullptr : &*found;
}
std::vector<const BundledIconEntry *> BundledIconCatalog::filter(std::string_view query,
    std::string_view category, std::string_view variant, bool descending) const
{
    const auto needle = lower(query);
    std::vector<const BundledIconEntry *> result;
    for (const auto &entry : entries_) {
        if (!category.empty() && entry.category != category) continue;
        if (!variant.empty() && entry.variant != variant) continue;
        if (!needle.empty() && lower(entry.name).find(needle) == std::string::npos
            && lower(entry.search_terms).find(needle) == std::string::npos) continue;
        result.push_back(&entry);
    }
    if (descending) std::reverse(result.begin(), result.end());
    return result;
}
} // namespace pbfiler
