#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace pbfiler {

struct ThemeData {
    std::string id = "light";
    std::string name = "Light";
    std::string author;
    std::string appearance = "light";
    std::unordered_map<std::string, std::string> colors;
    std::unordered_map<std::string, double> metrics;
    std::unordered_map<std::string, std::string> fonts;
    std::vector<std::string> warnings;
    std::filesystem::path source;
};

class ThemeLoader {
public:
    explicit ThemeLoader(std::vector<std::filesystem::path> search_directories);
    ThemeData load(std::string id) const;
    std::vector<ThemeData> enumerate() const;

    static double contrast_ratio(std::string_view first, std::string_view second);

private:
    ThemeData load_recursive(const std::string &id, std::vector<std::string> &stack) const;
    std::filesystem::path find(const std::string &id) const;
    std::vector<std::filesystem::path> search_directories_;
};

} // namespace pbfiler
