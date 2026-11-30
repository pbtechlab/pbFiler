#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

namespace pbfiler::platform::finder_bridge {

struct Window {
    std::uint64_t id = 0;
    std::filesystem::path folder;
    bool standard = true;
    bool minimized = false;
    bool has_sheet = false;
    bool closeable = true;
    unsigned tabs = 1;
};

struct Request {
    std::uint64_t token = 0;
    std::uint64_t window = 0;
    std::filesystem::path folder;
};

struct Close {
    Request request;
    bool tab_only = false;
};

// Pure routing state, independent of AX and the user's real Finder. Closing
// is authorized only after pbFiler acknowledges the exact pending folder.
class Policy {
public:
    void reset(const std::vector<Window> &baseline = {});
    std::vector<Request> observe(const std::vector<Window> &windows, bool finder_active,
                                 std::uint64_t focused_open = 0);
    std::optional<Close> complete(const Request &request, bool opened);
    void suppress_until_focus(std::uint64_t window);
    void resume(std::uint64_t window);

private:
    struct State {
        Window window;
        std::filesystem::path attempted;
        std::uint64_t pending = 0;
        bool initial_document = false;
        bool suppress = false;
    };
    std::unordered_map<std::uint64_t, State> windows_;
    std::uint64_t sequence_ = 0;
};
}
