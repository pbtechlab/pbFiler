#include "script/engine_python.h"

#include "platform/python_runtime.h"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace pbfiler::platform {

bool PythonApi::resolve(const SymbolLookup &lookup, std::string &error) noexcept
{
    try {
        std::string missing;
#define PBFILER_BIND_PYTHON(field, symbol)                                  \
        do {                                                               \
            field = reinterpret_cast<decltype(field)>(lookup(symbol));     \
            if (!field) {                                                  \
                if (!missing.empty()) missing += ", ";                    \
                missing += symbol;                                         \
            }                                                              \
        } while (false)

        PBFILER_BIND_PYTHON(get_version, "Py_GetVersion");
        PBFILER_BIND_PYTHON(is_initialized, "Py_IsInitialized");
        PBFILER_BIND_PYTHON(initialize_ex, "Py_InitializeEx");
        PBFILER_BIND_PYTHON(finalize_ex, "Py_FinalizeEx");
        PBFILER_BIND_PYTHON(eval_save_thread, "PyEval_SaveThread");
        PBFILER_BIND_PYTHON(eval_restore_thread, "PyEval_RestoreThread");
        PBFILER_BIND_PYTHON(gil_ensure, "PyGILState_Ensure");
        PBFILER_BIND_PYTHON(gil_release, "PyGILState_Release");
        PBFILER_BIND_PYTHON(eval_set_trace, "PyEval_SetTrace");
        PBFILER_BIND_PYTHON(err_set_interrupt, "PyErr_SetInterrupt");
        PBFILER_BIND_PYTHON(inc_ref, "Py_IncRef");
        PBFILER_BIND_PYTHON(dec_ref, "Py_DecRef");
        PBFILER_BIND_PYTHON(err_occurred, "PyErr_Occurred");
        PBFILER_BIND_PYTHON(err_fetch, "PyErr_Fetch");
        PBFILER_BIND_PYTHON(err_normalize_exception,
                            "PyErr_NormalizeException");
        PBFILER_BIND_PYTHON(err_clear, "PyErr_Clear");
        PBFILER_BIND_PYTHON(err_set_string, "PyErr_SetString");
        PBFILER_BIND_PYTHON(run_string_flags, "PyRun_StringFlags");
        PBFILER_BIND_PYTHON(eval_get_builtins, "PyEval_GetBuiltins");
        PBFILER_BIND_PYTHON(dict_new, "PyDict_New");
        PBFILER_BIND_PYTHON(dict_set_item_string, "PyDict_SetItemString");
        PBFILER_BIND_PYTHON(dict_get_item_string, "PyDict_GetItemString");
        PBFILER_BIND_PYTHON(dict_next, "PyDict_Next");
        PBFILER_BIND_PYTHON(list_new, "PyList_New");
        PBFILER_BIND_PYTHON(list_set_item, "PyList_SetItem");
        PBFILER_BIND_PYTHON(list_size, "PyList_Size");
        PBFILER_BIND_PYTHON(list_get_item, "PyList_GetItem");
        PBFILER_BIND_PYTHON(tuple_new, "PyTuple_New");
        PBFILER_BIND_PYTHON(tuple_set_item, "PyTuple_SetItem");
        PBFILER_BIND_PYTHON(tuple_size, "PyTuple_Size");
        PBFILER_BIND_PYTHON(tuple_get_item, "PyTuple_GetItem");
        PBFILER_BIND_PYTHON(unicode_from_string_and_size,
                            "PyUnicode_FromStringAndSize");
        PBFILER_BIND_PYTHON(unicode_as_utf8_and_size,
                            "PyUnicode_AsUTF8AndSize");
        PBFILER_BIND_PYTHON(long_from_long_long, "PyLong_FromLongLong");
        PBFILER_BIND_PYTHON(long_as_long_long_and_overflow,
                            "PyLong_AsLongLongAndOverflow");
        PBFILER_BIND_PYTHON(float_from_double, "PyFloat_FromDouble");
        PBFILER_BIND_PYTHON(float_as_double, "PyFloat_AsDouble");
        PBFILER_BIND_PYTHON(bool_from_long, "PyBool_FromLong");
        PBFILER_BIND_PYTHON(object_is_true, "PyObject_IsTrue");
        PBFILER_BIND_PYTHON(object_is_instance, "PyObject_IsInstance");
        PBFILER_BIND_PYTHON(object_get_attr_string,
                            "PyObject_GetAttrString");
        PBFILER_BIND_PYTHON(callable_check, "PyCallable_Check");
        PBFILER_BIND_PYTHON(object_call_object, "PyObject_CallObject");
        PBFILER_BIND_PYTHON(object_str, "PyObject_Str");
        PBFILER_BIND_PYTHON(cfunction_new_ex, "PyCFunction_NewEx");
#undef PBFILER_BIND_PYTHON

        if (!missing.empty()) {
            error = "CPython runtime is missing required stable ABI symbols: "
                + missing;
            return false;
        }
        return true;
    } catch (const std::exception &exception) {
        error = std::string("CPython symbol resolution failed: ")
            + exception.what();
    } catch (...) {
        error = "CPython symbol resolution failed";
    }
    return false;
}

} // namespace pbfiler::platform

namespace pbfiler::script {
namespace {

using PyObject = platform::PythonObject;
using PySize = platform::PythonSize;
using PythonApi = platform::PythonApi;

constexpr int kPythonFileInput = 257;
constexpr int kMethodVarArgs = 0x0001;
constexpr std::size_t kMaximumValueDepth = 64;

template <typename T>
T &require_service(const std::shared_ptr<T> &service, const char *name)
{
    if (!service) {
        throw std::runtime_error(std::string(name) + " service is unavailable");
    }
    return *service;
}

std::string path_utf8(const std::filesystem::path &path)
{
    const auto text = path.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};
}

class PythonEngine final : public ScriptEngine {
public:
    explicit PythonEngine(PythonEngineOptions options)
        : options_(std::move(options)) {}

    ~PythonEngine() override { shutdown(); }

