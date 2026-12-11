#include "studio.h"
#include "settings.h"
#include <sstream>

// The framework a release download of the studio clones when it has none.
static const char *const FRAMEWORK_REPOSITORY = "https://github.com/NightSightProductions/Recomp-Framework.git";
static const char *const FRAMEWORK_SETTING = "framework";
static const char *const CHECK_UPDATES_SETTING = "check-updates";
static const int FOLDERS_ABOVE_SEARCHED = 4;

static const size_t CONSOLE_LIMIT = 2 * 1024 * 1024;   // a log keeps its newest 2 MB
static const Uint64 CLOSE_PATIENCE_MS = 5000;   // how long Stop waits before offering to end the game
static const char SWITCH_SEPARATOR = '\x1f';   // between NAME=value pairs in the settings file

void Console::append(const std::string &more) {
    text += more;
    if (text.size() > CONSOLE_LIMIT) {
        size_t cut = text.find('\n', text.size() - CONSOLE_LIMIT);
        text.erase(0, cut == std::string::npos ? text.size() - CONSOLE_LIMIT : cut + 1);
    }
}

// ---------------- projects ----------------

const Project *Studio::chosen() const {
    for (const auto &project : projects)
        if (project.path == project_path)
            return &project;
    return nullptr;
}

// The project to open with when none is remembered: one that's built, or else one whose folder is still there, so a
// project that's been moved or deleted isn't the first thing shown.
static std::string first_usable(const std::vector<Project> &projects) {
    for (const auto &project : projects)
        if (project.exists && !project.built.empty())
            return project.path;
    for (const auto &project : projects)
        if (project.exists)
            return project.path;
    return projects.empty() ? "" : projects.front().path;
}

void Studio::refresh_projects() {
    Command::json({ "projects", "--json" }, [this](const Json &result, const std::string &problem) {
        if (!problem.empty()) {
            output.append(problem + "\n");
            return;
        }
        projects.clear();
        for (const auto &item : result.items) {
            Project project;
            project.path = item["path"].str();
            project.name = item["name"].str();
            project.target = item["target"].str("?");
            project.built = item["built"].str();
            project.exists = item["exists"].truthy();
            projects.push_back(project);
        }
        std::string path = project_path;
        if (!chosen())
            project_path = settings_get("project");
        if (!chosen())
            project_path = first_usable(projects);
        if (project_path != path || graphics.empty())
            choose_project(project_path);
    });
}

void Studio::choose_project(const std::string &path) {
    if (path.empty())
        return;
    bool changed = path != project_path || graphics.empty();
    project_path = path;
    settings_set("project", path);
    if (!changed)
        return;
    graphics.clear();   // the last project's, until this one's arrive
    refresh_graphics();
    refresh_platforms();
    refresh_game_dlls();
    follow_game_log();
}

void Studio::refresh_graphics() {
    std::string path = project_path;
    Command::json({ "graphics", "--json", "-C", path }, [this, path](const Json &result, const std::string &problem) {
        if (path != project_path || !problem.empty())
            return;
        graphics.clear();
        for (const auto &item : result.items)
            graphics.push_back({ item["name"].str(), item["label"].str(), item["about"].str(),
                                 item["build_folder"].str("build"), item["built"].truthy(),
                                 item["needs_path"].truthy() });
    });
}

void Studio::add_project(const std::string &path) {
    run_command({ "projects", "add", path }, "projects", {}, [this, path](int status) {
        refresh_projects();
        if (status == 0)
            choose_project(path);
    });
}

// ---------------- a new project ----------------

std::string NewProject::path() const {
    if (location.empty() || folder.empty())
        return "";
    bool has_separator = location.back() == '/';
    return location + (has_separator ? "" : "/") + folder;
}

std::string NewProject::missing() const {
    if (game.empty() && target.empty())
        return "Choose the game, or a target";
    if (location.empty())
        return "Choose where the project goes";
    if (folder.empty())
        return "Name the project's folder";
    return "";
}

// The dialog starts where the last project was made, else next to the chosen project.
void Studio::ask_for_new_project() {
    new_project = NewProject();
    std::string beside_chosen = project_path.substr(0, project_path.find_last_of('/'));
    new_project.location = settings_get("new-project-location", beside_chosen);
    new_project_asked = true;
}

