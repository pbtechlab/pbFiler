#include "script/engine_lua.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pbfiler::script {
namespace {

constexpr int hook_instruction_count = 1000;
constexpr int maximum_value_depth = 64;

class LuaPanic final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::string lua_string(lua_State *state, int index)
{
    std::size_t size = 0;
    const char *value = lua_tolstring(state, index, &size);
    return value ? std::string(value, size) : std::string("unknown Lua error");
}

std::string path_utf8(const std::filesystem::path &path)
{
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char *>(encoded.data()), encoded.size()};
}

class LuaEngine final : public ScriptEngine {
public:
    LuaEngine() = default;
    ~LuaEngine() override { close_state(); }

    void initialize(const ObjectModel &objects,
                    const ExecutionControl &control) override
    {
        if (state_) {
            return;
        }
        control.throw_if_interrupted();
        lua_State *created = luaL_newstate();
        if (!created) {
            throw std::runtime_error("Lua could not allocate a VM");
        }
        state_ = created;
        objects_ = &objects;
        *static_cast<LuaEngine **>(lua_getextraspace(state_)) = this;
        lua_atpanic(state_, &LuaEngine::panic);
        lua_sethook(state_, &LuaEngine::instruction_hook,
                    LUA_MASKCOUNT, hook_instruction_count);
        ActiveControl active(*this, control);
        try {
            luaL_openlibs(state_);
            control.throw_if_interrupted();
            restrict_standard_libraries();
            install_object_model();
            control.throw_if_interrupted();
        } catch (const LuaPanic &panic_error) {
            const std::string message = panic_error.what();
            close_state();
            objects_ = nullptr;
            throw std::runtime_error("Lua panic during initialization: " + message);
        } catch (...) {
            close_state();
            objects_ = nullptr;
            throw;
        }
    }

    Value execute(const ScriptInvocation &invocation,
                  const ExecutionControl &control) override
    {
        if (!state_ || !objects_) {
            throw std::runtime_error("Lua engine is not initialized");
        }
        if (invocation.language != ScriptLanguage::Lua) {
            throw std::runtime_error("Lua engine received a non-Lua invocation");
        }
        control.throw_if_interrupted();
        ActiveControl active(*this, control);
        try {
            return execute_chunk(invocation, control);
        } catch (const LuaPanic &panic_error) {
            const std::string message = panic_error.what();
            close_state();
            throw std::runtime_error("Lua panic: " + message);
        }
    }

    void request_cancel() override
    {
        interrupt_requested_.store(true, std::memory_order_release);
    }

private:
    class ActiveControl {
    public:
        ActiveControl(LuaEngine &engine, const ExecutionControl &control)
            : engine_(engine)
        {
            engine_.interrupt_requested_.store(false, std::memory_order_release);
            engine_.active_control_ = &control;
        }
        ~ActiveControl()
        {
            engine_.active_control_ = nullptr;
            engine_.interrupt_requested_.store(false, std::memory_order_release);
        }

    private:
        LuaEngine &engine_;
    };

    static LuaEngine &engine(lua_State *state)
    {
        auto *value = *static_cast<LuaEngine **>(lua_getextraspace(state));
        if (!value) {
            throw std::runtime_error("Lua host context is unavailable");
        }
        return *value;
    }

    const ExecutionControl &control() const
    {
        if (!active_control_) {
            throw std::runtime_error("Lua execution context is unavailable");
        }
        return *active_control_;
    }

    const ObjectServices &services() const
    {
        if (!objects_) {
            throw std::runtime_error("Lua object model is unavailable");
        }
        return objects_->services();
    }

    template <typename Service>
    static Service &require_service(const std::shared_ptr<Service> &service,
                                    const char *name)
    {
        if (!service) {
            throw std::runtime_error(std::string(name) + " service is unavailable");
        }
        return *service;
    }

    static int panic(lua_State *state)
    {
        throw LuaPanic(lua_string(state, -1));
    }

    static void instruction_hook(lua_State *state, lua_Debug *)
    {
        auto *host = *static_cast<LuaEngine **>(lua_getextraspace(state));
        if (!host) {
            luaL_error(state, "Lua host context was lost");
            return;
        }
        const auto *control = host->active_control_;
        if (host->interrupt_requested_.load(std::memory_order_acquire)
            || (control && control->interrupted())) {
            luaL_error(state, control && control->timed_out()
                ? "script execution timed out" : "script execution cancelled");
        }
    }

