#include "script/engine_qjs.h"

extern "C" {
#include "quickjs.h"
}

#ifndef QUICKJS_NG
#error "pbFiler's JavaScript engine requires QuickJS-NG"
#endif

#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pbfiler::script {
namespace {

constexpr int maximum_value_depth = 64;
constexpr std::size_t maximum_collection_entries = 1'000'000;
constexpr std::int64_t maximum_safe_js_integer = 9'007'199'254'740'991LL;

std::string path_utf8(const std::filesystem::path &path)
{
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char *>(encoded.data()), encoded.size()};
}

class ServiceFailure final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class JsValue final {
public:
    JsValue(JSContext *context, JSValue value) noexcept
        : context_(context), value_(value) {}

    ~JsValue()
    {
        if (context_) {
            JS_FreeValue(context_, value_);
        }
    }

    JsValue(const JsValue &) = delete;
    JsValue &operator=(const JsValue &) = delete;

    JsValue(JsValue &&other) noexcept
        : context_(std::exchange(other.context_, nullptr)), value_(other.value_) {}

    JsValue &operator=(JsValue &&other) noexcept
    {
        if (this != &other) {
            if (context_) {
                JS_FreeValue(context_, value_);
            }
            context_ = std::exchange(other.context_, nullptr);
            value_ = other.value_;
        }
        return *this;
    }

    JSValueConst get() const noexcept { return value_; }

    JSValue release() noexcept
    {
        context_ = nullptr;
        return value_;
    }

private:
    JSContext *context_ = nullptr;
    JSValue value_ = JS_UNDEFINED;
};

class JsAtom final {
public:
    JsAtom(JSContext *context, JSAtom atom) noexcept
        : context_(context), atom_(atom) {}

    ~JsAtom()
    {
        if (context_ && atom_ != JS_ATOM_NULL) {
            JS_FreeAtom(context_, atom_);
        }
    }

    JsAtom(const JsAtom &) = delete;
    JsAtom &operator=(const JsAtom &) = delete;

    JSAtom get() const noexcept { return atom_; }

private:
    JSContext *context_ = nullptr;
    JSAtom atom_ = JS_ATOM_NULL;
};

class JsCString final {
public:
    JsCString(JSContext *context, const char *value) noexcept
        : context_(context), value_(value) {}

    ~JsCString()
    {
        if (context_ && value_) {
            JS_FreeCString(context_, value_);
        }
    }

    JsCString(const JsCString &) = delete;
    JsCString &operator=(const JsCString &) = delete;

    const char *get() const noexcept { return value_; }

private:
    JSContext *context_ = nullptr;
    const char *value_ = nullptr;
};

enum class Binding : int {
    AppVersion,
    AppCommand,
    AppExit,
    PaneIds,
    PaneFocused,
    PaneCreate,
    PaneClose,
    PaneFocus,
    TabIds,
    TabActive,
    TabOpen,
    TabClose,
    TabActivate,
    TabMove,
    TabPath,
    TabNavigate,
    FileListEntries,
    FileListSelection,
    FileListSelect,
    FileListSort,
    FileListSetSort,
    FileListFilter,
    FileListSetFilter,
    FsExists,
    FsStat,
    FsCopy,
    FsMove,
    FsRemove,
    FsCreateDirectory,
    FsWriteText,
    FsSetAttributes,
    UiMessage,
    UiToast,
    UiStatus,
    ConfigGet,
    ConfigSet,
    ConfigErase,
    ConfigSave,
    ConfigActiveTheme,
    ConfigSetActiveTheme,
    EventAvailable,
};

struct FunctionDefinition {
    const char *name;
    int arguments;
    Binding binding;
};

class QuickJsEngine final : public ScriptEngine {
public:
    explicit QuickJsEngine(QuickJsLimits limits) noexcept : limits_(limits) {}
    ~QuickJsEngine() override { close_state(); }

    void initialize(const ObjectModel &objects,
                    const ExecutionControl &control) override
    {
        if (context_) {
            return;
        }
        control.throw_if_interrupted();
        if (limits_.memory_bytes == 0 || limits_.stack_bytes == 0) {
            throw std::runtime_error(
                "QuickJS memory and stack limits must be greater than zero");
        }

        runtime_ = JS_NewRuntime();
        if (!runtime_) {
            throw std::runtime_error("QuickJS could not allocate a runtime");
        }
        JS_SetMemoryLimit(runtime_, limits_.memory_bytes);
        JS_SetMaxStackSize(runtime_, limits_.stack_bytes);
        JS_SetRuntimeOpaque(runtime_, this);
        JS_SetInterruptHandler(runtime_, &QuickJsEngine::interrupt_handler, this);
        objects_ = &objects;

        ActiveControl active(*this, control);
        try {
            create_context(control);
            control.throw_if_interrupted();
        } catch (...) {
            close_state();
            throw;
        }
    }

    Value execute(const ScriptInvocation &invocation,
                  const ExecutionControl &control) override
    {
        if (!runtime_ || !objects_) {
            throw std::runtime_error("QuickJS engine is not initialized");
        }
        if (invocation.language != ScriptLanguage::JavaScript) {
            throw std::runtime_error(
                "QuickJS engine received a non-JavaScript invocation");
        }
        control.throw_if_interrupted();
        ActiveControl active(*this, control);
        if (!context_ || context_used_) {
            create_context(control);
        }
        struct MarkContextUsed final {
            bool &value;
            ~MarkContextUsed() { value = true; }
        } mark_used{context_used_};
        return execute_script(invocation, control);
    }

    void request_cancel() override
    {
        interrupt_requested_.store(true, std::memory_order_release);
    }

private:
    class ActiveControl final {
    public:
        ActiveControl(QuickJsEngine &engine, const ExecutionControl &control)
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
        QuickJsEngine &engine_;
    };

