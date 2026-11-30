#include "script/object_model.h"

#include <utility>

namespace pbfiler::script {

bool Value::is_null() const noexcept
{
    return std::holds_alternative<std::monostate>(data);
}

const Value *Value::find(std::string_view key) const noexcept
{
    const auto *object = std::get_if<ValueObject>(&data);
    if (!object) {
        return nullptr;
    }
    const auto found = object->find(key);
    return found == object->end() ? nullptr : &found->second;
}

ActionResult ActionResult::ok(Value value)
{
    return {true, std::move(value), {}};
}

ActionResult ActionResult::failure(std::string error)
{
    return {false, {}, std::move(error)};
}

ObjectModel::ObjectModel(ObjectServices services)
    : services_(std::move(services))
{
}

bool ObjectModel::complete() const noexcept
{
    return services_.app && services_.pane && services_.tab
        && services_.file_list && services_.fs && services_.ui
        && services_.config && services_.event;
}

std::vector<std::string> ObjectModel::missing_services() const
{
    std::vector<std::string> result;
    const auto add = [&](const auto &service, const char *name) {
        if (!service) {
            result.emplace_back(name);
        }
    };
    add(services_.app, "App");
    add(services_.pane, "Pane");
    add(services_.tab, "Tab");
    add(services_.file_list, "FileList");
    add(services_.fs, "Fs");
    add(services_.ui, "UI");
    add(services_.config, "Config");
    add(services_.event, "Event");
    return result;
}

} // namespace pbfiler::script
