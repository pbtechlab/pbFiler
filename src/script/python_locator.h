#pragma once

#include "script/script_host.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pbfiler::script {

enum class PythonCandidateKind {
    Configured,
    Launcher,
    Path,
    Registry,
    PlatformDefault,
};

// command may be an absolute interpreter/library path or a command name such
// as py/python3. The injected probe decides how to resolve and validate it.
struct PythonCandidate {
    PythonCandidateKind kind = PythonCandidateKind::Path;
    std::string command;
    std::vector<std::string> arguments;
    ValueObject hints;
};

struct PythonDetectionInputs {
    std::optional<PythonCandidate> configured;
    std::vector<PythonCandidate> launchers;
    std::vector<PythonCandidate> path_entries;
    std::vector<PythonCandidate> registry_entries;
    std::vector<PythonCandidate> platform_defaults;
};

class PythonCandidatePolicy {
public:
    virtual ~PythonCandidatePolicy() = default;
    virtual std::vector<PythonCandidate> ordered_candidates() const = 0;
};

// Preserves the PLAN order: explicit setting, launcher, PATH, registry, then
// platform defaults. The OS layer supplies every candidate; this class calls no
// registry, process, PATH, or filesystem API.
class StandardPythonCandidatePolicy final : public PythonCandidatePolicy {
public:
    explicit StandardPythonCandidatePolicy(PythonDetectionInputs inputs);
    std::vector<PythonCandidate> ordered_candidates() const override;

private:
    PythonDetectionInputs inputs_;
};

struct PythonRuntime {
    std::string executable;
    std::string library;
    std::string version;
    ValueObject details;
};

struct PythonProbeResult {
    bool usable = false;
    PythonRuntime runtime;
    std::string error;
};

using PythonProbe = std::function<PythonProbeResult(
    const PythonCandidate &, const ExecutionControl &)>;

struct PythonDetectionAttempt {
    PythonCandidate candidate;
    bool usable = false;
    std::string error;
};

struct PythonDetectionResult {
    std::optional<PythonRuntime> runtime;
    std::vector<PythonDetectionAttempt> attempts;
    bool cancelled = false;
    bool timed_out = false;
};

class PythonLocator {
public:
    PythonDetectionResult detect(const PythonCandidatePolicy &policy,
                                 const PythonProbe &probe,
                                 const ExecutionControl &control) const;
};

} // namespace pbfiler::script