    template <int (*Function)(lua_State *)>
    static int guarded(lua_State *state)
    {
        try {
            return Function(state);
        } catch (const ScriptInterrupted &interrupted) {
            lua_pushstring(state,
                interrupted.reason() == InterruptionReason::TimedOut
                    ? "script execution timed out" : "script execution cancelled");
        } catch (const std::exception &exception) {
            lua_pushstring(state, exception.what());
        } catch (...) {
            lua_pushliteral(state, "unknown C++ exception in Lua binding");
        }
        return lua_error(state);
    }

    static std::string require_string(lua_State *state, int index,
                                      const char *name)
    {
        if (lua_type(state, index) != LUA_TSTRING) {
            throw std::runtime_error(std::string(name) + " must be a string");
        }
        std::size_t size = 0;
        const char *value = lua_tolstring(state, index, &size);
        return std::string(value, size);
    }

    static bool optional_boolean(lua_State *state, int index, bool fallback)
    {
        if (index > lua_gettop(state) || lua_isnil(state, index)) {
            return fallback;
        }
        if (lua_type(state, index) != LUA_TBOOLEAN) {
            throw std::runtime_error("expected a boolean");
        }
        return lua_toboolean(state, index) != 0;
    }

    static ObjectId require_id(lua_State *state, int index, const char *name)
    {
        if (!lua_isinteger(state, index)) {
            throw std::runtime_error(std::string(name) + " must be an integer id");
        }
        const auto value = lua_tointeger(state, index);
        if (value < 0) {
            throw std::runtime_error(std::string(name) + " cannot be negative");
        }
        return static_cast<ObjectId>(value);
    }

    static std::optional<ObjectId> optional_id(lua_State *state, int index)
    {
        if (index > lua_gettop(state) || lua_isnil(state, index)) {
            return std::nullopt;
        }
        return require_id(state, index, "id");
    }

    static void push_id(lua_State *state, ObjectId value)
    {
        if (value > static_cast<ObjectId>(std::numeric_limits<lua_Integer>::max())) {
            throw std::runtime_error("object id exceeds Lua integer range");
        }
        lua_pushinteger(state, static_cast<lua_Integer>(value));
    }

    static Value value_from_lua(lua_State *state, int index)
    {
        std::set<const void *> active_tables;
        return value_from_lua(state, index, 0, active_tables);
    }

    static Value value_from_lua(lua_State *state, int index, int depth,
                                std::set<const void *> &active_tables)
    {
        if (depth > maximum_value_depth) {
            throw std::runtime_error("Lua value nesting exceeds the limit");
        }
        if (!lua_checkstack(state, 4)) {
            throw std::runtime_error("Lua stack exhausted while converting a value");
        }
        index = lua_absindex(state, index);
        switch (lua_type(state, index)) {
        case LUA_TNIL:
            return {};
        case LUA_TBOOLEAN:
            return Value(lua_toboolean(state, index) != 0);
        case LUA_TNUMBER:
            if (lua_isinteger(state, index)) {
                return Value(static_cast<std::int64_t>(lua_tointeger(state, index)));
            } else {
                const double value = static_cast<double>(lua_tonumber(state, index));
                if (!std::isfinite(value)) {
                    throw std::runtime_error("non-finite Lua numbers are unsupported");
                }
                return Value(value);
            }
        case LUA_TSTRING:
            return Value(require_string(state, index, "value"));
        case LUA_TTABLE:
            break;
        default:
            throw std::runtime_error("Lua value cannot be converted to the object model");
        }

        const void *identity = lua_topointer(state, index);
        if (!active_tables.insert(identity).second) {
            throw std::runtime_error("cyclic Lua tables are unsupported");
        }
        struct RemoveActive {
            std::set<const void *> &values;
            const void *identity;
            ~RemoveActive() { values.erase(identity); }
        } remove_active{active_tables, identity};

        bool has_integer_keys = false;
        bool has_string_keys = false;
        std::size_t integer_count = 0;
        std::size_t largest_index = 0;
        lua_pushnil(state);
        while (lua_next(state, index) != 0) {
            if (lua_isinteger(state, -2)) {
                const auto key = lua_tointeger(state, -2);
                if (key <= 0
                    || static_cast<unsigned long long>(key)
                        > std::numeric_limits<std::size_t>::max()) {
                    lua_pop(state, 1);
                    throw std::runtime_error(
                        "Lua array indices must be positive integers");
                }
                has_integer_keys = true;
                ++integer_count;
                largest_index = std::max(largest_index,
                    static_cast<std::size_t>(key));
            } else if (lua_type(state, -2) == LUA_TSTRING) {
                has_string_keys = true;
            } else {
                lua_pop(state, 1);
                throw std::runtime_error(
                    "Lua object keys must be strings or array indices");
            }
            lua_pop(state, 1);
        }
        if (has_integer_keys && has_string_keys) {
            throw std::runtime_error("mixed Lua array/object tables are unsupported");
        }
        if (has_integer_keys) {
            if (integer_count != largest_index) {
                throw std::runtime_error("sparse Lua arrays are unsupported");
            }
            ValueArray result;
            result.reserve(largest_index);
            for (std::size_t item = 1; item <= largest_index; ++item) {
                lua_rawgeti(state, index, static_cast<lua_Integer>(item));
                result.push_back(value_from_lua(
                    state, -1, depth + 1, active_tables));
                lua_pop(state, 1);
            }
            return Value(std::move(result));
        }

        ValueObject result;
        lua_pushnil(state);
        while (lua_next(state, index) != 0) {
            const auto key = require_string(state, -2, "object key");
            result.emplace(key, value_from_lua(
                state, -1, depth + 1, active_tables));
            lua_pop(state, 1);
        }
        return Value(std::move(result));
    }

