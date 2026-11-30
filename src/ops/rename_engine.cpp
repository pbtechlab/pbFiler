#include "ops/rename_engine.h"

#include "core/path.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string_view>
#include <system_error>

namespace pbfiler {
namespace {

enum class PathPresence { Missing, Present, Unknown };

constexpr std::uint32_t maximum_variable_lookbehind = 255;

struct Pcre2CodeDeleter {
    void operator()(pcre2_code *value) const noexcept
    {
        pcre2_code_free(value);
    }
};

struct Pcre2CompileContextDeleter {
    void operator()(pcre2_compile_context *value) const noexcept
    {
        pcre2_compile_context_free(value);
    }
};

using Pcre2Code = std::unique_ptr<pcre2_code, Pcre2CodeDeleter>;
using Pcre2CompileContext =
    std::unique_ptr<pcre2_compile_context, Pcre2CompileContextDeleter>;

std::string pcre2_error_text(int error_code)
{
    std::array<PCRE2_UCHAR, 256> buffer{};
    const auto length = pcre2_get_error_message(
        error_code, buffer.data(), static_cast<PCRE2_SIZE>(buffer.size()));
    if (length >= 0) {
        return std::string(reinterpret_cast<const char *>(buffer.data()),
                           static_cast<std::size_t>(length));
    }
    return "error code " + std::to_string(error_code);
}

std::string pcre2_failure_detail(std::string_view phase, int error_code,
                                 PCRE2_SIZE offset = PCRE2_UNSET)
{
    std::string detail = "PCRE2 ";
    detail.append(phase);
    detail.append(" error");
    if (offset != PCRE2_UNSET) {
        detail.append(" at byte ");
        detail.append(std::to_string(static_cast<std::size_t>(offset)));
    }
    detail.append(": ");
    detail.append(pcre2_error_text(error_code));
    detail.append(" (");
    detail.append(std::to_string(error_code));
    detail.push_back(')');
    return detail;
}

Pcre2Code compile_expression(const RenameRequest &request, std::string &detail)
{
    Pcre2CompileContext context(pcre2_compile_context_create(nullptr));
    if (!context) {
        detail = "PCRE2 compile context allocation failed";
        return {};
    }
    const auto context_status = pcre2_set_max_varlookbehind(
        context.get(), maximum_variable_lookbehind);
    if (context_status != 0) {
        detail = pcre2_failure_detail("configuration", context_status);
        return {};
    }

    int error_code = 0;
    PCRE2_SIZE error_offset = 0;
    std::uint32_t options = PCRE2_UTF | PCRE2_UCP;
    if (!request.case_sensitive) {
        options |= PCRE2_CASELESS;
    }
    auto *compiled = pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(request.expression.data()),
        static_cast<PCRE2_SIZE>(request.expression.size()), options,
        &error_code, &error_offset, context.get());
    if (!compiled) {
        detail = pcre2_failure_detail("compile", error_code, error_offset);
    }
    return Pcre2Code(compiled);
}

// PCRE2 accepts $&, but normalizing it to $0 makes the retained std::regex
// compatibility explicit while preserving an escaped dollar written as $$.
std::string normalize_replacement(std::string_view replacement)
{
    std::string normalized;
    normalized.reserve(replacement.size());
    for (std::size_t index = 0; index < replacement.size();) {
        if (replacement[index] == '$' && index + 1 < replacement.size()) {
            if (replacement[index + 1] == '$') {
                normalized.append("$$");
                index += 2;
                continue;
            }
            if (replacement[index + 1] == '&') {
                normalized.append("$0");
                index += 2;
                continue;
            }
        }
        normalized.push_back(replacement[index]);
        ++index;
    }
    return normalized;
}

struct SubstitutionResult {
    std::string value;
    std::string detail;
};

SubstitutionResult substitute_name(const pcre2_code *expression,
                                   std::string_view subject,
                                   std::string_view replacement,
                                   bool first_match_only)
{
    const auto subject_data = reinterpret_cast<PCRE2_SPTR>(subject.data());
    const auto replacement_data = reinterpret_cast<PCRE2_SPTR>(replacement.data());
    std::uint32_t options = PCRE2_SUBSTITUTE_OVERFLOW_LENGTH
        | PCRE2_SUBSTITUTE_UNSET_EMPTY;
    if (!first_match_only) {
        options |= PCRE2_SUBSTITUTE_GLOBAL;
    }

    PCRE2_SIZE required = 0;
    auto status = pcre2_substitute(
        expression, subject_data, static_cast<PCRE2_SIZE>(subject.size()), 0,
        options, nullptr, nullptr, replacement_data,
        static_cast<PCRE2_SIZE>(replacement.size()), nullptr, &required);
    if (status < 0 && status != PCRE2_ERROR_NOMEMORY) {
        return {{}, pcre2_failure_detail("substitute", status, required)};
    }
    if (required == PCRE2_UNSET) {
        return {{}, "PCRE2 substitute error: output length is unavailable"};
    }

    std::vector<PCRE2_UCHAR> output(
        std::max<PCRE2_SIZE>(required, static_cast<PCRE2_SIZE>(1)));
    for (int attempt = 0; attempt < 2; ++attempt) {
        PCRE2_SIZE available = static_cast<PCRE2_SIZE>(output.size());
        status = pcre2_substitute(
            expression, subject_data, static_cast<PCRE2_SIZE>(subject.size()), 0,
            options, nullptr, nullptr, replacement_data,
            static_cast<PCRE2_SIZE>(replacement.size()), output.data(), &available);
        if (status >= 0) {
            return {std::string(reinterpret_cast<const char *>(output.data()),
                                static_cast<std::size_t>(available)), {}};
        }
        if (status == PCRE2_ERROR_NOMEMORY
            && available != PCRE2_UNSET && available > output.size()) {
            output.resize(static_cast<std::size_t>(available));
            continue;
        }
        return {{}, pcre2_failure_detail("substitute", status, available)};
    }
    return {{}, "PCRE2 substitute error: output size changed repeatedly"};
}

PathPresence path_presence(const std::filesystem::path &value)
{
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path::for_io(value), error);
    if (error) {
        return error == std::errc::no_such_file_or_directory
            ? PathPresence::Missing : PathPresence::Unknown;
    }
    return status.type() == std::filesystem::file_type::not_found
        ? PathPresence::Missing : PathPresence::Present;
}