    void initialize(const ObjectModel &objects,
                    const ExecutionControl &control) override;
    Value execute(const ScriptInvocation &invocation,
                  const ExecutionControl &control) override;
    void request_cancel() override;

private:
    class Owned {
    public:
        Owned() = default;
        Owned(PythonApi *api, PyObject *value) : api_(api), value_(value) {}
        ~Owned() { reset(); }
        Owned(const Owned &) = delete;
        Owned &operator=(const Owned &) = delete;
        Owned(Owned &&other) noexcept
            : api_(std::exchange(other.api_, nullptr)),
              value_(std::exchange(other.value_, nullptr)) {}
        Owned &operator=(Owned &&other) noexcept
        {
            if (this != &other) {
                reset();
                api_ = std::exchange(other.api_, nullptr);
                value_ = std::exchange(other.value_, nullptr);
            }
            return *this;
        }
        PyObject *get() const noexcept { return value_; }
        PyObject *release() noexcept { return std::exchange(value_, nullptr); }
        explicit operator bool() const noexcept { return value_ != nullptr; }
        void reset(PyObject *value = nullptr)
        {
            if (value_ && api_) api_->dec_ref(value_);
            value_ = value;
        }

    private:
        PythonApi *api_ = nullptr;
        PyObject *value_ = nullptr;
    };

    struct ExternalGil {
        PythonEngine &engine;
        bool acquired = false;
        platform::PythonGilState state = 0;

        explicit ExternalGil(PythonEngine &value) : engine(value)
        {
            if (engine.owns_interpreter_) {
                engine.api_->eval_restore_thread(engine.saved_thread_state_);
                engine.saved_thread_state_ = nullptr;
            } else {
                state = engine.api_->gil_ensure();
            }
            acquired = true;
        }
        ~ExternalGil()
        {
            if (!acquired) return;
            if (engine.owns_interpreter_) {
                engine.saved_thread_state_ = engine.api_->eval_save_thread();
            } else {
                engine.api_->gil_release(state);
            }
        }
    };

    static PyObject *native_call(PyObject *, PyObject *arguments);
    static int trace_callback(PyObject *, platform::PythonFrameObject *, int,
                              PyObject *);

    void initialize_python_objects();
    void shutdown() noexcept;
    void release_python_objects() noexcept;
    std::string read_source(const ScriptInvocation &invocation,
                            const ExecutionControl &control) const;
    std::string error_text(std::string_view fallback) noexcept;
    [[noreturn]] void throw_python_error(std::string_view context);

    Owned to_python(const Value &value, std::size_t depth = 0);
    Value from_python(PyObject *value, std::size_t depth = 0);
    bool is_instance(PyObject *value, PyObject *type);
    std::string python_string(PyObject *value);
    Owned call(PyObject *callable, PyObject *arguments,
               std::string_view context);
    PyObject *find_entry_point(std::string_view dotted_name);
    Value dispatch(std::string_view service, std::string_view method,
                   const ValueArray &arguments);

    static Value file_record_value(const FileRecord &record);
    static Value id_array(const std::vector<ObjectId> &ids);
    static Value string_array(const std::vector<std::string> &values);
    static PaneSplit parse_split(std::string_view value);
    static SortDirection parse_direction(std::string_view value);
    static Value action_value(ActionResult result);

    static const Value &argument(const ValueArray &arguments, std::size_t index,
                                 const char *name);
    static std::string string_argument(const ValueArray &arguments,
                                       std::size_t index, const char *name);
    static ObjectId id_argument(const ValueArray &arguments, std::size_t index,
                                const char *name);
    static bool boolean_argument(const ValueArray &arguments, std::size_t index,
                                 bool fallback);
    static ValueObject object_argument(const ValueArray &arguments,
                                       std::size_t index);
    static std::vector<std::string> string_array_argument(
        const ValueArray &arguments, std::size_t index, const char *name);

    PythonEngineOptions options_;
    const ObjectModel *objects_ = nullptr;
    const ExecutionControl *active_control_ = nullptr;
    std::unique_ptr<platform::PythonRuntimeModule> module_;
    PythonApi *api_ = nullptr;
    bool owns_interpreter_ = false;
    std::thread::id initialization_thread_;
    platform::PythonThreadState *saved_thread_state_ = nullptr;
    std::atomic<bool> cancel_requested_{false};
    std::atomic<bool> execution_active_{false};

    PyObject *globals_ = nullptr;
    PyObject *execute_helper_ = nullptr;
    PyObject *invoke_helper_ = nullptr;
    PyObject *none_type_value_ = nullptr;
    PyObject *bool_type_ = nullptr;
    PyObject *int_type_ = nullptr;
    PyObject *float_type_ = nullptr;
    PyObject *string_type_ = nullptr;
    PyObject *list_type_ = nullptr;
    PyObject *tuple_type_ = nullptr;
    PyObject *dict_type_ = nullptr;
    PyObject *runtime_error_type_ = nullptr;