void Studio::choose_new_project_game() {
    SDL_ShowOpenFileDialog(
        [](void *context, const char *const *paths, int) {
            if (paths && paths[0])
                ((Studio *)context)->new_project.game = paths[0];
        },
        this, window, nullptr, 0, nullptr, false);
}

void Studio::choose_new_project_location() {
    SDL_ShowOpenFolderDialog(
        [](void *context, const char *const *paths, int) {
            if (paths && paths[0])
                ((Studio *)context)->new_project.location = paths[0];
        },
        this, window, new_project.location.empty() ? nullptr : new_project.location.c_str(), false);
}

void Studio::create_project() {
    std::string path = new_project.path();
    std::vector<std::string> arguments = { "new", path };
    if (!new_project.game.empty()) {
        arguments.push_back("--game");
        arguments.push_back(new_project.game);
    }
    if (!new_project.target.empty()) {
        arguments.push_back("--target");
        arguments.push_back(new_project.target);
    }
    if (!new_project.name.empty()) {
        arguments.push_back("--name");
        arguments.push_back(new_project.name);
    }
    if (new_project.link_framework) {
        arguments.push_back("--framework");
        arguments.push_back("link");
    }
    settings_set("new-project-location", new_project.location);
    run_command(arguments, "new", {}, [this, path](int status) {
        if (status == 0)
            add_project(path);
    });
}

void Studio::remove_project(const std::string &path) {
    run_command({ "projects", "remove", path }, "projects", {}, [this](int) { refresh_projects(); });
}

std::string Studio::graphics_label() const {
    std::string name = remembered("graphics", "default");
    for (const auto &choice : graphics)
        if (choice.name == name)
            return choice.label;
    return name == "default" ? "Project default" : name;
}

const GraphicsChoice *Studio::chosen_graphics() const {
    std::string name = remembered("graphics", "default");
    for (const auto &choice : graphics)
        if (choice.name == name)
            return &choice;
    return nullptr;
}

std::string Studio::graphics_file() const {
    const GraphicsChoice *choice = chosen_graphics();
    if (!choice || !choice->needs_file)
        return "";
    return remembered("graphics-file:" + choice->name);
}

void Studio::set_graphics_file(const std::string &file) {
    const GraphicsChoice *choice = chosen_graphics();
    if (choice && choice->needs_file)
        remember("graphics-file:" + choice->name, file);
}

// The file is remembered for the project and the choice; `then` runs once one is chosen (Play waiting for it).
void Studio::choose_graphics_file(std::function<void()> then) {
    const GraphicsChoice *choice = chosen_graphics();
    if (!choice || !choice->needs_file)
        return;
    struct Asked {
        Studio *studio;
        std::string choice;
        std::function<void()> then;
    };
    SDL_ShowOpenFileDialog(
        [](void *context, const char *const *paths, int) {
            Asked *asked = (Asked *)context;
            if (paths && paths[0]) {
                asked->studio->remember("graphics-file:" + asked->choice, paths[0]);
                if (asked->then)
                    asked->then();
            }
            delete asked;
        },
        new Asked{ this, choice->name, std::move(then) }, window, nullptr, 0, nullptr, false);
}

// A graphics choice other than the default builds into a folder of its own (build-<name>/), so the project being
// built isn't enough: Play needs that folder's app.
bool Studio::chosen_graphics_built() const {
    std::string name = remembered("graphics", "default");
    for (const auto &choice : graphics)
        if (choice.name == name)
            return choice.built;
    const Project *project = chosen();
    return project && !project->built.empty();
}

// ---------------- remembered per project ----------------

std::string Studio::remembered(const std::string &name, const std::string &fallback) const {
    return settings_get("project:" + project_path + ":" + name, fallback);
}

void Studio::remember(const std::string &name, const std::string &value) {
    settings_set("project:" + project_path + ":" + name, value);
}

Switches Studio::switches() const {
    Switches result;
    std::stringstream stored(remembered("switches"));
    std::string pair;
    while (std::getline(stored, pair, SWITCH_SEPARATOR)) {
        size_t equals = pair.find('=');
        if (equals != std::string::npos)
            result[pair.substr(0, equals)] = pair.substr(equals + 1);
    }
    return result;
}

