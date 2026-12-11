// @NAME@ on Recomp-Framework's win64 target: the game's settings (see framework/win64/runtime/game.h). Every name
// the runtime needs for this game comes from here.
#include "game.h"

const RtGame rt_game = {
    .name = "@NAME@",
    .exe = "@EXE@",                         // the Windows executable in the game folder
    .win_dir = "C:\\Games\\@APP_NAME@",     // where the game believes it is installed (no trailing backslash)
    .data_name = "@SLUG@",                  // ~/Library/Application Support/@SLUG@: other drives, saves, settings
    .log_name = "@APP_NAME@-recomp",        // ~/Library/Logs/@APP_NAME@-recomp.log
    .env_prefix = "@ENV_PREFIX@",           // @ENV_PREFIX@_GAME_DIR, @ENV_PREFIX@_STEAM_OFFLINE, @ENV_PREFIX@_CLOUD ...
    .steam_folder = "@STEAM_FOLDER@",       // steamapps/common/@STEAM_FOLDER@, for finding the game
    .steam_app_id = @STEAM_APP_ID@,         // the game's Steam app ID (0: no Steam)
    .relaunch_prefix = "@EXE_STEM@",        // the game starting an exe named @EXE_STEM@* relaunches the app
    .computer_name = "MAC",
};
