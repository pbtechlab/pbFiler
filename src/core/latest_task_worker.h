#pragma once
#include <functional>
#include <cstddef>
#include <memory>
#include <stop_token>

namespace pbfiler {
// Bounded workers and one pending task. Cancellation replaces queued work; a native
// call that ignores cancellation never holds up the UI or worker destruction.
class LatestTaskWorker {
public:
    using Task = std::function<void(std::stop_token)>;
    explicit LatestTaskWorker(std::size_t concurrency = 1);
    ~LatestTaskWorker();
    LatestTaskWorker(const LatestTaskWorker &) = delete;
    LatestTaskWorker &operator=(const LatestTaskWorker &) = delete;
    void submit(Task task);
    void cancel();
private:
    struct State;
    std::shared_ptr<State> state_;
};
}