void Studio::set_switches(const Switches &switches) {
    std::string stored;
    for (const auto &entry : switches) {
        if (!stored.empty())
            stored += SWITCH_SEPARATOR;
        stored += entry.first + "=" + entry.second;
    }
    remember("switches", stored);
}

void Studio::ask_for_switches() {
    if (switches_asked)
        return;
    switches_asked = true;
    Command::json({ "switches", "--all", "--json" }, [this](const Json &result, const std::string &problem) {
        if (!problem.empty()) {
            output.append(problem + "\n");
            return;
        }
        for (const auto &item : result.items)
            all_switches.push_back(
                { item["name"].str(), item["target"].str(), item["file"].str(), item["description"].str() });
    });
}

// ---------------- the developer's own editor ----------------

void Studio::ask_for_editors() {
    Command::json({ "ide", "--editors", "--json" }, [this](const Json &result, const std::string &problem) {
        if (!problem.empty()) {
            output.append(problem + "\n");
            return;
        }
        editors.clear();
        for (const auto &name : result["installed"].items)
            editors.push_back(name.str());
        default_editor = result["default"].str();
    });
}

std::string Studio::chosen_editor() const {
    std::string picked = settings_get("editor");
    for (const auto &name : editors)
        if (name == picked)
            return picked;
    return default_editor;
}

// The project in the editor, set up for it first if it isn't yet (`recomp ide --open`); the choice is remembered.
void Studio::open_in_editor(const std::string &editor) {
    if (!chosen() || editor.empty())
        return;
    settings_set("editor", editor);
    run_command({ "ide", "-C", project_path, "--open", editor }, "ide");
}

// ---------------- commands ----------------

static std::string describe_result(const std::string &kind, int status) {
    std::string what = kind.empty() ? "Command" : kind;
    what[0] = (char)toupper(what[0]);
    if (status == 0)
        return what + " finished";
    return what + " stopped (exit " + std::to_string(status) + ")";
}

void Studio::run_command(const std::vector<std::string> &arguments, const std::string &kind,
                         const Environment &environment, std::function<void(int status)> then) {
    if (busy()) {
        output.append("(" + main_kind + " is still running: stop it first)\n");
        return;
    }
    output.clear();
    output.follow = true;
    focus_window = "Output Log";
    main_kind = kind;
    last_result.clear();
    if (kind == "run")
        activity = "Running";
    else if (kind == "build")
        activity = "Building";
    else
        activity = "Running " + kind;
    if (const Project *project = chosen())
        activity += " " + project->name;
    main_command = Command::run(
        arguments, environment, [this](const std::string &text) { output.append(text); },
        [this, kind, then](int status) {
            last_result = describe_result(kind, status);
            last_result_ok = status == 0;
            activity.clear();
            output.append("\n" + last_result + "\n");
            if (then)
                then(status);
        });
}

// "check -C ~/game" typed into the status bar: split at spaces, with quotes keeping a path together.
static std::vector<std::string> split_words(const std::string &line) {
    std::vector<std::string> words;
    std::string word;
    bool quoted = false;
    bool in_word = false;   // a word has started, perhaps an empty "" one
    for (char character : line) {
        if (character == '"') {
            quoted = !quoted;
            in_word = true;
        } else if (character == ' ' && !quoted) {
            if (in_word)
                words.push_back(word);
            word.clear();
            in_word = false;
        } else {
            word += character;
            in_word = true;
        }
    }
    if (in_word)
        words.push_back(word);
    return words;
}

void Studio::run_typed_command(const std::string &line) {
    std::vector<std::string> words = split_words(line);
    if (!words.empty() && words.front() == "recomp")
        words.erase(words.begin());
    if (words.empty())
        return;
    run_command(words, words.front(), {}, [this](int) { refresh_projects(); });
}

// --graphics NAME, or NAME=FILE for a choice started with a file
static std::vector<std::string> graphics_arguments(const std::string &graphics, const std::string &file) {
    if (graphics.empty() || graphics == "default")
        return {};
    if (!file.empty())
        return { "--graphics", graphics + "=" + file };
    return { "--graphics", graphics };
}