    inline static thread_local PythonEngine *active_engine_ = nullptr;
};

constexpr const char kBootstrap[] = R"PYTHON(
import traceback as _pb_traceback

def _pb_execute(source, filename, namespace, _compile=compile, _exec=exec,
                _format=_pb_traceback.format_exception,
                _error=RuntimeError, _base=BaseException):
    namespace.pop("result", None)
    try:
        _exec(_compile(source, filename, "exec"), namespace, namespace)
        return namespace.get("result", None)
    except _base as exception:
        detail = "".join(_format(type(exception), exception,
                                 exception.__traceback__))
        raise _error(detail) from exception

def _pb_invoke(function, arguments, _format=_pb_traceback.format_exception,
               _error=RuntimeError, _base=BaseException):
    try:
        return function(arguments)
    except _base as exception:
        detail = "".join(_format(type(exception), exception,
                                 exception.__traceback__))
        raise _error(detail) from exception

class App:
    @staticmethod
    def version(): return _pb_native_call("App", "version", [])
    @staticmethod
    def command(command, arguments=None):
        return _pb_native_call("App", "command", [command, arguments])
    @staticmethod
    def exit(): return _pb_native_call("App", "exit", [])

class Pane:
    @staticmethod
    def ids(): return _pb_native_call("Pane", "ids", [])
    @staticmethod
    def focused(): return _pb_native_call("Pane", "focused", [])
    @staticmethod
    def create(split_from=None, split="none"):
        return _pb_native_call("Pane", "create", [split_from, split])
    @staticmethod
    def close(pane): return _pb_native_call("Pane", "close", [pane])
    @staticmethod
    def focus(pane): return _pb_native_call("Pane", "focus", [pane])

class Tab:
    @staticmethod
    def ids(pane): return _pb_native_call("Tab", "ids", [pane])
    @staticmethod
    def active(pane): return _pb_native_call("Tab", "active", [pane])
    @staticmethod
    def open(pane, path, activate=True):
        return _pb_native_call("Tab", "open", [pane, path, activate])
    @staticmethod
    def close(tab): return _pb_native_call("Tab", "close", [tab])
    @staticmethod
    def activate(tab): return _pb_native_call("Tab", "activate", [tab])
    @staticmethod
    def move(tab, destination_pane, destination_index):
        return _pb_native_call("Tab", "move",
                               [tab, destination_pane, destination_index])
    @staticmethod
    def path(tab): return _pb_native_call("Tab", "path", [tab])
    @staticmethod
    def navigate(tab, path):
        return _pb_native_call("Tab", "navigate", [tab, path])

class FileList:
    @staticmethod
    def entries(tab): return _pb_native_call("FileList", "entries", [tab])
    @staticmethod
    def selection(tab): return _pb_native_call("FileList", "selection", [tab])
    @staticmethod
    def select(tab, paths, replace=True):
        return _pb_native_call("FileList", "select", [tab, paths, replace])
    @staticmethod
    def sort(tab): return _pb_native_call("FileList", "sort", [tab])
    @staticmethod
    def setSort(tab, column, direction="ascending", folders_first=True):
        return _pb_native_call("FileList", "setSort",
                               [tab, column, direction, folders_first])
    @staticmethod
    def filter(tab): return _pb_native_call("FileList", "filter", [tab])
    @staticmethod
    def setFilter(tab, value):
        return _pb_native_call("FileList", "setFilter", [tab, value])

class Fs:
    @staticmethod
    def exists(path): return _pb_native_call("Fs", "exists", [path])
    @staticmethod
    def stat(path): return _pb_native_call("Fs", "stat", [path])
    @staticmethod
    def copy(sources, destination, options=None):
        return _pb_native_call("Fs", "copy", [sources, destination, options])
    @staticmethod
    def move(sources, destination, options=None):
        return _pb_native_call("Fs", "move", [sources, destination, options])
    @staticmethod
    def remove(paths, options=None):
        return _pb_native_call("Fs", "remove", [paths, options])
    @staticmethod
    def createDirectory(path):
        return _pb_native_call("Fs", "createDirectory", [path])
    @staticmethod
    def writeText(path, text, overwrite=False):
        return _pb_native_call("Fs", "writeText", [path, text, overwrite])
    @staticmethod
    def setAttributes(path, attributes=None):
        return _pb_native_call("Fs", "setAttributes", [path, attributes])

class UI:
    @staticmethod
    def message(title, text):
        return _pb_native_call("UI", "message", [title, text])
    @staticmethod
    def toast(text): return _pb_native_call("UI", "toast", [text])
    @staticmethod
    def status(text): return _pb_native_call("UI", "status", [text])

class Config:
    @staticmethod
    def get(key): return _pb_native_call("Config", "get", [key])
    @staticmethod
    def set(key, value): return _pb_native_call("Config", "set", [key, value])
    @staticmethod
    def erase(key): return _pb_native_call("Config", "erase", [key])
    @staticmethod
    def save(): return _pb_native_call("Config", "save", [])
    @staticmethod
    def activeTheme(): return _pb_native_call("Config", "activeTheme", [])
    @staticmethod
    def setActiveTheme(theme):
        return _pb_native_call("Config", "setActiveTheme", [theme])

class _EventKind:
    AppStarted = "app-started"
    AppExiting = "app-exiting"
    FolderChanged = "folder-changed"
    SelectionChanged = "selection-changed"
    ActiveTabChanged = "active-tab-changed"

class Event:
    Kind = _EventKind
    @staticmethod
    def available(): return _pb_native_call("Event", "available", [])

class _PbObjects: pass
pb = _PbObjects()
pb.App, pb.Pane, pb.Tab, pb.FileList = App, Pane, Tab, FileList
pb.Fs, pb.UI, pb.Config, pb.Event = Fs, UI, Config, Event
)PYTHON";

} // namespace

void PythonEngine::initialize(const ObjectModel &objects,
                              const ExecutionControl &control)
{
    control.throw_if_interrupted();
    objects_ = &objects;

    auto discovery = platform::make_python_runtime_discovery(
        options_.configured_runtime);
    StandardPythonCandidatePolicy policy(std::move(discovery.inputs));
    PythonLocator locator;
    auto detection = locator.detect(policy, discovery.probe, control);
    if (!detection.runtime) {
        control.throw_if_interrupted();
        std::ostringstream message;
        message << "Python 3.11 or newer was not found";
        if (detection.attempts.empty()) {
            message << "; no interpreter candidates were available";
        } else {
            message << ". Detection attempts:";
            for (const auto &attempt : detection.attempts) {
                message << "\n - " << attempt.candidate.command << ": "
                        << (attempt.error.empty() ? "not usable" : attempt.error);
            }
        }
        throw std::runtime_error(message.str());
    }

    std::string load_error;
    module_ = platform::load_python_runtime(*detection.runtime, load_error);
    if (!module_) {
        throw std::runtime_error(load_error.empty()
            ? "The detected CPython runtime could not be loaded"
            : load_error);
    }
    api_ = &module_->api();
    initialization_thread_ = std::this_thread::get_id();

    owns_interpreter_ = api_->is_initialized() == 0;
    platform::PythonGilState external_state = 0;
    bool external_gil = false;
    if (owns_interpreter_) {
        api_->initialize_ex(0);
        if (api_->is_initialized() == 0) {
            module_.reset();
            api_ = nullptr;
            throw std::runtime_error("CPython initialization failed");
        }
    } else {
        external_state = api_->gil_ensure();
        external_gil = true;
    }

    try {
        control.throw_if_interrupted();
        initialize_python_objects();
        control.throw_if_interrupted();
    } catch (...) {
        release_python_objects();
        if (owns_interpreter_) {
            api_->finalize_ex();
        } else if (external_gil) {
            api_->gil_release(external_state);
        }
        module_.reset();
        api_ = nullptr;
        owns_interpreter_ = false;
        throw;
    }

    if (owns_interpreter_) {
        saved_thread_state_ = api_->eval_save_thread();
    } else {
        api_->gil_release(external_state);
    }
}

