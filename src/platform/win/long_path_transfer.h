#pragma once

#include "platform/platform_actions.h"

namespace pbfiler::platform {

// Empty when Explorer can handle the entire selection through its usual batch.
std::optional<OperationResult> transfer_long_paths(
    const std::vector<std::filesystem::path> &sources, const std::filesystem::path &destination,
    ClipboardAction action, CollisionPolicy collisions, const OperationControl &control);

}
