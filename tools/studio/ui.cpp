#include "ui.h"
#include "icons.h"
#include "imgui_internal.h"
#include "misc/cpp/imgui_stdlib.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cfloat>
#include <ctime>
#include <sys/stat.h>

using namespace theme;

static const char *const VIEWPORT = "Viewport";
static const char *const LIBRARY = "Switch Library";
static const char *const OUTLINER = "Outliner";
static const char *const DETAILS = "Details";
static const char *const OUTPUT_LOG = "Output Log";
static const char *const GAME_LOG = "Game Log";
static const char *const PROFILER = "Profiler";
static const char *const DEVICES = "Devices";
static const char *const DOCKSPACE_HOST = "##dockspace";
static const float TOOL_SIZE = 28;   // the toolbar's play, stop and build buttons

static const char *const TRACE_KINDS[] = { "cpu", "gpu", "memory", "system" };
static const char *const TRACE_NAMES[] = { "CPU", "GPU", "Memory", "System" };
static const char *const HUD_CHOICES[] = { "off", "on", "full" };
static const char *const HUD_NAMES[] = { "Off", "On", "Full" };

// ---------------- small pieces ----------------

static bool contains_text(const std::string &haystack, const std::string &needle) {
    if (needle.empty())
        return true;
    auto found = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                             [](char left, char right) { return tolower(left) == tolower(right); });
    return found != haystack.end();
}

// The purple button for the one thing a panel is for ("Record Trace", "Run").
static bool primary_button(const char *label, ImVec2 size = ImVec2(0, 0), bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_Button, vec(ACCENT));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vec(ACCENT_HOVER));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, vec(ACCENT_PRESS));
    ImGui::PushStyleColor(ImGuiCol_Border, vec(with_alpha(ACCENT, 0)));
    ImGui::PushStyleColor(ImGuiCol_Text, vec(BRIGHT));
    bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::EndDisabled();
    return pressed && enabled;
}

// A search field with the magnifier drawn in it, the full width left.
static void search_field(const char *id, const char *hint, std::string *text) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(26, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint(id, hint, text);
    ImGui::PopStyleVar();
    ImVec2 min = ImGui::GetItemRectMin();
    ImVec2 max = ImGui::GetItemRectMax();
    icon_draw(ImGui::GetWindowDrawList(), Icon::Search, ImVec2(min.x + 14, (min.y + max.y) / 2), 13, MUTED);
}

static ImU32 target_colour(const std::string &target) {
    if (target == "win64")
        return ACCENT_SOFT;
    if (target == "win32")
        return rgb(0x26BBFF);
    if (target == "mac32")
        return PLAY;
    return MUTED;
}

// A small coloured label for a project's target.
static void target_tag(const std::string &target) {
    ImU32 colour = target_colour(target);
    std::string text = target == "?" ? "missing" : target;
    for (char &character : text)
        character = (char)toupper(character);
    ImVec2 size = ImGui::CalcTextSize(text.c_str());
    ImVec2 at = ImGui::GetCursorScreenPos();
    float height = ImGui::GetTextLineHeight();
    ImVec2 box_min = ImVec2(at.x, at.y + 1);
    ImVec2 box_max = ImVec2(at.x + size.x * 0.8f + 10, at.y + height - 1);
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(box_min, box_max, with_alpha(colour, 0.16f), 3);
    ImGui::PushFont(nullptr, ImGui::GetFontSize() * 0.8f);
    ImVec2 text_size = ImGui::CalcTextSize(text.c_str());
    draw->AddText(ImVec2(box_min.x + 5, (box_min.y + box_max.y - text_size.y) / 2), colour, text.c_str());
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(box_max.x - box_min.x, height));
}

// A category bar in the Details panel: the full width, a little lighter than the panel.
static bool category(const char *name) {
    ImGui::PushStyleColor(ImGuiCol_Header, vec(HEADER));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, vec(rgb(0x353535)));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, vec(HEADER));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6, 5));
    ImGui::PushFont(nullptr, ImGui::GetFontSize());
    bool open = ImGui::CollapsingHeader(name, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanFullWidth);
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    return open;
}

// The two columns of a category's properties: names on the left, values on the right, the line between them
// draggable.
static bool begin_properties(const char *id) {
    ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_NoSavedSettings;
    if (!ImGui::BeginTable(id, 2, flags))
        return false;
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.38f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.62f);
    return true;
}

// Starts a property row; the value's widget follows, as wide as its column.
static void property(const char *name) {
    ImGui::TableNextRow(0, ROW_HEIGHT);
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::Indent(10);
    ImGui::TextUnformatted(name);
    ImGui::Unindent(10);
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
}

static void property_text(const char *name, const std::string &value, ImU32 colour = TEXT) {
    property(name);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, vec(colour));
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) &&
        ImGui::CalcTextSize(value.c_str()).x > ImGui::GetItemRectSize().x - 1)
        ImGui::SetTooltip("%s", value.c_str());
}

static void vertical_separator() {
    ImGui::SameLine();
    ImVec2 at = ImGui::GetCursorScreenPos();
    float height = ImGui::GetFrameHeight();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, at.y + 4), ImVec2(at.x, at.y + height - 4), DROPDOWN, 1);
    ImGui::Dummy(ImVec2(1, height));
    ImGui::SameLine();
}

// A window with no title or frame, filling a fixed place (the bars along the top and bottom).
static bool begin_bar(const char *id, ImVec2 position, ImVec2 size, ImU32 background, ImVec2 padding) {
    ImGui::SetNextWindowPos(position);
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, vec(background));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                             ImGuiWindowFlags_NoScrollWithMouse;
    bool open = ImGui::Begin(id, nullptr, flags);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    return open;
}

static std::string window_title(const Studio &studio) {
    const Project *project = studio.chosen();
    return project ? project->name : "No project";
}

// ---------------- the title bar: the menus ----------------

static void draw_file_menu(Studio &studio) {
    if (!ImGui::BeginMenu("File"))
        return;
    if (ImGui::MenuItem("New Project...", nullptr, false, !studio.busy()))
        studio.ask_for_new_project();
    if (ImGui::MenuItem("Add Project...")) {
        SDL_ShowOpenFolderDialog(
            [](void *context, const char *const *paths, int) {
                if (paths && paths[0])
                    ((Studio *)context)->add_project(paths[0]);
            },
            &studio, studio.window, nullptr, false);
    }
    if (ImGui::MenuItem("Remove Project From List", nullptr, false, studio.chosen() != nullptr))
        studio.remove_project(studio.project_path);
    if (ImGui::MenuItem("Show Project Folder", nullptr, false, studio.chosen() && studio.chosen()->exists))
        platform_reveal(studio.project_path);
    ImGui::Separator();
    if (ImGui::MenuItem("Refresh Projects"))
        studio.refresh_projects();
    ImGui::EndMenu();
}

static void draw_window_menu(Studio &studio) {
    if (!ImGui::BeginMenu("Window"))
        return;
    for (const char *panel : { VIEWPORT, LIBRARY, OUTLINER, DEVICES, DETAILS, OUTPUT_LOG, GAME_LOG, PROFILER })
        if (ImGui::MenuItem(panel))
            studio.focus_window = panel;
    ImGui::Separator();
    if (ImGui::MenuItem("Reset Layout"))
        studio.reset_layout = true;
    ImGui::EndMenu();
}

