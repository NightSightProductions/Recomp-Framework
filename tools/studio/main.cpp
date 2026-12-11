// Recomp Studio: an editor for recomp projects that plays the game inside its viewport. Drawn with Dear ImGui on
// SDL3's GPU API, so the same code runs on every OS SDL does; what differs per OS is in platform.h.
//
// STUDIO_PYTHON and STUDIO_SCRIPT, set when the SDK builds the studio (tools/sdk/studio.py), say how to run the
// recomp CLI that does the work. A studio built without them (a release download) finds the framework when it starts.
#include "command.h"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlgpu3.h"
#include "platform.h"
#include "settings.h"
#include "studio.h"
#include "ui.h"
#include <SDL3/SDL.h>
#include <cstdio>

#ifndef STUDIO_PYTHON
#ifdef _WIN32
#define STUDIO_PYTHON "python"
#else
#define STUDIO_PYTHON "python3"
#endif
#endif
#ifndef STUDIO_SCRIPT
#define STUDIO_SCRIPT ""
#endif
// a release's version (.github/workflows/studio.yml), for its updates
#ifndef STUDIO_VERSION
#define STUDIO_VERSION ""
#endif

static const int START_WIDTH = 1600;
static const int START_HEIGHT = 940;

static Studio studio;

// The title bar's empty space, right of the menus: it moves the window, as an OS title bar would. x and y are in
// points from the window's top-left.
static bool is_empty_title_bar(float x, float y) {
    if (studio.game_fullscreen || studio.title_bar_menu_open)
        return false;
    return y < theme::TITLE_BAR_HEIGHT && x > studio.title_bar_menus_end;
}

static SDL_HitTestResult hit_test(SDL_Window *, const SDL_Point *point, void *) {
    if (is_empty_title_bar((float)point->x, (float)point->y))
        return SDL_HITTEST_DRAGGABLE;
    return SDL_HITTEST_NORMAL;
}

// While the game has the keyboard and mouse, ImGui doesn't see them: typing into the game mustn't also type into
// the studio's fields.
static bool is_for_the_game(const SDL_Event &event) {
    if (!game_view_has_focus())
        return false;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_WHEEL:
        return true;
    default:
        return false;
    }
}

// Returns false when the studio should quit.
static bool handle_events() {
    SDL_Event event;
    bool keep_going = true;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && game_view_has_focus())
            game_view_release();   // a click on the studio takes the keyboard back
        if (!is_for_the_game(event))
            ImGui_ImplSDL3_ProcessEvent(&event);
        switch (event.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            keep_going = false;
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            game_view_update_cursor();
            break;
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            studio.window_left_fullscreen();
            break;
        default:
            break;
        }
    }
    return keep_going;
}

static void render(SDL_GPUDevice *device, SDL_Window *window) {
    ImGui::Render();
    ImDrawData *draw_data = ImGui::GetDrawData();
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUTexture *target = nullptr;
    SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &target, nullptr, nullptr);
    bool minimized = draw_data->DisplaySize.x <= 0 || draw_data->DisplaySize.y <= 0;
    if (target && !minimized) {
        ImGui_ImplSDLGPU3_PrepareDrawData(draw_data, commands);
        SDL_GPUColorTargetInfo target_info = {};
        target_info.texture = target;
        // see-through, for the game below (ui.cpp paints the rest)
        target_info.clear_color = SDL_FColor{ 0, 0, 0, 0 };
        target_info.load_op = SDL_GPU_LOADOP_CLEAR;
        target_info.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target_info, 1, nullptr);
        ImGui_ImplSDLGPU3_RenderDrawData(draw_data, commands, pass);
        SDL_EndGPURenderPass(pass);
    }
    SDL_SubmitGPUCommandBuffer(commands);
}

// A device's screen, when the viewport shows one: its newest frame goes to the GPU before the studio draws it.
static void update_device_screen(SDL_GPUDevice *device) {
    if (device_screen_running())
        studio.device_screen.update(device);
    else if (studio.device_screen.texture)
        studio.device_screen.release(device);
}

static void set_up_imgui(SDL_Window *window, SDL_GPUDevice *device, const std::string &settings_folder) {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable;
    io.ConfigWindowsMoveFromTitleBarOnly = true;
    static std::string layout_file = settings_folder + "layout.ini";
    io.IniFilename = layout_file.c_str();
    studio.fonts = theme::apply(SDL_GetBasePath());

    ImGui_ImplSDL3_InitForSDLGPU(window);
    ImGui_ImplSDLGPU3_InitInfo info = {};
    info.Device = device;
    info.ColorTargetFormat = SDL_GetGPUSwapchainTextureFormat(device, window);
    info.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    ImGui_ImplSDLGPU3_Init(&info);
}

int main(int, char **) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "recomp-studio: SDL couldn't start: %s\n", SDL_GetError());
        return 1;
    }
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    SDL_Window *window = SDL_CreateWindow("Recomp Studio", START_WIDTH, START_HEIGHT, flags);
    SDL_GPUDevice *device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL |
                                                    SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_METALLIB,
                                                false, nullptr);
    if (!window || !device || !SDL_ClaimWindowForGPUDevice(device, window)) {
        fprintf(stderr, "recomp-studio: no window or GPU: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetGPUSwapchainParameters(device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, SDL_GPU_PRESENTMODE_VSYNC);
    studio.window = window;
    studio.title_inset = platform_prepare_window(window);
    platform_make_window_transparent(window);
    SDL_SetWindowHitTest(window, hit_test, nullptr);
    platform_watch_title_bar_double_clicks(window, is_empty_title_bar);
    SDL_SetWindowMinimumSize(window, 960, 600);

    char *pref_path = SDL_GetPrefPath("Nightsight Productions", "Recomp Studio");
    std::string settings_folder = pref_path ? pref_path : "";
    SDL_free(pref_path);
    settings_load(settings_folder);
    set_up_imgui(window, device, settings_folder);

    studio.version = STUDIO_VERSION;
    studio.python = STUDIO_PYTHON;
    studio.start_embedding();
    game_view_set_studio_claims([](float x, float y) { return ui_claims(studio, x, y); });
    SDL_ShowWindow(window);
    std::string script = studio.find_recomp_script(STUDIO_SCRIPT);
    if (script.empty())
        studio.framework_dialog_asked = true;   // after the window shows: on macOS a folder dialog is a sheet on it
    else
        studio.use_framework(script.substr(0, script.size() - std::string("/tools/recomp.py").size()));

    while (handle_events() && !studio.quit_asked) {
        commands_poll();
        studio.every_frame();
        update_device_screen(device);
        ImGui_ImplSDLGPU3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        ui_draw(studio);
        render(device, window);
    }

    studio.quit();
    SDL_WaitForGPUIdle(device);
    studio.device_screen.release(device);
    ImGui_ImplSDL3_Shutdown();
    ImGui_ImplSDLGPU3_Shutdown();
    ImGui::DestroyContext();
    SDL_ReleaseWindowFromGPUDevice(device, window);
    SDL_DestroyGPUDevice(device);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
