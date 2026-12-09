// @NAME@ on Recomp-Framework's win32 target: the game's settings and main() (see framework/win32/runtime/rt32.h).
//
// usage: @APP_NAME@ [game folder | @EXE@] [--image orig.exe]
//   game folder: the folder with @EXE@ (or @EXE@ in it, as Steam passes it through NightSight Recomp). Default:
//                @ENV_PREFIX@_GAME_DIR, else the Steam library's steamapps/common/@STEAM_FOLDER@
//   --image:     the executable to load; by default orig.exe in the app's Resources or next to this binary
#include "rt32.h"
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

void rt_init(const char *image_path);
void rt_run(void);
extern char rt_cmdline[1024];

static int is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int is_game_dir(const char *dir) {
    char exe[1200];
    snprintf(exe, sizeof exe, "%s/%s", dir, "@EXE@");
    return is_file(exe);
}

// A game folder from the command line: the folder itself, or the game's exe in it
static void take_game_dir_argument(const char *argument) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", argument);
    size_t length = strlen(dir);
    if (length > 4 && !strcasecmp(dir + length - 4, ".exe")) {
        char *slash = strrchr(dir, '/');
        if (slash)
            *slash = 0;
    }
    if (is_game_dir(dir))
        snprintf(rt_game_dir, sizeof rt_game_dir, "%s", dir);
}

static void find_game_dir(const char *home) {
    const char *from_environment = getenv("@ENV_PREFIX@_GAME_DIR");
    if (!rt_game_dir[0] && from_environment)
        snprintf(rt_game_dir, sizeof rt_game_dir, "%s", from_environment);
    if (!rt_game_dir[0])
        snprintf(rt_game_dir, sizeof rt_game_dir, "%s/Library/Application Support/Steam/steamapps/common/%s", home,
                 "@STEAM_FOLDER@");
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    const char *image = NULL;
    rt_verbose = getenv("RT_VERBOSE") != NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--image") && i + 1 < argc)
            image = argv[++i];
        else if (argv[i][0] != '-' && !rt_game_dir[0])
            take_game_dir_argument(argv[i]);
    }
    rt_log_to_file("@APP_NAME@-recomp");   // started from Finder or Steam: ~/Library/Logs/@APP_NAME@-recomp.log
    find_game_dir(home);
    if (!is_game_dir(rt_game_dir)) {
        fprintf(stderr, "@APP_NAME@: @EXE@ was not found in %s (pass the game's folder)\n", rt_game_dir);
        return 1;
    }

    // an --image relative to where we were started (we change to the game folder below)
    char absolute_image[1200];
    if (image && image[0] != '/') {
        char cwd[1024];
        getcwd(cwd, sizeof cwd);
        snprintf(absolute_image, sizeof absolute_image, "%s/%s", cwd, image);
        image = absolute_image;
    }

    snprintf(rt_data_dir, sizeof rt_data_dir, "%s/Library/Application Support/@SLUG@", home);
    mkdir(rt_data_dir, 0755);
    rt_game = (RtGame32){
        .name = "@NAME@",
        .exe = "@EXE@",
        .win_dir = "C:\\Games\\@APP_NAME@",
        .docs_dir = "C:\\Users\\Player\\Documents",
        .image = "orig.exe",
        .steam_app_id = @STEAM_APP_ID@,
    };
    snprintf(rt_cmdline, sizeof rt_cmdline, "\"%s\\%s\"", rt_game.win_dir, rt_game.exe);
    if (chdir(rt_game_dir)) {
        perror("chdir");
        return 1;
    }
    rt_init(image);
    rt_run();
    return 0;
}