// Each platform the project can be exported for; one it can't be (yet) is shown dimmed, with the reason as its
// tooltip.
static void draw_platform_items(Studio &studio) {
    bool has_project = studio.chosen() && studio.chosen()->exists;
    bool idle = !studio.busy() && !game_view_has_game();
    if (studio.platforms.empty())
        ImGui::TextDisabled("No platforms yet");
    for (const auto &platform : studio.platforms) {
        std::string label = "Package for " + platform.label + (platform.experimental ? " (experimental)" : "");
        if (ImGui::MenuItem(label.c_str(), nullptr, false, platform.available && has_project && idle))
            studio.export_for(platform.name);
        if (!platform.reason.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", platform.reason.c_str());
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Show Export Folder", nullptr, false, has_project))
        platform_reveal(studio.exports_folder());
}

static void draw_build_menu(Studio &studio) {
    if (!ImGui::BeginMenu("Build"))
        return;
    bool has_project = studio.chosen() && studio.chosen()->exists;
    bool idle = !studio.busy() && !game_view_has_game();
    if (ImGui::MenuItem("Run", ImGui::GetKeyChordName(ImGuiMod_Ctrl | ImGuiKey_R), false, has_project && idle))
        studio.play();
    if (ImGui::MenuItem("Stop", ImGui::GetKeyChordName(ImGuiMod_Ctrl | ImGuiKey_Period), false,
                        studio.busy() || game_view_has_game()))
        studio.stop();
    ImGui::Separator();
    if (ImGui::MenuItem("Build", ImGui::GetKeyChordName(ImGuiMod_Ctrl | ImGuiKey_B), false, has_project && idle))
        studio.build();
    if (ImGui::MenuItem("Recomp Check", nullptr, false, has_project && idle))
        studio.run_command({ "check", "-C", studio.project_path }, "check");
    if (ImGui::MenuItem("Set Up Editor Files", nullptr, false, has_project && idle))
        studio.run_command({ "ide", "-C", studio.project_path }, "ide");
    ImGui::Separator();
    if (ImGui::BeginMenu("Package Project")) {
        draw_platform_items(studio);
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

static void draw_tools_menu(Studio &studio) {
    if (!ImGui::BeginMenu("Tools"))
        return;
    bool has_project = studio.chosen() && studio.chosen()->exists;
    for (int kind = 0; kind < 4; kind++) {
        std::string label = std::string("Record ") + TRACE_NAMES[kind] + " Trace";
        if (ImGui::MenuItem(label.c_str(), nullptr, false, has_project))
            studio.record_trace(TRACE_KINDS[kind]);
    }
    if (ImGui::MenuItem("Show Traces Folder", nullptr, false, has_project))
        platform_reveal(studio.traces_folder());
    ImGui::Separator();
    for (const auto &name : studio.editors) {
        std::string item = "Open in " + name;
        if (ImGui::MenuItem(item.c_str(), nullptr, false, has_project && !studio.busy()))
            studio.open_in_editor(name);
    }
    ImGui::Separator();
    if (ImGui::MenuItem("SDK Status", nullptr, false, !studio.busy()))
        studio.run_command({ "sdk" }, "sdk");
    if (ImGui::MenuItem("Run the Doctor", nullptr, false, !studio.busy()))
        studio.run_command({ "doctor" }, "doctor");
    ImGui::Separator();
    if (ImGui::MenuItem("Check for Updates...", nullptr, false, !studio.checking_for_updates))
        studio.check_for_updates(true);
    if (ImGui::MenuItem("Check for Updates at Start", nullptr, studio.checks_for_updates_at_start()))
        studio.set_checks_for_updates_at_start(!studio.checks_for_updates_at_start());
    ImGui::EndMenu();
}

static void draw_title_bar(Studio &studio) {
    float padding_y = (TITLE_BAR_HEIGHT - ImGui::GetFontSize()) / 2;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8, padding_y));
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, vec(BACKGROUND));
    if (ImGui::BeginMainMenuBar()) {
        ImGui::SetCursorPosX(studio.title_inset + 6);
        draw_file_menu(studio);
        draw_window_menu(studio);
        draw_build_menu(studio);
        draw_tools_menu(studio);
        studio.title_bar_menus_end = ImGui::GetCursorPosX();
        studio.title_bar_menu_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);

        std::string title = window_title(studio);
        float width = ImGui::CalcTextSize(title.c_str()).x;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - width - 16);
        ImGui::TextColored(vec(MUTED), "%s", title.c_str());
        ImGui::EndMainMenuBar();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// ---------------- the toolbar ----------------

static void draw_project_picker(Studio &studio) {
    const Project *project = studio.chosen();
    std::string label = project ? project->name : "Choose a project";
    if (icon_label_button(label.c_str(), Icon::Gamepad, TEXT))
        ImGui::OpenPopup("projects");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && project)
        ImGui::SetTooltip("%s", project->path.c_str());
    if (ImGui::BeginPopup("projects")) {
        for (const auto &choice : studio.projects) {
            ImGui::BeginDisabled(!choice.exists);
            if (ImGui::MenuItem(choice.name.c_str(), choice.exists ? choice.target.c_str() : "missing",
                                choice.path == studio.project_path))
                studio.choose_project(choice.path);
            ImGui::EndDisabled();
        }
        ImGui::EndPopup();
    }
}

static void draw_graphics_picker(Studio &studio) {
    std::string label = studio.graphics_label();
    if (icon_label_button(label.c_str(), Icon::Gear, TEXT, !studio.graphics.empty()))
        ImGui::OpenPopup("graphics");
    if (ImGui::BeginPopup("graphics")) {
        std::string current = studio.remembered("graphics", "default");
        for (const auto &choice : studio.graphics) {
            if (ImGui::MenuItem(choice.label.c_str(), nullptr, choice.name == current))
                studio.remember("graphics", choice.name);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort) && !choice.about.empty()) {
                ImGui::SetNextWindowSize(ImVec2(340, 0));
                ImGui::BeginTooltip();
                ImGui::TextWrapped("%s", choice.about.c_str());
                ImGui::EndTooltip();
            }
        }
        ImGui::EndPopup();
    }
}

// The project in the developer's own editor: the button opens the editor picked last; its menu picks another, or
// only sets the project up for editors.
static void draw_editor_picker(Studio &studio) {
    bool has_project = studio.chosen() && studio.chosen()->exists;
    std::string editor = studio.chosen_editor();
    std::string label = editor.empty() ? "IDE" : editor;
    if (icon_label_button(label.c_str(), Icon::Log, ACCENT_SOFT, has_project && !studio.busy()))
        ImGui::OpenPopup("editor");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Open the project in your editor, set up for it first if it isn't yet");
    if (!ImGui::BeginPopup("editor"))
        return;
    if (studio.editors.empty())
        ImGui::TextDisabled("No editor found: VS Code, Cursor, Zed, CLion, Xcode...");
    for (const auto &name : studio.editors) {
        std::string item = "Open in " + name;
        if (ImGui::MenuItem(item.c_str(), nullptr, name == editor))
            studio.open_in_editor(name);
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Set Up Editor Files"))
        studio.run_command({ "ide", "-C", studio.project_path }, "ide");
    if (ImGui::MenuItem("Also Write an Xcode Project"))
        studio.run_command({ "ide", "-C", studio.project_path, "--xcode" }, "ide");
    ImGui::EndPopup();
}

static void draw_trace_picker(Studio &studio) {
    bool can_trace = studio.chosen() && studio.chosen()->exists;
    if (icon_label_button("Trace", Icon::Trace, ACCENT_SOFT, can_trace))
        ImGui::OpenPopup("trace");
    if (ImGui::BeginPopup("trace")) {
        ImGui::TextDisabled(game_view_pid() ? "Of the game in the viewport" : "Of the project's newest game");
        for (int kind = 0; kind < 4; kind++)
            if (ImGui::MenuItem(TRACE_NAMES[kind]))
                studio.record_trace(TRACE_KINDS[kind]);
        ImGui::EndPopup();
    }
}

static void draw_platforms_picker(Studio &studio) {
    bool has_project = studio.chosen() && studio.chosen()->exists;
    if (icon_label_button("Platforms", Icon::Package, TEXT, has_project))
        ImGui::OpenPopup("platforms");
    if (ImGui::BeginPopup("platforms")) {
        draw_platform_items(studio);
        ImGui::EndPopup();
    }
}

// The activity dot's colour: a command running, nothing run yet, or how the last command ended.
static ImU32 activity_colour(const Studio &studio) {
    if (!studio.activity.empty())
        return ACCENT_SOFT;
    if (studio.last_result.empty())
        return MUTED;
    return studio.last_result_ok ? SUCCESS : STOP;
}

// What's happening, at the right of the toolbar: a pulsing dot while a command runs.
static void draw_activity(const Studio &studio) {
    std::string text = !studio.activity.empty() ? studio.activity : studio.last_result;
    if (text.empty())
        text = "Ready";
    ImU32 colour = activity_colour(studio);
    float width = ImGui::CalcTextSize(text.c_str()).x + 22;
    ImGui::SameLine(ImGui::GetWindowWidth() - width - 260);
    ImVec2 at = ImGui::GetCursorScreenPos();
    float middle = at.y + ImGui::GetFrameHeight() / 2;
    float pulse = studio.activity.empty() ? 1 : 0.55f + 0.45f * sinf((float)ImGui::GetTime() * 5);
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + 6, middle), 4, with_alpha(colour, pulse));
    ImGui::SetCursorScreenPos(ImVec2(at.x + 16, at.y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(vec(studio.activity.empty() ? MUTED : TEXT), "%s", text.c_str());
}

static void draw_toolbar(Studio &studio) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    float padding_y = (TOOLBAR_HEIGHT - TOOL_SIZE) / 2;
    if (begin_bar("##toolbar", viewport->WorkPos, ImVec2(viewport->WorkSize.x, TOOLBAR_HEIGHT), BACKGROUND,
                  ImVec2(10, padding_y))) {
        // every toolbar control as tall as the play button, so they line up
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10, (TOOL_SIZE - ImGui::GetFontSize()) / 2));
        const Project *project = studio.chosen();
        bool has_project = project && project->exists;
        bool running = studio.busy() || game_view_has_game();

        draw_project_picker(studio);
        vertical_separator();
        if (icon_button("##play", Icon::Play, "Run in the viewport", PLAY, has_project && !running, TOOL_SIZE))
            studio.play();
        ImGui::SameLine(0, 2);
        if (icon_button("##stop", Icon::Stop, "Stop", STOP, running, TOOL_SIZE))
            studio.stop();
        ImGui::SameLine(0, 2);
        if (icon_button("##build", Icon::Build, "Build", TEXT, has_project && !running, TOOL_SIZE))
            studio.build();
        ImGui::SameLine(0, 2);
        if (icon_button("##check", Icon::Check, "Recomp Check: build it against this framework", TEXT,
                        has_project && !running, TOOL_SIZE))
            studio.run_command({ "check", "-C", studio.project_path }, "check");
        vertical_separator();
        draw_graphics_picker(studio);
        ImGui::SameLine();
        draw_platforms_picker(studio);

        vertical_separator();
        draw_editor_picker(studio);

        draw_activity(studio);
        ImGui::SameLine(ImGui::GetWindowWidth() - 250);
        draw_trace_picker(studio);
        ImGui::SameLine();
        if (icon_label_button("Folder", Icon::Folder, FOLDER, has_project))
            platform_reveal(studio.project_path);
        ImGui::PopStyleVar();
    }
    ImGui::End();
}