    struct PropertyNames final {
        JSContext *context = nullptr;
        JSPropertyEnum *values = nullptr;
        std::uint32_t size = 0;

        PropertyNames() = default;
        PropertyNames(const PropertyNames &) = delete;
        PropertyNames &operator=(const PropertyNames &) = delete;

        ~PropertyNames()
        {
            if (values) {
                JS_FreePropertyEnum(context, values, size);
            }
        }
    };

    static int interrupt_handler(JSRuntime *, void *opaque) noexcept
    {
        const auto *engine = static_cast<const QuickJsEngine *>(opaque);
        if (!engine) {
            return 1;
        }
        const auto *control = engine->active_control_;
        return engine->interrupt_requested_.load(std::memory_order_acquire)
                || (control && control->interrupted())
            ? 1 : 0;
    }

    static QuickJsEngine &engine(JSContext *context)
    {
        auto *value = static_cast<QuickJsEngine *>(JS_GetContextOpaque(context));
        if (!value) {
            throw std::runtime_error("QuickJS host context is unavailable");
        }
        return *value;
    }

    const ExecutionControl &control() const
    {
        if (!active_control_) {
            throw std::runtime_error(
                "QuickJS execution context is unavailable");
        }
        return *active_control_;
    }

    const ObjectServices &services() const
    {
        if (!objects_) {
            throw std::runtime_error("QuickJS object model is unavailable");
        }
        return objects_->services();
    }

    template <typename Service>
    static Service &require_service(const std::shared_ptr<Service> &service,
                                    const char *name)
    {
        if (!service) {
            throw std::runtime_error(std::string(name)
                                     + " service is unavailable");
        }
        return *service;
    }

    void clear_pending_exception() noexcept
    {
        if (context_ && JS_HasException(context_)) {
            JSValue exception = JS_GetException(context_);
            JS_FreeValue(context_, exception);
        }
    }

    std::optional<std::string> string_from_js_no_throw(JSValueConst value)
    {
        std::size_t size = 0;
        const char *text = JS_ToCStringLen(context_, &size, value);
        if (!text) {
            clear_pending_exception();
            return std::nullopt;
        }
        JsCString owned(context_, text);
        return std::string(owned.get(), size);
    }

    std::string take_exception_text()
    {
        if (!JS_HasException(context_)) {
            return "unknown JavaScript error";
        }

        JsValue exception(context_, JS_GetException(context_));
        auto message = string_from_js_no_throw(exception.get());
        if (JS_IsError(exception.get())) {
            JsValue stack(context_,
                JS_GetPropertyStr(context_, exception.get(), "stack"));
            if (!JS_IsException(stack.get())) {
                if (auto text = string_from_js_no_throw(stack.get());
                    text && !text->empty()) {
                    if (message && !message->empty()
                        && text->find(*message) == std::string::npos) {
                        return *message + "\n" + *text;
                    }
                    return *text;
                }
            } else {
                clear_pending_exception();
            }
        }
        if (message && !message->empty()) {
            return *message;
        }
        return "JavaScript raised an unprintable exception";
    }

    [[noreturn]] void throw_pending(std::string_view operation)
    {
        std::string message = take_exception_text();
        throw std::runtime_error(std::string(operation) + ": " + message);
    }

    JSValue checked_value(JSValue value, std::string_view operation)
    {
        if (JS_IsException(value)) {
            throw_pending(operation);
        }
        return value;
    }

    void check_result(int result, std::string_view operation)
    {
        if (result < 0) {
            throw_pending(operation);
        }
    }

    static JSValue binding_call(JSContext *context, JSValueConst,
                                int argument_count,
                                JSValueConst *arguments, int magic) noexcept
    {
        try {
            auto &host = engine(context);
            host.control().throw_if_interrupted();
            JsValue result(context, host.invoke_binding(
                static_cast<Binding>(magic), argument_count, arguments));
            host.control().throw_if_interrupted();
            return result.release();
        } catch (const ScriptInterrupted &interrupted) {
            auto *host = static_cast<QuickJsEngine *>(
                JS_GetContextOpaque(context));
            if (host) host->clear_pending_exception();
            return JS_ThrowInternalError(context, "%s",
                interrupted.reason() == InterruptionReason::TimedOut
                    ? "script execution timed out"
                    : "script execution cancelled");
        } catch (const ServiceFailure &failure) {
            auto *host = static_cast<QuickJsEngine *>(
                JS_GetContextOpaque(context));
            if (host) host->clear_pending_exception();
            return JS_ThrowPlainError(context, "%s", failure.what());
        } catch (const std::bad_alloc &) {
            auto *host = static_cast<QuickJsEngine *>(
                JS_GetContextOpaque(context));
            if (host) host->clear_pending_exception();
            return JS_ThrowOutOfMemory(context);
        } catch (const std::exception &exception) {
            auto *host = static_cast<QuickJsEngine *>(
                JS_GetContextOpaque(context));
            if (host) host->clear_pending_exception();
            return JS_ThrowInternalError(context, "%s", exception.what());
        } catch (...) {
            auto *host = static_cast<QuickJsEngine *>(
                JS_GetContextOpaque(context));
            if (host) host->clear_pending_exception();
            return JS_ThrowInternalError(context, "%s",
                "unknown C++ exception in QuickJS binding");
        }
    }

    void require_argument(int argument_count, int index,
                          const char *name) const
    {
        if (index >= argument_count) {
            throw std::runtime_error(std::string(name) + " is required");
        }
    }

