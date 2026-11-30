#include "script/script_host.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pbfiler::script {
namespace detail {

struct RunState {
    std::uint64_t id = 0;
    std::chrono::steady_clock::time_point started;
    std::chrono::steady_clock::time_point deadline;
    bool has_deadline = false;
    std::atomic<bool> cancellation_requested{false};
    std::atomic<bool> timeout_requested{false};
    std::atomic<ExecutionStatus> status{ExecutionStatus::Queued};

    std::mutex engine_mutex;
    std::weak_ptr<ScriptEngine> engine;

    std::mutex completion_mutex;
    std::condition_variable_any completion;
    bool finished = false;
};

} // namespace detail

namespace {

using Clock = std::chrono::steady_clock;

void request_engine_cancel(const std::shared_ptr<detail::RunState> &state) noexcept
{
    std::shared_ptr<ScriptEngine> engine;
    {
        std::lock_guard lock(state->engine_mutex);
        engine = state->engine.lock();
    }
    if (engine) {
        try {
            engine->request_cancel();
        } catch (...) {
            // Cancellation crosses an untrusted engine boundary. It must never
            // unwind into the UI or a timeout thread.
        }
    }
}

class TimeoutWatcher {
public:
    TimeoutWatcher(std::shared_ptr<detail::RunState> state,
                   std::shared_ptr<ScriptEngine> engine)
        : state_(std::move(state))
    {
        if (!state_->has_deadline) {
            return;
        }
        worker_ = std::jthread([state = state_, engine = std::move(engine)](
                                   std::stop_token stop) {
            std::unique_lock lock(state->completion_mutex);
            const bool completed = state->completion.wait_until(
                lock, stop, state->deadline, [&] { return state->finished; });
            if (completed || stop.stop_requested()) {
                return;
            }
            state->timeout_requested.store(true, std::memory_order_release);
            lock.unlock();
            try {
                engine->request_cancel();
            } catch (...) {
            }
        });
    }

    ~TimeoutWatcher()
    {
        {
            std::lock_guard lock(state_->completion_mutex);
            state_->finished = true;
        }
        state_->completion.notify_all();
        if (worker_.joinable()) {
            worker_.request_stop();
        }
    }

    TimeoutWatcher(const TimeoutWatcher &) = delete;
    TimeoutWatcher &operator=(const TimeoutWatcher &) = delete;

private:
    std::shared_ptr<detail::RunState> state_;
    std::jthread worker_;
};

} // namespace

struct ScriptHost::Impl {
    struct EngineSlot {
        explicit EngineSlot(EngineFactory value) : factory(std::move(value)) {}
        mutable std::mutex mutex;
        EngineFactory factory;
        std::shared_ptr<ScriptEngine> engine;
    };

    explicit Impl(std::shared_ptr<const ObjectModel> value)
        : objects(std::move(value)) {}

    std::shared_ptr<const ObjectModel> objects;
    mutable std::mutex mutex;
    std::map<ScriptLanguage, std::shared_ptr<EngineSlot>> engines;
    std::unordered_map<std::uint64_t, std::shared_ptr<detail::RunState>> active;
    std::atomic<std::uint64_t> next_run_id{1};
};

namespace {

void finish_result(ScriptExecutionResult &result,
                   const std::shared_ptr<detail::RunState> &state,
                   ExecutionStatus status, std::string error = {})
{
    state->status.store(status, std::memory_order_release);
    result.status = status;
    result.error = std::move(error);
    result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - state->started);
}

ExecutionStatus interrupted_status(const ExecutionControl &control) noexcept
{
    return control.timed_out() ? ExecutionStatus::TimedOut
                               : ExecutionStatus::Cancelled;
}

} // namespace

const char *language_name(ScriptLanguage language) noexcept
{
    switch (language) {
    case ScriptLanguage::Lua: return "lua";
    case ScriptLanguage::JavaScript: return "javascript";
    case ScriptLanguage::Python: return "python";
    }
    return "unknown";
}