void Studio::build(std::function<void()> then) {
    if (!chosen())
        return;
    std::vector<std::string> arguments = { "build", "-C", project_path };
    for (const auto &argument : graphics_arguments(remembered("graphics"), graphics_file()))
        arguments.push_back(argument);
    run_command(arguments, "build", {}, [this, then](int status) {
        refresh_projects();
        refresh_graphics();
        if (status == 0 && then)
            then();
    });
}

void Studio::play() {
    const Project *project = chosen();
    if (!project || busy() || game_view_has_game())
        return;
    if (!chosen_graphics_built()) {   // nothing to run yet with this graphics choice
        build([this] { play(); });
        return;
    }
    const GraphicsChoice *graphics_choice = chosen_graphics();
    if (graphics_choice && graphics_choice->needs_file && graphics_file().empty()) {
        choose_graphics_file([this] { play(); });
        return;
    }
    std::vector<std::string> arguments = { "run", "-C", project_path };
    for (const auto &argument : graphics_arguments(remembered("graphics"), graphics_file()))
        arguments.push_back(argument);
    std::string hud = remembered("hud", "off");
    if (hud == "on")
        arguments.push_back("--hud");
    else if (hud == "full")
        arguments.push_back("--full-hud");
    Switches chosen_switches = switches();
    run_command(arguments, "run", Environment(chosen_switches.begin(), chosen_switches.end()));
    activity = "Starting " + project->name;
}

// A game in the viewport is asked to close, as by its window's close button; if it hasn't after a few seconds,
// the studio offers to end it. Any other command is interrupted.
void Studio::stop() {
    if (game_view_has_game()) {
        game_view_ask_to_close();
        close_asked_at = SDL_GetTicks();
        activity = "Closing the game";
        return;
    }
    if (busy())
        main_command->interrupt();
}

std::string Studio::traces_folder() const {
    return project_path + "/build/traces";
}

void Studio::record_trace(const std::string &kind) {
    if (!chosen() || (trace_command && trace_command->running()))
        return;
    std::vector<std::string> arguments = { "trace",      kind,        "-C",
                                           project_path, "--seconds", remembered("trace-seconds", "10") };
    if (game_view_pid() > 0) {
        arguments.push_back("--pid");
        arguments.push_back(std::to_string(game_view_pid()));
    }
    output.append("\n");
    focus_window = "Output Log";
    trace_command = Command::run(
        arguments, {}, [this](const std::string &text) { output.append(text); },
        [this](int status) { output.append(status == 0 ? "\nTrace recorded\n" : "\nThe trace failed\n"); });
}

void Studio::follow_game_log() {
    static int following = 0;   // the project being followed: an older one's last lines are dropped
    int project = ++following;
    if (log_command)
        log_command->interrupt();
    game_log.clear();
    log_command = Command::run(
        { "log", "-f", "-C", project_path }, {},
        [this, project](const std::string &text) {
            if (project == following)
                game_log.append(text);
        },
        [](int) {});
}

// ---------------- the game's own DLLs ----------------

void Studio::refresh_game_dlls() {
    game_dlls.clear();
    const Project *project = chosen();
    if (!project || project->target != "win64")
        return;
    std::string path = project_path;
    Command::json({ "modules", "--json", "-C", path }, [this, path](const Json &result, const std::string &problem) {
        if (path != project_path || !problem.empty())
            return;
        game_dlls.clear();
        for (const auto &item : result.items)
            game_dlls.push_back({ item["name"].str(), item["file"].str(), item["state"].str(), item["change"].str(),
                                  item["problem"].str() });
    });
}

void Studio::change_game_dll(const std::string &name, const std::string &change) {
    run_command({ "modules", change, name, "-C", project_path }, "modules", {}, [this](int) { refresh_game_dlls(); });
}

// ---------------- platforms and devices ----------------

void Studio::refresh_platforms() {
    std::string path = project_path;
    Command::json({ "platforms", "--json", "-C", path }, [this, path](const Json &result, const std::string &problem) {
        if (path != project_path || !problem.empty())
            return;
        platforms.clear();
        for (const auto &item : result.items) {
            PlatformInfo platform;
            platform.name = item["name"].str();
            platform.label = item["label"].str();
            platform.reason = item["reason"].str();
            platform.available = item["available"].truthy();
            platform.experimental = item["experimental"].truthy();
            platforms.push_back(platform);
        }
    });
}

std::string Studio::exports_folder() const {
    return project_path + "/export";
}