void PythonEngine::initialize_python_objects()
{
    globals_ = api_->dict_new();
    if (!globals_) throw_python_error("Python globals creation failed");

    auto *builtins = api_->eval_get_builtins();
    if (!builtins
        || api_->dict_set_item_string(globals_, "__builtins__", builtins) != 0) {
        throw_python_error("Python builtins initialization failed");
    }

    const auto retain_builtin = [this, builtins](const char *name) -> PyObject * {
        auto *value = api_->dict_get_item_string(builtins, name);
        if (!value) {
            throw std::runtime_error(std::string("CPython builtins is missing ")
                                     + name);
        }
        api_->inc_ref(value);
        return value;
    };
    none_type_value_ = retain_builtin("None");
    bool_type_ = retain_builtin("bool");
    int_type_ = retain_builtin("int");
    float_type_ = retain_builtin("float");
    string_type_ = retain_builtin("str");
    list_type_ = retain_builtin("list");
    tuple_type_ = retain_builtin("tuple");
    dict_type_ = retain_builtin("dict");
    runtime_error_type_ = retain_builtin("RuntimeError");

    static platform::PythonMethodDef method{
        "_pb_native_call", &PythonEngine::native_call, kMethodVarArgs,
        "Dispatch a pbFiler ObjectModel call."};
    Owned native(api_, api_->cfunction_new_ex(&method, nullptr, nullptr));
    if (!native
        || api_->dict_set_item_string(globals_, "_pb_native_call",
                                      native.get()) != 0) {
        throw_python_error("Python ObjectModel bridge creation failed");
    }

    Owned bootstrap(api_, api_->run_string_flags(
        kBootstrap, kPythonFileInput, globals_, globals_, nullptr));
    if (!bootstrap) throw_python_error("Python adapter bootstrap failed");

    execute_helper_ = api_->dict_get_item_string(globals_, "_pb_execute");
    invoke_helper_ = api_->dict_get_item_string(globals_, "_pb_invoke");
    if (!execute_helper_ || !invoke_helper_) {
        throw std::runtime_error("Python adapter bootstrap did not install helpers");
    }
    api_->inc_ref(execute_helper_);
    api_->inc_ref(invoke_helper_);
}

void PythonEngine::release_python_objects() noexcept
{
    if (!api_) return;
    const auto release = [this](PyObject *&value) {
        if (value) api_->dec_ref(std::exchange(value, nullptr));
    };
    release(execute_helper_);
    release(invoke_helper_);
    release(globals_);
    release(none_type_value_);
    release(bool_type_);
    release(int_type_);
    release(float_type_);
    release(string_type_);
    release(list_type_);
    release(tuple_type_);
    release(dict_type_);
    release(runtime_error_type_);
}

void PythonEngine::shutdown() noexcept
{
    if (!module_ || !api_) return;
    cancel_requested_.store(true, std::memory_order_release);

    if (owns_interpreter_) {
        // CPython requires finalization on the thread that initialized the
        // interpreter.  If host teardown occurs elsewhere, retaining the
        // module/interpreter until process exit is safer than cross-thread
        // Py_FinalizeEx or unloading live CPython code.
        if (initialization_thread_ != std::this_thread::get_id()
            || !saved_thread_state_) {
            module_->keep_loaded_until_process_exit();
            module_.reset();
            api_ = nullptr;
            return;
        }
        api_->eval_restore_thread(saved_thread_state_);
        saved_thread_state_ = nullptr;
        release_python_objects();
        api_->finalize_ex();
    } else if (api_->is_initialized() != 0) {
        const auto state = api_->gil_ensure();
        release_python_objects();
        api_->gil_release(state);
    }
    module_.reset();
    api_ = nullptr;
}

std::string PythonEngine::read_source(const ScriptInvocation &invocation,
                                      const ExecutionControl &control) const
{
    if (!invocation.source.empty()) {
        return invocation.source;
    }
    if (invocation.file.empty()) {
        throw std::runtime_error(
            "Python invocation has neither source nor file");
    }
    std::ifstream input(invocation.file, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Python file could not be opened: "
                                 + path_utf8(invocation.file));
    }
    std::string result;
    char buffer[64 * 1024];
    while (input) {
        control.throw_if_interrupted();
        input.read(buffer, static_cast<std::streamsize>(sizeof buffer));
        const auto count = input.gcount();
        if (count > 0) result.append(buffer, static_cast<std::size_t>(count));
    }
    if (!input.eof()) {
        throw std::runtime_error("Python file could not be read: "
                                 + path_utf8(invocation.file));
    }
    return result;
}

