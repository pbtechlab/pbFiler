#pragma once

#include "script/script_host.h"

#include <memory>

namespace pbfiler::script {

// Constructs only the C++ adapter. lua_State and standard libraries are first
// created by ScriptEngine::initialize(), preserving ScriptHost's lazy-start
// guarantee.
std::unique_ptr<ScriptEngine> make_lua_engine();

} // namespace pbfiler::script
