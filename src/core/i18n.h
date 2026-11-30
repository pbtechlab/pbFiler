#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pbfiler {

class I18n {
public:
    explicit I18n(std::vector<std::filesystem::path> search_directories);
    bool load(std::string language, std::string &error);
    std::string text(std::string_view key) const;
    std::string format(std::string_view key, const std::vector<std::string> &args) const;
    const std::string &language() const { return language_; }
    const std::filesystem::path &source() const { return source_; }

private:
    bool read(const std::string &language,
              std::unordered_map<std::string, std::string> &target,
              std::filesystem::path &source, std::string &error) const;

    std::vector<std::filesystem::path> search_directories_;
    std::unordered_map<std::string, std::string> strings_;
    std::unordered_map<std::string, std::string> english_;
    std::string language_ = "ja";
    std::filesystem::path source_;
};

} // namespace pbfiler