    std::string require_string(int argument_count, JSValueConst *arguments,
                               int index, const char *name)
    {
        require_argument(argument_count, index, name);
        if (!JS_IsString(arguments[index])) {
            throw std::runtime_error(std::string(name) + " must be a string");
        }
        std::size_t size = 0;
        const char *value = JS_ToCStringLen(
            context_, &size, arguments[index]);
        if (!value) {
            throw_pending(std::string("convert ") + name);
        }
        JsCString owned(context_, value);
        return std::string(owned.get(), size);
    }

    bool optional_boolean(int argument_count, JSValueConst *arguments,
                          int index, bool fallback)
    {
        if (index >= argument_count || JS_IsUndefined(arguments[index])
            || JS_IsNull(arguments[index])) {
            return fallback;
        }
        if (!JS_IsBool(arguments[index])) {
            throw std::runtime_error("expected a boolean");
        }
        const int result = JS_ToBool(context_, arguments[index]);
        if (result < 0) {
            throw_pending("convert boolean");
        }
        return result != 0;
    }

    std::int64_t bigint_to_int64(JSValueConst value, const char *name)
    {
        std::size_t size = 0;
        const char *text = JS_ToCStringLen(context_, &size, value);
        if (!text) {
            throw_pending(std::string("convert ") + name);
        }
        JsCString owned(context_, text);
        std::int64_t result = 0;
        const auto converted = std::from_chars(
            owned.get(), owned.get() + size, result, 10);
        const auto error = converted.ec;
        const bool consumed_all = converted.ptr == owned.get() + size;
        if (error == std::errc::result_out_of_range) {
            throw std::runtime_error(std::string(name)
                                     + " exceeds the signed 64-bit range");
        }
        if (error != std::errc{} || !consumed_all) {
            throw std::runtime_error(std::string(name)
                                     + " is not a valid integer");
        }
        return result;
    }

    ObjectId require_id(int argument_count, JSValueConst *arguments,
                        int index, const char *name)
    {
        require_argument(argument_count, index, name);
        const JSValueConst value = arguments[index];
        if (JS_IsBigInt(value)) {
            const auto integer = bigint_to_int64(value, name);
            if (integer < 0) {
                throw std::runtime_error(std::string(name)
                                         + " cannot be negative");
            }
            return static_cast<ObjectId>(integer);
        }
        if (!JS_IsNumber(value)) {
            throw std::runtime_error(std::string(name)
                                     + " must be an integer id");
        }
        double number = 0.0;
        if (JS_ToFloat64(context_, &number, value) < 0) {
            throw_pending(std::string("convert ") + name);
        }
        if (!std::isfinite(number) || std::floor(number) != number) {
            throw std::runtime_error(std::string(name)
                                     + " must be an integer id");
        }
        if (number < 0.0) {
            throw std::runtime_error(std::string(name)
                                     + " cannot be negative");
        }
        if (number > static_cast<double>(maximum_safe_js_integer)) {
            throw std::runtime_error(std::string(name)
                                     + " must use BigInt above Number.MAX_SAFE_INTEGER");
        }
        return static_cast<ObjectId>(number);
    }

    std::optional<ObjectId> optional_id(
        int argument_count, JSValueConst *arguments, int index)
    {
        if (index >= argument_count || JS_IsUndefined(arguments[index])
            || JS_IsNull(arguments[index])) {
            return std::nullopt;
        }
        return require_id(argument_count, arguments, index, "id");
    }

    Value value_from_js(JSValueConst value)
    {
        std::set<const void *> active_objects;
        return value_from_js(value, 0, active_objects);
    }

