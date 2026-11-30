#include "core/latest_task_worker.h"
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <algorithm>

namespace pbfiler {
struct LatestTaskWorker::State {
    std::mutex mutex;
    std::condition_variable ready;
    struct Request { Task task; std::stop_token stop; };
    std::optional<Request> pending;
    std::stop_source active;
    bool closed = false;
};
LatestTaskWorker::LatestTaskWorker(std::size_t concurrency) : state_(std::make_shared<State>())
{
    // The thread owns its state, not the facade. A stalled OS provider can
    // finish safely after the facade is gone; there is no detached `this`.
    for (std::size_t i = 0; i < std::clamp<std::size_t>(concurrency, 1, 4); ++i)
    std::thread([state = state_] {
        for (;;) {
            Task task;
            std::stop_token stop;
            {
                std::unique_lock lock(state->mutex);
                state->ready.wait(lock, [&] { return state->closed || state->pending.has_value(); });
                if (state->closed) return;
                task = std::move(state->pending->task);
                stop = state->pending->stop;
                state->pending.reset();
            }
            try { task(stop); } catch (...) { /* A failed task must not terminate the process. */ }
        }
    }).detach();
}
LatestTaskWorker::~LatestTaskWorker()
{
    std::stop_source active;
    {
        std::lock_guard lock(state_->mutex);
        state_->closed = true;
        state_->pending.reset();
        active = state_->active;
    }
    active.request_stop();
    state_->ready.notify_all();
}
void LatestTaskWorker::submit(Task task)
{
    std::stop_source active;
    {
        std::lock_guard lock(state_->mutex);
        active = state_->active;
        state_->active = std::stop_source{};
        state_->pending = State::Request{std::move(task), state_->active.get_token()};
    }
    active.request_stop();
    state_->ready.notify_one();
}
void LatestTaskWorker::cancel()
{
    std::stop_source active;
    {
        std::lock_guard lock(state_->mutex);
        state_->pending.reset();
        active = state_->active;
    }
    active.request_stop();
}
}