// ---------------- the status bar ----------------

static void draw_status_bar(Studio &studio) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImVec2 position = ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + viewport->WorkSize.y - STATUS_BAR_HEIGHT);
    float padding_y = (STATUS_BAR_HEIGHT - ImGui::GetFrameHeight() + 4) / 2;
    if (begin_bar("##status", position, ImVec2(viewport->WorkSize.x, STATUS_BAR_HEIGHT), BACKGROUND,
                  ImVec2(6, padding_y))) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8, 2));
        if (icon_label_button(OUTPUT_LOG, Icon::Log, TEXT))
            studio.focus_window = OUTPUT_LOG;
        ImGui::SameLine(0, 2);
        if (icon_label_button(GAME_LOG, Icon::Log, TEXT))
            studio.focus_window = GAME_LOG;
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(vec(MUTED), "recomp");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(360);
        if (ImGui::InputTextWithHint("##command", "Enter a command, as: check, sdk, graphics", &studio.command_field,
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
            studio.run_typed_command(studio.command_field);
            studio.command_field.clear();
        }
        if (studio.updates.any()) {
            ImGui::SameLine();
            if (primary_button("Update Available"))
                studio.updates_dialog_asked = true;
        }

        std::string game;
        if (game_view_has_game()) {
            game = studio.game_title.empty() ? "Game" : studio.game_title;
            game += "  ·  pid " + std::to_string(studio.game_pid);
            if (studio.game_focused)
                game += "  ·  Shift+F1 to release";
        } else if (studio.embedding) {
            game = "No game";
        } else {
            game = "Games open in their own windows";
        }
        float width = ImGui::CalcTextSize(game.c_str()).x + 22;
        ImGui::SameLine(ImGui::GetWindowWidth() - width - 8);
        ImVec2 at = ImGui::GetCursorScreenPos();
        ImU32 dot = game_view_has_game() ? (studio.game_focused ? ACCENT_SOFT : SUCCESS) : MUTED;
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + 5, at.y + ImGui::GetFrameHeight() / 2), 3.5f, dot);
        ImGui::SetCursorScreenPos(ImVec2(at.x + 16, at.y));
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(vec(MUTED), "%s", game.c_str());
        ImGui::PopStyleVar();
    }
    ImGui::End();
}

// ---------------- the panels' places ----------------

// The default layout: the right quarter for the outliner over the details; the rest has the logs along its bottom,
// and above them the library at the left of the viewport.
static void build_default_layout(ImGuiID dockspace, ImVec2 size) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, size);
    ImGuiID right;
    ImGuiID left;
    ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Right, 0.24f, &right, &left);
    ImGuiID outliner;
    ImGuiID details;
    ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.4f, &outliner, &details);
    ImGuiID bottom;
    ImGuiID top;
    ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.3f, &bottom, &top);
    ImGuiID library;
    ImGuiID viewport;
    ImGui::DockBuilderSplitNode(top, ImGuiDir_Left, 0.26f, &library, &viewport);

    ImGui::DockBuilderDockWindow(VIEWPORT, viewport);
    ImGui::DockBuilderDockWindow(LIBRARY, library);
    ImGui::DockBuilderDockWindow(OUTLINER, outliner);
    ImGui::DockBuilderDockWindow(DEVICES, outliner);
    ImGui::DockBuilderDockWindow(DETAILS, details);
    ImGui::DockBuilderDockWindow(OUTPUT_LOG, bottom);
    ImGui::DockBuilderDockWindow(GAME_LOG, bottom);
    ImGui::DockBuilderDockWindow(PROFILER, bottom);
    ImGui::DockBuilderGetNode(viewport)->LocalFlags |= ImGuiDockNodeFlags_HiddenTabBar;
    ImGui::DockBuilderFinish(dockspace);
}

static void draw_dockspace(Studio &studio) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImVec2 position = ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + TOOLBAR_HEIGHT);
    ImVec2 size = ImVec2(viewport->WorkSize.x, viewport->WorkSize.y - TOOLBAR_HEIGHT - STATUS_BAR_HEIGHT);
    ImGui::SetNextWindowPos(position);
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(3, 0));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                             ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                             ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin(DOCKSPACE_HOST, nullptr, flags);
    ImGui::PopStyleVar();
    ImGuiID dockspace = ImGui::GetID("studio-dockspace");
    if (studio.reset_layout || !ImGui::DockBuilderGetNode(dockspace)) {
        build_default_layout(dockspace, ImVec2(size.x - 6, size.y));
        studio.reset_layout = false;
    }
    ImGui::DockSpace(dockspace, ImVec2(0, 0), ImGuiDockNodeFlags_None);
    ImGui::End();
}

// The window's background, behind the panels and in the gaps between them; left open where the game's picture is,
// so the game (below the studio's drawing) shows through.
static void paint_background(const Studio &studio) {
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    ImVec2 size = ImGui::GetMainViewport()->Size;
    if (!(studio.picture_visible && game_view_has_game())) {
        draw->AddRectFilled(ImVec2(0, 0), size, BACKGROUND);
        return;
    }
    const ViewRect &hole = studio.picture;
    draw->AddRectFilled(ImVec2(0, 0), ImVec2(size.x, hole.y), BACKGROUND);
    draw->AddRectFilled(ImVec2(0, hole.y + hole.height), size, BACKGROUND);
    draw->AddRectFilled(ImVec2(0, hole.y), ImVec2(hole.x, hole.y + hole.height), BACKGROUND);
    draw->AddRectFilled(ImVec2(hole.x + hole.width, hole.y), ImVec2(size.x, hole.y + hole.height), BACKGROUND);
}

// ---------------- the viewport ----------------

// A rounded label or button drawn over the picture; its place is remembered so a click there is the studio's, not
// the game's.
static bool pill(Studio &studio, const char *id, Icon icon, const char *label, ImU32 icon_colour) {
    ImGui::PushStyleColor(ImGuiCol_Button, vec(with_alpha(HEADER, 0.92f)));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vec(HOVER));
    ImGui::PushStyleColor(ImGuiCol_Border, vec(with_alpha(BACKGROUND, 0.8f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 12);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10, 3));
    bool pressed;
    ImGui::PushID(id);
    if (label)
        pressed = icon_label_button(label, icon, icon_colour);
    else
        pressed = icon_button("##pill", icon, id, icon_colour);
    ImGui::PopID();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    ImVec2 min = ImGui::GetItemRectMin();
    ImVec2 size = ImGui::GetItemRectSize();
    studio.claims.push_back({ min.x, min.y, size.x, size.y });
    return pressed;
}