Value PythonEngine::execute(const ScriptInvocation &invocation,
                            const ExecutionControl &control)
{
    control.throw_if_interrupted();
    const auto source = read_source(invocation, control);
    const auto filename = !invocation.source.empty() || invocation.file.empty()
        ? std::string("<pbFiler-python>") : path_utf8(invocation.file);

    ExternalGil gil(*this);
    cancel_requested_.store(false, std::memory_order_release);
    active_control_ = &control;
    active_engine_ = this;
    execution_active_.store(true, std::memory_order_release);
    api_->eval_set_trace(&PythonEngine::trace_callback, nullptr);

    const auto cleanup = [this]() noexcept {
        api_->eval_set_trace(nullptr, nullptr);
        if (api_->err_occurred()) api_->err_clear();
        execution_active_.store(false, std::memory_order_release);
        active_engine_ = nullptr;
        active_control_ = nullptr;
    };

    try {
        auto python_arguments = to_python(Value(invocation.arguments));
        if (api_->dict_set_item_string(globals_, "args",
                                       python_arguments.get()) != 0) {
            throw_python_error("Python arguments installation failed");
        }

        Owned helper_arguments(api_, api_->tuple_new(3));
        if (!helper_arguments) {
            throw_python_error("Python call tuple creation failed");
        }
        auto source_value = to_python(Value(source));
        auto filename_value = to_python(Value(filename));
        api_->inc_ref(globals_);
        Owned globals_value(api_, globals_);
        if (api_->tuple_set_item(helper_arguments.get(), 0,
                                 source_value.release()) != 0
            || api_->tuple_set_item(helper_arguments.get(), 1,
                                    filename_value.release()) != 0
            || api_->tuple_set_item(helper_arguments.get(), 2,
                                    globals_value.release()) != 0) {
            throw_python_error("Python execution tuple initialization failed");
        }
        auto result = call(execute_helper_, helper_arguments.get(),
                           "Python execution failed");

        if (!invocation.entry_point.empty()) {
            Owned entry(api_, find_entry_point(invocation.entry_point));
            if (!entry) {
                throw std::runtime_error("Python entry point was not found: "
                                         + invocation.entry_point);
            }
            if (api_->callable_check(entry.get()) == 0) {
                throw std::runtime_error("Python entry point is not callable: "
                                         + invocation.entry_point);
            }
            Owned invoke_arguments(api_, api_->tuple_new(2));
            if (!invoke_arguments) {
                throw_python_error("Python invocation tuple creation failed");
            }
            auto argument_value = to_python(Value(invocation.arguments));
            if (api_->tuple_set_item(invoke_arguments.get(), 0,
                                     entry.release()) != 0
                || api_->tuple_set_item(invoke_arguments.get(), 1,
                                        argument_value.release()) != 0) {
                throw_python_error("Python invocation tuple initialization failed");
            }
            result = call(invoke_helper_, invoke_arguments.get(),
                          "Python entry point failed");
        }

        auto value = from_python(result.get());
        control.throw_if_interrupted();
        cleanup();
        return value;
    } catch (...) {
        cleanup();
        control.throw_if_interrupted();
        throw;
    }
}

void PythonEngine::request_cancel()
{
    cancel_requested_.store(true, std::memory_order_release);
    if (execution_active_.load(std::memory_order_acquire) && api_) {
        // CPython documents PyErr_SetInterrupt as callable without holding the
        // GIL.  The per-thread trace callback remains the authoritative check
        // and maps the host's cancel/timeout reason back to ScriptHost.
        api_->err_set_interrupt();
    }
}

int PythonEngine::trace_callback(PyObject *, platform::PythonFrameObject *, int,
                                 PyObject *)
{
    auto *engine = active_engine_;
    if (!engine || !engine->active_control_) return 0;
    const auto interrupted = engine->cancel_requested_.load(
                                 std::memory_order_acquire)
        || engine->active_control_->interrupted();
    if (!interrupted) return 0;
    const char *message = engine->active_control_->timed_out()
        ? "Python execution timed out" : "Python execution was cancelled";
    engine->api_->err_set_string(engine->runtime_error_type_, message);
    return -1;
}

PythonEngine::Owned PythonEngine::call(PyObject *callable, PyObject *arguments,
                                       std::string_view context)
{
    Owned result(api_, api_->object_call_object(callable, arguments));
    if (!result) {
        if (active_control_ && active_control_->interrupted()) {
            api_->err_clear();
            active_control_->throw_if_interrupted();
        }
        throw_python_error(context);
    }
    return result;
}

PyObject *PythonEngine::find_entry_point(std::string_view dotted_name)
{
    const auto dot = dotted_name.find('.');
    const auto first = dotted_name.substr(0, dot);
    auto *value = api_->dict_get_item_string(globals_,
        std::string(first).c_str());
    if (!value) return nullptr;
    api_->inc_ref(value);

    std::size_t position = dot;
    while (position != std::string_view::npos) {
        const auto start = position + 1;
        position = dotted_name.find('.', start);
        const auto part = dotted_name.substr(start, position - start);
        if (part.empty()) {
            api_->dec_ref(value);
            return nullptr;
        }
        auto *next = api_->object_get_attr_string(value,
            std::string(part).c_str());
        api_->dec_ref(value);
        if (!next) {
            api_->err_clear();
            return nullptr;
        }
        value = next;
    }
    return value;
}

std::string PythonEngine::python_string(PyObject *value)
{
    PySize size = 0;
    const auto *text = api_->unicode_as_utf8_and_size(value, &size);
    if (!text || size < 0) throw_python_error("Python string conversion failed");
    return {text, static_cast<std::size_t>(size)};
}

bool PythonEngine::is_instance(PyObject *value, PyObject *type)
{
    const auto result = api_->object_is_instance(value, type);
    if (result < 0) throw_python_error("Python type check failed");
    return result != 0;
}

std::string PythonEngine::error_text(std::string_view fallback) noexcept
{
    if (!api_ || !api_->err_occurred()) return std::string(fallback);
    PyObject *type = nullptr;
    PyObject *value = nullptr;
    PyObject *traceback = nullptr;
    api_->err_fetch(&type, &value, &traceback);
    api_->err_normalize_exception(&type, &value, &traceback);

    std::string result(fallback);
    auto *display = value ? value : type;
    if (display) {
        auto *text = api_->object_str(display);
        if (text) {
            PySize size = 0;
            if (const auto *bytes = api_->unicode_as_utf8_and_size(text, &size);
                bytes && size >= 0) {
                result.assign(bytes, static_cast<std::size_t>(size));
            } else {
                api_->err_clear();
            }
            api_->dec_ref(text);
        } else {
            api_->err_clear();
        }
    }
    if (type) api_->dec_ref(type);
    if (value) api_->dec_ref(value);
    if (traceback) api_->dec_ref(traceback);
    return result;
}