bool valid_utf8(std::string_view text)
{
    for (std::size_t index = 0; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7f) {
            ++index;
            continue;
        }
        std::size_t continuation = 0;
        std::uint32_t codepoint = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            continuation = 1;
            codepoint = first & 0x1f;
        } else if (first >= 0xe0 && first <= 0xef) {
            continuation = 2;
            codepoint = first & 0x0f;
        } else if (first >= 0xf0 && first <= 0xf4) {
            continuation = 3;
            codepoint = first & 0x07;
        } else {
            return false;
        }
        if (index + continuation >= text.size()) {
            return false;
        }
        for (std::size_t offset = 1; offset <= continuation; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xc0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if ((continuation == 2 && codepoint < 0x800)
            || (continuation == 3 && codepoint < 0x10000)
            || (codepoint >= 0xd800 && codepoint <= 0xdfff)
            || codepoint > 0x10ffff) {
            return false;
        }
        index += continuation + 1;
    }
    return true;
}

bool valid_rename_name(std::string_view name)
{
    static constexpr std::string_view forbidden = "<>:\"/\\|?*";
    if (name.empty() || name == "." || name == ".."
        || name.find_first_of(forbidden) != std::string_view::npos
        || name.back() == ' ' || name.back() == '.'
        || !valid_utf8(name) || path::is_reserved_device_name(name)) {
        return false;
    }
    return std::none_of(name.begin(), name.end(), [](unsigned char ch) {
        return ch == 0 || ch < 0x20;
    });
}

bool same_path(const std::filesystem::path &left, const std::filesystem::path &right)
{
    return path::equivalent_lexical(left, right);
}

bool strict_descendant(const std::filesystem::path &candidate,
                       const std::filesystem::path &parent)
{
    return !same_path(candidate, parent)
        && path::is_same_or_descendant(candidate, parent);
}

void reject(RenamePreviewItem &item, RenamePreviewStatus status, std::string error)
{
    item.status = status;
    item.error = std::move(error);
}