void Studio::export_for(const std::string &platform) {
    if (!chosen())
        return;
    std::vector<std::string> arguments = { "export", "-C", project_path, "--platform", platform };
    for (const auto &argument : graphics_arguments(remembered("graphics"), graphics_file()))
        arguments.push_back(argument);
    run_command(arguments, "export", {}, [this](int) {
        refresh_projects();
        refresh_graphics();
    });
}

void Studio::refresh_devices() {
    devices_asked = true;
    Command::json({ "devices", "--json" }, [this](const Json &result, const std::string &problem) {
        if (!problem.empty()) {
            output.append(problem + "\n");
            return;
        }
        devices.clear();
        for (const auto &item : result.items) {
            DeviceInfo device;
            device.id = item["id"].str();
            device.name = item["name"].str();
            device.model = item["model"].str();
            device.os = item["os"].str();
            device.kind = item["kind"].str();
            device.platform = item["platform"].str();
            device.state = item["state"].str();
            device.available = item["available"].truthy();
            device.can_show_screen = item["can_show_screen"].truthy();
            devices.push_back(device);
        }
        if (!chosen_device())
            device_id = settings_get("device");
    });
}

const DeviceInfo *Studio::chosen_device() const {
    for (const auto &device : devices)
        if (device.id == device_id)
            return &device;
    return nullptr;
}

void Studio::choose_device(const std::string &id) {
    if (id == device_id)
        return;
    if (showing_device_screen())
        show_device_screen(false);
    device_id = id;
    settings_set("device", id);
}

// The build for the device's platform is brought up to date first (it does nothing when it is), so what runs on the
// device is what the project's sources say now.
void Studio::run_on_device() {
    const DeviceInfo *device = chosen_device();
    if (!chosen() || !device || busy())
        return;
    std::string platform = device->platform;
    std::string id = device->id;
    std::vector<std::string> graphics_choice = graphics_arguments(remembered("graphics"), graphics_file());
    std::vector<std::string> build_arguments = { "build", "-C", project_path, "--platform", platform };
    build_arguments.insert(build_arguments.end(), graphics_choice.begin(), graphics_choice.end());
    run_command(build_arguments, "build", {}, [this, platform, id, graphics_choice](int status) {
        if (status != 0)
            return;
        std::vector<std::string> run_arguments = { "run", "-C", project_path, "--platform", platform, "--device", id };
        run_arguments.insert(run_arguments.end(), graphics_choice.begin(), graphics_choice.end());
        Switches chosen_switches = switches();
        run_command(run_arguments, "run on the device", Environment(chosen_switches.begin(), chosen_switches.end()));
    });
}

void Studio::record_device_trace(const std::string &kind) {
    const DeviceInfo *device = chosen_device();
    if (!chosen() || !device || (trace_command && trace_command->running()))
        return;
    std::vector<std::string> arguments = { "trace",   kind,       "-C",       project_path,
                                           "--device", device->id, "--seconds", remembered("trace-seconds", "10") };
    output.append("\n");
    focus_window = "Output Log";
    trace_command = Command::run(
        arguments, {}, [this](const std::string &text) { output.append(text); },
        [this](int status) { output.append(status == 0 ? "\nTrace recorded\n" : "\nThe trace failed\n"); });
}

void Studio::show_device_screen(bool show) {
    if (!show) {
        device_screen_stop();
        return;
    }
    const DeviceInfo *device = chosen_device();
    if (!device)
        return;
    if (!device_screen_start(device->id, device->name))
        output.append("This system can't show a device's screen yet\n");
}

bool Studio::showing_device_screen() const {
    return device_screen_running();
}

// ---------------- the game ----------------

void Studio::start_embedding() {
    GameViewEvents events;
    events.connected = [this](int pid) {
        game_pid = pid;
        activity.clear();
        game_view_focus();
    };
    events.left = [this] {
        game_pid = 0;
        game_title.clear();
        game_width = 0;
        game_height = 0;
        game_captured = false;
        game_focused = false;
        close_asked_at = 0;
        offer_end_game = false;
        if (game_asked_fullscreen)
            game_wants_fullscreen(false);
        if (activity == "Closing the game")
            activity.clear();
    };
    events.resized = [this](int width, int height) {
        game_width = width;
        game_height = height;
    };
    events.titled = [this](const std::string &title) { game_title = title; };
    events.wants_fullscreen = [this](bool fullscreen) { game_wants_fullscreen(fullscreen); };
    events.captured = [this](bool captured) { game_captured = captured; };
    events.focused = [this](bool focused) { game_focused = focused; };
    events.stop_pressed = [this] { stop(); };
    embedding = game_view_start(window, events);
    if (embedding)
        commands_set_shared_environment({ { "RT_EMBED", game_view_socket_path() } });
}