ExecutionControl::ExecutionControl(std::shared_ptr<detail::RunState> state)
    : state_(std::move(state))
{
}

bool ExecutionControl::cancellation_requested() const noexcept
{
    return state_ && state_->cancellation_requested.load(std::memory_order_acquire);
}

bool ExecutionControl::timed_out() const noexcept
{
    if (!state_) {
        return false;
    }
    if (state_->timeout_requested.load(std::memory_order_acquire)) {
        return true;
    }
    return state_->has_deadline && Clock::now() >= state_->deadline;
}

bool ExecutionControl::interrupted() const noexcept
{
    return timed_out() || cancellation_requested();
}

std::chrono::milliseconds ExecutionControl::remaining() const noexcept
{
    if (!state_ || !state_->has_deadline) {
        return std::chrono::milliseconds::max();
    }
    const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
        state_->deadline - Clock::now());
    return std::max(value, std::chrono::milliseconds{0});
}

void ExecutionControl::throw_if_interrupted() const
{
    if (timed_out()) {
        throw ScriptInterrupted(InterruptionReason::TimedOut);
    }
    if (cancellation_requested()) {
        throw ScriptInterrupted(InterruptionReason::Cancelled);
    }
}

const char *ScriptInterrupted::what() const noexcept
{
    return reason_ == InterruptionReason::TimedOut
        ? "script execution timed out" : "script execution cancelled";
}

ScriptHost::ScriptHost(std::shared_ptr<const ObjectModel> objects)
    : impl_(std::make_unique<Impl>(std::move(objects)))
{
}

ScriptHost::~ScriptHost()
{
    cancel_all();
}

bool ScriptHost::register_engine(ScriptLanguage language, EngineFactory factory)
{
    if (!factory) {
        return false;
    }
    std::lock_guard host_lock(impl_->mutex);
    const auto found = impl_->engines.find(language);
    if (found != impl_->engines.end()) {
        std::lock_guard slot_lock(found->second->mutex);
        if (found->second->engine) {
            return false;
        }
        found->second->factory = std::move(factory);
        return true;
    }
    impl_->engines.emplace(language,
        std::make_shared<Impl::EngineSlot>(std::move(factory)));
    return true;
}

bool ScriptHost::has_engine(ScriptLanguage language) const
{
    std::lock_guard lock(impl_->mutex);
    return impl_->engines.contains(language);
}

bool ScriptHost::is_initialized(ScriptLanguage language) const
{
    std::shared_ptr<Impl::EngineSlot> slot;
    {
        std::lock_guard lock(impl_->mutex);
        const auto found = impl_->engines.find(language);
        if (found == impl_->engines.end()) {
            return false;
        }
        slot = found->second;
    }
    std::lock_guard lock(slot->mutex);
    return static_cast<bool>(slot->engine);
}

