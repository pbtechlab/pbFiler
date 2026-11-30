#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pbfiler {

struct KeyStroke {
    std::string key;
    bool control = false;
    bool shift = false;
    bool alt = false;

    bool operator==(const KeyStroke &) const = default;
};

std::optional<KeyStroke> parse_key_stroke(std::string_view text);
std::string format_key_stroke(const KeyStroke &stroke);
// Accept arrows, U/D/L/R, or comma-separated direction names (up,right).
std::optional<std::string> normalize_mouse_gesture(std::string_view text);

class KeyBindings {
public:
    KeyBindings();

    void apply_overrides(const std::unordered_map<std::string, std::string> &overrides);
    std::optional<std::string> command_for(const KeyStroke &stroke) const;
    std::optional<KeyStroke> binding_for(std::string_view command) const;
    const std::unordered_map<std::string, KeyStroke> &bindings() const { return bindings_; }

private:
    std::unordered_map<std::string, KeyStroke> bindings_;
};

} // namespace pbfiler
