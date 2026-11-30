#pragma once

#include "script/script_host.h"

#include <memory>
#include <optional>
#include <string>

namespace pbfiler::script {

struct PythonEngineOptions {
    // Interpreter executable or CPython dynamic-library path.  When omitted,
    // PBFILER_PYTHON and then the platform locator policy are used.
    std::optional<std::string> configured_runtime;
};

// Constructs only the C++ adapter.  Interpreter discovery and LoadLibrary /
// dlopen are deferred until ScriptEngine::initialize(), so registering this
// factory is safe on machines without Python.
std::unique_ptr<ScriptEngine> make_python_engine(
    PythonEngineOptions options = {});

} // namespace pbfiler::script
