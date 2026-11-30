#pragma once

#include "script/object_model.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pbfiler::script {

enum class ScriptLanguage { Lua, JavaScript, Python };

const char *language_name(ScriptLanguage language) noexcept;

enum class ExecutionStatus {
    Queued,
    Initializing,
    Running,
    Succeeded,
    Cancelled,
    TimedOut,
    Failed,
};

enum class InterruptionReason { Cancelled, TimedOut };

namespace detail {
struct RunState;
}

// Engines and object-model services use this cooperative control at safe
// points. ScriptHost also calls ScriptEngine::request_cancel() when a user
// cancellation or deadline is observed so an engine can trigger its native
// interrupt hook.
class ExecutionControl {
public:
    bool cancellation_requested() const noexcept;
    bool timed_out() const noexcept;
    bool interrupted() const noexcept;
    std::chrono::milliseconds remaining() const noexcept;
    void throw_if_interrupted() const;

private:
    explicit ExecutionControl(std::shared_ptr<detail::RunState> state);
    std::shared_ptr<detail::RunState> state_;
    friend class ScriptHost;
};

class ScriptInterrupted final : public std::exception {
public:
    explicit ScriptInterrupted(InterruptionReason reason) noexcept
        : reason_(reason) {}

    InterruptionReason reason() const noexcept { return reason_; }
    const char *what() const noexcept override;

private:
    InterruptionReason reason_;
};

struct ScriptInvocation {
    ScriptLanguage language = ScriptLanguage::Lua;
    std::filesystem::path file;
    std::string source;
    std::string entry_point;
    ValueObject arguments;
    // A non-positive timeout means no host deadline. Engines still receive
    // explicit user cancellation through ExecutionControl.
    std::chrono::milliseconds timeout{0};
};

struct ScriptExecutionResult {
    std::uint64_t run_id = 0;
    ExecutionStatus status = ExecutionStatus::Failed;
    Value value;
    std::string error;
    std::chrono::milliseconds elapsed{0};

    bool succeeded() const noexcept { return status == ExecutionStatus::Succeeded; }
};

class ScriptEngine {
public:
    virtual ~ScriptEngine() = default;

    // initialize() is called exactly once for a successfully created engine,
    // immediately before that language's first invocation, never at host
    // construction or factory registration time.
    virtual void initialize(const ObjectModel &objects,
                            const ExecutionControl &control) = 0;
    virtual Value execute(const ScriptInvocation &invocation,
                          const ExecutionControl &control) = 0;

    // Implementations may call a thread-safe VM interrupt API here. Throwing
    // is permitted; ScriptHost catches exceptions at this boundary.
    virtual void request_cancel() {}
};

using EngineFactory = std::function<std::unique_ptr<ScriptEngine>()>;
using RunStartedCallback = std::function<void(std::uint64_t)>;

class ScriptHost {
public:
    explicit ScriptHost(std::shared_ptr<const ObjectModel> objects);
    ~ScriptHost();

    ScriptHost(const ScriptHost &) = delete;
    ScriptHost &operator=(const ScriptHost &) = delete;

    // Registering a factory does not invoke it. A factory can be replaced only
    // while its language has never initialized.
    bool register_engine(ScriptLanguage language, EngineFactory factory);
    bool has_engine(ScriptLanguage language) const;
    bool is_initialized(ScriptLanguage language) const;

    // execute() is synchronous and intended to run on a worker. on_started is
    // invoked before any engine work, allowing the caller to retain a run id
    // and cancel it from another thread.
    ScriptExecutionResult execute(const ScriptInvocation &invocation,
                                  RunStartedCallback on_started = {});
    std::optional<ExecutionStatus> status(std::uint64_t run_id) const noexcept;
    bool cancel(std::uint64_t run_id) noexcept;
    void cancel_all() noexcept;

    const std::shared_ptr<const ObjectModel> &object_model() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pbfiler::script