    static void push_value(lua_State *state, const Value &value, int depth = 0)
    {
        if (depth > maximum_value_depth) {
            throw std::runtime_error("object-model value nesting exceeds the limit");
        }
        if (!lua_checkstack(state, 4)) {
            throw std::runtime_error("Lua stack exhausted while pushing a value");
        }
        if (std::holds_alternative<std::monostate>(value.data)) {
            lua_pushnil(state);
        } else if (const auto boolean = std::get_if<bool>(&value.data)) {
            lua_pushboolean(state, *boolean);
        } else if (const auto integer = std::get_if<std::int64_t>(&value.data)) {
            static_assert(std::numeric_limits<lua_Integer>::is_signed);
            if (static_cast<std::intmax_t>(*integer)
                    < static_cast<std::intmax_t>(
                        std::numeric_limits<lua_Integer>::min())
                || static_cast<std::intmax_t>(*integer)
                    > static_cast<std::intmax_t>(
                        std::numeric_limits<lua_Integer>::max())) {
                throw std::runtime_error("Value integer exceeds Lua integer range");
            }
            lua_pushinteger(state, static_cast<lua_Integer>(*integer));
        } else if (const auto number = std::get_if<double>(&value.data)) {
            if (!std::isfinite(*number)) {
                throw std::runtime_error(
                    "non-finite object-model numbers are unsupported");
            }
            lua_pushnumber(state, static_cast<lua_Number>(*number));
        } else if (const auto text = std::get_if<std::string>(&value.data)) {
            lua_pushlstring(state, text->data(), text->size());
        } else if (const auto array = std::get_if<ValueArray>(&value.data)) {
            lua_createtable(state,
                static_cast<int>(std::min<std::size_t>(array->size(), INT_MAX)), 0);
            for (std::size_t index = 0; index < array->size(); ++index) {
                push_value(state, (*array)[index], depth + 1);
                lua_rawseti(state, -2, static_cast<lua_Integer>(index + 1));
            }
        } else if (const auto object = std::get_if<ValueObject>(&value.data)) {
            lua_createtable(state, 0,
                static_cast<int>(std::min<std::size_t>(object->size(), INT_MAX)));
            for (const auto &[key, object_value] : *object) {
                lua_pushlstring(state, key.data(), key.size());
                push_value(state, object_value, depth + 1);
                lua_rawset(state, -3);
            }
        }
    }

    static Value file_record_value(const FileRecord &record)
    {
        ValueObject value;
        value.emplace("path", record.path);
        value.emplace("name", record.name);
        value.emplace("extension", record.extension);
        value.emplace("directory", record.directory);
        value.emplace("size", record.size
                <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
            ? Value(static_cast<std::int64_t>(record.size))
            : Value(static_cast<double>(record.size)));
        value.emplace("modifiedUnixMs", record.modified_unix_ms);
        value.emplace("attributes", record.attributes);
        return Value(std::move(value));
    }

