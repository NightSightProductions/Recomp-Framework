// The studio's icons, drawn as shapes so they're sharp at any scale and need no icon font or image files.
#pragma once
#include "imgui.h"

enum class Icon {
    Play,
    Stop,
    Build,
    Check,
    Gamepad,
    Folder,
    Search,
    Plus,
    Minus,
    Close,
    Gear,
    Trace,
    Log,
    Switch,
    Focus,
    Fullscreen,
    Chevron,   // pointing down: a menu
    Phone,   // an iPhone or iPad
    Package,   // an export
    Dot,
};

// Draws icon centred on centre, size points across, in colour.
void icon_draw(ImDrawList *draw, Icon icon, ImVec2 centre, float size, ImU32 colour);

// A square button showing an icon, with a tooltip; a disabled one is drawn dim and can't be pressed.
bool icon_button(const char *id, Icon icon, const char *tooltip, ImU32 colour, bool enabled = true, float size = 0);

// A button with an icon and a label, as the toolbar's.
bool icon_label_button(const char *label, Icon icon, ImU32 icon_colour, bool enabled = true);
