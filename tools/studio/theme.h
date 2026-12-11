// The studio's look: a dark editor palette, with Nightsight's purple as the accent.
//
// The greys have fixed roles (panels #242424 on a #151515 background, headers #2F2F2F, dropdowns #383838, text
// #C0C0C0), so a panel, its header and its fields stay apart; the accent is the SDK's (tools/sdk theme, from
// nightsightproductions.com).
#pragma once
#include "imgui.h"

namespace theme {

// An opaque colour from 0xRRGGBB, as ImGui packs it.
constexpr ImU32 rgb(unsigned value) {
    return IM_COL32((value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF, 0xFF);
}

constexpr ImU32 BACKGROUND = rgb(0x151515);   // behind the panels, and the gaps between them
constexpr ImU32 INPUT = rgb(0x0F0F0F);   // text fields, the viewport with no game
constexpr ImU32 RECESSED = rgb(0x1A1A1A);   // menus, the log
constexpr ImU32 PANEL = rgb(0x242424);   // a panel's body
constexpr ImU32 HEADER = rgb(0x2F2F2F);   // category bars, table headings
constexpr ImU32 DROPDOWN = rgb(0x383838);   // buttons and dropdowns
constexpr ImU32 OUTLINE = rgb(0x4C4C4C);   // around dropdowns and menus
constexpr ImU32 HOVER = rgb(0x575757);   // a control under the mouse
constexpr ImU32 MUTED = rgb(0x808080);   // secondary text
constexpr ImU32 TEXT = rgb(0xC0C0C0);   // ordinary text
constexpr ImU32 BRIGHT = rgb(0xFFFFFF);   // text under the mouse, the active tab
constexpr ImU32 ACCENT = rgb(0x8A2BE2);   // selection, the active tab, the primary button
constexpr ImU32 ACCENT_HOVER = rgb(0x9D45F0);   // the primary button under the mouse
constexpr ImU32 ACCENT_PRESS = rgb(0x6C1FB4);   // the primary button held down
constexpr ImU32 ACCENT_SOFT = rgb(0xBA55D3);   // the accent as text
constexpr ImU32 SELECT_INACTIVE = rgb(0x45305F);   // a selection in a panel that isn't focused
constexpr ImU32 PLAY = rgb(0x8BC24A);   // the play button
constexpr ImU32 STOP = rgb(0xEF3535);   // the stop button, errors
constexpr ImU32 WARNING = rgb(0xFFB800);   // something to look at
constexpr ImU32 SUCCESS = rgb(0x1FE44B);   // a command that worked
constexpr ImU32 FOLDER = rgb(0xB68F55);   // folders

constexpr float ROW_HEIGHT = 24;   // a property row, a list row
constexpr float TITLE_BAR_HEIGHT = 30;   // the menus (and on macOS, the window's buttons)
constexpr float TOOLBAR_HEIGHT = 40;   // play, stop, build, the project and its graphics
constexpr float STATUS_BAR_HEIGHT = 26;   // the bottom line: the log toggles, the command field, the game

struct Fonts {
    ImFont *text = nullptr;   // Roboto, at 10 points
    ImFont *heading = nullptr;   // the same, a little larger: a panel's title
    ImFont *monospace = nullptr;   // the logs
};

// Sets ImGui's colours and sizes, and loads the fonts from the folder they were installed to (the app's
// resources); ImGui's own font stands in for any that is missing.
Fonts apply(const char *font_folder);

ImVec4 vec(ImU32 colour);
ImU32 with_alpha(ImU32 colour, float alpha);

}   // namespace theme