    Value value_from_js(JSValueConst value, int depth,
                        std::set<const void *> &active_objects)
    {
        control().throw_if_interrupted();
        if (depth > maximum_value_depth) {
            throw std::runtime_error(
                "JavaScript value nesting exceeds the limit");
        }
        if (JS_IsUndefined(value) || JS_IsNull(value)) {
            return {};
        }
        if (JS_IsBool(value)) {
            const int boolean = JS_ToBool(context_, value);
            if (boolean < 0) {
                throw_pending("convert JavaScript boolean");
            }
            return Value(boolean != 0);
        }
        if (JS_IsBigInt(value)) {
            return Value(bigint_to_int64(value, "JavaScript BigInt"));
        }
        if (JS_IsNumber(value)) {
            double number = 0.0;
            if (JS_ToFloat64(context_, &number, value) < 0) {
                throw_pending("convert JavaScript number");
            }
            if (!std::isfinite(number)) {
                throw std::runtime_error(
                    "non-finite JavaScript numbers are unsupported");
            }
            if (std::floor(number) == number
                && number >= -static_cast<double>(maximum_safe_js_integer)
                && number <= static_cast<double>(maximum_safe_js_integer)) {
                return Value(static_cast<std::int64_t>(number));
            }
            return Value(number);
        }
        if (JS_IsString(value)) {
            std::size_t size = 0;
            const char *text = JS_ToCStringLen(context_, &size, value);
            if (!text) {
                throw_pending("convert JavaScript string");
            }
            JsCString owned(context_, text);
            return Value(std::string(owned.get(), size));
        }
        if (!JS_IsObject(value) || JS_IsFunction(context_, value)) {
            throw std::runtime_error(
                "JavaScript value cannot be converted to the object model");
        }

        const void *identity = JS_VALUE_GET_PTR(value);
        if (!active_objects.insert(identity).second) {
            throw std::runtime_error(
                "cyclic JavaScript objects are unsupported");
        }
        struct RemoveActive final {
            std::set<const void *> &objects;
            const void *identity;
            ~RemoveActive() { objects.erase(identity); }
        } remove_active{active_objects, identity};

        if (JS_IsArray(value)) {
            std::int64_t length = 0;
            if (JS_GetLength(context_, value, &length) < 0) {
                throw_pending("read JavaScript array length");
            }
            if (length < 0
                || static_cast<std::uint64_t>(length)
                    > maximum_collection_entries) {
                throw std::runtime_error(
                    "JavaScript array exceeds the conversion limit");
            }
            ValueArray result;
            result.reserve(static_cast<std::size_t>(length));
            for (std::int64_t index = 0; index < length; ++index) {
                control().throw_if_interrupted();
                JsValue item(context_, checked_value(
                    JS_GetPropertyInt64(context_, value, index),
                    "read JavaScript array element"));
                result.push_back(value_from_js(
                    item.get(), depth + 1, active_objects));
            }
            return Value(std::move(result));
        }

        PropertyNames names;
        names.context = context_;
        if (JS_GetOwnPropertyNames(context_, &names.values, &names.size, value,
                JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
            throw_pending("enumerate JavaScript object");
        }
        if (names.size > maximum_collection_entries) {
            throw std::runtime_error(
                "JavaScript object exceeds the conversion limit");
        }

        ValueObject result;
        for (std::uint32_t index = 0; index < names.size; ++index) {
            control().throw_if_interrupted();
            std::size_t key_size = 0;
            const char *key_text = JS_AtomToCStringLen(
                context_, &key_size, names.values[index].atom);
            if (!key_text) {
                throw_pending("convert JavaScript object key");
            }
            JsCString owned_key(context_, key_text);
            std::string key(owned_key.get(), key_size);
            JsValue item(context_, checked_value(
                JS_GetProperty(context_, value, names.values[index].atom),
                "read JavaScript object property"));
            result.emplace(std::move(key), value_from_js(
                item.get(), depth + 1, active_objects));
        }
        return Value(std::move(result));
    }

    JSValue value_to_js(const Value &value, int depth = 0)
    {
        control().throw_if_interrupted();
        if (depth > maximum_value_depth) {
            throw std::runtime_error(
                "object-model value nesting exceeds the limit");
        }
        if (std::holds_alternative<std::monostate>(value.data)) {
            return JS_NULL;
        }
        if (const auto *boolean = std::get_if<bool>(&value.data)) {
            return JS_NewBool(context_, *boolean);
        }
        if (const auto *integer = std::get_if<std::int64_t>(&value.data)) {
            if (*integer >= -maximum_safe_js_integer
                && *integer <= maximum_safe_js_integer) {
                return JS_NewInt64(context_, *integer);
            }
            return checked_value(JS_NewBigInt64(context_, *integer),
                                 "create JavaScript BigInt");
        }
        if (const auto *number = std::get_if<double>(&value.data)) {
            if (!std::isfinite(*number)) {
                throw std::runtime_error(
                    "non-finite object-model numbers are unsupported");
            }
            return JS_NewFloat64(context_, *number);
        }
        if (const auto *text = std::get_if<std::string>(&value.data)) {
            return checked_value(
                JS_NewStringLen(context_, text->data(), text->size()),
                "create JavaScript string");
        }
        if (const auto *array = std::get_if<ValueArray>(&value.data)) {
            if (array->size() > maximum_collection_entries) {
                throw std::runtime_error(
                    "object-model array exceeds the conversion limit");
            }
            JsValue result(context_, checked_value(
                JS_NewArray(context_), "create JavaScript array"));
            for (std::size_t index = 0; index < array->size(); ++index) {
                JsValue item(context_, value_to_js((*array)[index], depth + 1));
                const int set_result = JS_DefinePropertyValueUint32(
                    context_, result.get(), static_cast<std::uint32_t>(index),
                    item.release(), JS_PROP_C_W_E);
                check_result(set_result, "write JavaScript array element");
            }
            return result.release();
        }

        const auto &object = std::get<ValueObject>(value.data);
        if (object.size() > maximum_collection_entries) {
            throw std::runtime_error(
                "object-model object exceeds the conversion limit");
        }
        JsValue result(context_, checked_value(
            JS_NewObject(context_), "create JavaScript object"));
        for (const auto &[key, object_value] : object) {
            JsAtom atom(context_, JS_NewAtomLen(
                context_, key.data(), key.size()));
            if (atom.get() == JS_ATOM_NULL) {
                throw_pending("create JavaScript property name");
            }
            JsValue item(context_, value_to_js(object_value, depth + 1));
            const int set_result = JS_DefinePropertyValue(
                context_, result.get(), atom.get(), item.release(),
                JS_PROP_C_W_E);
            check_result(set_result, "write JavaScript object property");
        }
        return result.release();
    }

    ValueObject optional_object(int argument_count,
                                JSValueConst *arguments, int index)
    {
        if (index >= argument_count || JS_IsUndefined(arguments[index])
            || JS_IsNull(arguments[index])) {
            return {};
        }
        auto value = value_from_js(arguments[index]);
        auto *object = std::get_if<ValueObject>(&value.data);
        if (!object) {
            throw std::runtime_error("options must be an object");
        }
        return std::move(*object);
    }

    std::vector<std::string> require_string_array(
        int argument_count, JSValueConst *arguments, int index,
        const char *name)
    {
        require_argument(argument_count, index, name);
        auto value = value_from_js(arguments[index]);
        const auto *array = std::get_if<ValueArray>(&value.data);
        if (!array) {
            throw std::runtime_error(std::string(name) + " must be an array");
        }
        std::vector<std::string> result;
        result.reserve(array->size());
        for (const auto &item : *array) {
            const auto *text = std::get_if<std::string>(&item.data);
            if (!text) {
                throw std::runtime_error(std::string(name)
                    + " must contain only strings");
            }
            result.push_back(*text);
        }
        return result;
    }

    JSValue return_action(ActionResult result)
    {
        if (!result.success) {
            throw ServiceFailure(result.error.empty()
                ? "object-model action failed" : std::move(result.error));
        }
        return result.value.is_null()
            ? JS_NewBool(context_, true) : value_to_js(result.value);
    }

    static PaneSplit parse_split(std::string_view value)
    {
        if (value.empty() || value == "none") return PaneSplit::None;
        if (value == "horizontal") return PaneSplit::Horizontal;
        if (value == "vertical") return PaneSplit::Vertical;
        throw std::runtime_error(
            "split must be none, horizontal, or vertical");
    }

    static SortDirection parse_direction(std::string_view value)
    {
        if (value == "ascending" || value == "asc") {
            return SortDirection::Ascending;
        }
        if (value == "descending" || value == "desc") {
            return SortDirection::Descending;
        }
        throw std::runtime_error(
            "sort direction must be ascending or descending");
    }

    static Value file_record_value(const FileRecord &record)
    {
        ValueObject value;
        value.emplace("path", record.path);
        value.emplace("name", record.name);
        value.emplace("extension", record.extension);
        value.emplace("directory", record.directory);
        value.emplace("size", record.size <= static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())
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
            if (id > static_cast<ObjectId>(
                    std::numeric_limits<std::int64_t>::max())) {
                throw std::runtime_error(
                    "object id exceeds Value integer range");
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

    JSValue id_to_js(ObjectId id)
    {
        if (id > static_cast<ObjectId>(
                std::numeric_limits<std::int64_t>::max())) {
            throw std::runtime_error("object id exceeds JavaScript binding range");
        }
        return value_to_js(Value(static_cast<std::int64_t>(id)));
    }

    JSValue invoke_binding(Binding binding, int argument_count,
                           JSValueConst *arguments)
    {
        switch (binding) {
        case Binding::AppVersion: {
            return value_to_js(Value(require_service(
                services().app, "App").version()));
        }
        case Binding::AppCommand: {
            auto result = require_service(services().app, "App").execute_command(
                require_string(argument_count, arguments, 0, "command"),
                optional_object(argument_count, arguments, 1), control());
            control().throw_if_interrupted();
            return return_action(std::move(result));
        }
        case Binding::AppExit:
            require_service(services().app, "App").request_exit();
            return JS_NewBool(context_, true);

        case Binding::PaneIds:
            return value_to_js(id_array(require_service(
                services().pane, "Pane").ids()));
        case Binding::PaneFocused: {
            const auto value = require_service(
                services().pane, "Pane").focused();
            return value ? id_to_js(*value) : JS_NULL;
        }
        case Binding::PaneCreate: {
            const auto split = argument_count > 1
                    && !JS_IsUndefined(arguments[1])
                    && !JS_IsNull(arguments[1])
                ? parse_split(require_string(
                    argument_count, arguments, 1, "split"))
                : PaneSplit::None;
            return return_action(require_service(
                services().pane, "Pane").create(
                    optional_id(argument_count, arguments, 0), split));
        }
        case Binding::PaneClose:
            return return_action(require_service(
                services().pane, "Pane").close(require_id(
                    argument_count, arguments, 0, "pane")));
        case Binding::PaneFocus:
            return return_action(require_service(
                services().pane, "Pane").focus(require_id(
                    argument_count, arguments, 0, "pane")));

        case Binding::TabIds:
            return value_to_js(id_array(require_service(
                services().tab, "Tab").ids(require_id(
                    argument_count, arguments, 0, "pane"))));
        case Binding::TabActive: {
            const auto value = require_service(
                services().tab, "Tab").active(require_id(
                    argument_count, arguments, 0, "pane"));
            return value ? id_to_js(*value) : JS_NULL;
        }
        case Binding::TabOpen:
            return return_action(require_service(services().tab, "Tab").open(
                require_id(argument_count, arguments, 0, "pane"),
                require_string(argument_count, arguments, 1, "path"),
                optional_boolean(argument_count, arguments, 2, true)));
        case Binding::TabClose:
            return return_action(require_service(services().tab, "Tab").close(
                require_id(argument_count, arguments, 0, "tab")));
        case Binding::TabActivate:
            return return_action(require_service(
                services().tab, "Tab").activate(require_id(
                    argument_count, arguments, 0, "tab")));
        case Binding::TabMove: {
            const auto index = require_id(
                argument_count, arguments, 2, "destination index");
            if (index > std::numeric_limits<std::size_t>::max()) {
                throw std::runtime_error("destination index is too large");
            }
            return return_action(require_service(services().tab, "Tab").move(
                require_id(argument_count, arguments, 0, "tab"),
                require_id(argument_count, arguments, 1, "destination pane"),
                static_cast<std::size_t>(index)));
        }
        case Binding::TabPath: {
            const auto value = require_service(
                services().tab, "Tab").path(require_id(
                    argument_count, arguments, 0, "tab"));
            return value ? value_to_js(Value(*value)) : JS_NULL;
        }
        case Binding::TabNavigate:
            return return_action(require_service(
                services().tab, "Tab").navigate(
                    require_id(argument_count, arguments, 0, "tab"),
                    require_string(argument_count, arguments, 1, "path")));

        case Binding::FileListEntries: {
            const auto entries = require_service(
                services().file_list, "FileList").entries(require_id(
                    argument_count, arguments, 0, "tab"));
            ValueArray result;
            result.reserve(entries.size());
            for (const auto &entry : entries) {
                control().throw_if_interrupted();
                result.push_back(file_record_value(entry));
            }
            return value_to_js(Value(std::move(result)));
        }
        case Binding::FileListSelection:
            return value_to_js(string_array(require_service(
                services().file_list, "FileList").selected_paths(require_id(
                    argument_count, arguments, 0, "tab"))));
        case Binding::FileListSelect:
            return return_action(require_service(
                services().file_list, "FileList").select(
                    require_id(argument_count, arguments, 0, "tab"),
                    require_string_array(
                        argument_count, arguments, 1, "paths"),
                    optional_boolean(argument_count, arguments, 2, true)));
        case Binding::FileListSort: {
            const auto sort = require_service(
                services().file_list, "FileList").sort(require_id(
                    argument_count, arguments, 0, "tab"));
            ValueObject result;
            result.emplace("column", sort.column);
            result.emplace("direction",
                sort.direction == SortDirection::Ascending
                    ? "ascending" : "descending");
            result.emplace("foldersFirst", sort.folders_first);
            return value_to_js(Value(std::move(result)));
        }
        case Binding::FileListSetSort: {
            SortSpec sort;
            sort.column = require_string(
                argument_count, arguments, 1, "column");
            sort.direction = argument_count > 2
                    && !JS_IsUndefined(arguments[2])
                    && !JS_IsNull(arguments[2])
                ? parse_direction(require_string(
                    argument_count, arguments, 2, "direction"))
                : SortDirection::Ascending;
            sort.folders_first = optional_boolean(
                argument_count, arguments, 3, true);
            return return_action(require_service(
                services().file_list, "FileList").set_sort(
                    require_id(argument_count, arguments, 0, "tab"), sort));
        }
        case Binding::FileListFilter:
            return value_to_js(Value(require_service(
                services().file_list, "FileList").filter(require_id(
                    argument_count, arguments, 0, "tab"))));
        case Binding::FileListSetFilter:
            return return_action(require_service(
                services().file_list, "FileList").set_filter(
                    require_id(argument_count, arguments, 0, "tab"),
                    require_string(argument_count, arguments, 1, "filter")));

        case Binding::FsExists:
            return JS_NewBool(context_, require_service(
                services().fs, "Fs").exists(require_string(
                    argument_count, arguments, 0, "path")));
        case Binding::FsStat: {
            const auto value = require_service(
                services().fs, "Fs").stat(require_string(
                    argument_count, arguments, 0, "path"));
            return value ? value_to_js(file_record_value(*value)) : JS_NULL;
        }
        case Binding::FsCopy: {
            auto result = require_service(services().fs, "Fs").copy(
                require_string_array(
                    argument_count, arguments, 0, "sources"),
                require_string(argument_count, arguments, 1, "destination"),
                optional_object(argument_count, arguments, 2), {}, control());
            control().throw_if_interrupted();
            return return_action(std::move(result));
        }
        case Binding::FsMove: {
            auto result = require_service(services().fs, "Fs").move(
                require_string_array(
                    argument_count, arguments, 0, "sources"),
                require_string(argument_count, arguments, 1, "destination"),
                optional_object(argument_count, arguments, 2), {}, control());
            control().throw_if_interrupted();
            return return_action(std::move(result));
        }
        case Binding::FsRemove: {
            auto result = require_service(services().fs, "Fs").remove(
                require_string_array(
                    argument_count, arguments, 0, "paths"),
                optional_object(argument_count, arguments, 1), {}, control());
            control().throw_if_interrupted();
            return return_action(std::move(result));
        }
        case Binding::FsCreateDirectory:
            return return_action(require_service(
                services().fs, "Fs").create_directory(require_string(
                    argument_count, arguments, 0, "path")));
        case Binding::FsWriteText:
            return return_action(require_service(
                services().fs, "Fs").write_text(
                    require_string(argument_count, arguments, 0, "path"),
                    require_string(argument_count, arguments, 1, "text"),
                    optional_boolean(argument_count, arguments, 2, false)));
        case Binding::FsSetAttributes:
            return return_action(require_service(
                services().fs, "Fs").set_attributes(
                    require_string(argument_count, arguments, 0, "path"),
                    optional_object(argument_count, arguments, 1)));

        case Binding::UiMessage:
            require_service(services().ui, "UI").message(
                require_string(argument_count, arguments, 0, "title"),
                require_string(argument_count, arguments, 1, "text"));
            return JS_NewBool(context_, true);
        case Binding::UiToast:
            require_service(services().ui, "UI").toast(
                require_string(argument_count, arguments, 0, "text"));
            return JS_NewBool(context_, true);
        case Binding::UiStatus:
            require_service(services().ui, "UI").set_status(
                require_string(argument_count, arguments, 0, "text"));
            return JS_NewBool(context_, true);

        case Binding::ConfigGet:
            return value_to_js(require_service(
                services().config, "Config").get(require_string(
                    argument_count, arguments, 0, "key")));
        case Binding::ConfigSet:
            require_argument(argument_count, 1, "value");
            return return_action(require_service(
                services().config, "Config").set(
                    require_string(argument_count, arguments, 0, "key"),
                    value_from_js(arguments[1])));
        case Binding::ConfigErase:
            return return_action(require_service(
                services().config, "Config").erase(require_string(
                    argument_count, arguments, 0, "key")));
        case Binding::ConfigSave:
            return return_action(require_service(
                services().config, "Config").save());
        case Binding::ConfigActiveTheme:
            return value_to_js(Value(require_service(
                services().config, "Config").active_theme()));
        case Binding::ConfigSetActiveTheme:
            return return_action(require_service(
                services().config, "Config").set_active_theme(require_string(
                    argument_count, arguments, 0, "theme")));

        case Binding::EventAvailable:
            return JS_NewBool(context_, static_cast<bool>(services().event));
        }
        throw std::runtime_error("unknown QuickJS object-model binding");
    }

    void define_property(JSValueConst object, std::string_view name,
                         JSValue value, int flags = JS_PROP_C_W_E)
    {
        JsValue owned_value(context_, value);
        JsAtom atom(context_, JS_NewAtomLen(
            context_, name.data(), name.size()));
        if (atom.get() == JS_ATOM_NULL) {
            throw_pending("create JavaScript property name");
        }
        const int result = JS_DefinePropertyValue(
            context_, object, atom.get(), owned_value.release(), flags);
        check_result(result, "define JavaScript property");
    }

    JsValue make_binding_object(
        std::initializer_list<FunctionDefinition> definitions)
    {
        JsValue object(context_, checked_value(
            JS_NewObject(context_), "create JavaScript host object"));
        for (const auto &definition : definitions) {
            JsValue function(context_, checked_value(JS_NewCFunctionMagic(
                context_, &QuickJsEngine::binding_call, definition.name,
                definition.arguments, JS_CFUNC_generic_magic,
                static_cast<int>(definition.binding)),
                "create JavaScript host function"));
            define_property(object.get(), definition.name, function.release());
        }
        check_result(JS_FreezeObject(context_, object.get()),
                     "freeze JavaScript host object");
        return object;
    }

    void define_global(JSValueConst global, const char *name, JsValue value)
    {
        define_property(global, name, value.release(), JS_PROP_ENUMERABLE);
    }

    void install_object_model()
    {
        JsValue global(context_, checked_value(
            JS_GetGlobalObject(context_), "get JavaScript global object"));

        define_global(global.get(), "App", make_binding_object({
            {"version", 0, Binding::AppVersion},
            {"command", 2, Binding::AppCommand},
            {"exit", 0, Binding::AppExit},
        }));
        define_global(global.get(), "Pane", make_binding_object({
            {"ids", 0, Binding::PaneIds},
            {"focused", 0, Binding::PaneFocused},
            {"create", 2, Binding::PaneCreate},
            {"close", 1, Binding::PaneClose},
            {"focus", 1, Binding::PaneFocus},
        }));
        define_global(global.get(), "Tab", make_binding_object({
            {"ids", 1, Binding::TabIds},
            {"active", 1, Binding::TabActive},
            {"open", 3, Binding::TabOpen},
            {"close", 1, Binding::TabClose},
            {"activate", 1, Binding::TabActivate},
            {"move", 3, Binding::TabMove},
            {"path", 1, Binding::TabPath},
            {"navigate", 2, Binding::TabNavigate},
        }));
        define_global(global.get(), "FileList", make_binding_object({
            {"entries", 1, Binding::FileListEntries},
            {"selection", 1, Binding::FileListSelection},
            {"select", 3, Binding::FileListSelect},
            {"sort", 1, Binding::FileListSort},
            {"setSort", 4, Binding::FileListSetSort},
            {"filter", 1, Binding::FileListFilter},
            {"setFilter", 2, Binding::FileListSetFilter},
        }));
        define_global(global.get(), "Fs", make_binding_object({
            {"exists", 1, Binding::FsExists},
            {"stat", 1, Binding::FsStat},
            {"copy", 3, Binding::FsCopy},
            {"move", 3, Binding::FsMove},
            {"remove", 2, Binding::FsRemove},
            {"createDirectory", 1, Binding::FsCreateDirectory},
            {"writeText", 3, Binding::FsWriteText},
            {"setAttributes", 2, Binding::FsSetAttributes},
        }));
        define_global(global.get(), "UI", make_binding_object({
            {"message", 2, Binding::UiMessage},
            {"toast", 1, Binding::UiToast},
            {"status", 1, Binding::UiStatus},
        }));
        define_global(global.get(), "Config", make_binding_object({
            {"get", 1, Binding::ConfigGet},
            {"set", 2, Binding::ConfigSet},
            {"erase", 1, Binding::ConfigErase},
            {"save", 0, Binding::ConfigSave},
            {"activeTheme", 0, Binding::ConfigActiveTheme},
            {"setActiveTheme", 1, Binding::ConfigSetActiveTheme},
        }));

        // Event.Kind must be installed before the Event wrapper is frozen.
        JsValue event_with_kind(context_, checked_value(
            JS_NewObject(context_), "create JavaScript Event object"));
        JsValue available(context_, checked_value(JS_NewCFunctionMagic(
            context_, &QuickJsEngine::binding_call, "available", 0,
            JS_CFUNC_generic_magic,
            static_cast<int>(Binding::EventAvailable)),
            "create JavaScript Event.available"));
        define_property(event_with_kind.get(), "available", available.release());

        JsValue kinds(context_, checked_value(
            JS_NewObject(context_), "create JavaScript event kinds"));
        for (const auto &[name, value] :
             std::initializer_list<std::pair<const char *, const char *>>{
                 {"AppStarted", "app-started"},
                 {"AppExiting", "app-exiting"},
                 {"FolderChanged", "folder-changed"},
                 {"SelectionChanged", "selection-changed"},
                 {"ActiveTabChanged", "active-tab-changed"}}) {
            define_property(kinds.get(), name, value_to_js(Value(value)));
        }
        check_result(JS_FreezeObject(context_, kinds.get()),
                     "freeze JavaScript event kinds");
        define_property(event_with_kind.get(), "Kind", kinds.release());
        check_result(JS_FreezeObject(context_, event_with_kind.get()),
                     "freeze JavaScript Event object");
        define_global(global.get(), "Event", std::move(event_with_kind));

        // args is deliberately writable between invocations but cannot be
        // deleted or reconfigured by a script.
        define_property(global.get(), "args", JS_UNDEFINED,
                        JS_PROP_WRITABLE | JS_PROP_ENUMERABLE);
    }

    std::string read_source_file(const std::filesystem::path &file,
                                 const ExecutionControl &control_value) const
    {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            throw std::runtime_error(
                "JavaScript file could not be opened: " + path_utf8(file));
        }
        std::string result;
        std::vector<char> buffer(64U * 1024U);
        while (input) {
            control_value.throw_if_interrupted();
            input.read(buffer.data(),
                       static_cast<std::streamsize>(buffer.size()));
            const auto count = input.gcount();
            if (count > 0) {
                result.append(buffer.data(), static_cast<std::size_t>(count));
            }
        }
        if (!input.eof()) {
            throw std::runtime_error(
                "JavaScript file could not be read: " + path_utf8(file));
        }
        return result;
    }

    void set_invocation_arguments(const ValueObject &arguments)
    {
        JsValue global(context_, checked_value(
            JS_GetGlobalObject(context_), "get JavaScript global object"));
        JsValue value(context_, value_to_js(Value(arguments)));
        const int result = JS_SetPropertyStr(
            context_, global.get(), "args", value.release());
        check_result(result, "set JavaScript args");
    }

    JSValue resolve_entry_point(std::string_view name)
    {
        if (name.empty() || name.find('\0') != std::string_view::npos) {
            throw std::runtime_error("invalid JavaScript entry point");
        }
        JsValue current(context_, checked_value(
            JS_GetGlobalObject(context_), "get JavaScript global object"));
        std::size_t start = 0;
        while (start < name.size()) {
            const auto end = name.find('.', start);
            const auto part = name.substr(start,
                end == std::string_view::npos
                    ? name.size() - start : end - start);
            if (part.empty()) {
                throw std::runtime_error("invalid JavaScript entry point");
            }
            std::string property(part);
            JsValue next(context_, checked_value(JS_GetPropertyStr(
                context_, current.get(), property.c_str()),
                "resolve JavaScript entry point"));
            current = std::move(next);
            if (end == std::string_view::npos) {
                break;
            }
            if (!JS_IsObject(current.get())) {
                throw std::runtime_error(
                    "JavaScript entry-point parent is not an object");
            }
            start = end + 1;
        }
        if (!JS_IsFunction(context_, current.get())) {
            throw std::runtime_error(
                "JavaScript entry point is not a function");
        }
        return current.release();
    }

    [[noreturn]] void throw_script_exception(
        const ExecutionControl &control_value)
    {
        std::string message;
        try {
            message = take_exception_text();
        } catch (...) {
            clear_pending_exception();
            message = "JavaScript exception details are unavailable";
        }
        control_value.throw_if_interrupted();
        throw std::runtime_error(std::move(message));
    }

    Value execute_script(const ScriptInvocation &invocation,
                         const ExecutionControl &control_value)
    {
        set_invocation_arguments(invocation.arguments);

        std::string source;
        std::string source_name;
        if (!invocation.source.empty()) {
            source = invocation.source;
            source_name = "pbFiler macro";
        } else if (!invocation.file.empty()) {
            source = read_source_file(invocation.file, control_value);
            source_name = path_utf8(invocation.file);
        } else {
            throw std::runtime_error(
                "JavaScript invocation has neither source nor file");
        }

        control_value.throw_if_interrupted();
        JsValue evaluation(context_, JS_Eval(
            context_, source.data(), source.size(), source_name.c_str(),
            JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT));
        if (JS_IsException(evaluation.get())) {
            throw_script_exception(control_value);
        }

        JsValue result(context_, JS_UNDEFINED);
        if (invocation.entry_point.empty()) {
            result = std::move(evaluation);
        } else {
            JsValue function(context_, resolve_entry_point(
                invocation.entry_point));
            JsValue entry_arguments(context_,
                value_to_js(Value(invocation.arguments)));
            JSValueConst call_arguments[] = {entry_arguments.get()};
            result = JsValue(context_, JS_Call(
                context_, function.get(), JS_UNDEFINED, 1, call_arguments));
            if (JS_IsException(result.get())) {
                throw_script_exception(control_value);
            }
        }

        control_value.throw_if_interrupted();
        return value_from_js(result.get());
    }

    void create_context(const ExecutionControl &control_value)
    {
        if (context_) {
            JS_SetContextOpaque(context_, nullptr);
            JS_FreeContext(context_);
            context_ = nullptr;
        }
        control_value.throw_if_interrupted();
        context_ = JS_NewContext(runtime_);
        if (!context_) {
            throw std::runtime_error("QuickJS could not allocate a context");
        }
        JS_SetContextOpaque(context_, this);
        install_object_model();
        control_value.throw_if_interrupted();
    }

    void close_state() noexcept
    {
        active_control_ = nullptr;
        interrupt_requested_.store(false, std::memory_order_release);
        if (context_) {
            JS_SetContextOpaque(context_, nullptr);
            JS_FreeContext(context_);
            context_ = nullptr;
        }
        if (runtime_) {
            JS_SetInterruptHandler(runtime_, nullptr, nullptr);
            JS_SetRuntimeOpaque(runtime_, nullptr);
            JS_FreeRuntime(runtime_);
            runtime_ = nullptr;
        }
        objects_ = nullptr;
        context_used_ = false;
    }

    QuickJsLimits limits_;
    JSRuntime *runtime_ = nullptr;
    JSContext *context_ = nullptr;
    const ObjectModel *objects_ = nullptr;
    const ExecutionControl *active_control_ = nullptr;
    std::atomic<bool> interrupt_requested_{false};
    bool context_used_ = false;
};

} // namespace

std::unique_ptr<ScriptEngine> make_quickjs_engine(QuickJsLimits limits)
{
    return std::make_unique<QuickJsEngine>(limits);
}

} // namespace pbfiler::script
