#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pbfiler {
enum class IconCollection { Material, OpenMoji };

struct BundledIconEntry {
    std::string id;
    std::string name;
    std::string category;
    std::string variant;
    std::string search_terms;
    std::filesystem::path file;
};

class BundledIconCatalog {
public:
    explicit BundledIconCatalog(IconCollection collection = IconCollection::Material)
        : collection_(collection) {}
    void load(const std::filesystem::path &directory,
        const std::filesystem::path &images_directory = {}, bool require_files = true);
    const std::vector<BundledIconEntry> &entries() const { return entries_; }
    const BundledIconEntry *find(std::string_view reference) const;
    std::vector<const BundledIconEntry *> filter(std::string_view query,
        std::string_view category, std::string_view variant, bool descending) const;
    static bool is_reference(std::string_view value) {
        return value.starts_with("material:") || value.starts_with("openmoji:");
    }
    std::string reference(std::string_view id) const { return std::string(prefix()) + std::string(id); }
private:
    std::string_view prefix() const {
        return collection_ == IconCollection::Material ? "material:" : "openmoji:";
    }
    IconCollection collection_;
    std::vector<BundledIconEntry> entries_;
};
} // namespace pbfiler
