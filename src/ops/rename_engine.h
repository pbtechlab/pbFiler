#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace pbfiler {

struct RenameRequest {
    std::vector<std::filesystem::path> sources;
    std::string expression;
    std::string replacement;
    bool case_sensitive = true;
    bool first_match_only = false;
};

enum class RenamePreviewStatus {
    Ready,
    Unchanged,
    SourceMissing,
    DuplicateSource,
    NestedSource,
    InvalidName,
    Collision
};

struct RenamePreviewItem {
    std::filesystem::path source;
    std::filesystem::path target;
    std::string original_name;
    std::string proposed_name;
    RenamePreviewStatus status = RenamePreviewStatus::Ready;
    std::string error;
};

struct RenamePreview {
    RenameRequest request;
    std::vector<RenamePreviewItem> items;
    std::string error;
    std::string detail;

    std::size_t ready_count() const;
    bool executable() const;
};

struct RenameExecutionOptions {
    // The normal UI should leave this false. When true, entries rejected by the
    // preview are skipped while independent valid entries are still renamed.
    bool allow_partial = false;
};

enum class RenameOutcome {
    Renamed,
    Unchanged,
    Rejected,
    Failed,
    RolledBack,
    NotAttempted
};

struct RenameResultItem {
    std::filesystem::path source;
    std::filesystem::path target;
    std::filesystem::path final_path;
    RenameOutcome outcome = RenameOutcome::NotAttempted;
    std::string error;
    std::error_code cause;
};

struct RenameExecutionResult {
    std::vector<RenameResultItem> items;
    std::size_t requested = 0;
    std::size_t completed = 0;
    std::size_t unchanged = 0;
    std::size_t rejected = 0;
    std::size_t failed = 0;
    std::size_t rolled_back = 0;
    std::size_t not_attempted = 0;
    bool success = false;
    bool partial = false;
    std::string error;
};

class RenameEngine {
public:
    // Uses PCRE2 in UTF/UCP mode. Replacement captures use $0/$1/...;
    // the legacy whole-match spelling $& remains accepted.
    static RenamePreview preview(RenameRequest request);

    // Rebuilds the preview from approved.request immediately before touching
    // the filesystem so stale collision and source checks are not trusted.
    static RenameExecutionResult execute(
        const RenamePreview &approved,
        RenameExecutionOptions options = {});
};

} // namespace pbfiler
