#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pbfiler::script {

class ExecutionControl;

struct Value;
using ValueArray = std::vector<Value>;
using ValueObject = std::map<std::string, Value, std::less<>>;

// The single data representation exposed to every language binding. Paths and
// all other strings are UTF-8 at this boundary.
struct Value {
    using Storage = std::variant<std::monostate, bool, std::int64_t, double,
                                 std::string, ValueArray, ValueObject>;

    Storage data;

    Value() = default;
    Value(std::nullptr_t) : data(std::monostate{}) {}
    Value(bool value) : data(value) {}
    Value(std::int64_t value) : data(value) {}
    Value(double value) : data(value) {}
    Value(const char *value) : data(std::string(value ? value : "")) {}
    Value(std::string value) : data(std::move(value)) {}
    Value(ValueArray value) : data(std::move(value)) {}
    Value(ValueObject value) : data(std::move(value)) {}

    bool is_null() const noexcept;
    const Value *find(std::string_view key) const noexcept;
};

using ObjectId = std::uint64_t;

struct ActionResult {
    bool success = false;
    Value value;
    std::string error;

    static ActionResult ok(Value value = {});
    static ActionResult failure(std::string error);
};

enum class PaneSplit { None, Horizontal, Vertical };
enum class SortDirection { Ascending, Descending };

struct FileRecord {
    std::string path;
    std::string name;
    std::string extension;
    bool directory = false;
    std::uint64_t size = 0;
    std::int64_t modified_unix_ms = 0;
    ValueObject attributes;
};

struct SortSpec {
    std::string column = "name";
    SortDirection direction = SortDirection::Ascending;
    bool folders_first = true;
};

struct CustomColumn {
    std::string id;
    std::string title;
    std::string value_type = "string";
    int preferred_width = 120;
};

struct FsProgress {
    std::uint64_t completed_items = 0;
    std::uint64_t total_items = 0;
    std::uint64_t completed_bytes = 0;
    std::uint64_t total_bytes = 0;
    std::string current_path;
};

using ProgressCallback = std::function<void(const FsProgress &)>;

class AppObject {
public:
    virtual ~AppObject() = default;
    virtual std::string version() const = 0;
    virtual ActionResult execute_command(std::string_view command,
                                         const ValueObject &arguments,
                                         const ExecutionControl &control) = 0;
    virtual void request_exit() = 0;
};

// PaneObject and TabObject are collection facades. ObjectId values are stable
// for the lifetime of the corresponding pane/tab and never encode a path.
class PaneObject {
public:
    virtual ~PaneObject() = default;
    virtual std::vector<ObjectId> ids() const = 0;
    virtual std::optional<ObjectId> focused() const = 0;
    virtual ActionResult create(std::optional<ObjectId> split_from,
                                PaneSplit split) = 0;
    virtual ActionResult close(ObjectId pane) = 0;
    virtual ActionResult focus(ObjectId pane) = 0;
};

class TabObject {
public:
    virtual ~TabObject() = default;
    virtual std::vector<ObjectId> ids(ObjectId pane) const = 0;
    virtual std::optional<ObjectId> active(ObjectId pane) const = 0;
    virtual ActionResult open(ObjectId pane, std::string_view path,
                              bool activate) = 0;
    virtual ActionResult close(ObjectId tab) = 0;
    virtual ActionResult activate(ObjectId tab) = 0;
    virtual ActionResult move(ObjectId tab, ObjectId destination_pane,
                              std::size_t destination_index) = 0;
    virtual std::optional<std::string> path(ObjectId tab) const = 0;
    virtual ActionResult navigate(ObjectId tab, std::string_view path) = 0;
};

