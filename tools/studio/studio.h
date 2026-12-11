// The studio's state and what it can do: the projects, the game it shows, the commands it runs. ui.cpp draws it.
#pragma once
#include "command.h"
#include "device_screen.h"
#include "platform.h"
#include "theme.h"
#include <SDL3/SDL.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct Project {
    std::string path;
    std::string name;
    std::string target;   // win64, win32, mac32, or "?" for a project that isn't there
    std::string built;   // the app's name, empty if it isn't built
    bool exists = false;
};

struct GraphicsChoice {   // `recomp graphics --json`
    std::string name;
    std::string label;
    std::string about;
    std::string build_folder;
    bool built = false;   // its build folder has the app
    bool needs_file = false;   // started with a file the developer names (a Vulkan driver's ICD file, a library)
};

struct PlatformInfo {   // `recomp platforms --json`
    std::string name;   // macos, ios, ios-simulator, windows, linux
    std::string label;
    std::string reason;   // why the project can't be exported for it
    bool available = false;
    bool experimental = false;
};

struct DeviceInfo {   // `recomp devices --json`
    std::string id;   // the UDID
    std::string name;
    std::string model;
    std::string os;
    std::string kind;   // device or simulator
    std::string platform;   // the platform its builds are for: ios or ios-simulator
    std::string state;
    bool available = false;   // connected, or a simulator that can start
    bool can_show_screen = false;   // on a cable: the viewport can show its screen
};

struct GameDll {   // `recomp modules --json`: a DLL from the game's folder (win64)
    std::string name;   // what `recomp modules add` takes
    std::string file;
    std::string state;   // translated, not translated...
    std::string change;   // "add", "remove", or "" when it can't be translated
    std::string problem;
};

struct SwitchInfo {   // `recomp switches --all --json`
    std::string name;
    std::string target;
    std::string file;
    std::string description;
};

// A log panel's text, cut from the front once it's long.
struct Console {
    std::string text;
    bool follow = true;   // scrolls to the newest line
    void append(const std::string &more);
    void clear() {
        text.clear();
    }
};

using Switches = std::map<std::string, std::string>;   // name → value

// File > New Project...: what the dialog has been given so far, for `recomp new`.
struct NewProject {
    std::string game;   // the game's executable, or a mac32 game's .app
    std::string target;   // empty: read from the game
    std::string location;   // the folder the project's own folder is made in
    std::string folder = "MyGame-Recomp";
    std::string name;   // empty: the folder's name without "-Recomp"
    bool link_framework = false;   // framework/ links to this checkout, instead of being a git submodule
    std::string path() const;
    std::string missing() const;   // what Create still needs; empty once it can go
};

// What `recomp update --json` found (tools/sdk/update.py). Updates are offered, and installed only when asked.
struct UpdateInfo {
    bool checked = false;
    bool framework_can_update = false;
    int framework_behind = 0;   // commits
    std::string framework_reason;   // why there's nothing to update, or why it can't be
    bool studio_available = false;
    std::string studio_latest;   // the newest release's version
    std::string studio_reason;
    bool any() const {
        return framework_can_update || studio_available;
    }
};

struct Studio {
    SDL_Window *window = nullptr;
    std::string version;   // the release's ("1.2"); empty for a studio built from a framework checkout
    std::string python;   // what runs the recomp script
    theme::Fonts fonts;
    float title_inset = 0;   // the OS's window buttons, at the top-left
    bool embedding = false;   // games show in the viewport (false: in windows of their own)

    std::vector<Project> projects;
    std::string project_path;   // the chosen one
    std::vector<GraphicsChoice> graphics;
    std::vector<SwitchInfo> all_switches;
    bool switches_asked = false;
    std::vector<PlatformInfo> platforms;   // what the chosen project can be exported for
    std::vector<GameDll> game_dlls;   // the chosen win64 project's
    std::vector<DeviceInfo> devices;
    bool devices_asked = false;
    std::string device_id;   // the chosen device
    DeviceScreen device_screen;   // its screen, while the viewport shows it
    std::vector<std::string> editors;   // the editors `recomp ide --open` can use here
    std::string default_editor;

    Console output;   // the commands the studio runs
    Console game_log;   // `recomp log -f`
    std::shared_ptr<Command> main_command;   // build, run, check ...: one at a time
    std::string main_kind;
    std::string last_result;   // "Build finished", "Run stopped (exit 1)"
    bool last_result_ok = true;
    std::shared_ptr<Command> log_command;
    std::shared_ptr<Command> trace_command;
    std::string activity;   // what the toolbar says is happening

    // the game in the viewport
    int game_pid = 0;
    std::string game_title;
    int game_width = 0;
    int game_height = 0;
    bool game_fullscreen = false;   // the window shows only the game
    bool game_asked_fullscreen = false;   // the game is fullscreen, which fills the window only when chosen
    bool game_captured = false;
    bool game_focused = false;
    Uint64 close_asked_at = 0;   // Stop asked the game to close, at this tick; 0 if it hasn't
    bool offer_end_game = false;

