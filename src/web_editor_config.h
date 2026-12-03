#pragma once

#include "parameters.h"

#include <iosfwd>
#include <span>
#include <string>

namespace relay {
class Controller;

namespace web {
struct PresetLabel {
    std::wstring name;
    std::wstring group;
};

struct Module {
    std::wstring_view name;
    Param power;
    Param order;
    std::span<const Param> params;
};

std::span<const Module> modules();
bool visible(Param id);
bool editable(Param id);
void quote(std::wostream& out, std::wstring_view value);
std::wstring makeConfig(Controller& controller, std::span<const PresetLabel> presets);
void writeFilterPreview(std::wostream& out, const Parameters& values, bool sideB);
bool moveModule(Controller& controller, std::size_t from, std::size_t to);
}
}