void recount(RenameExecutionResult &result)
{
    result.completed = 0;
    result.unchanged = 0;
    result.rejected = 0;
    result.failed = 0;
    result.rolled_back = 0;
    result.not_attempted = 0;
    for (const auto &item : result.items) {
        switch (item.outcome) {
        case RenameOutcome::Renamed: ++result.completed; break;
        case RenameOutcome::Unchanged: ++result.unchanged; break;
        case RenameOutcome::Rejected: ++result.rejected; break;
        case RenameOutcome::Failed: ++result.failed; break;
        case RenameOutcome::RolledBack: ++result.rolled_back; break;
        case RenameOutcome::NotAttempted: ++result.not_attempted; break;
        }
    }
    result.success = result.failed == 0 && result.rejected == 0
        && result.rolled_back == 0 && result.not_attempted == 0;
    result.partial = result.completed > 0 && !result.success;
}

std::filesystem::path temporary_path_for(
    const std::filesystem::path &source,
    std::size_t item_index,
    const std::vector<std::filesystem::path> &reserved)
{
    static std::atomic<std::uint64_t> sequence{0};
    const auto token = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    for (std::size_t attempt = 0; attempt < 10000; ++attempt) {
        const auto name = ".pbfiler-rename-" + std::to_string(token) + "-"
            + std::to_string(item_index) + "-" + std::to_string(attempt) + ".tmp";
        const auto candidate = source.parent_path() / path::from_utf8(name);
        if (path_presence(candidate) != PathPresence::Missing) {
            continue;
        }
        const bool reserved_collision = std::any_of(
            reserved.begin(), reserved.end(), [&](const auto &value) {
                return same_path(candidate, value);
            });
        if (!reserved_collision) {
            return candidate;
        }
    }
    return {};
}

} // namespace

std::size_t RenamePreview::ready_count() const
{
    return static_cast<std::size_t>(std::count_if(items.begin(), items.end(), [](const auto &item) {
        return item.status == RenamePreviewStatus::Ready;
    }));
}

bool RenamePreview::executable() const
{
    return error.empty() && ready_count() > 0
        && std::all_of(items.begin(), items.end(), [](const auto &item) {
            return item.status == RenamePreviewStatus::Ready
                || item.status == RenamePreviewStatus::Unchanged;
        });
}

RenamePreview RenameEngine::preview(RenameRequest request)
{
    RenamePreview result;
    result.request = std::move(request);
    if (result.request.sources.empty()) {
        result.error = "rename.no_sources";
        return result;
    }

    auto expression = compile_expression(result.request, result.detail);
    if (!expression) {
        result.error = "rename.regex_invalid";
        return result;
    }

    result.items.reserve(result.request.sources.size());
    const auto replacement = normalize_replacement(result.request.replacement);
    for (const auto &source : result.request.sources) {
        RenamePreviewItem item;
        item.source = path::normalize(source);
        item.original_name = path::to_utf8(item.source.filename());
        const auto presence = path_presence(item.source);
        if (presence != PathPresence::Present) {
            reject(item, RenamePreviewStatus::SourceMissing,
                   presence == PathPresence::Missing
                       ? "rename.source_missing" : "rename.source_unavailable");
            result.items.push_back(std::move(item));
            continue;
        }
        auto substituted = substitute_name(expression.get(), item.original_name,
                                           replacement,
                                           result.request.first_match_only);
        if (!substituted.detail.empty()) {
            result.error = "rename.regex_invalid";
            result.detail = std::move(substituted.detail);
            result.items.clear();
            return result;
        }
        item.proposed_name = std::move(substituted.value);
        if (item.proposed_name == item.original_name) {
            item.target = item.source;
            item.status = RenamePreviewStatus::Unchanged;
        } else if (!valid_rename_name(item.proposed_name)) {
            reject(item, RenamePreviewStatus::InvalidName, "rename.invalid_name");
        } else {
            item.target = item.source.parent_path() / path::from_utf8(item.proposed_name);
        }
        result.items.push_back(std::move(item));
    }

    for (std::size_t left = 0; left < result.items.size(); ++left) {
        for (std::size_t right = left + 1; right < result.items.size(); ++right) {
            if (same_path(result.items[left].source, result.items[right].source)) {
                reject(result.items[left], RenamePreviewStatus::DuplicateSource,
                       "rename.duplicate_source");
                reject(result.items[right], RenamePreviewStatus::DuplicateSource,
                       "rename.duplicate_source");
            }
        }
    }

    for (std::size_t left = 0; left < result.items.size(); ++left) {
        if (result.items[left].status != RenamePreviewStatus::Ready) {
            continue;
        }
        for (std::size_t right = left + 1; right < result.items.size(); ++right) {
            if (result.items[right].status != RenamePreviewStatus::Ready) {
                continue;
            }
            if (strict_descendant(result.items[left].source, result.items[right].source)
                || strict_descendant(result.items[right].source, result.items[left].source)) {
                reject(result.items[left], RenamePreviewStatus::NestedSource,
                       "rename.nested_sources");
                reject(result.items[right], RenamePreviewStatus::NestedSource,
                       "rename.nested_sources");
                break;
            }
        }
    }

    for (std::size_t left = 0; left < result.items.size(); ++left) {
        if (result.items[left].status != RenamePreviewStatus::Ready) {
            continue;
        }
        for (std::size_t right = left + 1; right < result.items.size(); ++right) {
            if (result.items[right].status == RenamePreviewStatus::Ready
                && same_path(result.items[left].target, result.items[right].target)) {
                reject(result.items[left], RenamePreviewStatus::Collision,
                       "rename.target_duplicate");
                reject(result.items[right], RenamePreviewStatus::Collision,
                       "rename.target_duplicate");
            }
        }
    }

    // A target occupied by another selected source is safe only if that source
    // is itself still scheduled to move. Repeat because one rejected dependency
    // can make another target unavailable.
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t index = 0; index < result.items.size(); ++index) {
            auto &item = result.items[index];
            if (item.status != RenamePreviewStatus::Ready) {
                continue;
            }
            const auto presence = path_presence(item.target);
            if (presence == PathPresence::Missing) {
                continue;
            }
            if (same_path(item.target, item.source)) {
                continue; // Includes case-only renames on case-insensitive filesystems.
            }
            auto occupant = result.items.size();
            for (std::size_t candidate = 0; candidate < result.items.size(); ++candidate) {
                if (same_path(result.items[candidate].source, item.target)) {
                    occupant = candidate;
                    break;
                }
            }
            if (presence == PathPresence::Present && occupant < result.items.size()
                && result.items[occupant].status == RenamePreviewStatus::Ready) {
                continue;
            }
            reject(item, RenamePreviewStatus::Collision,
                   presence == PathPresence::Unknown
                       ? "rename.target_unavailable" : "rename.target_exists");
            changed = true;
        }
    }
    return result;
}