    static Value id_array(const std::vector<ObjectId> &ids)
    {
        ValueArray result;
        result.reserve(ids.size());
        for (const auto id : ids) {
            if (id > static_cast<ObjectId>(std::numeric_limits<std::int64_t>::max())) {
                throw std::runtime_error("object id exceeds Value integer range");
            }
            result.emplace_back(static_cast<std::int64_t>(id));
        }
        return Value(std::move(result));
    }

    static Value string_array(const std::vector<std::string> &values)
    {
        ValueArray result;
        result.reserve(values.size());
        for (const auto &value : values) {
            result.emplace_back(value);
        }
        return Value(std::move(result));
    }

    static ValueObject optional_object(lua_State *state, int index)
    {
        if (index > lua_gettop(state) || lua_isnil(state, index)) {
            return {};
        }
        auto value = value_from_lua(state, index);
        auto *object = std::get_if<ValueObject>(&value.data);
        if (!object) {
            throw std::runtime_error("options must be an object table");
        }
        return std::move(*object);
    }

    static std::vector<std::string> require_string_array(
        lua_State *state, int index, const char *name)
    {
        auto value = value_from_lua(state, index);
        if (const auto *empty = std::get_if<ValueObject>(&value.data);
            empty && empty->empty()) {
            return {};
        }
        const auto *array = std::get_if<ValueArray>(&value.data);
        if (!array) {
            throw std::runtime_error(std::string(name) + " must be an array");
        }
        std::vector<std::string> result;
        result.reserve(array->size());
        for (const auto &item : *array) {
            const auto *text = std::get_if<std::string>(&item.data);
            if (!text) {
                throw std::runtime_error(
                    std::string(name) + " must contain only strings");
            }
            result.push_back(*text);
        }
        return result;
    }

    static int return_action(lua_State *state, ActionResult result)
    {
        if (!result.success) {
            lua_pushnil(state);
            lua_pushlstring(state, result.error.data(), result.error.size());
            return 2;
        }
        if (result.value.is_null()) {
            lua_pushboolean(state, 1);
        } else {
            push_value(state, result.value);
        }
        lua_pushnil(state);
        return 2;
    }

    static PaneSplit parse_split(std::string_view value)
    {
        if (value.empty() || value == "none") return PaneSplit::None;
        if (value == "horizontal") return PaneSplit::Horizontal;
        if (value == "vertical") return PaneSplit::Vertical;
        throw std::runtime_error("split must be none, horizontal, or vertical");
    }

    static SortDirection parse_direction(std::string_view value)
    {
        if (value == "ascending" || value == "asc") {
            return SortDirection::Ascending;
        }
        if (value == "descending" || value == "desc") {
            return SortDirection::Descending;
        }
        throw std::runtime_error("sort direction must be ascending or descending");
    }

    static int app_version(lua_State *state)
    {
        auto &host = engine(state);
        host.control().throw_if_interrupted();
        const auto version = require_service(host.services().app, "App").version();
        lua_pushlstring(state, version.data(), version.size());
        return 1;
    }

    static int app_command(lua_State *state)
    {
        auto &host = engine(state);
        const auto command = require_string(state, 1, "command");
        auto arguments = optional_object(state, 2);
        auto result = require_service(host.services().app, "App").execute_command(
            command, arguments, host.control());
        host.control().throw_if_interrupted();
        return return_action(state, std::move(result));
    }

    static int app_exit(lua_State *state)
    {
        auto &host = engine(state);
        host.control().throw_if_interrupted();
        require_service(host.services().app, "App").request_exit();
        lua_pushboolean(state, 1);
        return 1;
    }

    static int pane_ids(lua_State *state)
    {
        auto &host = engine(state);
        push_value(state, id_array(
            require_service(host.services().pane, "Pane").ids()));
        return 1;
    }

    static int pane_focused(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(host.services().pane, "Pane").focused();
        if (value) push_id(state, *value); else lua_pushnil(state);
        return 1;
    }

