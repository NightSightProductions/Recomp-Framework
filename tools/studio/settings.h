// What the studio remembers between runs: the chosen project, and for each project its graphics, HUD, debug switches
// and trace settings. Kept as "name<TAB>value" lines in the studio's folder of the user's settings (SDL's pref path),
// next to ImGui's imgui.ini for the panel layout.
#pragma once
#include <string>

void settings_load(const std::string &folder);
std::string settings_get(const std::string &name, const std::string &fallback = "");
void settings_set(const std::string &name, const std::string &value);   // written straight away