static void draw_game_menu(Studio &studio) {
    if (!ImGui::BeginPopup("game"))
        return;
    if (ImGui::MenuItem("Focus Game", nullptr, false, !studio.game_focused))
        game_view_focus();
    if (ImGui::MenuItem("Release Mouse and Keyboard", "Shift+F1", false, studio.game_focused))
        game_view_release();
    if (ImGui::MenuItem("Fullscreen Fills the Window", nullptr, studio.fullscreen_fills_window()))
        studio.set_fullscreen_fills_window(!studio.fullscreen_fills_window());
    ImGui::Separator();
    if (ImGui::MenuItem("Close Game"))
        studio.stop();
    if (ImGui::MenuItem("End Game Now"))
        game_view_end();
    ImGui::EndPopup();
}

static void draw_viewport_overlay(Studio &studio, ImVec2 origin) {
    ImGui::SetCursorScreenPos(ImVec2(origin.x + 8, origin.y + 8));
    if (pill(studio, "Game", Icon::Gamepad, studio.game_title.empty() ? "Game" : studio.game_title.c_str(), TEXT))
        ImGui::OpenPopup("game");
    draw_game_menu(studio);
    if (studio.game_width > 0) {
        ImGui::SameLine(0, 4);
        std::string size = std::to_string(studio.game_width) + " × " + std::to_string(studio.game_height);
        pill(studio, "size", Icon::Fullscreen, size.c_str(), MUTED);
    }
    ImGui::SameLine(0, 4);
    if (studio.game_focused)
        pill(studio, "release", Icon::Focus, "Shift+F1 releases the mouse", ACCENT_SOFT);
    else if (pill(studio, "focus", Icon::Focus, "Focus Game", TEXT))
        game_view_focus();
    ImGui::SameLine(0, 4);
    if (pill(studio, "trace", Icon::Trace, "CPU Trace", ACCENT_SOFT))
        studio.record_trace("cpu");
}

// A device's screen, as large as the viewport allows at its own shape, or what the capture is waiting for.
static void draw_device_screen(Studio &studio, ImVec2 origin, ImVec2 size) {
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), rgb(0x101012));
    const DeviceScreen &screen = studio.device_screen;
    if (screen.texture && screen.width > 0 && screen.height > 0) {
        float scale = std::min(size.x / screen.width, size.y / screen.height);
        ImVec2 shown = ImVec2(screen.width * scale, screen.height * scale);
        ImVec2 corner = ImVec2(origin.x + (size.x - shown.x) / 2, origin.y + (size.y - shown.y) / 2);
        draw->AddImage((ImTextureID)(intptr_t)screen.texture, corner, ImVec2(corner.x + shown.x, corner.y + shown.y));
    } else {
        std::string waiting = device_screen_status();
        if (waiting.empty())
            waiting = "Waiting for the device";
        ImVec2 text_size = ImGui::CalcTextSize(waiting.c_str());
        draw->AddText(ImVec2(origin.x + (size.x - text_size.x) / 2, origin.y + (size.y - text_size.y) / 2), MUTED,
                      waiting.c_str());
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x + 8, origin.y + 8));
    const DeviceInfo *device = studio.chosen_device();
    pill(studio, "device", Icon::Phone, device ? device->name.c_str() : "Device", TEXT);
    ImGui::SameLine(0, 4);
    if (pill(studio, "hide-device", Icon::Close, "Hide Screen", MUTED))
        studio.show_device_screen(false);
}

// No game: a dark picture with a big play button.
static void draw_viewport_placeholder(Studio &studio, ImVec2 origin, ImVec2 size) {
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilledMultiColor(origin, ImVec2(origin.x + size.x, origin.y + size.y), rgb(0x1C1C1F), rgb(0x1C1C1F),
                                  INPUT, INPUT);
    const Project *project = studio.chosen();
    bool can_play = project && project->exists && !studio.busy();
    ImVec2 centre = ImVec2(origin.x + size.x / 2, origin.y + size.y / 2 - 18);
    float radius = 34;
    ImGui::SetCursorScreenPos(ImVec2(centre.x - radius, centre.y - radius));
    bool pressed = ImGui::InvisibleButton("##big-play", ImVec2(radius * 2, radius * 2));
    bool hovered = ImGui::IsItemHovered() && can_play;
    draw->AddCircleFilled(centre, radius, hovered ? rgb(0x2F2F2F) : rgb(0x262626));
    draw->AddCircle(centre, radius, can_play ? with_alpha(PLAY, hovered ? 1 : 0.6f) : DROPDOWN, 0, 2);
    icon_draw(draw, Icon::Play, ImVec2(centre.x + 4, centre.y), radius, can_play ? PLAY : MUTED);
    if (pressed && can_play)
        studio.play();

    std::string headline;
    std::string detail;
    if (!project) {
        headline = "No project";
        detail = "Add one from the File menu.";
    } else if (!project->exists) {
        headline = project->name + " isn't there";
        detail = "Its folder has moved or gone: remove it from the list, or add it again.";
    } else if (studio.busy()) {
        headline = studio.activity.empty() ? "Working" : studio.activity;
        detail = "The Output Log has the details.";
    } else {
        headline = "Run " + project->name;
        if (!studio.chosen_graphics_built())
            detail = "Not built yet with these graphics: Play builds it first, then runs it here.";
        else if (studio.embedding)
            detail = "It plays here; fullscreen in the game makes this window fullscreen.";
        else
            detail = "It opens in a window of its own on this system.";
    }
    ImVec2 headline_size = ImGui::CalcTextSize(headline.c_str());
    draw->AddText(ImVec2(centre.x - headline_size.x / 2, centre.y + radius + 14), TEXT, headline.c_str());
    ImVec2 detail_size = ImGui::CalcTextSize(detail.c_str());
    draw->AddText(ImVec2(centre.x - detail_size.x / 2, centre.y + radius + 34), MUTED, detail.c_str());
}

static void draw_viewport(Studio &studio) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    bool visible = ImGui::Begin(VIEWPORT, nullptr, flags);
    ImGui::PopStyleVar();
    studio.picture_visible = visible;
    if (visible) {
        ImVec2 origin = ImGui::GetCursorScreenPos();
        ImVec2 size = ImGui::GetContentRegionAvail();
        studio.picture = { origin.x, origin.y, size.x, size.y };
        if (game_view_has_game())
            draw_viewport_overlay(studio, origin);
        else if (studio.showing_device_screen())
            draw_device_screen(studio, origin, size);
        else
            draw_viewport_placeholder(studio, origin, size);
    }
    ImGui::End();
}

// ---------------- the library: every debug switch ----------------

struct LibraryCategory {
    const char *name;
    const char *target;   // the switches' target, "" for any, "chosen" for the project's chosen ones
};

static const LibraryCategory LIBRARY_CATEGORIES[] = {
    { "Chosen", "chosen" }, { "Every Switch", "" }, { "All Targets", "every target" },
    { "Win64", "win64" },   { "Win32", "win32" },   { "Mac32", "mac32" },
};

static void draw_library_categories(Studio &studio) {
    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0, 0.5f));
    int index = 0;
    for (const auto &category : LIBRARY_CATEGORIES) {
        bool selected = studio.library_category == index;
        ImGui::PushStyleColor(ImGuiCol_Header, vec(HEADER));
        ImGui::PushStyleColor(ImGuiCol_Text, vec(selected ? BRIGHT : TEXT));
        if (ImGui::Selectable(category.name, selected, 0, ImVec2(0, ROW_HEIGHT + 4)))
            studio.library_category = index;
        ImGui::PopStyleColor(2);
        if (selected) {   // an accent line on the chosen category
            ImVec2 min = ImGui::GetItemRectMin();
            ImVec2 max = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRectFilled(min, ImVec2(min.x + 2, max.y), ACCENT);
        }
        index++;
    }
    ImGui::PopStyleVar();
}