// Fullscreen in the game is the studio's window fullscreen, showing only the game, when that's chosen in the game
// menu; otherwise the game stays in the viewport, with the toolbar and panels around it.
void Studio::game_wants_fullscreen(bool fullscreen) {
    game_asked_fullscreen = fullscreen;
    bool fill_window = fullscreen && fullscreen_fills_window();
    if (game_fullscreen == fill_window)
        return;
    game_fullscreen = fill_window;
    SDL_SetWindowFullscreen(window, fill_window);
}

bool Studio::fullscreen_fills_window() const {
    return settings_get("fullscreen-games") == "window";
}

void Studio::set_fullscreen_fills_window(bool fill) {
    settings_set("fullscreen-games", fill ? "window" : "viewport");
    game_wants_fullscreen(game_asked_fullscreen);
}

void Studio::window_left_fullscreen() {
    game_fullscreen = false;
}

void Studio::every_frame() {
    bool waited_long = close_asked_at && SDL_GetTicks() - close_asked_at > CLOSE_PATIENCE_MS;
    if (waited_long && game_view_has_game() && !offer_end_game)
        offer_end_game = true;
}

void Studio::quit() {
    if (game_view_has_game())
        game_view_ask_to_close();
    if (main_command)
        main_command->interrupt();
    if (log_command)
        log_command->interrupt();
    device_screen_stop();
    game_view_stop();
}

// ---------------- the framework the studio works with ----------------

static std::string recomp_script_in(const std::string &framework) {
    if (framework.empty())
        return "";
    std::string script = framework + "/tools/recomp.py";
    return SDL_GetPathInfo(script.c_str(), nullptr) ? script : "";
}

std::string Studio::find_recomp_script(const std::string &built_with) const {
    if (!built_with.empty() && SDL_GetPathInfo(built_with.c_str(), nullptr))
        return built_with;
    const char *named = SDL_getenv("RECOMP_FRAMEWORK");
    if (named && !recomp_script_in(named).empty())
        return recomp_script_in(named);
    std::string folder = SDL_GetBasePath() ? SDL_GetBasePath() : "";
    for (int level = 0; level < FOLDERS_ABOVE_SEARCHED && !folder.empty(); level++) {
        if (!recomp_script_in(folder).empty())
            return recomp_script_in(folder);
        folder = folder.substr(0, folder.find_last_of("/\\", folder.size() - 2) + 1);
    }
    return recomp_script_in(settings_get(FRAMEWORK_SETTING));
}

void Studio::use_framework(const std::string &folder) {
    std::string script = recomp_script_in(folder);
    if (script.empty()) {
        output.append(folder + " isn't a Recomp-Framework folder: it has no tools/recomp.py.\n");
        framework_dialog_asked = true;
        return;
    }
    settings_set(FRAMEWORK_SETTING, folder);
    has_framework = true;
    commands_set_script(python, script);
    refresh_projects();
    ask_for_editors();
    if (checks_for_updates_at_start())
        check_for_updates(false);
}

bool Studio::checks_for_updates_at_start() const {
    return settings_get(CHECK_UPDATES_SETTING, "on") == "on";
}

void Studio::set_checks_for_updates_at_start(bool check) {
    settings_set(CHECK_UPDATES_SETTING, check ? "on" : "off");
}

// The studio's own folder of the user's settings (SDL's pref path), where it keeps the framework it downloads.
static std::string downloaded_framework_folder() {
    char *settings_folder = SDL_GetPrefPath("Nightsight Productions", "Recomp Studio");
    std::string folder = settings_folder ? std::string(settings_folder) + "Recomp-Framework" : "";
    SDL_free(settings_folder);
    return folder;
}