[[noreturn]] void PythonEngine::throw_python_error(std::string_view context)
{
    auto detail = error_text("unknown CPython error");
    throw std::runtime_error(std::string(context) + ": " + detail);
}

PythonEngine::Owned PythonEngine::to_python(const Value &value,
                                            std::size_t depth)
{
    if (depth > kMaximumValueDepth) {
        throw std::runtime_error("Value exceeds the Python conversion depth limit");
    }
    if (std::holds_alternative<std::monostate>(value.data)) {
        api_->inc_ref(none_type_value_);
        return Owned(api_, none_type_value_);
    }
    if (const auto *boolean = std::get_if<bool>(&value.data)) {
        return Owned(api_, api_->bool_from_long(*boolean ? 1L : 0L));
    }
    if (const auto *integer = std::get_if<std::int64_t>(&value.data)) {
        return Owned(api_, api_->long_from_long_long(
            static_cast<long long>(*integer)));
    }
    if (const auto *number = std::get_if<double>(&value.data)) {
        if (!std::isfinite(*number)) {
            throw std::runtime_error("Non-finite numbers cannot cross the Python API");
        }
        return Owned(api_, api_->float_from_double(*number));
    }
    if (const auto *text = std::get_if<std::string>(&value.data)) {
        if (text->size() > static_cast<std::size_t>(
                std::numeric_limits<PySize>::max())) {
            throw std::runtime_error("String is too large for CPython");
        }
        auto result = Owned(api_, api_->unicode_from_string_and_size(
            text->data(), static_cast<PySize>(text->size())));
        if (!result) throw_python_error("UTF-8 conversion to Python failed");
        return result;
    }
    if (const auto *array = std::get_if<ValueArray>(&value.data)) {
        if (array->size() > static_cast<std::size_t>(
                std::numeric_limits<PySize>::max())) {
            throw std::runtime_error("Array is too large for CPython");
        }
        Owned result(api_, api_->list_new(static_cast<PySize>(array->size())));
        if (!result) throw_python_error("Python list creation failed");
        for (std::size_t index = 0; index < array->size(); ++index) {
            auto item = to_python((*array)[index], depth + 1);
            auto *transferred = item.release();
            if (api_->list_set_item(result.get(), static_cast<PySize>(index),
                                    transferred) != 0) {
                throw_python_error("Python list population failed");
            }
        }
        return result;
    }
    const auto &object = std::get<ValueObject>(value.data);
    Owned result(api_, api_->dict_new());
    if (!result) throw_python_error("Python dictionary creation failed");
    for (const auto &[key, member] : object) {
        auto item = to_python(member, depth + 1);
        if (api_->dict_set_item_string(result.get(), key.c_str(), item.get()) != 0) {
            throw_python_error("Python dictionary population failed");
        }
    }
    return result;
}

Value PythonEngine::from_python(PyObject *value, std::size_t depth)
{
    if (!value || value == none_type_value_) return {};
    if (depth > kMaximumValueDepth) {
        throw std::runtime_error("Python value exceeds the conversion depth limit");
    }
    if (is_instance(value, bool_type_)) {
        const auto result = api_->object_is_true(value);
        if (result < 0) throw_python_error("Python boolean conversion failed");
        return Value(result != 0);
    }
    if (is_instance(value, int_type_)) {
        int overflow = 0;
        const auto result = api_->long_as_long_long_and_overflow(value, &overflow);
        if (overflow != 0) {
            api_->err_clear();
            throw std::runtime_error("Python integer exceeds the Value integer range");
        }
        if (api_->err_occurred()) {
            throw_python_error("Python integer conversion failed");
        }
        return Value(static_cast<std::int64_t>(result));
    }
    if (is_instance(value, float_type_)) {
        const auto result = api_->float_as_double(value);
        if (api_->err_occurred()) {
            throw_python_error("Python float conversion failed");
        }
        if (!std::isfinite(result)) {
            throw std::runtime_error("Non-finite Python numbers are unsupported");
        }
        return Value(result);
    }
    if (is_instance(value, string_type_)) return Value(python_string(value));

    const auto sequence = is_instance(value, list_type_)
        || is_instance(value, tuple_type_);
    if (sequence) {
        const auto is_list = is_instance(value, list_type_);
        const auto size = is_list ? api_->list_size(value) : api_->tuple_size(value);
        if (size < 0) throw_python_error("Python sequence conversion failed");
        ValueArray result;
        result.reserve(static_cast<std::size_t>(size));
        for (PySize index = 0; index < size; ++index) {
            auto *item = is_list ? api_->list_get_item(value, index)
                                 : api_->tuple_get_item(value, index);
            if (!item) throw_python_error("Python sequence item access failed");
            result.push_back(from_python(item, depth + 1));
        }
        return Value(std::move(result));
    }
    if (is_instance(value, dict_type_)) {
        ValueObject result;
        PySize position = 0;
        PyObject *key = nullptr;
        PyObject *member = nullptr;
        while (api_->dict_next(value, &position, &key, &member) != 0) {
            if (!is_instance(key, string_type_)) {
                throw std::runtime_error(
                    "Python dictionaries exposed to pbFiler require string keys");
            }
            result.insert_or_assign(python_string(key),
                                    from_python(member, depth + 1));
        }
        return Value(std::move(result));
    }
    throw std::runtime_error(
        "Unsupported Python value; expected None, bool, int, float, str, list, tuple, or dict");
}