// One switch: an icon tile, its name, where it's read; + adds it to the project's.
static void draw_library_item(Studio &studio, const SwitchInfo &info, Switches &chosen, bool *changed) {
    ImGui::PushID(info.name.c_str());
    float height = 38;
    ImVec2 start = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    bool is_chosen = chosen.count(info.name) != 0;
    if (ImGui::Selectable("##item", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(width, height)) &&
        ImGui::IsMouseDoubleClicked(0) && !is_chosen) {
        chosen[info.name] = "1";
        *changed = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetNextWindowSize(ImVec2(380, 0));
        ImGui::BeginTooltip();
        ImGui::TextColored(vec(BRIGHT), "%s", info.name.c_str());
        ImGui::TextWrapped("%s", info.description.c_str());
        ImGui::TextColored(vec(MUTED), "%s", info.file.c_str());
        ImGui::EndTooltip();
    }
    ImDrawList *draw = ImGui::GetWindowDrawList();
    ImVec2 tile_min = ImVec2(start.x + 2, start.y + 3);
    ImVec2 tile_max = ImVec2(start.x + height - 4, start.y + height - 3);
    draw->AddRectFilled(tile_min, tile_max, INPUT, 3);
    icon_draw(draw, Icon::Switch, ImVec2((tile_min.x + tile_max.x) / 2, (tile_min.y + tile_max.y) / 2), 22,
              is_chosen ? ACCENT_SOFT : MUTED);
    float text_x = tile_max.x + 8;
    draw->PushClipRect(ImVec2(text_x, start.y), ImVec2(start.x + width - 28, start.y + height), true);
    draw->AddText(ImVec2(text_x, start.y + 4), is_chosen ? BRIGHT : TEXT, info.name.c_str());
    draw->AddText(ImVec2(text_x, start.y + 20), MUTED, info.target.c_str());
    draw->PopClipRect();

    ImGui::SetCursorScreenPos(ImVec2(start.x + width - 24, start.y + (height - 22) / 2));
    if (is_chosen) {
        if (icon_button("##remove", Icon::Minus, "Take it off the project's switches", TEXT, true, 22)) {
            chosen.erase(info.name);
            *changed = true;
        }
    } else if (icon_button("##add", Icon::Plus, "Add it to the project's switches", TEXT, true, 22)) {
        chosen[info.name] = "1";
        *changed = true;
    }
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + height));
    ImGui::Dummy(ImVec2(width, 2));   // the gap to the next item (ImGui wants an item where the cursor was moved)
    ImGui::PopID();
}

static void draw_library(Studio &studio) {
    if (!ImGui::Begin(LIBRARY)) {
        ImGui::End();
        return;
    }
    studio.ask_for_switches();
    search_field("##library-search", "Search Switches", &studio.library_filter);
    ImGui::Spacing();

    ImGui::BeginChild("categories", ImVec2(86, 0));
    draw_library_categories(studio);
    ImGui::EndChild();
    ImGui::SameLine(0, 4);
    ImGui::BeginChild("items", ImVec2(0, 0), ImGuiChildFlags_None);
    const LibraryCategory &category = LIBRARY_CATEGORIES[studio.library_category];
    Switches chosen = studio.switches();
    bool changed = false;
    int shown = 0;
    for (const auto &info : studio.all_switches) {
        bool wanted = category.target[0] == 0 || info.target == category.target ||
                      (std::string(category.target) == "chosen" && chosen.count(info.name));
        if (!wanted || !(contains_text(info.name, studio.library_filter) ||
                         contains_text(info.description, studio.library_filter)))
            continue;
        draw_library_item(studio, info, chosen, &changed);
        shown++;
    }
    if (studio.all_switches.empty())
        ImGui::TextDisabled("Reading the framework's switches...");
    else if (shown == 0)
        ImGui::TextDisabled("Nothing matches.");
    ImGui::EndChild();
    if (changed)
        studio.set_switches(chosen);
    ImGui::End();
}

// ---------------- the outliner: the projects ----------------

static void draw_project_context_menu(Studio &studio, const Project &project) {
    if (!ImGui::BeginPopupContextItem())
        return;
    studio.choose_project(project.path);
    bool idle = !studio.busy() && !game_view_has_game();
    if (ImGui::MenuItem("Run", nullptr, false, project.exists && idle))
        studio.play();
    if (ImGui::MenuItem("Build", nullptr, false, project.exists && idle))
        studio.build();
    if (ImGui::MenuItem("Show in File Manager", nullptr, false, project.exists))
        platform_reveal(project.path);
    ImGui::Separator();
    if (ImGui::MenuItem("Remove From List"))
        studio.remove_project(project.path);
    ImGui::EndPopup();
}

static void draw_project_row(Studio &studio, const Project &project) {
    ImGui::TableNextRow(0, ROW_HEIGHT);
    ImGui::TableNextColumn();
    bool selected = project.path == studio.project_path;
    ImGui::PushID(project.path.c_str());
    ImVec2 start = ImGui::GetCursorScreenPos();
    if (ImGui::Selectable("##row", selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                          ImVec2(0, ROW_HEIGHT - 4)))
        studio.choose_project(project.path);
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0) && project.exists)
        studio.play();
    draw_project_context_menu(studio, project);
    ImU32 colour = MUTED;
    if (selected)
        colour = BRIGHT;
    else if (project.exists)
        colour = TEXT;
    icon_draw(ImGui::GetWindowDrawList(), Icon::Gamepad, ImVec2(start.x + 9, start.y + (ROW_HEIGHT - 4) / 2), 15,
              colour);
    ImGui::SameLine(26);
    ImGui::TextColored(vec(colour), "%s", project.name.c_str());
    ImGui::TableNextColumn();
    target_tag(project.target);
    ImGui::TableNextColumn();
    const char *state = "built";
    if (!project.exists)
        state = "missing";
    else if (project.built.empty())
        state = "not built";
    ImGui::TextColored(vec(selected ? BRIGHT : MUTED), "%s", state);
    ImGui::PopID();
}

static void draw_outliner(Studio &studio) {
    if (!ImGui::Begin(OUTLINER)) {
        ImGui::End();
        return;
    }
    float footer = ROW_HEIGHT + 4;
    float add_width = ImGui::GetFrameHeight();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - add_width - 6);
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x - add_width - 6);
    ImGui::BeginGroup();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(26, ImGui::GetStyle().FramePadding.y));
    ImGui::InputTextWithHint("##outliner-search", "Search Projects", &studio.outliner_filter);
    ImGui::PopStyleVar();
    ImVec2 min = ImGui::GetItemRectMin();
    ImVec2 max = ImGui::GetItemRectMax();
    icon_draw(ImGui::GetWindowDrawList(), Icon::Search, ImVec2(min.x + 14, (min.y + max.y) / 2), 13, MUTED);
    ImGui::EndGroup();
    ImGui::PopItemWidth();
    ImGui::SameLine(0, 6);
    if (icon_button("##add-project", Icon::Plus, "Add a project", TEXT)) {
        SDL_ShowOpenFolderDialog(
            [](void *context, const char *const *paths, int) {
                if (paths && paths[0])
                    ((Studio *)context)->add_project(paths[0]);
            },
            &studio, studio.window, nullptr, false);
    }

    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                            ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_PadOuterX;
    if (ImGui::BeginTable("projects", 3, flags, ImVec2(0, -footer))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Item Label", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthFixed, 64);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 64);
        ImGui::TableHeadersRow();
        for (const auto &project : studio.projects)
            if (contains_text(project.name, studio.outliner_filter) ||
                contains_text(project.path, studio.outliner_filter))
                draw_project_row(studio, project);
        ImGui::EndTable();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(vec(MUTED), "%zu projects (%d selected)", studio.projects.size(), studio.chosen() ? 1 : 0);
    ImGui::End();
}

// ---------------- devices: iPhones, iPads and simulators ----------------

static void draw_device_row(Studio &studio, const DeviceInfo &device) {
    ImGui::TableNextRow(0, ROW_HEIGHT);
    ImGui::TableNextColumn();
    bool selected = device.id == studio.device_id;
    ImGui::PushID(device.id.c_str());
    ImVec2 start = ImGui::GetCursorScreenPos();
    if (ImGui::Selectable("##row", selected, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, ROW_HEIGHT - 4)))
        studio.choose_device(device.id);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s%s\n%s\n%s", device.model.c_str(),
                          device.os.empty() ? "" : (", iOS " + device.os).c_str(), device.id.c_str(),
                          device.state.c_str());
    ImU32 colour = MUTED;
    if (selected)
        colour = BRIGHT;
    else if (device.available)
        colour = TEXT;
    icon_draw(ImGui::GetWindowDrawList(), Icon::Phone, ImVec2(start.x + 9, start.y + (ROW_HEIGHT - 4) / 2), 15,
              colour);
    ImGui::SameLine(26);
    ImGui::TextColored(vec(colour), "%s", device.name.c_str());
    ImGui::TableNextColumn();
    ImGui::TextColored(vec(selected ? BRIGHT : MUTED), "%s", device.kind.c_str());
    ImGui::PopID();
}