RenameExecutionResult RenameEngine::execute(
    const RenamePreview &approved,
    RenameExecutionOptions options)
{
    const auto current = preview(approved.request);
    RenameExecutionResult result;
    result.requested = current.request.sources.size();

    if (!current.error.empty()) {
        result.error = current.error;
        result.items.reserve(current.request.sources.size());
        for (const auto &source : current.request.sources) {
            result.items.push_back({source, {}, source, RenameOutcome::Rejected, current.error});
        }
        recount(result);
        return result;
    }

    result.items.reserve(current.items.size());
    std::vector<std::size_t> ready;
    for (std::size_t index = 0; index < current.items.size(); ++index) {
        const auto &item = current.items[index];
        RenameResultItem execution;
        execution.source = item.source;
        execution.target = item.target;
        execution.final_path = item.source;
        if (item.status == RenamePreviewStatus::Ready) {
            execution.outcome = RenameOutcome::NotAttempted;
            ready.push_back(index);
        } else if (item.status == RenamePreviewStatus::Unchanged) {
            execution.outcome = RenameOutcome::Unchanged;
        } else {
            execution.outcome = RenameOutcome::Rejected;
            execution.error = item.error;
        }
        result.items.push_back(std::move(execution));
    }

    const bool has_rejected = std::any_of(result.items.begin(), result.items.end(), [](const auto &item) {
        return item.outcome == RenameOutcome::Rejected;
    });
    if (has_rejected && !options.allow_partial) {
        for (auto &item : result.items) {
            if (item.outcome == RenameOutcome::NotAttempted) {
                item.error = "rename.preview_blocked";
            }
        }
        result.error = "rename.preview_blocked";
        recount(result);
        return result;
    }
    if (ready.empty()) {
        recount(result);
        return result;
    }

    struct Stage {
        std::size_t item = 0;
        std::filesystem::path source;
        std::filesystem::path target;
        std::filesystem::path temporary;
        bool at_temporary = false;
        bool at_target = false;
    };
    std::vector<Stage> stages;
    stages.reserve(ready.size());
    std::vector<std::filesystem::path> reserved;
    reserved.reserve(ready.size() * 3);
    for (const auto index : ready) {
        reserved.push_back(result.items[index].source);
        reserved.push_back(result.items[index].target);
    }
    for (const auto index : ready) {
        auto temporary = temporary_path_for(result.items[index].source, index, reserved);
        if (temporary.empty()) {
            result.items[index].outcome = RenameOutcome::Failed;
            result.items[index].error = "rename.temp_name_failed";
            for (auto &item : result.items) {
                if (item.outcome == RenameOutcome::NotAttempted && item.error.empty()) {
                    item.error = "rename.not_attempted";
                }
            }
            result.error = "rename.temp_name_failed";
            recount(result);
            return result;
        }
        reserved.push_back(temporary);
        stages.push_back({index, result.items[index].source,
                          result.items[index].target, std::move(temporary)});
    }

    for (std::size_t stage_index = 0; stage_index < stages.size(); ++stage_index) {
        auto &stage = stages[stage_index];
        const auto error = path::rename_no_replace(stage.source, stage.temporary);
        if (!error) {
            stage.at_temporary = true;
            continue;
        }

        auto &failed = result.items[stage.item];
        failed.outcome = RenameOutcome::Failed;
        failed.error = error.message();
        failed.cause = error;
        for (std::size_t rollback = stage_index; rollback-- > 0;) {
            auto &previous = stages[rollback];
            if (!previous.at_temporary) {
                continue;
            }
            const auto rollback_error = path::rename_no_replace(previous.temporary, previous.source);
            auto &item = result.items[previous.item];
            if (rollback_error) {
                item.outcome = RenameOutcome::Failed;
                item.final_path = previous.temporary;
                item.error = "rename.rollback_failed: " + rollback_error.message();
            } else {
                previous.at_temporary = false;
                item.outcome = RenameOutcome::RolledBack;
                item.final_path = previous.source;
            }
        }
        for (std::size_t remaining = stage_index + 1; remaining < stages.size(); ++remaining) {
            result.items[stages[remaining].item].error = "rename.not_attempted";
        }
        result.error = "rename.stage_failed";
        recount(result);
        return result;
    }

    for (std::size_t stage_index = 0; stage_index < stages.size(); ++stage_index) {
        auto &stage = stages[stage_index];
        const auto error = path::rename_no_replace(stage.temporary, stage.target);
        if (!error) {
            stage.at_temporary = false;
            stage.at_target = true;
            continue;
        }

        auto &failed_commit = result.items[stage.item];
        failed_commit.outcome = RenameOutcome::Failed;
        failed_commit.error = error.message();
        failed_commit.cause = error;

        // First put committed targets back into their now-empty temporary
        // slots. This vacates every original source before restoring sources.
        for (std::size_t rollback = stage_index; rollback-- > 0;) {
            auto &committed = stages[rollback];
            if (!committed.at_target) {
                continue;
            }
            const auto rollback_error = path::rename_no_replace(committed.target, committed.temporary);
            if (rollback_error) {
                auto &item = result.items[committed.item];
                item.outcome = RenameOutcome::Renamed;
                item.final_path = committed.target;
                item.error = "rename.rollback_failed: " + rollback_error.message();
            } else {
                committed.at_target = false;
                committed.at_temporary = true;
            }
        }
        for (std::size_t rollback = stages.size(); rollback-- > 0;) {
            auto &staged = stages[rollback];
            if (!staged.at_temporary) {
                continue;
            }
            const auto rollback_error = path::rename_no_replace(staged.temporary, staged.source);
            auto &item = result.items[staged.item];
            if (rollback_error) {
                item.outcome = RenameOutcome::Failed;
                item.final_path = staged.temporary;
                item.error = "rename.rollback_failed: " + rollback_error.message();
            } else {
                staged.at_temporary = false;
                item.final_path = staged.source;
                if (staged.item != stage.item) {
                    item.outcome = RenameOutcome::RolledBack;
                    item.error.clear();
                }
            }
        }
        result.error = "rename.commit_failed";
        recount(result);
        return result;
    }

    for (const auto &stage : stages) {
        auto &item = result.items[stage.item];
        item.outcome = RenameOutcome::Renamed;
        item.final_path = stage.target;
        item.error.clear();
    }
    recount(result);
    return result;
}

} // namespace pbfiler