ScriptExecutionResult ScriptHost::execute(const ScriptInvocation &invocation,
                                          RunStartedCallback on_started)
{
    ScriptExecutionResult result;
    const auto state = std::make_shared<detail::RunState>();
    state->id = impl_->next_run_id.fetch_add(1, std::memory_order_relaxed);
    state->started = Clock::now();
    state->has_deadline = invocation.timeout.count() > 0;
    if (state->has_deadline) {
        state->deadline = state->started + invocation.timeout;
    }
    result.run_id = state->id;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->active.emplace(state->id, state);
    }
    const auto active_guard = std::unique_ptr<void, std::function<void(void *)>>(
        reinterpret_cast<void *>(1), [this, id = state->id](void *) {
            std::lock_guard lock(impl_->mutex);
            impl_->active.erase(id);
        });
    ExecutionControl control(state);

    if (on_started) {
        try {
            on_started(state->id);
        } catch (const std::exception &exception) {
            finish_result(result, state, ExecutionStatus::Failed, exception.what());
            return result;
        } catch (...) {
            finish_result(result, state, ExecutionStatus::Failed,
                          "run-start observer failed");
            return result;
        }
    }

    std::shared_ptr<Impl::EngineSlot> slot;
    {
        std::lock_guard lock(impl_->mutex);
        const auto found = impl_->engines.find(invocation.language);
        if (found != impl_->engines.end()) {
            slot = found->second;
        }
    }
    if (!slot) {
        finish_result(result, state, ExecutionStatus::Failed,
            std::string("script engine is not registered: ")
                + language_name(invocation.language));
        return result;
    }
    if (!impl_->objects) {
        finish_result(result, state, ExecutionStatus::Failed,
                      "script object model is not available");
        return result;
    }

    std::unique_lock slot_lock(slot->mutex);
    if (control.interrupted()) {
        finish_result(result, state, interrupted_status(control));
        return result;
    }

    std::shared_ptr<ScriptEngine> engine = slot->engine;
    try {
        const bool needs_initialization = !engine;
        if (needs_initialization) {
            state->status.store(ExecutionStatus::Initializing,
                                std::memory_order_release);
            auto created = slot->factory();
            if (!created) {
                throw std::runtime_error("script engine factory returned null");
            }
            engine = std::shared_ptr<ScriptEngine>(std::move(created));
        }
        {
            std::lock_guard lock(state->engine_mutex);
            state->engine = engine;
        }
        TimeoutWatcher timeout(state, engine);
        if (needs_initialization) {
            engine->initialize(*impl_->objects, control);
            control.throw_if_interrupted();
            slot->engine = engine;
        }
        control.throw_if_interrupted();
        state->status.store(ExecutionStatus::Running, std::memory_order_release);
        result.value = engine->execute(invocation, control);
        control.throw_if_interrupted();
        finish_result(result, state, ExecutionStatus::Succeeded);
    } catch (const ScriptInterrupted &interrupted) {
        finish_result(result, state,
            interrupted.reason() == InterruptionReason::TimedOut
                ? ExecutionStatus::TimedOut : ExecutionStatus::Cancelled,
            interrupted.what());
    } catch (const std::exception &exception) {
        if (control.interrupted()) {
            finish_result(result, state, interrupted_status(control), exception.what());
        } else {
            finish_result(result, state, ExecutionStatus::Failed, exception.what());
        }
    } catch (...) {
        finish_result(result, state, ExecutionStatus::Failed,
                      "script engine raised an unknown exception");
    }
    return result;
}

bool ScriptHost::cancel(std::uint64_t run_id) noexcept
{
    std::shared_ptr<detail::RunState> state;
    {
        std::lock_guard lock(impl_->mutex);
        const auto found = impl_->active.find(run_id);
        if (found == impl_->active.end()) {
            return false;
        }
        state = found->second;
    }
    state->cancellation_requested.store(true, std::memory_order_release);
    request_engine_cancel(state);
    return true;
}

std::optional<ExecutionStatus> ScriptHost::status(
    std::uint64_t run_id) const noexcept
{
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->active.find(run_id);
    if (found == impl_->active.end()) {
        return std::nullopt;
    }
    return found->second->status.load(std::memory_order_acquire);
}

void ScriptHost::cancel_all() noexcept
{
    std::vector<std::shared_ptr<detail::RunState>> active;
    {
        std::lock_guard lock(impl_->mutex);
        active.reserve(impl_->active.size());
        for (const auto &[id, state] : impl_->active) {
            (void)id;
            active.push_back(state);
        }
    }
    for (const auto &state : active) {
        state->cancellation_requested.store(true, std::memory_order_release);
        request_engine_cancel(state);
    }
}

const std::shared_ptr<const ObjectModel> &ScriptHost::object_model() const noexcept
{
    return impl_->objects;
}

} // namespace pbfiler::script