// What can be done with the chosen device: run the project there, show its screen, record a trace.
static void draw_device_actions(Studio &studio) {
    const DeviceInfo *device = studio.chosen_device();
    if (!device) {
        ImGui::TextColored(vec(MUTED), "Choose a device");
        return;
    }
    bool has_project = studio.chosen() && studio.chosen()->exists;
    bool idle = !studio.busy() && !game_view_has_game();
    ImGui::TextColored(vec(MUTED), "%s", device->state.c_str());
    if (icon_label_button("Build and Run", Icon::Play, PLAY, has_project && idle && device->available))
        studio.run_on_device();
    ImGui::SameLine();
    bool showing = studio.showing_device_screen();
    if (icon_label_button(showing ? "Hide Screen" : "Show Screen", Icon::Phone, TEXT,
                          showing || device->can_show_screen))
        studio.show_device_screen(!showing);
    if (!device->can_show_screen && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(device->kind == "simulator" ? "A simulator shows in its own window"
                                                      : "Connect the device with a cable to show its screen here");
    ImGui::SameLine();
    if (icon_label_button("Trace", Icon::Trace, ACCENT_SOFT, has_project && device->available))
        ImGui::OpenPopup("device-trace");
    if (ImGui::BeginPopup("device-trace")) {
        ImGui::TextDisabled("Of the project's game on %s", device->name.c_str());
        for (int kind = 0; kind < 4; kind++)
            if (ImGui::MenuItem(TRACE_NAMES[kind]))
                studio.record_device_trace(TRACE_KINDS[kind]);
        ImGui::EndPopup();
    }
}

static void draw_devices(Studio &studio) {
    if (!ImGui::Begin(DEVICES)) {
        ImGui::End();
        return;
    }
    if (!studio.devices_asked)
        studio.refresh_devices();
    if (icon_label_button("Refresh", Icon::Search, TEXT))
        studio.refresh_devices();
    float actions_height = ImGui::GetFrameHeightWithSpacing() * 2 + 8;
    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_PadOuterX;
    if (ImGui::BeginTable("devices", 2, flags, ImVec2(0, -actions_height))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 72);
        ImGui::TableHeadersRow();
        for (const auto &device : studio.devices)
            draw_device_row(studio, device);
        ImGui::EndTable();
    }
    draw_device_actions(studio);
    ImGui::End();
}

// ---------------- the details of the chosen project ----------------

static void draw_details_header(Studio &studio, const Project &project) {
    ImVec2 start = ImGui::GetCursorScreenPos();
    float side = 34;
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(start, ImVec2(start.x + side, start.y + side), INPUT, 4);
    icon_draw(draw, Icon::Gamepad, ImVec2(start.x + side / 2, start.y + side / 2), 22, ACCENT_SOFT);
    ImGui::SetCursorScreenPos(ImVec2(start.x + side + 10, start.y));
    ImGui::BeginGroup();
    ImGui::PushFont(studio.fonts.heading);
    ImGui::TextColored(vec(BRIGHT), "%s", project.name.c_str());
    ImGui::PopFont();
    ImGui::TextColored(vec(MUTED), "%s", project.path.c_str());
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + side + 8));
    search_field("##details-search", "Search Details", &studio.details_filter);
    ImGui::Spacing();
}

static bool shows(const Studio &studio, const char *name) {
    return contains_text(name, studio.details_filter);
}

static void draw_project_category(Studio &studio, const Project &project) {
    if (!category("Project") || !begin_properties("project"))
        return;
    if (shows(studio, "Name"))
        property_text("Name", project.name);
    if (shows(studio, "Target")) {
        property("Target");
        ImGui::AlignTextToFramePadding();
        target_tag(project.target);
    }
    if (shows(studio, "Folder")) {
        property("Folder");
        if (ImGui::TextLink(project.path.c_str()))
            platform_reveal(project.path);
    }
    if (shows(studio, "App"))
        property_text("App", project.built.empty() ? "not built yet" : project.built,
                      project.built.empty() ? MUTED : TEXT);
    ImGui::EndTable();
}

static void draw_choice_combo(Studio &studio, const char *id, const char *setting, const char *const *values,
                              const char *const *names, int count, const char *fallback) {
    std::string current = studio.remembered(setting, fallback);
    int index = 0;
    for (int i = 0; i < count; i++)
        if (current == values[i])
            index = i;
    if (ImGui::BeginCombo(id, names[index])) {
        for (int i = 0; i < count; i++)
            if (ImGui::Selectable(names[i], i == index))
                studio.remember(setting, values[i]);
        ImGui::EndCombo();
    }
}

static void draw_switch_rows(Studio &studio) {
    Switches chosen = studio.switches();
    bool changed = false;
    std::string removed;
    for (auto &entry : chosen) {
        if (!shows(studio, entry.first.c_str()) && !shows(studio, "Switches"))
            continue;
        ImGui::PushID(entry.first.c_str());
        property(entry.first.c_str());
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - 4);
        if (ImGui::InputText("##value", &entry.second))
            changed = true;
        ImGui::SameLine(0, 4);
        if (icon_button("##remove", Icon::Close, "Remove this switch", MUTED))
            removed = entry.first;
        ImGui::PopID();
    }
    if (!removed.empty()) {
        chosen.erase(removed);
        changed = true;
    }
    if (changed)
        studio.set_switches(chosen);
}

// The file a graphics choice starts with (a Vulkan driver's ICD file): typed or pasted, or picked with the file
// dialog (which hides folders like /usr/local).
static void draw_graphics_file(Studio &studio) {
    property("Graphics File");
    const char *button = "Choose...";
    float button_width = ImGui::CalcTextSize(button).x + ImGui::GetStyle().FramePadding.x * 2;
    std::string file = studio.graphics_file();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - button_width - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::InputTextWithHint("##graphics-file", "the file's path: Play asks if empty", &file))
        studio.set_graphics_file(file);
    ImGui::SameLine();
    if (ImGui::Button(button))
        studio.choose_graphics_file();
}

static void draw_run_category(Studio &studio, const Project &project) {
    if (!category("Run") || !begin_properties("run"))
        return;
    if (shows(studio, "Graphics")) {
        property("Graphics");
        std::string current = studio.remembered("graphics", "default");
        if (ImGui::BeginCombo("##graphics", studio.graphics_label().c_str())) {
            for (const auto &choice : studio.graphics)
                if (ImGui::Selectable(choice.label.c_str(), choice.name == current))
                    studio.remember("graphics", choice.name);
            ImGui::EndCombo();
        }
        const GraphicsChoice *chosen = studio.chosen_graphics();
        if (chosen && chosen->needs_file)
            draw_graphics_file(studio);
    }
    if (shows(studio, "Metal HUD")) {
        property("Metal HUD");
        draw_choice_combo(studio, "##hud", "hud", HUD_CHOICES, HUD_NAMES, 3, "off");
    }
    if (shows(studio, "Switches")) {
        property("Debug Switches");
        size_t count = studio.switches().size();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(vec(count ? TEXT : MUTED), count ? "%zu set" : "none", count);
        ImGui::SameLine();
        if (ImGui::SmallButton("Library")) {
            studio.library_category = 0;
            studio.focus_window = LIBRARY;
        }
    }
    draw_switch_rows(studio);
    ImGui::EndTable();

    ImGui::Spacing();
    bool can_run = project.exists && !studio.busy() && !game_view_has_game();
    if (primary_button(!studio.chosen_graphics_built() ? "Build and Run" : "Run in the Viewport", ImVec2(-FLT_MIN, 0),
                       can_run))
        studio.play();
    ImGui::Spacing();
}

static void draw_build_category(Studio &studio, const Project &project) {
    if (!category("Build"))
        return;
    if (begin_properties("build")) {
        std::string folder = "build";
        for (const auto &choice : studio.graphics)
            if (choice.name == studio.remembered("graphics", "default"))
                folder = choice.build_folder;
        property_text("Build Folder", folder + "/");
        ImGui::EndTable();
    }
    bool idle = project.exists && !studio.busy() && !game_view_has_game();
    float third = (ImGui::GetContentRegionAvail().x - 8) / 3;
    ImGui::BeginDisabled(!idle);
    // "##button" keeps its ID apart from the Build header above it, which has the same label.
    if (ImGui::Button("Build##button", ImVec2(third, 0)))
        studio.build();
    ImGui::SameLine(0, 4);
    if (ImGui::Button("Recomp Check", ImVec2(third, 0)))
        studio.run_command({ "check", "-C", studio.project_path }, "check");
    ImGui::SameLine(0, 4);
    if (ImGui::Button("Editor Files", ImVec2(third, 0)))
        studio.run_command({ "ide", "-C", studio.project_path }, "ide");
    ImGui::EndDisabled();
    ImGui::Spacing();
}