PyObject *PythonEngine::native_call(PyObject *, PyObject *arguments)
{
    auto *engine = active_engine_;
    if (!engine) return nullptr;
    try {
        const auto size = engine->api_->tuple_size(arguments);
        if (size != 3) {
            throw std::runtime_error(
                "pbFiler native dispatch expects service, method, and arguments");
        }
        auto *service_value = engine->api_->tuple_get_item(arguments, 0);
        auto *method_value = engine->api_->tuple_get_item(arguments, 1);
        auto *arguments_value = engine->api_->tuple_get_item(arguments, 2);
        if (!service_value || !method_value || !arguments_value) {
            throw std::runtime_error("pbFiler native dispatch arguments are invalid");
        }
        const auto service = engine->python_string(service_value);
        const auto method = engine->python_string(method_value);
        auto converted = engine->from_python(arguments_value);
        const auto *array = std::get_if<ValueArray>(&converted.data);
        if (!array) {
            throw std::runtime_error("pbFiler native arguments must be a list");
        }
        engine->active_control_->throw_if_interrupted();
        auto result = engine->dispatch(service, method, *array);
        engine->active_control_->throw_if_interrupted();
        return engine->to_python(result).release();
    } catch (const std::exception &exception) {
        if (engine->api_->err_occurred()) engine->api_->err_clear();
        engine->api_->err_set_string(engine->runtime_error_type_,
                                     exception.what());
    } catch (...) {
        if (engine->api_->err_occurred()) engine->api_->err_clear();
        engine->api_->err_set_string(engine->runtime_error_type_,
                                     "pbFiler native call failed");
    }
    return nullptr;
}

Value PythonEngine::file_record_value(const FileRecord &record)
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

Value PythonEngine::id_array(const std::vector<ObjectId> &ids)
{
    ValueArray result;
    result.reserve(ids.size());
    for (const auto id : ids) {
        if (id > static_cast<ObjectId>(std::numeric_limits<std::int64_t>::max())) {
            throw std::runtime_error("Object id exceeds the Value integer range");
        }
        result.emplace_back(static_cast<std::int64_t>(id));
    }
    return Value(std::move(result));
}

Value PythonEngine::string_array(const std::vector<std::string> &values)
{
    ValueArray result;
    result.reserve(values.size());
    for (const auto &value : values) result.emplace_back(value);
    return Value(std::move(result));
}

PaneSplit PythonEngine::parse_split(std::string_view value)
{
    if (value.empty() || value == "none") return PaneSplit::None;
    if (value == "horizontal") return PaneSplit::Horizontal;
    if (value == "vertical") return PaneSplit::Vertical;
    throw std::runtime_error("split must be none, horizontal, or vertical");
}

SortDirection PythonEngine::parse_direction(std::string_view value)
{
    if (value == "ascending" || value == "asc") {
        return SortDirection::Ascending;
    }
    if (value == "descending" || value == "desc") {
        return SortDirection::Descending;
    }
    throw std::runtime_error("sort direction must be ascending or descending");
}

Value PythonEngine::action_value(ActionResult result)
{
    if (!result.success) {
        throw std::runtime_error(result.error.empty()
            ? "pbFiler action failed" : result.error);
    }
    return result.value.is_null() ? Value(true) : std::move(result.value);
}

const Value &PythonEngine::argument(const ValueArray &arguments,
                                    std::size_t index, const char *name)
{
    if (index >= arguments.size()) {
        throw std::runtime_error(std::string("Missing argument: ") + name);
    }
    return arguments[index];
}

std::string PythonEngine::string_argument(const ValueArray &arguments,
                                          std::size_t index, const char *name)
{
    const auto *value = std::get_if<std::string>(
        &argument(arguments, index, name).data);
    if (!value) throw std::runtime_error(std::string(name) + " must be a string");
    return *value;
}

ObjectId PythonEngine::id_argument(const ValueArray &arguments,
                                   std::size_t index, const char *name)
{
    const auto *value = std::get_if<std::int64_t>(
        &argument(arguments, index, name).data);
    if (!value || *value < 0) {
        throw std::runtime_error(std::string(name)
                                 + " must be a non-negative integer");
    }
    return static_cast<ObjectId>(*value);
}

bool PythonEngine::boolean_argument(const ValueArray &arguments,
                                    std::size_t index, bool fallback)
{
    if (index >= arguments.size() || arguments[index].is_null()) return fallback;
    const auto *value = std::get_if<bool>(&arguments[index].data);
    if (!value) throw std::runtime_error("Boolean argument expected");
    return *value;
}

ValueObject PythonEngine::object_argument(const ValueArray &arguments,
                                          std::size_t index)
{
    if (index >= arguments.size() || arguments[index].is_null()) return {};
    const auto *value = std::get_if<ValueObject>(&arguments[index].data);
    if (!value) throw std::runtime_error("Options must be a dictionary");
    return *value;
}

