#pragma once

#include "script/python_locator.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace pbfiler::platform {

// CPython is deliberately not a build dependency.  These opaque declarations
// mirror the public C ABI types needed by the adapter without including
// Python.h.  Platform implementations resolve every entry point from the
// selected runtime at ScriptEngine::initialize() time.
struct PythonObject;
struct PythonThreadState;
struct PythonFrameObject;

using PythonSize = std::intptr_t;
using PythonGilState = int;
using PythonCFunction = PythonObject *(*)(PythonObject *, PythonObject *);
using PythonTraceFunction = int (*)(PythonObject *, PythonFrameObject *, int,
                                    PythonObject *);

struct PythonMethodDef {
    const char *name = nullptr;
    PythonCFunction function = nullptr;
    int flags = 0;
    const char *documentation = nullptr;
};

struct PythonApi {
    const char *(*get_version)() = nullptr;
    int (*is_initialized)() = nullptr;
    void (*initialize_ex)(int) = nullptr;
    int (*finalize_ex)() = nullptr;
    PythonThreadState *(*eval_save_thread)() = nullptr;
    void (*eval_restore_thread)(PythonThreadState *) = nullptr;
    PythonGilState (*gil_ensure)() = nullptr;
    void (*gil_release)(PythonGilState) = nullptr;
    void (*eval_set_trace)(PythonTraceFunction, PythonObject *) = nullptr;
    void (*err_set_interrupt)() = nullptr;

    void (*inc_ref)(PythonObject *) = nullptr;
    void (*dec_ref)(PythonObject *) = nullptr;
    PythonObject *(*err_occurred)() = nullptr;
    void (*err_fetch)(PythonObject **, PythonObject **, PythonObject **) = nullptr;
    void (*err_normalize_exception)(PythonObject **, PythonObject **,
                                    PythonObject **) = nullptr;
    void (*err_clear)() = nullptr;
    void (*err_set_string)(PythonObject *, const char *) = nullptr;

    PythonObject *(*run_string_flags)(const char *, int, PythonObject *,
                                      PythonObject *, void *) = nullptr;
    PythonObject *(*eval_get_builtins)() = nullptr;

    PythonObject *(*dict_new)() = nullptr;
    int (*dict_set_item_string)(PythonObject *, const char *, PythonObject *) = nullptr;
    PythonObject *(*dict_get_item_string)(PythonObject *, const char *) = nullptr;
    int (*dict_next)(PythonObject *, PythonSize *, PythonObject **,
                     PythonObject **) = nullptr;

    PythonObject *(*list_new)(PythonSize) = nullptr;
    int (*list_set_item)(PythonObject *, PythonSize, PythonObject *) = nullptr;
    PythonSize (*list_size)(PythonObject *) = nullptr;
    PythonObject *(*list_get_item)(PythonObject *, PythonSize) = nullptr;
    PythonObject *(*tuple_new)(PythonSize) = nullptr;
    int (*tuple_set_item)(PythonObject *, PythonSize, PythonObject *) = nullptr;
    PythonSize (*tuple_size)(PythonObject *) = nullptr;
    PythonObject *(*tuple_get_item)(PythonObject *, PythonSize) = nullptr;

    PythonObject *(*unicode_from_string_and_size)(const char *, PythonSize) = nullptr;
    const char *(*unicode_as_utf8_and_size)(PythonObject *, PythonSize *) = nullptr;
    PythonObject *(*long_from_long_long)(long long) = nullptr;
    long long (*long_as_long_long_and_overflow)(PythonObject *, int *) = nullptr;
    PythonObject *(*float_from_double)(double) = nullptr;
    double (*float_as_double)(PythonObject *) = nullptr;
    PythonObject *(*bool_from_long)(long) = nullptr;
    int (*object_is_true)(PythonObject *) = nullptr;
    int (*object_is_instance)(PythonObject *, PythonObject *) = nullptr;

    PythonObject *(*object_get_attr_string)(PythonObject *, const char *) = nullptr;
    int (*callable_check)(PythonObject *) = nullptr;
    PythonObject *(*object_call_object)(PythonObject *, PythonObject *) = nullptr;
    PythonObject *(*object_str)(PythonObject *) = nullptr;
    PythonObject *(*cfunction_new_ex)(PythonMethodDef *, PythonObject *,
                                     PythonObject *) = nullptr;

    using SymbolLookup = std::function<void *(const char *)>;
    bool resolve(const SymbolLookup &lookup, std::string &error) noexcept;
};

class PythonRuntimeModule {
public:
    virtual ~PythonRuntimeModule() = default;
    virtual PythonApi &api() noexcept = 0;
    virtual const PythonApi &api() const noexcept = 0;
    virtual const std::string &loaded_path() const noexcept = 0;
    // Used only when an interpreter owned by the engine cannot legally be
    // finalized on the current thread.  The OS then reclaims the module at
    // process exit; unloading live CPython code would be unsafe.
    virtual void keep_loaded_until_process_exit() noexcept = 0;
};

struct PythonRuntimeDiscovery {
    script::PythonDetectionInputs inputs;
    script::PythonProbe probe;
};

// Each OS supplies concrete launcher/PATH/registry/default candidates and a
// process-based probe.  Calling this does not load a Python DLL into pbFiler.
PythonRuntimeDiscovery make_python_runtime_discovery(
    std::optional<std::string> configured);

// This is the sole dynamic-library boundary.  It is called only from the
// Python engine's initialize() method after a candidate has been selected.
std::unique_ptr<PythonRuntimeModule> load_python_runtime(
    const script::PythonRuntime &runtime, std::string &error);

} // namespace pbfiler::platform