class FileListObject {
public:
    virtual ~FileListObject() = default;
    virtual std::vector<FileRecord> entries(ObjectId tab) const = 0;
    virtual std::vector<std::string> selected_paths(ObjectId tab) const = 0;
    virtual ActionResult select(ObjectId tab,
                                const std::vector<std::string> &paths,
                                bool replace) = 0;
    virtual SortSpec sort(ObjectId tab) const = 0;
    virtual ActionResult set_sort(ObjectId tab, const SortSpec &sort) = 0;
    virtual std::string filter(ObjectId tab) const = 0;
    virtual ActionResult set_filter(ObjectId tab, std::string_view filter) = 0;
    virtual ActionResult add_custom_column(const CustomColumn &column) = 0;
    virtual ActionResult set_custom_column_values(
        ObjectId tab, std::string_view column,
        const std::map<std::string, Value, std::less<>> &values_by_path) = 0;
};

class FsObject {
public:
    virtual ~FsObject() = default;
    virtual bool exists(std::string_view path) const = 0;
    virtual std::optional<FileRecord> stat(std::string_view path) const = 0;
    virtual ActionResult copy(const std::vector<std::string> &sources,
                              std::string_view destination,
                              const ValueObject &options,
                              const ProgressCallback &progress,
                              const ExecutionControl &control) = 0;
    virtual ActionResult move(const std::vector<std::string> &sources,
                              std::string_view destination,
                              const ValueObject &options,
                              const ProgressCallback &progress,
                              const ExecutionControl &control) = 0;
    virtual ActionResult remove(const std::vector<std::string> &paths,
                                const ValueObject &options,
                                const ProgressCallback &progress,
                                const ExecutionControl &control) = 0;
    virtual ActionResult create_directory(std::string_view path) = 0;
    virtual ActionResult write_text(std::string_view path,
                                    std::string_view utf8,
                                    bool overwrite) = 0;
    virtual ActionResult set_attributes(std::string_view path,
                                        const ValueObject &attributes) = 0;
};

class UIObject {
public:
    virtual ~UIObject() = default;
    virtual void message(std::string_view title, std::string_view text) = 0;
    virtual std::optional<std::string> input(std::string_view title,
                                             std::string_view prompt,
                                             std::string_view initial) = 0;
    virtual std::optional<std::size_t> choose(
        std::string_view title, const std::vector<std::string> &items,
        std::optional<std::size_t> initial) = 0;
    virtual ObjectId begin_progress(std::string_view title,
                                    bool cancellable) = 0;
    virtual bool update_progress(ObjectId progress, const FsProgress &value) = 0;
    virtual void end_progress(ObjectId progress) = 0;
    virtual void set_status(std::string_view text) = 0;
    virtual void toast(std::string_view text) = 0;
};

class ConfigObject {
public:
    virtual ~ConfigObject() = default;
    virtual Value get(std::string_view key) const = 0;
    virtual ActionResult set(std::string_view key, Value value) = 0;
    virtual ActionResult erase(std::string_view key) = 0;
    virtual ActionResult save() = 0;
    virtual std::string active_theme() const = 0;
    virtual ActionResult set_active_theme(std::string_view id) = 0;
};

enum class EventKind {
    AppStarted,
    AppExiting,
    FolderChanged,
    SelectionChanged,
    ActiveTabChanged,
};

struct EventPayload {
    EventKind kind = EventKind::AppStarted;
    std::optional<ObjectId> pane;
    std::optional<ObjectId> tab;
    ValueObject data;
};

using EventCallback = std::function<void(const EventPayload &)>;

class EventObject {
public:
    virtual ~EventObject() = default;
    virtual ObjectId subscribe(EventKind kind, EventCallback callback) = 0;
    virtual void unsubscribe(ObjectId subscription) = 0;
};

struct ObjectServices {
    std::shared_ptr<AppObject> app;
    std::shared_ptr<PaneObject> pane;
    std::shared_ptr<TabObject> tab;
    std::shared_ptr<FileListObject> file_list;
    std::shared_ptr<FsObject> fs;
    std::shared_ptr<UIObject> ui;
    std::shared_ptr<ConfigObject> config;
    std::shared_ptr<EventObject> event;
};

class ObjectModel {
public:
    explicit ObjectModel(ObjectServices services);

    const ObjectServices &services() const noexcept { return services_; }
    bool complete() const noexcept;
    std::vector<std::string> missing_services() const;

private:
    ObjectServices services_;
};

} // namespace pbfiler::script
