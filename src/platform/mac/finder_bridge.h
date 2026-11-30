#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace pbfiler::platform {

using FinderOpenCompletion = std::function<void(bool)>;
using FinderOpenHandler = std::function<void(std::filesystem::path, FinderOpenCompletion)>;

// A private, same-login-session IPC endpoint. A reply is sent only after the
// normal application acknowledges successfully opening the requested folder.
class FinderOpenServer {
public:
    FinderOpenServer(FinderOpenHandler handler, std::function<void(bool)> activate,
                     std::string endpoint = {});
    ~FinderOpenServer();
    FinderOpenServer(const FinderOpenServer &) = delete;
    FinderOpenServer &operator=(const FinderOpenServer &) = delete;
    bool running() const;
    bool retry();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class FinderBridgeState { Disabled, Starting, AccessibilityRequired, Ready, Error };
struct FinderBridgeStatus {
    FinderBridgeState state = FinderBridgeState::Disabled;
    std::string error;
};

// Call off the UI thread. Only this app's per-user LaunchAgent is managed.
bool configure_finder_bridge(bool enabled, const std::filesystem::path &application,
                             const std::filesystem::path &data, std::string &error);
FinderBridgeStatus finder_bridge_status(const std::filesystem::path &data);
void show_finder_bridge_accessibility_settings(const std::filesystem::path &data);
void activate_finder_bridge_application(bool activate = true);
int run_finder_bridge_agent(const std::filesystem::path &application,
                            const std::filesystem::path &data);
}
