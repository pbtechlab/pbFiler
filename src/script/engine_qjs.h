#pragma once

#include "script/script_host.h"

#include <cstddef>
#include <memory>

namespace pbfiler::script {

struct QuickJsLimits {
    std::size_t memory_bytes = 64U * 1024U * 1024U;
    std::size_t stack_bytes = 1024U * 1024U;
};

// Constructing the adapter is deliberately cheap. The QuickJS runtime and
// context are not allocated until ScriptHost calls initialize().
std::unique_ptr<ScriptEngine> make_quickjs_engine(
    QuickJsLimits limits = {});

} // namespace pbfiler::script