    // drawing
    ViewRect picture;   // the viewport's picture this frame
    bool picture_visible = false;
    std::vector<ViewRect> claims;   // what the studio draws over the picture: its clicks are the studio's
    // The title bar's empty space moves the window. It is decided by position, not by what ImGui saw hovered in the
    // last frame: a click that comes before the next frame must still reach the menu under it.
    float title_bar_menus_end = 0;   // from the window's left edge, in points
    bool title_bar_menu_open = false;
    bool reset_layout = false;
    std::string outliner_filter;
    std::string library_filter;
    int library_category = 1;   // Every Switch
    std::string details_filter;
    std::string command_field;
    const char *focus_window = nullptr;   // a panel to bring forward next frame

    // ---- projects ----
    const Project *chosen() const;
    void refresh_projects();
    void choose_project(const std::string &path);
    void refresh_graphics();   // the chosen project's graphics choices, and which of them are built
    void add_project(const std::string &path);
    NewProject new_project;
    bool new_project_asked = false;   // the dialog opens next frame
    void ask_for_new_project();
    void choose_new_project_game();   // the OS's dialogs
    void choose_new_project_location();
    void create_project();   // `recomp new`, then the project joins the list
    void remove_project(const std::string &path);
    std::string graphics_label() const;
    bool chosen_graphics_built() const;   // the app Play would start is there
    const GraphicsChoice *chosen_graphics() const;
    std::string graphics_file() const;   // the file the chosen graphics start with, if they need one
    void choose_graphics_file(std::function<void()> then = nullptr);   // asks for it with the OS's file dialog
    void set_graphics_file(const std::string &file);

    // ---- the game's own DLLs (win64) ----
    void refresh_game_dlls();
    void change_game_dll(const std::string &name, const std::string &change);   // "add" or "remove"

    // ---- platforms and devices ----
    void refresh_platforms();
    void export_for(const std::string &platform);   // `recomp export`: build and package for players
    std::string exports_folder() const;
    void refresh_devices();
    const DeviceInfo *chosen_device() const;
    void choose_device(const std::string &id);
    void run_on_device();   // build for the device's platform, then install it there and start it
    void record_device_trace(const std::string &kind);   // of the project's game running on the device
    void show_device_screen(bool show);
    bool showing_device_screen() const;

    // ---- remembered per project ----
    std::string remembered(const std::string &name, const std::string &fallback = "") const;
    void remember(const std::string &name, const std::string &value);
    Switches switches() const;
    void set_switches(const Switches &switches);
    void ask_for_switches();

    // ---- the developer's own editor ----
    void ask_for_editors();
    std::string chosen_editor() const;   // the one picked last, else the SDK's default
    void open_in_editor(const std::string &editor);

    // ---- commands ----
    bool busy() const {
        return main_command && main_command->running();
    }
    void run_command(const std::vector<std::string> &arguments, const std::string &kind,
                     const Environment &environment = {}, std::function<void(int status)> then = nullptr);
    void run_typed_command(const std::string &line);   // the status bar's command field
    void build(std::function<void()> then = nullptr);
    void play();
    void stop();
    void record_trace(const std::string &kind);
    void follow_game_log();
    std::string traces_folder() const;

    // ---- the game ----
    void start_embedding();
    void game_wants_fullscreen(bool fullscreen);
    bool fullscreen_fills_window() const;
    void set_fullscreen_fills_window(bool fill);
    void window_left_fullscreen();
    void every_frame();   // timers: a game that won't close
    void quit();
    bool quit_asked = false;   // the studio closes after this frame (a new version of it was installed)

    // ---- the framework the studio works with ----
    // The recomp script the studio was built with (built_with), else RECOMP_FRAMEWORK, a framework in a folder above
    // the studio, or the one used last. Empty when there's none: the studio then offers to download one.
    std::string find_recomp_script(const std::string &built_with) const;
    void use_framework(const std::string &folder);   // runs its recomp script from now on
    bool framework_dialog_asked = false;
    bool downloading_framework = false;
    bool has_framework = false;   // use_framework found one
    void download_framework();   // a clone of Recomp-Framework in the studio's own folder
    void choose_framework_folder();   // the OS's folder dialog

    // ---- updates ----
    UpdateInfo updates;
    bool updates_dialog_asked = false;
    bool checking_for_updates = false;
    void check_for_updates(bool show_dialog);
    bool can_install_updates() const;   // not while a command or a game runs
    bool checks_for_updates_at_start() const;
    void set_checks_for_updates_at_start(bool check);
    void update_framework();
    void update_studio();   // then restarts into the new one
};
