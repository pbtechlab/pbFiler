#include "script/python_locator.h"

#include <set>
#include <sstream>
#include <utility>

namespace pbfiler::script {
namespace {

std::string candidate_key(const PythonCandidate &candidate)
{
    std::ostringstream output;
    output << candidate.command;
    for (const auto &argument : candidate.arguments) {
        output << '\0' << argument;
    }
    return output.str();
}

void append_candidates(std::vector<PythonCandidate> &output,
                       std::set<std::string> &seen,
                       const std::vector<PythonCandidate> &input,
                       PythonCandidateKind kind)
{
    for (auto candidate : input) {
        if (candidate.command.empty()) {
            continue;
        }
        candidate.kind = kind;
        if (seen.insert(candidate_key(candidate)).second) {
            output.push_back(std::move(candidate));
        }
    }
}

} // namespace

StandardPythonCandidatePolicy::StandardPythonCandidatePolicy(
    PythonDetectionInputs inputs)
    : inputs_(std::move(inputs))
{
}

std::vector<PythonCandidate> StandardPythonCandidatePolicy::ordered_candidates() const
{
    std::vector<PythonCandidate> result;
    std::set<std::string> seen;
    if (inputs_.configured && !inputs_.configured->command.empty()) {
        auto candidate = *inputs_.configured;
        candidate.kind = PythonCandidateKind::Configured;
        if (seen.insert(candidate_key(candidate)).second) {
            result.push_back(std::move(candidate));
        }
    }
    append_candidates(result, seen, inputs_.launchers,
                      PythonCandidateKind::Launcher);
    append_candidates(result, seen, inputs_.path_entries,
                      PythonCandidateKind::Path);
    append_candidates(result, seen, inputs_.registry_entries,
                      PythonCandidateKind::Registry);
    append_candidates(result, seen, inputs_.platform_defaults,
                      PythonCandidateKind::PlatformDefault);
    return result;
}

PythonDetectionResult PythonLocator::detect(
    const PythonCandidatePolicy &policy, const PythonProbe &probe,
    const ExecutionControl &control) const
{
    PythonDetectionResult result;
    if (!probe) {
        result.attempts.push_back({{}, false, "Python probe is not configured"});
        return result;
    }
    std::vector<PythonCandidate> candidates;
    try {
        candidates = policy.ordered_candidates();
    } catch (const std::exception &exception) {
        result.attempts.push_back({{}, false, exception.what()});
        return result;
    } catch (...) {
        result.attempts.push_back(
            {{}, false, "Python candidate policy raised an unknown exception"});
        return result;
    }

    for (const auto &candidate : candidates) {
        try {
            control.throw_if_interrupted();
            auto probed = probe(candidate, control);
            PythonDetectionAttempt attempt{candidate, probed.usable,
                                           std::move(probed.error)};
            result.attempts.push_back(std::move(attempt));
            if (probed.usable) {
                if (probed.runtime.executable.empty()) {
                    probed.runtime.executable = candidate.command;
                }
                result.runtime = std::move(probed.runtime);
                return result;
            }
        } catch (const ScriptInterrupted &interrupted) {
            result.cancelled = interrupted.reason() == InterruptionReason::Cancelled;
            result.timed_out = interrupted.reason() == InterruptionReason::TimedOut;
            return result;
        } catch (const std::exception &exception) {
            result.attempts.push_back({candidate, false, exception.what()});
        } catch (...) {
            result.attempts.push_back(
                {candidate, false, "Python probe raised an unknown exception"});
        }
    }
    result.cancelled = control.cancellation_requested();
    result.timed_out = control.timed_out();
    return result;
}

} // namespace pbfiler::script