// The game's DLLs from its folder (win64): each one translated with the game, or not, with a button to change it.
static void draw_game_dlls_category(Studio &studio) {
    if (!category("Game DLLs"))
        return;
    if (studio.game_dlls.empty()) {
        ImGui::TextDisabled("The game imports no DLLs from its own folder.");
        ImGui::Spacing();
        return;
    }
    bool idle = !studio.busy() && !game_view_has_game();
    if (begin_properties("game-dlls")) {
        for (const auto &dll : studio.game_dlls) {
            ImGui::PushID(dll.name.c_str());
            property(dll.file.c_str());
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(vec(dll.change == "remove" ? SUCCESS : MUTED), "%s", dll.state.c_str());
            if (!dll.problem.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", dll.problem.c_str());
            if (!dll.change.empty()) {
                ImGui::SameLine();   // at the right of the value column
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - 64);
                if (primary_button(dll.change == "add" ? "Add" : "Remove", ImVec2(64, 0), idle))
                    studio.change_game_dll(dll.name, dll.change);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
}

static void draw_embedding_category(Studio &studio) {
    if (!category("Viewport") || !begin_properties("viewport"))
        return;
    property_text("Games", studio.embedding ? "shown in the viewport" : "in windows of their own",
                  studio.embedding ? TEXT : WARNING);
    if (studio.embedding)
        property_text("Socket", game_view_socket_path(), MUTED);
    property_text("Release", "Shift+F1");
    ImGui::EndTable();
}

static void draw_details(Studio &studio) {
    if (!ImGui::Begin(DETAILS)) {
        ImGui::End();
        return;
    }
    const Project *project = studio.chosen();
    if (!project) {
        ImGui::TextDisabled("Select a project in the Outliner to see its details.");
        ImGui::End();
        return;
    }
    Project shown = *project;   // a command finishing may refresh the list while this draws
    draw_details_header(studio, shown);
    ImGui::BeginChild("properties");
    draw_project_category(studio, shown);
    if (shown.exists) {
        draw_run_category(studio, shown);
        draw_build_category(studio, shown);
        if (shown.target == "win64")
            draw_game_dlls_category(studio);
    }
    draw_embedding_category(studio);
    ImGui::EndChild();
    ImGui::End();
}

// ---------------- the logs and the profiler ----------------

static void draw_console(Studio &studio, Console &console, const char *id) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, vec(RECESSED));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 6));
    ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PushFont(studio.fonts.monospace);
    ImGui::TextUnformatted(console.text.c_str(), console.text.c_str() + console.text.size());
    ImGui::PopFont();
    if (ImGui::GetScrollY() < ImGui::GetScrollMaxY() - 4 && ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel > 0)
        console.follow = false;
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4)
        console.follow = true;
    if (console.follow)
        ImGui::SetScrollHereY(1);
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

static void draw_output_log(Studio &studio) {
    if (!ImGui::Begin(OUTPUT_LOG)) {
        ImGui::End();
        return;
    }
    if (ImGui::Button("Clear"))
        studio.output.clear();
    ImGui::SameLine();
    if (studio.busy() && ImGui::Button("Stop"))
        studio.main_command->interrupt();
    if (!studio.last_result.empty()) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(vec(studio.last_result_ok ? SUCCESS : STOP), "%s", studio.last_result.c_str());
    }
    draw_console(studio, studio.output, "output");
    ImGui::End();
}

static void draw_game_log(Studio &studio) {
    if (!ImGui::Begin(GAME_LOG)) {
        ImGui::End();
        return;
    }
    if (ImGui::Button("Clear"))
        studio.game_log.clear();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(vec(MUTED), "recomp log -f: the newest game.log of the project, as it's written");
    draw_console(studio, studio.game_log, "game-log");
    ImGui::End();
}

struct TraceFile {
    std::string name;
    std::string path;
    time_t modified = 0;
};

static std::vector<TraceFile> list_traces(const std::string &folder) {
    std::vector<TraceFile> traces;
    SDL_EnumerateDirectory(
        folder.c_str(),
        [](void *context, const char *directory, const char *name) -> SDL_EnumerationResult {
            std::string path = std::string(directory) + name;
            struct stat info;
            if (stat(path.c_str(), &info) == 0 && std::string(name).find(".trace") != std::string::npos)
                ((std::vector<TraceFile> *)context)->push_back({ name, path, info.st_mtime });
            return SDL_ENUM_CONTINUE;
        },
        &traces);
    std::sort(traces.begin(), traces.end(),
              [](const TraceFile &left, const TraceFile &right) { return left.modified > right.modified; });
    return traces;
}