    static int pane_create(lua_State *state)
    {
        auto &host = engine(state);
        const auto from = optional_id(state, 1);
        const auto split = 2 <= lua_gettop(state) && !lua_isnil(state, 2)
            ? parse_split(require_string(state, 2, "split")) : PaneSplit::None;
        return return_action(state,
            require_service(host.services().pane, "Pane").create(from, split));
    }

    static int pane_close(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().pane, "Pane").close(require_id(state, 1, "pane")));
    }

    static int pane_focus(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().pane, "Pane").focus(require_id(state, 1, "pane")));
    }

    static int tab_ids(lua_State *state)
    {
        auto &host = engine(state);
        push_value(state, id_array(require_service(host.services().tab, "Tab").ids(
            require_id(state, 1, "pane"))));
        return 1;
    }

    static int tab_active(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(host.services().tab, "Tab").active(
            require_id(state, 1, "pane"));
        if (value) push_id(state, *value); else lua_pushnil(state);
        return 1;
    }

    static int tab_open(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().tab, "Tab").open(
            require_id(state, 1, "pane"), require_string(state, 2, "path"),
            optional_boolean(state, 3, true)));
    }

    static int tab_close(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().tab, "Tab").close(
            require_id(state, 1, "tab")));
    }

    static int tab_activate(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().tab, "Tab").activate(
            require_id(state, 1, "tab")));
    }

    static int tab_move(lua_State *state)
    {
        auto &host = engine(state);
        const auto index = require_id(state, 3, "destination index");
        if (index > std::numeric_limits<std::size_t>::max()) {
            throw std::runtime_error("destination index is too large");
        }
        return return_action(state, require_service(host.services().tab, "Tab").move(
            require_id(state, 1, "tab"), require_id(state, 2, "destination pane"),
            static_cast<std::size_t>(index)));
    }

    static int tab_path(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(host.services().tab, "Tab").path(
            require_id(state, 1, "tab"));
        if (value) lua_pushlstring(state, value->data(), value->size());
        else lua_pushnil(state);
        return 1;
    }

    static int tab_navigate(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().tab, "Tab").navigate(
            require_id(state, 1, "tab"), require_string(state, 2, "path")));
    }

    static int file_list_entries(lua_State *state)
    {
        auto &host = engine(state);
        const auto entries = require_service(
            host.services().file_list, "FileList").entries(require_id(state, 1, "tab"));
        ValueArray result;
        result.reserve(entries.size());
        for (const auto &entry : entries) result.push_back(file_record_value(entry));
        push_value(state, Value(std::move(result)));
        return 1;
    }

    static int file_list_selection(lua_State *state)
    {
        auto &host = engine(state);
        push_value(state, string_array(require_service(
            host.services().file_list, "FileList").selected_paths(
                require_id(state, 1, "tab"))));
        return 1;
    }

    static int file_list_select(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().file_list, "FileList").select(
                require_id(state, 1, "tab"),
                require_string_array(state, 2, "paths"),
                optional_boolean(state, 3, true)));
    }

    static int file_list_sort(lua_State *state)
    {
        auto &host = engine(state);
        const auto sort = require_service(host.services().file_list, "FileList").sort(
            require_id(state, 1, "tab"));
        ValueObject result;
        result.emplace("column", sort.column);
        result.emplace("direction", sort.direction == SortDirection::Ascending
            ? "ascending" : "descending");
        result.emplace("foldersFirst", sort.folders_first);
        push_value(state, Value(std::move(result)));
        return 1;
    }

    static int file_list_set_sort(lua_State *state)
    {
        auto &host = engine(state);
        SortSpec sort;
        sort.column = require_string(state, 2, "column");
        sort.direction = 3 <= lua_gettop(state) && !lua_isnil(state, 3)
            ? parse_direction(require_string(state, 3, "direction"))
            : SortDirection::Ascending;
        sort.folders_first = optional_boolean(state, 4, true);
        return return_action(state, require_service(
            host.services().file_list, "FileList").set_sort(
                require_id(state, 1, "tab"), sort));
    }

    static int file_list_filter(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(host.services().file_list, "FileList").filter(
            require_id(state, 1, "tab"));
        lua_pushlstring(state, value.data(), value.size());
        return 1;
    }

    static int file_list_set_filter(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().file_list, "FileList").set_filter(
                require_id(state, 1, "tab"), require_string(state, 2, "filter")));
    }

    static int fs_exists(lua_State *state)
    {
        auto &host = engine(state);
        lua_pushboolean(state, require_service(host.services().fs, "Fs").exists(
            require_string(state, 1, "path")));
        return 1;
    }

    static int fs_stat(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(host.services().fs, "Fs").stat(
            require_string(state, 1, "path"));
        if (value) push_value(state, file_record_value(*value));
        else lua_pushnil(state);
        return 1;
    }

    static int fs_copy(lua_State *state)
    {
        auto &host = engine(state);
        auto result = require_service(host.services().fs, "Fs").copy(
            require_string_array(state, 1, "sources"),
            require_string(state, 2, "destination"), optional_object(state, 3), {},
            host.control());
        host.control().throw_if_interrupted();
        return return_action(state, std::move(result));
    }

    static int fs_move(lua_State *state)
    {
        auto &host = engine(state);
        auto result = require_service(host.services().fs, "Fs").move(
            require_string_array(state, 1, "sources"),
            require_string(state, 2, "destination"), optional_object(state, 3), {},
            host.control());
        host.control().throw_if_interrupted();
        return return_action(state, std::move(result));
    }

    static int fs_remove(lua_State *state)
    {
        auto &host = engine(state);
        auto result = require_service(host.services().fs, "Fs").remove(
            require_string_array(state, 1, "paths"), optional_object(state, 2), {},
            host.control());
        host.control().throw_if_interrupted();
        return return_action(state, std::move(result));
    }

    static int fs_create_directory(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().fs, "Fs").create_directory(
                require_string(state, 1, "path")));
    }

    static int fs_write_text(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().fs, "Fs").write_text(
            require_string(state, 1, "path"), require_string(state, 2, "text"),
            optional_boolean(state, 3, false)));
    }

    static int fs_set_attributes(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().fs, "Fs").set_attributes(
                require_string(state, 1, "path"), optional_object(state, 2)));
    }

    static int ui_message(lua_State *state)
    {
        auto &host = engine(state);
        host.control().throw_if_interrupted();
        require_service(host.services().ui, "UI").message(
            require_string(state, 1, "title"), require_string(state, 2, "text"));
        lua_pushboolean(state, 1);
        return 1;
    }

    static int ui_toast(lua_State *state)
    {
        auto &host = engine(state);
        require_service(host.services().ui, "UI").toast(
            require_string(state, 1, "text"));
        lua_pushboolean(state, 1);
        return 1;
    }

    static int ui_status(lua_State *state)
    {
        auto &host = engine(state);
        require_service(host.services().ui, "UI").set_status(
            require_string(state, 1, "text"));
        lua_pushboolean(state, 1);
        return 1;
    }

    static int config_get(lua_State *state)
    {
        auto &host = engine(state);
        push_value(state, require_service(host.services().config, "Config").get(
            require_string(state, 1, "key")));
        return 1;
    }

    static int config_set(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(host.services().config, "Config").set(
            require_string(state, 1, "key"), value_from_lua(state, 2)));
    }

    static int config_erase(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().config, "Config").erase(require_string(state, 1, "key")));
    }

    static int config_save(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state,
            require_service(host.services().config, "Config").save());
    }

    static int config_active_theme(lua_State *state)
    {
        auto &host = engine(state);
        const auto value = require_service(
            host.services().config, "Config").active_theme();
        lua_pushlstring(state, value.data(), value.size());
        return 1;
    }

    static int config_set_active_theme(lua_State *state)
    {
        auto &host = engine(state);
        return return_action(state, require_service(
            host.services().config, "Config").set_active_theme(
                require_string(state, 1, "theme")));
    }

    static int event_available(lua_State *state)
    {
        lua_pushboolean(state, static_cast<bool>(engine(state).services().event));
        return 1;
    }

    static int traceback(lua_State *state)
    {
        const char *message = lua_tostring(state, 1);
        if (message) luaL_traceback(state, state, message, 1);
        else lua_pushliteral(state, "Lua raised a non-string error");
        return 1;
    }

    void restrict_standard_libraries()
    {
        lua_pushnil(state_);
        lua_setglobal(state_, "io");
        lua_pushnil(state_);
        lua_setglobal(state_, "debug");

        lua_getglobal(state_, "os");
        if (lua_istable(state_, -1)) {
            for (const char *name : {"execute", "exit", "remove", "rename", "tmpname"}) {
                lua_pushnil(state_);
                lua_setfield(state_, -2, name);
            }
        }
        lua_pop(state_, 1);

        lua_getglobal(state_, "package");
        if (lua_istable(state_, -1)) {
            lua_pushnil(state_);
            lua_setfield(state_, -2, "loadlib");
            lua_pushliteral(state_, "");
            lua_setfield(state_, -2, "cpath");
            lua_getfield(state_, -1, "searchers");
            if (lua_istable(state_, -1)) {
                lua_pushnil(state_);
                lua_rawseti(state_, -2, 3);
                lua_pushnil(state_);
                lua_rawseti(state_, -2, 4);
            }
            lua_pop(state_, 1);
            lua_getfield(state_, -1, "loaded");
            if (lua_istable(state_, -1)) {
                lua_pushnil(state_);
                lua_setfield(state_, -2, "io");
                lua_pushnil(state_);
                lua_setfield(state_, -2, "debug");
            }
            lua_pop(state_, 1);
        }
        lua_pop(state_, 1);
    }

    void install_object_model()
    {
        const luaL_Reg app[] = {
            {"version", guarded<app_version>}, {"command", guarded<app_command>},
            {"exit", guarded<app_exit>}, {nullptr, nullptr}};
        luaL_newlib(state_, app);
        lua_setglobal(state_, "App");

        const luaL_Reg pane[] = {
            {"ids", guarded<pane_ids>}, {"focused", guarded<pane_focused>},
            {"create", guarded<pane_create>}, {"close", guarded<pane_close>},
            {"focus", guarded<pane_focus>}, {nullptr, nullptr}};
        luaL_newlib(state_, pane);
        lua_setglobal(state_, "Pane");

        const luaL_Reg tab[] = {
            {"ids", guarded<tab_ids>}, {"active", guarded<tab_active>},
            {"open", guarded<tab_open>}, {"close", guarded<tab_close>},
            {"activate", guarded<tab_activate>}, {"move", guarded<tab_move>},
            {"path", guarded<tab_path>}, {"navigate", guarded<tab_navigate>},
            {nullptr, nullptr}};
        luaL_newlib(state_, tab);
        lua_setglobal(state_, "Tab");

        const luaL_Reg file_list[] = {
            {"entries", guarded<file_list_entries>},
            {"selection", guarded<file_list_selection>},
            {"select", guarded<file_list_select>},
            {"sort", guarded<file_list_sort>},
            {"setSort", guarded<file_list_set_sort>},
            {"filter", guarded<file_list_filter>},
            {"setFilter", guarded<file_list_set_filter>},
            {nullptr, nullptr}};
        luaL_newlib(state_, file_list);
        lua_setglobal(state_, "FileList");

        const luaL_Reg fs[] = {
            {"exists", guarded<fs_exists>}, {"stat", guarded<fs_stat>},
            {"copy", guarded<fs_copy>}, {"move", guarded<fs_move>},
            {"remove", guarded<fs_remove>},
            {"createDirectory", guarded<fs_create_directory>},
            {"writeText", guarded<fs_write_text>},
            {"setAttributes", guarded<fs_set_attributes>},
            {nullptr, nullptr}};
        luaL_newlib(state_, fs);
        lua_setglobal(state_, "Fs");

        const luaL_Reg ui[] = {
            {"message", guarded<ui_message>}, {"toast", guarded<ui_toast>},
            {"status", guarded<ui_status>}, {nullptr, nullptr}};
        luaL_newlib(state_, ui);
        lua_setglobal(state_, "UI");

        const luaL_Reg config[] = {
            {"get", guarded<config_get>}, {"set", guarded<config_set>},
            {"erase", guarded<config_erase>}, {"save", guarded<config_save>},
            {"activeTheme", guarded<config_active_theme>},
            {"setActiveTheme", guarded<config_set_active_theme>},
            {nullptr, nullptr}};
        luaL_newlib(state_, config);
        lua_setglobal(state_, "Config");

        const luaL_Reg event[] = {
            {"available", guarded<event_available>}, {nullptr, nullptr}};
        luaL_newlib(state_, event);
        lua_newtable(state_);
        for (const auto &[name, value] : std::map<const char *, const char *>{
                 {"AppStarted", "app-started"}, {"AppExiting", "app-exiting"},
                 {"FolderChanged", "folder-changed"},
                 {"SelectionChanged", "selection-changed"},
                 {"ActiveTabChanged", "active-tab-changed"}}) {
            lua_pushstring(state_, value);
            lua_setfield(state_, -2, name);
        }
        lua_setfield(state_, -2, "Kind");
        lua_setglobal(state_, "Event");
    }

    std::string read_source_file(const std::filesystem::path &file,
                                 const ExecutionControl &control) const
    {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            throw std::runtime_error("Lua file could not be opened: " + path_utf8(file));
        }
        std::string result;
        std::vector<char> buffer(64 * 1024);
        while (input) {
            control.throw_if_interrupted();
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto count = input.gcount();
            if (count > 0) result.append(buffer.data(), static_cast<std::size_t>(count));
        }
        if (!input.eof()) {
            throw std::runtime_error("Lua file could not be read: " + path_utf8(file));
        }
        return result;
    }

    void push_entry_point(std::string_view name)
    {
        std::size_t start = 0;
        bool first = true;
        while (start < name.size()) {
            const auto end = name.find('.', start);
            const auto part = name.substr(start,
                end == std::string_view::npos ? name.size() - start : end - start);
            if (part.empty()) throw std::runtime_error("invalid Lua entry point");
            if (first) {
                lua_getglobal(state_, std::string(part).c_str());
                first = false;
            } else {
                if (!lua_istable(state_, -1)) {
                    throw std::runtime_error("Lua entry-point parent is not a table");
                }
                lua_getfield(state_, -1, std::string(part).c_str());
                lua_remove(state_, -2);
            }
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
        if (!lua_isfunction(state_, -1)) {
            throw std::runtime_error("Lua entry point is not a function");
        }
    }

    [[noreturn]] void throw_lua_error(const ExecutionControl &control)
    {
        const auto message = lua_string(state_, -1);
        lua_settop(state_, 0);
        control.throw_if_interrupted();
        throw std::runtime_error(message);
    }

    Value execute_chunk(const ScriptInvocation &invocation,
                        const ExecutionControl &control)
    {
        lua_settop(state_, 0);
        push_value(state_, Value(invocation.arguments));
        lua_setglobal(state_, "args");

        std::string source;
        std::string chunk_name;
        if (!invocation.source.empty()) {
            source = invocation.source;
            chunk_name = "=pbFiler macro";
        } else if (!invocation.file.empty()) {
            source = read_source_file(invocation.file, control);
            chunk_name = "@" + path_utf8(invocation.file);
        } else {
            throw std::runtime_error("Lua invocation has neither source nor file");
        }

        lua_pushcfunction(state_, &LuaEngine::traceback);
        const int error_handler = lua_gettop(state_);
        if (luaL_loadbufferx(state_, source.data(), source.size(),
                             chunk_name.c_str(), "t") != LUA_OK) {
            throw_lua_error(control);
        }

        if (invocation.entry_point.empty()) {
            if (lua_pcall(state_, 0, 1, error_handler) != LUA_OK) {
                throw_lua_error(control);
            }
        } else {
            if (lua_pcall(state_, 0, 0, error_handler) != LUA_OK) {
                throw_lua_error(control);
            }
            push_entry_point(invocation.entry_point);
            push_value(state_, Value(invocation.arguments));
            if (lua_pcall(state_, 1, 1, error_handler) != LUA_OK) {
                throw_lua_error(control);
            }
        }
        control.throw_if_interrupted();
        auto result = value_from_lua(state_, -1);
        lua_settop(state_, 0);
        return result;
    }

    void close_state() noexcept
    {
        lua_State *value = std::exchange(state_, nullptr);
        active_control_ = nullptr;
        if (value) {
            try {
                *static_cast<LuaEngine **>(lua_getextraspace(value)) = nullptr;
                lua_close(value);
            } catch (...) {
            }
        }
    }

    lua_State *state_ = nullptr;
    const ObjectModel *objects_ = nullptr;
    const ExecutionControl *active_control_ = nullptr;
    std::atomic<bool> interrupt_requested_{false};
};

} // namespace

std::unique_ptr<ScriptEngine> make_lua_engine()
{
    return std::make_unique<LuaEngine>();
}

} // namespace pbfiler::script
