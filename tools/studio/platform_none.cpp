// An OS the studio can't yet show games inside: its games open in windows of their own, and the rest works.
#include "platform.h"
#include <SDL3/SDL.h>

float platform_prepare_window(SDL_Window *) {
    return 0;
}

void platform_make_window_transparent(SDL_Window *) {
}

void platform_watch_title_bar_double_clicks(SDL_Window *, std::function<bool(float, float)>) {
}

void platform_reveal(const std::string &path) {
    SDL_OpenURL(("file://" + path).c_str());
}

bool game_view_start(SDL_Window *, const GameViewEvents &) {
    return false;
}

void game_view_stop() {
}

std::string game_view_socket_path() {
    return "";
}

void game_view_place(const ViewRect &, bool) {
}

void game_view_set_studio_claims(std::function<bool(float x, float y)>) {
}

bool game_view_has_game() {
    return false;
}

bool game_view_has_focus() {
    return false;
}

int game_view_pid() {
    return 0;
}

void game_view_focus() {
}

void game_view_release() {
}

void game_view_ask_to_close() {
}

void game_view_end() {
}

void game_view_update_cursor() {
}

bool device_screen_start(const std::string &, const std::string &) {
    return false;
}

void device_screen_stop() {
}

bool device_screen_running() {
    return false;
}

std::string device_screen_status() {
    return "A device's screen can only be shown on a Mac for now";
}

bool device_screen_take_frame(std::vector<unsigned char> &, int &, int &) {
    return false;
}