static void draw_trace_controls(Studio &studio) {
    std::string kind = studio.remembered("trace-kind", "cpu");
    for (int index = 0; index < 4; index++) {
        if (index)
            ImGui::SameLine(0, 2);
        bool selected = kind == TRACE_KINDS[index];
        ImGui::PushStyleColor(ImGuiCol_Button, vec(selected ? SELECT_INACTIVE : DROPDOWN));
        if (ImGui::Button(TRACE_NAMES[index], ImVec2(70, 0)))
            studio.remember("trace-kind", TRACE_KINDS[index]);
        ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(vec(MUTED), "for");
    ImGui::SameLine();
    int seconds = std::max(1, atoi(studio.remembered("trace-seconds", "10").c_str()));
    ImGui::SetNextItemWidth(90);
    if (ImGui::InputInt("seconds", &seconds))
        studio.remember("trace-seconds", std::to_string(std::clamp(seconds, 1, 600)));
    ImGui::SameLine();
    bool recording = studio.trace_command && studio.trace_command->running();
    bool can_record = studio.chosen() && studio.chosen()->exists && !recording;
    if (primary_button(recording ? "Recording..." : "Record Trace", ImVec2(130, 0), can_record))
        studio.record_trace(kind);
    ImGui::SameLine();
    if (ImGui::Button("Show Folder"))
        platform_reveal(studio.traces_folder());
}

static void draw_profiler(Studio &studio) {
    if (!ImGui::Begin(PROFILER)) {
        ImGui::End();
        return;
    }
    draw_trace_controls(studio);
    ImGui::TextColored(vec(MUTED), "Instruments records %s; the trace opens in Instruments when it's done.",
                       game_view_pid() ? "the game in the viewport" : "the project's newest game");
    ImGuiTableFlags flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable;
    static std::vector<TraceFile> traces;
    static double listed_at = -10;
    if (ImGui::GetTime() - listed_at > 2) {   // the folder is read now and then, not every frame
        traces = list_traces(studio.traces_folder() + "/");
        listed_at = ImGui::GetTime();
    }
    if (ImGui::BeginTable("traces", 3, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Trace", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Recorded", ImGuiTableColumnFlags_WidthFixed, 150);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableHeadersRow();
        for (const auto &trace : traces) {
            ImGui::TableNextRow(0, ROW_HEIGHT);
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(trace.name.c_str());
            ImGui::TableNextColumn();
            char when[64];
            strftime(when, sizeof when, "%d %b %H:%M:%S", localtime(&trace.modified));
            ImGui::TextColored(vec(MUTED), "%s", when);
            ImGui::TableNextColumn();
            ImGui::PushID(trace.path.c_str());
            if (ImGui::SmallButton("Open"))
                SDL_OpenURL(("file://" + trace.path).c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// ---------------- File > New Project... ----------------

static const char *const TARGET_CHOICES[] = { "", "win64", "win32", "mac32" };
static const char *const TARGET_NAMES[] = { "From the game", "win64: 64-bit Windows", "win32: 32-bit Windows",
                                            "mac32: 32-bit Intel Mac" };

// A path field with a button that asks the OS's dialog for it.
static void path_field(const char *id, const char *hint, std::string *path, const std::function<void()> &choose) {
    const char *button = "Choose...";
    float button_width = ImGui::CalcTextSize(button).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - button_width - ImGui::GetStyle().ItemSpacing.x);
    ImGui::InputTextWithHint(id, hint, path);
    ImGui::SameLine();
    ImGui::PushID(id);
    if (ImGui::Button(button))
        choose();
    ImGui::PopID();
}

static void draw_target_choice(NewProject &form) {
    int chosen = 0;
    for (int i = 0; i < 4; i++)
        if (form.target == TARGET_CHOICES[i])
            chosen = i;
    if (ImGui::BeginCombo("##new-target", TARGET_NAMES[chosen])) {
        for (int i = 0; i < 4; i++)
            if (ImGui::Selectable(TARGET_NAMES[i], i == chosen))
                form.target = TARGET_CHOICES[i];
        ImGui::EndCombo();
    }
}

static void draw_new_project_fields(Studio &studio) {
    NewProject &form = studio.new_project;
    if (!begin_properties("new-project"))
        return;
    property("Game");
    path_field("##new-game", "the game's .exe, or a Mac game's .app", &form.game,
               [&studio] { studio.choose_new_project_game(); });
    property("Target");
    draw_target_choice(form);
    property("Location");
    path_field("##new-location", "the folder the project goes in", &form.location,
               [&studio] { studio.choose_new_project_location(); });
    property("Folder");
    ImGui::InputText("##new-folder", &form.folder);
    property("Name");
    ImGui::InputTextWithHint("##new-name", "the folder's, without -Recomp", &form.name);
    property("Framework");
    int framework = form.link_framework ? 1 : 0;
    const char *frameworks[] = { "Git submodule", "Link to this checkout" };
    if (ImGui::Combo("##new-framework", &framework, frameworks, 2))
        form.link_framework = framework == 1;
    ImGui::EndTable();
}

static void draw_new_project(Studio &studio) {
    if (studio.new_project_asked) {
        ImGui::OpenPopup("New Project");
        studio.new_project_asked = false;
    }
    ImGui::SetNextWindowSize(ImVec2(620, 0));
    if (!ImGui::BeginPopupModal("New Project", nullptr, ImGuiWindowFlags_NoResize))
        return;
    draw_new_project_fields(studio);
    ImGui::Spacing();
    std::string missing = studio.new_project.missing();
    std::string note = missing.empty() ? "Creates " + studio.new_project.path() : missing;
    ImGui::TextColored(vec(MUTED), "%s", note.c_str());
    ImGui::Spacing();
    if (primary_button("Create", ImVec2(120, 0), missing.empty() && !studio.busy())) {
        studio.create_project();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0)))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---------------- the framework and updates ----------------

// At the first start, when the studio can't find a Recomp-Framework checkout: download one, or pick one.
static void draw_framework_dialog(Studio &studio) {
    const char *title = "Recomp-Framework";
    if (studio.framework_dialog_asked) {
        ImGui::OpenPopup(title);
        studio.framework_dialog_asked = false;
    }
    ImGui::SetNextWindowSize(ImVec2(460, 0));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoResize))
        return;
    ImGui::TextWrapped("The studio works on games through a checkout of Recomp-Framework. Download the latest one "
                       "(with git), or choose a checkout you already have.");
    ImGui::Spacing();
    if (studio.downloading_framework)
        ImGui::TextColored(vec(MUTED), "Downloading... (the Output Log shows how far it is)");
    ImGui::Spacing();
    bool idle = !studio.downloading_framework;
    if (primary_button("Download", ImVec2(140, 0), idle))
        studio.download_framework();
    ImGui::SameLine();
    ImGui::BeginDisabled(!idle);
    if (ImGui::Button("Choose Folder...", ImVec2(140, 0))) {
        studio.choose_framework_folder();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (!studio.downloading_framework && studio.has_framework)
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static void draw_updates_dialog(Studio &studio) {
    const char *title = "Updates";
    if (studio.updates_dialog_asked) {
        ImGui::OpenPopup(title);
        studio.updates_dialog_asked = false;
    }
    ImGui::SetNextWindowSize(ImVec2(480, 0));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoResize))
        return;
    const UpdateInfo &updates = studio.updates;
    bool can_install = studio.can_install_updates();
    if (studio.checking_for_updates) {
        ImGui::TextColored(vec(MUTED), "Checking...");
    } else if (!updates.checked) {
        ImGui::TextColored(vec(MUTED), "Not checked yet.");
    } else {
        ImGui::TextColored(vec(TEXT), "Recomp-Framework");
        if (updates.framework_can_update) {
            std::string news = std::to_string(updates.framework_behind) + " new commits";
            ImGui::TextColored(vec(MUTED), "%s", news.c_str());
            if (primary_button("Update Framework", ImVec2(180, 0), can_install)) {
                studio.update_framework();
                ImGui::CloseCurrentPopup();
            }
        } else {
            ImGui::TextColored(vec(MUTED), "%s", updates.framework_reason.c_str());
        }
        ImGui::Spacing();
        ImGui::TextColored(vec(TEXT), "Recomp Studio");
        if (updates.studio_available) {
            std::string news = "Version " + updates.studio_latest + " (this is " + studio.version + ")";
            ImGui::TextColored(vec(MUTED), "%s", news.c_str());
            if (primary_button("Update and Restart", ImVec2(180, 0), can_install)) {
                studio.update_studio();
                ImGui::CloseCurrentPopup();
            }
        } else {
            ImGui::TextColored(vec(MUTED), "%s", updates.studio_reason.c_str());
        }
        if (!can_install && updates.any())
            ImGui::TextColored(vec(MUTED), "Stop the game and wait for the running command to install updates.");
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(studio.checking_for_updates);
    if (ImGui::Button("Check Again", ImVec2(120, 0)))
        studio.check_for_updates(true);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Close", ImVec2(120, 0)))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---------------- the frame ----------------

static void draw_end_game_offer(Studio &studio) {
    if (studio.offer_end_game) {
        ImGui::OpenPopup("The game hasn't closed");
        studio.offer_end_game = false;
        studio.close_asked_at = 0;
    }
    ImGui::SetNextWindowSize(ImVec2(380, 0));
    if (ImGui::BeginPopupModal("The game hasn't closed", nullptr, ImGuiWindowFlags_NoResize)) {
        ImGui::TextWrapped("It may be showing its own question, or have stopped responding. Ending it loses "
                           "anything it hasn't saved.");
        ImGui::Spacing();
        if (primary_button("End It", ImVec2(120, 0))) {
            game_view_end();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep Waiting", ImVec2(120, 0)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

static void handle_shortcuts(Studio &studio) {
    ImGuiInputFlags global = ImGuiInputFlags_RouteGlobal;
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_R, global))
        studio.play();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Period, global))
        studio.stop();
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_B, global) && !studio.busy() && !game_view_has_game())
        studio.build();
}

// What the studio draws over the picture, for ui_claims: the pills (added as they're drawn) and any window that
// isn't docked (menus, tooltips, the modal, a panel pulled out to float).
static void note_floating_windows(Studio &studio) {
    ImGuiContext &context = *ImGui::GetCurrentContext();
    for (ImGuiWindow *window : context.Windows) {
        if (!window->WasActive || window->Hidden || window->DockIsActive || window->ParentWindow)
            continue;
        if (strcmp(window->Name, DOCKSPACE_HOST) == 0 || strcmp(window->Name, VIEWPORT) == 0)
            continue;
        studio.claims.push_back({ window->Pos.x, window->Pos.y, window->Size.x, window->Size.y });
    }
}

// Fullscreen in the game: the window shows only the game.
static void draw_fullscreen_game(Studio &studio) {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    studio.picture = { viewport->Pos.x, viewport->Pos.y, viewport->Size.x, viewport->Size.y };
    studio.picture_visible = true;
}

void ui_draw(Studio &studio) {
    studio.claims.clear();
    handle_shortcuts(studio);
    if (studio.game_fullscreen && game_view_has_game()) {
        draw_fullscreen_game(studio);
    } else {
        draw_title_bar(studio);
        draw_toolbar(studio);
        draw_status_bar(studio);
        draw_dockspace(studio);
        draw_viewport(studio);
        draw_library(studio);
        draw_outliner(studio);
        draw_devices(studio);
        draw_details(studio);
        draw_output_log(studio);
        draw_game_log(studio);
        draw_profiler(studio);
    }
    draw_end_game_offer(studio);   // also over a fullscreen game, which Stop may not close
    draw_new_project(studio);
    draw_framework_dialog(studio);
    draw_updates_dialog(studio);
    if (studio.focus_window) {
        ImGui::SetWindowFocus(studio.focus_window);
        studio.focus_window = nullptr;
    }
    paint_background(studio);
    note_floating_windows(studio);
    game_view_place(studio.picture, studio.picture_visible);
}

bool ui_claims(const Studio &studio, float x, float y) {
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        return true;
    for (const auto &claim : studio.claims)
        if (claim.contains(x, y))
            return true;
    return false;
}
