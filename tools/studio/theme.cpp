#include "theme.h"
#include <string>
#include <sys/stat.h>

namespace theme {

ImVec4 vec(ImU32 colour) {
    return ImGui::ColorConvertU32ToFloat4(colour);
}

ImU32 with_alpha(ImU32 colour, float alpha) {
    ImVec4 value = vec(colour);
    value.w = alpha;
    return ImGui::ColorConvertFloat4ToU32(value);
}

static bool file_exists(const std::string &path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0;
}

static ImFont *load_font(const char *folder, const char *name, float size) {
    std::string path = std::string(folder ? folder : "") + name;
    if (!folder || !file_exists(path))
        return nullptr;
    return ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(), size);
}

static void set_sizes(ImGuiStyle &style) {
    style.WindowPadding = ImVec2(8, 8);
    style.FramePadding = ImVec2(8, 4);
    style.ItemSpacing = ImVec2(6, 5);
    style.ItemInnerSpacing = ImVec2(6, 4);
    style.CellPadding = ImVec2(6, 4);
    style.IndentSpacing = 14;
    style.ScrollbarSize = 10;
    style.GrabMinSize = 10;

    style.WindowBorderSize = 0;
    style.ChildBorderSize = 0;
    style.PopupBorderSize = 1;
    style.FrameBorderSize = 1;   // fields are outlined, to stand out from the panel
    style.TabBorderSize = 0;

    style.WindowRounding = 4;
    style.ChildRounding = 4;
    style.FrameRounding = 4;
    style.PopupRounding = 4;
    style.ScrollbarRounding = 8;
    style.GrabRounding = 4;
    style.TabRounding = 4;

    style.TabBarBorderSize = 0;
    style.TabBarOverlineSize = 2;   // the active tab's accent line
    style.DockingSeparatorSize = 3;   // the dark gaps between panels
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.SeparatorTextBorderSize = 1;
    style.SelectableTextAlign = ImVec2(0, 0.5f);
}

static void set_colours(ImGuiStyle &style) {
    ImVec4 *colours = style.Colors;
    colours[ImGuiCol_Text] = vec(TEXT);
    colours[ImGuiCol_TextDisabled] = vec(MUTED);
    colours[ImGuiCol_WindowBg] = vec(PANEL);
    colours[ImGuiCol_ChildBg] = vec(with_alpha(PANEL, 0));
    colours[ImGuiCol_PopupBg] = vec(RECESSED);
    colours[ImGuiCol_Border] = vec(DROPDOWN);
    colours[ImGuiCol_BorderShadow] = vec(with_alpha(BACKGROUND, 0));
    colours[ImGuiCol_FrameBg] = vec(INPUT);
    colours[ImGuiCol_FrameBgHovered] = vec(INPUT);
    colours[ImGuiCol_FrameBgActive] = vec(INPUT);
    colours[ImGuiCol_TitleBg] = vec(BACKGROUND);
    colours[ImGuiCol_TitleBgActive] = vec(BACKGROUND);
    colours[ImGuiCol_TitleBgCollapsed] = vec(BACKGROUND);
    colours[ImGuiCol_MenuBarBg] = vec(BACKGROUND);
    colours[ImGuiCol_ScrollbarBg] = vec(with_alpha(PANEL, 0));
    colours[ImGuiCol_ScrollbarGrab] = vec(DROPDOWN);
    colours[ImGuiCol_ScrollbarGrabHovered] = vec(HOVER);
    colours[ImGuiCol_ScrollbarGrabActive] = vec(MUTED);
    colours[ImGuiCol_CheckMark] = vec(ACCENT_SOFT);
    colours[ImGuiCol_SliderGrab] = vec(ACCENT);
    colours[ImGuiCol_SliderGrabActive] = vec(ACCENT_HOVER);
    colours[ImGuiCol_Button] = vec(DROPDOWN);
    colours[ImGuiCol_ButtonHovered] = vec(HOVER);
    colours[ImGuiCol_ButtonActive] = vec(HEADER);
    colours[ImGuiCol_Header] = vec(ACCENT);
    colours[ImGuiCol_HeaderHovered] = vec(DROPDOWN);
    colours[ImGuiCol_HeaderActive] = vec(ACCENT_PRESS);
    colours[ImGuiCol_Separator] = vec(BACKGROUND);
    colours[ImGuiCol_SeparatorHovered] = vec(ACCENT);
    colours[ImGuiCol_SeparatorActive] = vec(ACCENT_HOVER);
    colours[ImGuiCol_ResizeGrip] = vec(with_alpha(PANEL, 0));
    colours[ImGuiCol_ResizeGripHovered] = vec(ACCENT);
    colours[ImGuiCol_ResizeGripActive] = vec(ACCENT_HOVER);
    colours[ImGuiCol_InputTextCursor] = vec(BRIGHT);
    colours[ImGuiCol_Tab] = vec(BACKGROUND);
    colours[ImGuiCol_TabHovered] = vec(HEADER);
    colours[ImGuiCol_TabSelected] = vec(PANEL);
    colours[ImGuiCol_TabSelectedOverline] = vec(ACCENT);
    colours[ImGuiCol_TabDimmed] = vec(BACKGROUND);
    colours[ImGuiCol_TabDimmedSelected] = vec(PANEL);
    colours[ImGuiCol_TabDimmedSelectedOverline] = vec(with_alpha(PANEL, 0));
    colours[ImGuiCol_DockingPreview] = vec(with_alpha(ACCENT, 0.5f));
    colours[ImGuiCol_DockingEmptyBg] = vec(BACKGROUND);
    colours[ImGuiCol_TableHeaderBg] = vec(HEADER);
    colours[ImGuiCol_TableBorderStrong] = vec(BACKGROUND);
    colours[ImGuiCol_TableBorderLight] = vec(HEADER);
    colours[ImGuiCol_TableRowBg] = vec(with_alpha(PANEL, 0));
    colours[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    colours[ImGuiCol_TextLink] = vec(ACCENT_SOFT);
    colours[ImGuiCol_TextSelectedBg] = vec(with_alpha(ACCENT, 0.45f));
    colours[ImGuiCol_DragDropTarget] = vec(ACCENT_SOFT);
    colours[ImGuiCol_NavCursor] = vec(ACCENT_SOFT);
    colours[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
}

Fonts apply(const char *font_folder) {
    ImGuiStyle &style = ImGui::GetStyle();
    style = ImGuiStyle();
    set_sizes(style);
    set_colours(style);

    Fonts fonts;
    fonts.text = load_font(font_folder, "Roboto-Medium.ttf", 13);
    if (!fonts.text)
        fonts.text = ImGui::GetIO().Fonts->AddFontDefault();
    fonts.heading = load_font(font_folder, "Roboto-Medium.ttf", 15);
    if (!fonts.heading)
        fonts.heading = fonts.text;
    fonts.monospace = load_font(font_folder, "Cousine-Regular.ttf", 12.5f);
    if (!fonts.monospace)
        fonts.monospace = fonts.text;
    ImGui::GetIO().FontDefault = fonts.text;
    return fonts;
}

}   // namespace theme
