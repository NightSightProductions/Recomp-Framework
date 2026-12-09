#include "icons.h"
#include "theme.h"
#include "imgui_internal.h"
#include <cmath>
#include <string>

static ImVec2 at(ImVec2 centre, float size, float x, float y) {   // x, y from -0.5 to 0.5 of the icon
    return ImVec2(centre.x + x * size, centre.y + y * size);
}

static void draw_play(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    draw->AddTriangleFilled(at(centre, size, -0.28f, -0.36f), at(centre, size, 0.36f, 0),
                            at(centre, size, -0.28f, 0.36f), colour);
}

static void draw_stop(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    draw->AddRectFilled(at(centre, size, -0.3f, -0.3f), at(centre, size, 0.3f, 0.3f), colour, size * 0.08f);
}

static void draw_build(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {   // a hammer
    float line = size * 0.11f;
    draw->AddLine(at(centre, size, -0.32f, 0.36f), at(centre, size, 0.12f, -0.08f), colour, line * 1.4f);
    ImVec2 head[4] = { at(centre, size, -0.06f, -0.22f), at(centre, size, 0.16f, -0.44f),
                       at(centre, size, 0.42f, -0.18f), at(centre, size, 0.2f, 0.04f) };
    draw->AddConvexPolyFilled(head, 4, colour);
}

static void draw_check(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    ImVec2 points[3] = { at(centre, size, -0.34f, 0.02f), at(centre, size, -0.1f, 0.28f),
                         at(centre, size, 0.36f, -0.26f) };
    draw->AddPolyline(points, 3, colour, 0, size * 0.12f);
}

static void draw_gamepad(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.08f;
    draw->AddRect(at(centre, size, -0.46f, -0.24f), at(centre, size, 0.46f, 0.26f), colour, size * 0.22f, 0, line);
    draw->AddLine(at(centre, size, -0.3f, 0), at(centre, size, -0.1f, 0), colour, line);
    draw->AddLine(at(centre, size, -0.2f, -0.1f), at(centre, size, -0.2f, 0.1f), colour, line);
    draw->AddCircleFilled(at(centre, size, 0.16f, 0.06f), size * 0.05f, colour);
    draw->AddCircleFilled(at(centre, size, 0.28f, -0.06f), size * 0.05f, colour);
}

static void draw_phone(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.08f;
    draw->AddRect(at(centre, size, -0.24f, -0.42f), at(centre, size, 0.24f, 0.42f), colour, size * 0.1f, 0, line);
    draw->AddLine(at(centre, size, -0.08f, 0.3f), at(centre, size, 0.08f, 0.3f), colour, line);
}

// a box with its lid's seam and a band across it
static void draw_package(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.08f;
    draw->AddRect(at(centre, size, -0.4f, -0.3f), at(centre, size, 0.4f, 0.36f), colour, size * 0.05f, 0, line);
    draw->AddLine(at(centre, size, -0.4f, -0.1f), at(centre, size, 0.4f, -0.1f), colour, line);
    draw->AddLine(at(centre, size, 0, -0.3f), at(centre, size, 0, 0.36f), colour, line);
}

static void draw_folder(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    draw->AddRectFilled(at(centre, size, -0.44f, -0.3f), at(centre, size, -0.04f, -0.14f), colour, size * 0.05f);
    draw->AddRectFilled(at(centre, size, -0.44f, -0.2f), at(centre, size, 0.44f, 0.32f), colour, size * 0.06f);
}

static void draw_search(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.1f;
    draw->AddCircle(at(centre, size, -0.08f, -0.08f), size * 0.26f, colour, 0, line);
    draw->AddLine(at(centre, size, 0.11f, 0.11f), at(centre, size, 0.36f, 0.36f), colour, line * 1.3f);
}

static void draw_plus(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.11f;
    draw->AddLine(at(centre, size, -0.32f, 0), at(centre, size, 0.32f, 0), colour, line);
    draw->AddLine(at(centre, size, 0, -0.32f), at(centre, size, 0, 0.32f), colour, line);
}

static void draw_minus(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    draw->AddLine(at(centre, size, -0.32f, 0), at(centre, size, 0.32f, 0), colour, size * 0.11f);
}

static void draw_close(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.1f;
    draw->AddLine(at(centre, size, -0.26f, -0.26f), at(centre, size, 0.26f, 0.26f), colour, line);
    draw->AddLine(at(centre, size, -0.26f, 0.26f), at(centre, size, 0.26f, -0.26f), colour, line);
}

static void draw_gear(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    const int teeth = 8;
    for (int tooth = 0; tooth < teeth; tooth++) {
        float angle = tooth * 2 * IM_PI / teeth;   // IM_PI: MinGW's <cmath> has no M_PI
        ImVec2 inner = ImVec2(centre.x + cosf(angle) * size * 0.2f, centre.y + sinf(angle) * size * 0.2f);
        ImVec2 outer = ImVec2(centre.x + cosf(angle) * size * 0.42f, centre.y + sinf(angle) * size * 0.42f);
        draw->AddLine(inner, outer, colour, size * 0.14f);
    }
    draw->AddCircleFilled(centre, size * 0.3f, colour);
    draw->AddCircleFilled(centre, size * 0.12f, theme::PANEL);
}

static void draw_trace(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {   // a pulse line
    ImVec2 points[6] = { at(centre, size, -0.46f, 0.04f),  at(centre, size, -0.2f, 0.04f),
                         at(centre, size, -0.08f, -0.32f), at(centre, size, 0.08f, 0.34f),
                         at(centre, size, 0.2f, 0.04f),    at(centre, size, 0.46f, 0.04f) };
    draw->AddPolyline(points, 6, colour, 0, size * 0.09f);
}

static void draw_log(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    float line = size * 0.09f;
    draw->AddLine(at(centre, size, -0.34f, -0.24f), at(centre, size, 0.34f, -0.24f), colour, line);
    draw->AddLine(at(centre, size, -0.34f, 0), at(centre, size, 0.2f, 0), colour, line);
    draw->AddLine(at(centre, size, -0.34f, 0.24f), at(centre, size, 0.3f, 0.24f), colour, line);
}

static void draw_switch(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {   // a toggle
    draw->AddRect(at(centre, size, -0.42f, -0.2f), at(centre, size, 0.42f, 0.2f), colour, size * 0.2f, 0, size * 0.08f);
    draw->AddCircleFilled(at(centre, size, 0.2f, 0), size * 0.13f, colour);
}

static void draw_focus(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {   // a crosshair
    float line = size * 0.08f;
    draw->AddCircle(centre, size * 0.28f, colour, 0, line);
    draw->AddLine(at(centre, size, 0, -0.46f), at(centre, size, 0, -0.16f), colour, line);
    draw->AddLine(at(centre, size, 0, 0.16f), at(centre, size, 0, 0.46f), colour, line);
    draw->AddLine(at(centre, size, -0.46f, 0), at(centre, size, -0.16f, 0), colour, line);
    draw->AddLine(at(centre, size, 0.16f, 0), at(centre, size, 0.46f, 0), colour, line);
}

static void draw_fullscreen(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {   // four corners
    float line = size * 0.09f;
    float reach = 0.38f;   // how far the corners are from the centre
    float arm = 0.16f;   // the length of a corner's two arms
    const float corners[4][2] = { { -reach, -reach }, { reach, -reach }, { -reach, reach }, { reach, reach } };
    for (const auto &corner : corners) {
        float x = corner[0];
        float y = corner[1];
        float in_x = x < 0 ? arm : -arm;
        float in_y = y < 0 ? arm : -arm;
        ImVec2 points[3] = { at(centre, size, x + in_x, y), at(centre, size, x, y), at(centre, size, x, y + in_y) };
        draw->AddPolyline(points, 3, colour, 0, line);
    }
}

static void draw_chevron(ImDrawList *draw, ImVec2 centre, float size, ImU32 colour) {
    ImVec2 points[3] = { at(centre, size, -0.22f, -0.1f), at(centre, size, 0, 0.12f), at(centre, size, 0.22f, -0.1f) };
    draw->AddPolyline(points, 3, colour, 0, size * 0.1f);
}

void icon_draw(ImDrawList *draw, Icon icon, ImVec2 centre, float size, ImU32 colour) {
    switch (icon) {
    case Icon::Play:
        draw_play(draw, centre, size, colour);
        break;
    case Icon::Stop:
        draw_stop(draw, centre, size, colour);
        break;
    case Icon::Build:
        draw_build(draw, centre, size, colour);
        break;
    case Icon::Check:
        draw_check(draw, centre, size, colour);
        break;
    case Icon::Gamepad:
        draw_gamepad(draw, centre, size, colour);
        break;
    case Icon::Folder:
        draw_folder(draw, centre, size, colour);
        break;
    case Icon::Phone:
        draw_phone(draw, centre, size, colour);
        break;
    case Icon::Package:
        draw_package(draw, centre, size, colour);
        break;
    case Icon::Search:
        draw_search(draw, centre, size, colour);
        break;
    case Icon::Plus:
        draw_plus(draw, centre, size, colour);
        break;
    case Icon::Minus:
        draw_minus(draw, centre, size, colour);
        break;
    case Icon::Close:
        draw_close(draw, centre, size, colour);
        break;
    case Icon::Gear:
        draw_gear(draw, centre, size, colour);
        break;
    case Icon::Trace:
        draw_trace(draw, centre, size, colour);
        break;
    case Icon::Log:
        draw_log(draw, centre, size, colour);
        break;
    case Icon::Switch:
        draw_switch(draw, centre, size, colour);
        break;
    case Icon::Focus:
        draw_focus(draw, centre, size, colour);
        break;
    case Icon::Fullscreen:
        draw_fullscreen(draw, centre, size, colour);
        break;
    case Icon::Chevron:
        draw_chevron(draw, centre, size, colour);
        break;
    case Icon::Dot:
        draw->AddCircleFilled(centre, size * 0.22f, colour);
        break;
    }
}

bool icon_button(const char *id, Icon icon, const char *tooltip, ImU32 colour, bool enabled, float size) {
    float side = size > 0 ? size : ImGui::GetFrameHeight();
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::vec(theme::with_alpha(theme::DROPDOWN, 0)));
    ImGui::PushStyleColor(ImGuiCol_Border, theme::vec(theme::with_alpha(theme::DROPDOWN, 0)));
    bool pressed = ImGui::Button(id, ImVec2(side, side));
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    ImVec2 min = ImGui::GetItemRectMin();
    ImVec2 max = ImGui::GetItemRectMax();
    ImVec2 centre = ImVec2((min.x + max.x) / 2, (min.y + max.y) / 2);
    ImU32 drawn = enabled ? colour : theme::with_alpha(theme::MUTED, 0.45f);
    icon_draw(ImGui::GetWindowDrawList(), icon, centre, side * 0.58f, drawn);
    if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("%s", tooltip);
    return pressed && enabled;
}

bool icon_label_button(const char *label, Icon icon, ImU32 icon_colour, bool enabled) {
    float icon_space = ImGui::GetFontSize() + 4;
    ImGui::BeginDisabled(!enabled);
    ImGuiStyle &style = ImGui::GetStyle();
    ImVec2 text = ImGui::CalcTextSize(label, nullptr, true);
    ImVec2 size = ImVec2(text.x + icon_space + style.FramePadding.x * 2, ImGui::GetFrameHeight());
    ImVec2 start = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::Button((std::string("##") + label).c_str(), size);
    ImGui::EndDisabled();
    ImDrawList *draw = ImGui::GetWindowDrawList();
    float middle = start.y + size.y / 2;
    ImU32 drawn = enabled ? icon_colour : theme::with_alpha(theme::MUTED, 0.45f);
    icon_draw(draw, icon, ImVec2(start.x + style.FramePadding.x + icon_space / 2 - 2, middle), ImGui::GetFontSize(),
              drawn);
    draw->AddText(ImVec2(start.x + style.FramePadding.x + icon_space, middle - text.y / 2),
                  enabled ? theme::TEXT : theme::MUTED, label, ImGui::FindRenderedTextEnd(label));
    return pressed && enabled;
}
