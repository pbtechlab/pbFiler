#include "core/i18n.h"

#include <fstream>
#include <nlohmann/json.hpp>

namespace pbfiler {

I18n::I18n(std::vector<std::filesystem::path> search_directories)
    : search_directories_(std::move(search_directories))
{
}

bool I18n::read(const std::string &language,
                std::unordered_map<std::string, std::string> &target,
                std::filesystem::path &source, std::string &error) const
{
    for (const auto &directory : search_directories_) {
        const auto candidate = directory / (language + ".json");
        if (!std::filesystem::is_regular_file(candidate)) {
            continue;
        }
        try {
            std::ifstream input(candidate, std::ios::binary);
            const auto root = nlohmann::json::parse(input);
            const auto &items = root.at("strings");
            target.clear();
            for (auto it = items.begin(); it != items.end(); ++it) {
                if (it.value().is_string()) {
                    target[it.key()] = it.value().get<std::string>();
                }
            }
            source = candidate;
            return true;
        } catch (const std::exception &exception) {
            error = exception.what();
            return false;
        }
    }
    error = "language file not found: " + language;
    return false;
}

bool I18n::load(std::string language, std::string &error)
{
    error.clear();
    std::filesystem::path english_source;
    std::string ignored;
    read("en", english_, english_source, ignored);
    std::unordered_map<std::string, std::string> loaded;
    std::filesystem::path loaded_source;
    if (!read(language, loaded, loaded_source, error)) {
        if (language == "en" || !read("en", loaded, loaded_source, error)) {
            return false;
        }
        language = "en";
    }
    language_ = std::move(language);
    strings_ = std::move(loaded);
    source_ = std::move(loaded_source);
    return true;
}

std::string I18n::text(std::string_view key) const
{
    if (const auto found = strings_.find(std::string(key)); found != strings_.end()) {
        return found->second;
    }
    if (const auto found = english_.find(std::string(key)); found != english_.end()) {
        return found->second;
    }
    return std::string(key);
}

std::string I18n::format(std::string_view key, const std::vector<std::string> &args) const
{
    auto result = text(key);
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto marker = "{" + std::to_string(i) + "}";
        for (std::size_t at = 0; (at = result.find(marker, at)) != std::string::npos;) {
            result.replace(at, marker.size(), args[i]);
            at += args[i].size();
        }
    }
    return result;
}

} // namespace pbfiler
