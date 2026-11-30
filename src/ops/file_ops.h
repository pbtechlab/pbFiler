#pragma once

#include "platform/platform_actions.h"

#include <filesystem>
#include <string>
#include <vector>

namespace pbfiler {

class FileOps {
public:
    static bool create_folder(const std::filesystem::path &parent,
                              std::string_view preferred_name,
                              std::filesystem::path &created,
                              std::string &error);
    static bool create_text_file(const std::filesystem::path &parent,
                                 std::string_view preferred_name,
                                 std::filesystem::path &created,
                                 std::string &error);
    static bool rename(const std::filesystem::path &source,
                       std::string_view new_name,
                       std::filesystem::path &result,
                       std::string &error, std::error_code *cause = nullptr);
    static platform::OperationResult paste(const std::filesystem::path &destination,
                                            platform::CollisionPolicy collisions);
    static platform::OperationResult paste(const std::filesystem::path &destination,
                                            platform::CollisionPolicy collisions,
                                            const platform::OperationControl &control);
    static platform::OperationResult paste(const std::vector<std::filesystem::path> &sources,
                                            platform::ClipboardAction action,
                                            const std::filesystem::path &destination,
                                            platform::CollisionPolicy collisions,
                                            const platform::OperationControl &control);
    static platform::OperationResult trash(const std::vector<std::filesystem::path> &targets);
    static platform::OperationResult trash(const std::vector<std::filesystem::path> &targets,
                                            const platform::OperationControl &control);

    static bool valid_filename(std::string_view name);
};

} // namespace pbfiler
