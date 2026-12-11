// What differs between operating systems: the window's frame, and showing a running game inside the viewport.
//
// The game is a separate process (host/embed.h). On macOS its Metal layer is shown through Core Animation below
// the studio's own transparent drawing, so ImGui's menus and the viewport's buttons draw over the game; an invisible
// view above takes the mouse and keyboard for the game. An OS without an implementation returns false from
// game_view_start, and its games open in windows of their own.
#pragma once
#include <functional>
#include <string>
#include <vector>

struct SDL_Window;

// The window drawn edge to edge, with the OS's own title bar hidden; returns how much of the top-left the OS's
// window buttons still take (macOS's traffic lights), for the menus to start after.
float platform_prepare_window(SDL_Window *window);
// After the GPU has the window: its drawing may be see-through where the game is.
void platform_make_window_transparent(SDL_Window *window);
// A double-click on the title bar's empty space does what the OS's setting for title bars says (zoom or minimise),
// as on any other window. is_empty_title_bar takes a point in points from the window's top-left.
void platform_watch_title_bar_double_clicks(SDL_Window *window,
                                            std::function<bool(float x, float y)> is_empty_title_bar);
// The OS's file manager, showing path.
void platform_reveal(const std::string &path);

struct GameViewEvents {
    std::function<void(int pid)> connected;
    std::function<void()> left;
    std::function<void(int width, int height)> resized;   // the game's pixels
    std::function<void(const std::string &title)> titled;
    std::function<void(bool fullscreen)> wants_fullscreen;
    std::function<void(bool captured)> captured;
    std::function<void(bool focused)> focused;
    std::function<void()> stop_pressed;   // the studio's Stop shortcut, pressed while the game had the keyboard
};

// A rectangle in the window, in points from its top-left.
struct ViewRect {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    bool contains(float point_x, float point_y) const {
        return point_x >= x && point_y >= y && point_x < x + width && point_y < y + height;
    }
};

// Listens for games; false if this OS can't show them inside the studio (yet).
bool game_view_start(SDL_Window *window, const GameViewEvents &events);
void game_view_stop();
// RT_EMBED for the games the studio starts; empty if it couldn't listen.
std::string game_view_socket_path();

// Where the viewport's picture is this frame, or hidden.
void game_view_place(const ViewRect &area, bool visible);
// Asked when the mouse goes down over the game: true if the studio draws something there (a button, a menu), so
// the click is the studio's.
void game_view_set_studio_claims(std::function<bool(float x, float y)> studio_claims);

bool game_view_has_game();
bool game_view_has_focus();   // the game has the keyboard and the mouse
int game_view_pid();
void game_view_focus();
void game_view_release();   // as Shift-F1
void game_view_ask_to_close();
void game_view_end();   // a game that won't close
void game_view_update_cursor();   // after the studio's window became active or stopped being

// ---- the screen of an iPhone or iPad, shown in the viewport ----
// A device on a cable shows its screen through the Mac's screen capture of iOS devices (the capture QuickTime Player
// uses). Frames arrive on a thread of the OS's and are kept until the studio takes them. An OS without an
// implementation returns false from device_screen_start.

// Starts showing the device with this UDID (its name, if the OS reports it by name); false if this OS can't.
bool device_screen_start(const std::string &device_id, const std::string &device_name);
void device_screen_stop();
bool device_screen_running();
// What the viewport says while there's no picture: waiting for the device, or what went wrong.
std::string device_screen_status();
// The newest frame since the last call, as rows of BGRA pixels with no padding; false when none has come since.
bool device_screen_take_frame(std::vector<unsigned char> &pixels, int &width, int &height);