void Studio::download_framework() {
    std::string folder = downloaded_framework_folder();
    if (!recomp_script_in(folder).empty()) {   // downloaded before
        use_framework(folder);
        return;
    }
    downloading_framework = true;
    activity = "Downloading Recomp-Framework";
    focus_window = "Output Log";
    main_command = Command::run_program(
        { "git", "clone", "--recurse-submodules", "--shallow-submodules", FRAMEWORK_REPOSITORY, folder },
        [this](const std::string &text) { output.append(text); },
        [this, folder](int status) {
            downloading_framework = false;
            activity.clear();
            if (status == 0) {
                use_framework(folder);
                return;
            }
            output.append("\nThe download stopped (git needs to be installed: on a Mac, `xcode-select --install`).\n");
            framework_dialog_asked = true;
        });
}

// The folder dialog answers on a thread of its own on some systems: the answer is handed to the main thread.
struct FrameworkPicked {
    Studio *studio;
    std::string folder;
};

static void framework_folder_picked(void *data, const char *const *chosen, int) {
    Studio *studio = static_cast<Studio *>(data);
    if (!chosen || !chosen[0]) {
        studio->framework_dialog_asked = true;   // cancelled: the choice is offered again
        return;
    }
    SDL_RunOnMainThread(
        [](void *picked_data) {
            FrameworkPicked *picked = static_cast<FrameworkPicked *>(picked_data);
            picked->studio->use_framework(picked->folder);
            delete picked;
        },
        new FrameworkPicked{ studio, chosen[0] }, false);
}

void Studio::choose_framework_folder() {
    SDL_ShowOpenFolderDialog(framework_folder_picked, this, window, nullptr, false);
}

// ---------------- updates ----------------

void Studio::check_for_updates(bool show_dialog) {
    if (checking_for_updates)
        return;
    checking_for_updates = true;
    Command::json({ "update", "--json", "--studio-version", version },
                  [this, show_dialog](const Json &result, const std::string &problem) {
                      checking_for_updates = false;
                      if (!problem.empty()) {
                          output.append(problem + "\n");
                          return;
                      }
                      const Json &framework = result["framework"];
                      const Json &studio_release = result["studio"];
                      updates.checked = true;
                      updates.framework_can_update = framework["can_update"].truthy();
                      updates.framework_behind = (int)framework["behind"].number;
                      updates.framework_reason = framework["reason"].str();
                      updates.studio_available = studio_release["available"].truthy();
                      updates.studio_latest = studio_release["latest"].str();
                      updates.studio_reason = studio_release["reason"].str();
                      if (show_dialog)
                          updates_dialog_asked = true;
                  });
}

bool Studio::can_install_updates() const {
    return !busy() && !game_view_has_game() && !downloading_framework;
}

void Studio::update_framework() {
    run_command({ "update", "framework" }, "update", {}, [this](int status) {
        if (status != 0)
            return;
        updates.framework_can_update = false;
        updates.framework_behind = 0;
        refresh_projects();
    });
}

// What the update replaces: the .app on macOS (SDL's base path is its Contents/Resources), the folder elsewhere.
static std::string running_studio_location() {
    std::string base = SDL_GetBasePath() ? SDL_GetBasePath() : "";
    size_t app = base.find(".app/");
    if (app != std::string::npos)
        return base.substr(0, app + 4);
    while (!base.empty() && (base.back() == '/' || base.back() == '\\'))
        base.pop_back();
    return base;
}

// The new studio, started on its own before this one closes.
static void start_new_studio(const std::string &location) {
#ifdef __APPLE__
    std::vector<const char *> arguments = { "open", "-n", location.c_str(), nullptr };
#elif defined(_WIN32)
    std::string program = location + "/recomp-studio.exe";
    std::vector<const char *> arguments = { program.c_str(), nullptr };
#else
    std::string program = location + "/recomp-studio";
    std::vector<const char *> arguments = { program.c_str(), nullptr };
#endif
    SDL_Process *process = SDL_CreateProcess(arguments.data(), false);
    SDL_DestroyProcess(process);   // it keeps running
}

void Studio::update_studio() {
    std::string location = running_studio_location();
    run_command({ "update", "studio", "--into", location }, "update", {}, [this, location](int status) {
        if (status != 0)
            return;
        start_new_studio(location);
        quit_asked = true;
    });
}