std::vector<std::string> PythonEngine::string_array_argument(
    const ValueArray &arguments, std::size_t index, const char *name)
{
    const auto *array = std::get_if<ValueArray>(
        &argument(arguments, index, name).data);
    if (!array) throw std::runtime_error(std::string(name) + " must be a list");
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

Value PythonEngine::dispatch(std::string_view service, std::string_view method,
                             const ValueArray &arguments)
{
    const auto &services = objects_->services();
    if (service == "App") {
        auto &app = require_service(services.app, "App");
        if (method == "version") return Value(app.version());
        if (method == "command") {
            return action_value(app.execute_command(
                string_argument(arguments, 0, "command"),
                object_argument(arguments, 1), *active_control_));
        }
        if (method == "exit") {
            app.request_exit();
            return Value(true);
        }
    } else if (service == "Pane") {
        auto &pane = require_service(services.pane, "Pane");
        if (method == "ids") return id_array(pane.ids());
        if (method == "focused") {
            const auto value = pane.focused();
            if (!value) return {};
            if (*value > static_cast<ObjectId>(
                    std::numeric_limits<std::int64_t>::max())) {
                throw std::runtime_error("Object id exceeds the Value integer range");
            }
            return Value(static_cast<std::int64_t>(*value));
        }
        if (method == "create") {
            std::optional<ObjectId> from;
            if (!argument(arguments, 0, "split_from").is_null()) {
                from = id_argument(arguments, 0, "split_from");
            }
            return action_value(pane.create(from, parse_split(
                string_argument(arguments, 1, "split"))));
        }
        if (method == "close") {
            return action_value(pane.close(id_argument(arguments, 0, "pane")));
        }
        if (method == "focus") {
            return action_value(pane.focus(id_argument(arguments, 0, "pane")));
        }
    } else if (service == "Tab") {
        auto &tab = require_service(services.tab, "Tab");
        if (method == "ids") return id_array(tab.ids(
            id_argument(arguments, 0, "pane")));
        if (method == "active") {
            const auto value = tab.active(id_argument(arguments, 0, "pane"));
            if (!value) return {};
            if (*value > static_cast<ObjectId>(
                    std::numeric_limits<std::int64_t>::max())) {
                throw std::runtime_error("Object id exceeds the Value integer range");
            }
            return Value(static_cast<std::int64_t>(*value));
        }
        if (method == "open") {
            return action_value(tab.open(id_argument(arguments, 0, "pane"),
                string_argument(arguments, 1, "path"),
                boolean_argument(arguments, 2, true)));
        }
        if (method == "close") {
            return action_value(tab.close(id_argument(arguments, 0, "tab")));
        }
        if (method == "activate") {
            return action_value(tab.activate(id_argument(arguments, 0, "tab")));
        }
        if (method == "move") {
            const auto index = id_argument(arguments, 2, "destination_index");
            if (index > static_cast<ObjectId>(
                    std::numeric_limits<std::size_t>::max())) {
                throw std::runtime_error("Destination index is too large");
            }
            return action_value(tab.move(id_argument(arguments, 0, "tab"),
                id_argument(arguments, 1, "destination_pane"),
                static_cast<std::size_t>(index)));
        }
        if (method == "path") {
            const auto value = tab.path(id_argument(arguments, 0, "tab"));
            return value ? Value(*value) : Value{};
        }
        if (method == "navigate") {
            return action_value(tab.navigate(id_argument(arguments, 0, "tab"),
                string_argument(arguments, 1, "path")));
        }
    } else if (service == "FileList") {
        auto &list = require_service(services.file_list, "FileList");
        const auto tab = id_argument(arguments, 0, "tab");
        if (method == "entries") {
            ValueArray result;
            for (const auto &entry : list.entries(tab)) {
                result.push_back(file_record_value(entry));
            }
            return Value(std::move(result));
        }
        if (method == "selection") return string_array(list.selected_paths(tab));
        if (method == "select") {
            return action_value(list.select(tab,
                string_array_argument(arguments, 1, "paths"),
                boolean_argument(arguments, 2, true)));
        }
        if (method == "sort") {
            const auto sort = list.sort(tab);
            return Value(ValueObject{{"column", sort.column},
                {"direction", sort.direction == SortDirection::Ascending
                    ? Value("ascending") : Value("descending")},
                {"foldersFirst", sort.folders_first}});
        }
        if (method == "setSort") {
            SortSpec sort;
            sort.column = string_argument(arguments, 1, "column");
            sort.direction = parse_direction(
                string_argument(arguments, 2, "direction"));
            sort.folders_first = boolean_argument(arguments, 3, true);
            return action_value(list.set_sort(tab, sort));
        }
        if (method == "filter") return Value(list.filter(tab));
        if (method == "setFilter") {
            return action_value(list.set_filter(tab,
                string_argument(arguments, 1, "filter")));
        }
    } else if (service == "Fs") {
        auto &fs = require_service(services.fs, "Fs");
        if (method == "exists") {
            return Value(fs.exists(string_argument(arguments, 0, "path")));
        }
        if (method == "stat") {
            const auto result = fs.stat(string_argument(arguments, 0, "path"));
            return result ? file_record_value(*result) : Value{};
        }
        if (method == "copy") {
            auto result = fs.copy(string_array_argument(arguments, 0, "sources"),
                string_argument(arguments, 1, "destination"),
                object_argument(arguments, 2), {}, *active_control_);
            active_control_->throw_if_interrupted();
            return action_value(std::move(result));
        }
        if (method == "move") {
            auto result = fs.move(string_array_argument(arguments, 0, "sources"),
                string_argument(arguments, 1, "destination"),
                object_argument(arguments, 2), {}, *active_control_);
            active_control_->throw_if_interrupted();
            return action_value(std::move(result));
        }
        if (method == "remove") {
            auto result = fs.remove(string_array_argument(arguments, 0, "paths"),
                object_argument(arguments, 1), {}, *active_control_);
            active_control_->throw_if_interrupted();
            return action_value(std::move(result));
        }
        if (method == "createDirectory") {
            return action_value(fs.create_directory(
                string_argument(arguments, 0, "path")));
        }
        if (method == "writeText") {
            return action_value(fs.write_text(
                string_argument(arguments, 0, "path"),
                string_argument(arguments, 1, "text"),
                boolean_argument(arguments, 2, false)));
        }
        if (method == "setAttributes") {
            return action_value(fs.set_attributes(
                string_argument(arguments, 0, "path"),
                object_argument(arguments, 1)));
        }
    } else if (service == "UI") {
        auto &ui = require_service(services.ui, "UI");
        if (method == "message") {
            ui.message(string_argument(arguments, 0, "title"),
                       string_argument(arguments, 1, "text"));
            return Value(true);
        }
        if (method == "toast") {
            ui.toast(string_argument(arguments, 0, "text"));
            return Value(true);
        }
        if (method == "status") {
            ui.set_status(string_argument(arguments, 0, "text"));
            return Value(true);
        }
    } else if (service == "Config") {
        auto &config = require_service(services.config, "Config");
        if (method == "get") {
            return config.get(string_argument(arguments, 0, "key"));
        }
        if (method == "set") {
            return action_value(config.set(string_argument(arguments, 0, "key"),
                argument(arguments, 1, "value")));
        }
        if (method == "erase") {
            return action_value(config.erase(
                string_argument(arguments, 0, "key")));
        }
        if (method == "save") return action_value(config.save());
        if (method == "activeTheme") return Value(config.active_theme());
        if (method == "setActiveTheme") {
            return action_value(config.set_active_theme(
                string_argument(arguments, 0, "theme")));
        }
    } else if (service == "Event" && method == "available") {
        return Value(static_cast<bool>(services.event));
    }
    throw std::runtime_error("Unknown pbFiler Python API call: "
                             + std::string(service) + "." + std::string(method));
}

std::unique_ptr<ScriptEngine> make_python_engine(PythonEngineOptions options)
{
    return std::make_unique<PythonEngine>(std::move(options));
}

} // namespace pbfiler::script
