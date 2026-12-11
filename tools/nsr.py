#!/usr/bin/env python3
"""NightSight Recomp (NSR): one Steam Play compatibility tool for every native Mac port built on Recomp-Framework.

Steam for Mac has the same compatibility-tool support as Steam on Linux, switched off; NotProton
(github.com/NotProtonNot/NotProton) switches it on. NSR registers a single tool, "NightSight Recomp (NSR)", in
~/Library/Application Support/Steam/compatibilitytools.d/nsr_proton. Choose it for a game (the game > Properties >
Compatibility > Force the use of a specific Steam Play compatibility tool) and Play on the game's own library entry
starts its native app on the Windows release Steam installed, with playtime, presence and the Steam overlay.

The tool's ID contains "proton" on purpose: Steam for Mac maps a game's Steam Auto-Cloud rules for Windows paths
(Saved Games, Documents, AppData...) into the tool's prefix, steamapps/compatdata/<appid>/pfx/drive_c/users/steamuser,
only for a tool whose name contains "proton"; for any other tool it skips every rule, so saves that the Windows
release syncs with Auto-Cloud never sync on the Mac. A port saves into that prefix to share them with Windows.
`install` moves games registered with the tool's earlier ID, "nsr", over to it (see cmd_install).

Steam calls the tool's `run` launcher with the game's Windows exe and SteamAppId in the environment. The launcher
looks the app ID up in games.conf (next to it) and starts that game's .app. Adding a game is a config edit.

NotProton plugins work too: a plugin in ~/Library/Application Support/notproton/plugins/*.conf that is switched on
for the game (NOTPROTON_<ID>=1 in the game's environment) is applied the way NotProton's own launcher applies it:
`inject` loads its dylib into the game, its `env` lines are set, and NOTPROTON_ENV_<NAME>=value sets <NAME>.
`depends`, `requires` and `tools` are honoured.

A game's environment (plugin switches, runtime settings) goes in games.conf with `set-env`, not in Steam's launch
options: Steam for Mac starts a game with launch options as `env VAR=value <tool>`, which fails ("OS Error 260")
for compatibility tools other than NotProton's own.

The overlay and plugin libraries are inserted with DYLD_INSERT_LIBRARIES, which macOS strips when it starts a system
binary such as /bin/sh, so `run` is a small compiled launcher that execs the app directly. `install` needs clang
(Apple's Command Line Tools). Only Python's standard library is used.

usage:
  nsr.py install [--display "NightSight Recomp (NSR)"]
  nsr.py add --appid 201810 --app /Applications/Game.app [--exe 'game*.exe'] [--pass-paths [--force-exe Game.exe]]
             [--name "Game"]
  nsr.py set-env --appid 201810 [NAME=value ...]   (no values: clear)
  nsr.py remove --appid 201810
  nsr.py list
  nsr.py uninstall
  (every command takes --id <tool id>, default "nsr_proton"; keep "proton" in it, see above)

  --exe          glob (case-insensitive) for the Windows exe Steam starts as the game, or several separated by "|"
                 (a launcher and the game: 'idTechLauncher.exe|DOOMEternalx64vk.exe'); anything else Steam runs first
                 (redistributable installers, helpers) finishes at once. If left out, the game's exe is found in its
                 Steam folder, provided there is exactly one (not counting crash handlers and installers).
  --pass-paths   start the app as `app <exe path> <game folder> [args]`, for ports that load the original game's
                 files from the Steam folder (Recomp-Framework apps). Without it the app only gets the game's own
                 arguments (self-contained ports).
  --force-exe    with --pass-paths: always pass this exe from the game folder, whichever launch option Steam picked
                 (for a game that ships several exes where the port supports one)

games.conf has one game per line, tab separated: appid, app executable, exe glob, force exe, pass-paths (yes/no),
name, and optionally environment (space-separated NAME=value). The launcher writes what each launch did to
~/Library/Logs/<tool id>.log.
Set NSR_TOOLS_DIR / NSR_STEAM_ROOT to use another compatibilitytools.d / Steam folder (for testing).
Based on a community contributor's multi-game version of the earlier one-tool-per-game Steam Play script, which
NSR replaces.
"""
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile

TOOLS = (os.environ.get("NSR_TOOLS_DIR")
         or os.path.expanduser("~/Library/Application Support/Steam/compatibilitytools.d"))
DEFAULT_ID = "nsr_proton"
DEFAULT_DISPLAY = "NightSight Recomp (NSR)"
LEGACY_ID = "nsr"   # the tool's ID before it had to contain "proton" (Auto-Cloud); `install` migrates it

DECLARATION = '''"compatibilitytools"
{
  "compat_tools"
  {
    "%(id)s"
    {
      "install_path" "."
      "display_name" "%(display)s"
      "from_oslist" "windows"
      "to_oslist" "macos"
    }
  }
}
'''
MANIFEST = '''"manifest"
{
  "version" "2"
  "commandline" "/run %verb%"
}
'''

# Steam runs:  run <verb> <Windows executable> [arguments]   (SteamAppId in the environment)
LAUNCHER = r'''#include <ctype.h>
#include <dirent.h>
#include <fnmatch.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

extern char **environ;
#define TOOL_ID "@ID@"

static FILE *log_file;
static void log_line(const char *format, ...) {
    if (!log_file)
        return;
    va_list arguments;
    va_start(arguments, format);
    vfprintf(log_file, format, arguments);
    va_end(arguments);
    fputc('\n', log_file);
    fflush(log_file);
}
static void alert(const char *message) {
    char script[2048];
    snprintf(script, sizeof script, "display alert \"NightSight Recomp\" message \"%s\"", message);
    execl("/usr/bin/osascript", "osascript", "-e", script, (char *)NULL);
}

// ---------------- games.conf ----------------

#define CONF_FIELDS 7   // appid, app executable, exe glob, force exe, pass-paths, name, environment

static int lookup(const char *conf, const char *appid, char *bin, char *glob, char *force, char *mode, char *name,
                  char *envs) {
    FILE *file = fopen(conf, "r");
    if (!file)
        return 0;
    char line[PATH_MAX * 3];
    int found = 0;
    while (!found && fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!*line || *line == '#')
            continue;
        char *fields_of_line[CONF_FIELDS] = { 0 };
        int field_count = 0;
        char *rest = line;
        while (field_count < CONF_FIELDS) {
            fields_of_line[field_count++] = rest;
            char *tab = strchr(rest, '\t');
            if (!tab)
                break;
            *tab = 0;
            rest = tab + 1;
        }
        if (field_count < 5 || strcmp(fields_of_line[0], appid))
            continue;
        snprintf(bin, PATH_MAX, "%s", fields_of_line[1]);
        snprintf(glob, PATH_MAX, "%s", fields_of_line[2]);
        snprintf(force, PATH_MAX, "%s", fields_of_line[3]);
        snprintf(mode, 16, "%s", fields_of_line[4]);
        snprintf(name, 256, "%s", field_count > 5 && fields_of_line[5] ? fields_of_line[5] : "");
        snprintf(envs, PATH_MAX, "%s", field_count > 6 && fields_of_line[6] ? fields_of_line[6] : "");
        found = 1;
    }
    fclose(file);
    return found;
}

// ---------------- NotProton plugins ----------------
// ~/Library/Application Support/notproton/plugins/*.conf, read in byte order: "[ID]" starts a section, then
// "key = value" lines; a key may repeat (env, requires, tools). Applied as NotProton's launcher does.

#define MAX_FIELDS 4096
typedef struct {
    char *id;
    char *key;
    char *value;
} Field;
static Field fields[MAX_FIELDS];
static int field_count;

static char *trim(char *text) {
    while (isspace((unsigned char)*text))
        text++;
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1]))
        *--end = 0;
    return text;
}
static int compare_strings(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}
static void read_plugins(const char *folder) {
    DIR *directory = opendir(folder);
    if (!directory)
        return;
    char *names[256];
    int name_count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) && name_count < 256) {
        size_t length = strlen(entry->d_name);
        if (length > 5 && !strcmp(entry->d_name + length - 5, ".conf") && !strpbrk(entry->d_name, "\t\n"))
            names[name_count++] = strdup(entry->d_name);
    }
    closedir(directory);
    qsort(names, name_count, sizeof *names, compare_strings);
    for (int i = 0; i < name_count; i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", folder, names[i]);
        FILE *file = fopen(path, "r");
        if (!file)
            continue;
        log_line("plugins: reading %s", path);
        char line[4096];
        char *section = NULL;
        while (fgets(line, sizeof line, file)) {
            line[strcspn(line, "\r\n")] = 0;
            char *text = trim(line);
            if (!*text || *text == '#' || *text == ';')
                continue;
            if (*text == '[') {
                char *closing = strchr(text, ']');
                if (closing) {
                    *closing = 0;
                    section = strdup(trim(text + 1));
                }
                continue;
            }
            char *equals = strchr(text, '=');
            if (!equals || !section || field_count >= MAX_FIELDS)
                continue;
            *equals = 0;
            fields[field_count].id = section;
            fields[field_count].key = strdup(trim(text));
            fields[field_count].value = strdup(trim(equals + 1));
            field_count++;
        }
        fclose(file);
    }
}
// The value of the plugin's first `key` line, or NULL.
static const char *first(const char *id, const char *key) {
    for (int i = 0; i < field_count; i++) {
        if (!strcmp(fields[i].id, id) && !strcmp(fields[i].key, key))
            return fields[i].value;
    }
    return NULL;
}
static int has_section(const char *id) {
    for (int i = 0; i < field_count; i++) {
        if (!strcmp(fields[i].id, id))
            return 1;
    }
    return 0;
}
// relative paths hang off $HOME
static void home_path(const char *path, char *out) {
    const char *home = getenv("HOME");
    if (!home)
        home = "";
    if (path[0] == '/')
        snprintf(out, PATH_MAX, "%s", path);
    else if (path[0] == '~' && path[1] == '/')
        snprintf(out, PATH_MAX, "%s/%s", home, path + 2);
    else
        snprintf(out, PATH_MAX, "%s/%s", home, path);
}
// the first required file that is there
static int requires_file(const char *id, char *out) {
    for (int i = 0; i < field_count; i++) {
        if (!strcmp(fields[i].id, id) && !strcmp(fields[i].key, "requires")) {
            home_path(fields[i].value, out);
            if (access(out, R_OK) == 0)
                return 1;
        }
    }
    return 0;
}
static int installed(const char *id) {
    char path[PATH_MAX];
    return !first(id, "requires") || requires_file(id, path);
}
static int switched(const char *id) {
    const char *value = getenv(id);
    if (first(id, "type"))
        return value && *value;
    const char *on = first(id, "on");
    return value && !strcmp(value, on && *on ? on : "1");
}
// "tools" names the tools a plugin is for; none means all
static int for_tool(const char *id) {
    int any = 0;
    for (int i = 0; i < field_count; i++) {
        if (!strcmp(fields[i].id, id) && !strcmp(fields[i].key, "tools") && *fields[i].value) {
            any = 1;
            // also the tool's earlier ID, "nsr", for plugins written before the rename
            if (fnmatch(fields[i].value, TOOL_ID, 0) == 0 || fnmatch(fields[i].value, "nsr", 0) == 0)
                return 1;
        }
    }
    return !any;
}
static int active(const char *id, int depth) {
    if (depth > 32 || !has_section(id) || !for_tool(id) || !switched(id) || !installed(id))
        return 0;
    const char *dependency = first(id, "depends");
    return !dependency || !*dependency || active(dependency, depth + 1);
}
// what the launch sets itself: no plugin or option may replace it
static int reserved(const char *name) {
    static const char *const prefixes[] = { "DYLD_", "STEAM_COMPAT_", "NOTPROTON_", "WINE", "CX_", NULL };
    static const char *const exact[] = { "PATH", "HOME", "STEAM_DYLD_INSERT_LIBRARIES", "SteamAppId", "UID", "EUID",
                                         "PPID", "SHELLOPTS", "BASHOPTS", NULL };
    for (int i = 0; prefixes[i]; i++) {
        if (!strncmp(name, prefixes[i], strlen(prefixes[i])))
            return 1;
    }
    for (int i = 0; exact[i]; i++) {
        if (!strcmp(name, exact[i]))
            return 1;
    }
    return 0;
}
static int valid_name(const char *name, size_t length) {
    if (!length || !(isupper((unsigned char)name[0]) || name[0] == '_'))
        return 0;
    for (size_t i = 0; i < length; i++) {
        if (!(isupper((unsigned char)name[i]) || isdigit((unsigned char)name[i]) || name[i] == '_'))
            return 0;
    }
    return 1;
}
// NAME=value, with ~/ and $HOME expanded
static void set_plugin_env(const char *id, const char *line) {
    const char *equals = strchr(line, '=');
    if (!equals) {
        log_line("plugins: %s skips env line %s (no =)", id, line);
        return;
    }
    char name[256];
    size_t name_length = (size_t)(equals - line);
    if (name_length >= sizeof name || !valid_name(line, name_length)) {
        log_line("plugins: %s skips env %.*s (not a valid name)", id, (int)name_length, line);
        return;
    }
    memcpy(name, line, name_length);
    name[name_length] = 0;
    if (reserved(name)) {
        log_line("plugins: %s skips env %s (set by the launch)", id, name);
        return;
    }
    const char *home = getenv("HOME");
    if (!home)
        home = "";
    char value[PATH_MAX * 2] = "";
    const char *rest = equals + 1;
    if (rest[0] == '~' && rest[1] == '/') {
        snprintf(value, sizeof value, "%s/", home);
        rest += 2;
    }
    while (*rest) {
        const char *home_variable = strstr(rest, "$HOME");
        size_t before_variable = home_variable ? (size_t)(home_variable - rest) : strlen(rest);
        strncat(value, rest, before_variable);
        rest += before_variable;
        if (home_variable) {
            strncat(value, home, sizeof value - strlen(value) - 1);
            rest += 5;
        }
    }
    setenv(name, value, 1);
    log_line("plugins: %s sets %s=%s", id, name, value);
}
// The switched-on plugins: sets their environment, and puts the dylibs they insert in `dylibs` (a colon list).
static void apply_plugins(char *dylibs, size_t size) {
    const char *home = getenv("HOME");
    if (!home)
        home = "";
    char folder[PATH_MAX];
    snprintf(folder, sizeof folder, "%s/Library/Application Support/notproton/plugins", home);
    read_plugins(folder);
    dylibs[0] = 0;
    for (int i = 0; i < field_count; i++) {
        const char *id = fields[i].id;
        int seen = 0;
        for (int j = 0; j < i; j++) {
            if (!strcmp(fields[j].id, id)) {
                seen = 1;
                break;
            }
        }
        if (seen)
            continue;
        if (!installed(id)) {
            if (switched(id))
                log_line("plugins: %s is on but its required files are missing", id);
            continue;
        }
        if (!active(id, 0))
            continue;
        log_line("plugins: %s is on", id);
        const char *inject = first(id, "inject");
        if (inject && !strcmp(inject, "1")) {
            char library[PATH_MAX];
            if (!requires_file(id, library)) {
                log_line("plugins: %s asks to load a dylib but names none that exists", id);
            } else if (strchr(library, ':')) {
                log_line("plugins: %s skipped: %s has a colon in it", id, library);
            } else if (!strstr(dylibs, library)) {
                if (*dylibs)
                    strncat(dylibs, ":", size - strlen(dylibs) - 1);
                strncat(dylibs, library, size - strlen(dylibs) - 1);
                log_line("plugins: %s loads %s", id, library);
            }
        }
        for (int j = 0; j < field_count; j++) {
            if (!strcmp(fields[j].id, id) && !strcmp(fields[j].key, "env"))
                set_plugin_env(id, fields[j].value);
        }
    }
    // NOTPROTON_ENV_<NAME>=value launch options set <NAME>
    for (char **variable = environ; *variable; variable++) {
        if (strncmp(*variable, "NOTPROTON_ENV_", 14))
            continue;
        const char *equals = strchr(*variable, '=');
        if (!equals)
            continue;
        char key[256];
        char name[256];
        size_t key_length = (size_t)(equals - *variable);
        if (key_length >= sizeof key)
            continue;
        memcpy(key, *variable, key_length);
        key[key_length] = 0;
        snprintf(name, sizeof name, "%s", key + 14);
        if (!valid_name(name, strlen(name)) && !isalpha((unsigned char)name[0]))
            continue;
        if (has_section(key) && !for_tool(key)) {
            log_line("plugins: %s is not for " TOOL_ID ", ignored", key);
            continue;
        }
        if (reserved(name)) {
            log_line("plugins: %s would replace a setting the launch sets, ignored", key);
            continue;
        }
        setenv(name, equals + 1, 1);
        log_line("plugins: %s sets %s", key, name);
    }
}

int main(int argc, char **argv) {
    if (argc < 2)
        return 0;
    const char *verb = argv[1];
    const char *appid = getenv("SteamAppId");
    if (!appid || !*appid)
        appid = getenv("STEAM_COMPAT_APP_ID");
    if (!appid)
        appid = "";
    int launch = !strcmp(verb, "run") || !strcmp(verb, "waitforexitandrun") || !strcmp(verb, "waitforexit");
    {   // ~/Library/Logs/<tool>.log: what Steam asked for and what the launch did (latest launch)
        char log_path[PATH_MAX];
        const char *home = getenv("HOME");
        snprintf(log_path, sizeof log_path, "%s/Library/Logs/" TOOL_ID ".log", home ? home : "/tmp");
        log_file = fopen(log_path, launch ? "w" : "a");
        for (int i = 0; i < argc; i++)
            log_line("argv[%d] = %s", i, argv[i]);
        for (char **variable = environ; *variable; variable++) {
            if (!strncmp(*variable, "DYLD_", 5) || !strncasecmp(*variable, "steam", 5)
                || !strncmp(*variable, "NOTPROTON_", 10))
                log_line("%s", *variable);
        }
    }
    if (!strcmp(verb, "getcompatpath") || !strcmp(verb, "getnativepath")) {
        if (argc > 2)
            printf("%s\n", argv[2]);
        return 0;
    }
    if (!launch || argc < 3)
        return 0;

    char self[PATH_MAX];
    char conf[PATH_MAX];
    snprintf(self, sizeof self, "%s", argv[0]);
    snprintf(conf, sizeof conf, "%s/games.conf", dirname(self));
    char bin[PATH_MAX];
    char glob[PATH_MAX];
    char force[PATH_MAX];
    char mode[16];
    char name[256];
    char envs[PATH_MAX];
    if (!lookup(conf, appid, bin, glob, force, mode, name, envs)) {
        log_line("no games.conf entry for app %s (%s)", appid, conf);
        alert("This game is not set up in NightSight Recomp. Choose another compatibility tool for it in Steam, "
              "or add it with nsr.py add.");
        return 1;
    }
    char path[PATH_MAX];
    char dir[PATH_MAX];
    char base[PATH_MAX];
    char exe[PATH_MAX];
    snprintf(path, sizeof path, "%s", argv[2]);
    snprintf(dir, sizeof dir, "%s", dirname(path));
    snprintf(path, sizeof path, "%s", argv[2]);
    snprintf(base, sizeof base, "%s", basename(path));
    int match = 0;   // the glob may list alternatives: "launcher.exe|game.exe"
    char *alternative = glob;
    while (alternative && !match) {
        char one[PATH_MAX];
        char *bar = strchr(alternative, '|');
        int length = bar ? (int)(bar - alternative) : (int)strlen(alternative);
        snprintf(one, sizeof one, "%.*s", length, alternative);
        match = fnmatch(one, base, FNM_CASEFOLD) == 0;
        alternative = bar ? bar + 1 : NULL;
    }
    if (!match) {
        log_line("%s is not the game (%s): nothing to do", base, glob);
        return 0;
    }
    // a forced exe is in the game's install folder, which is also the game folder then: Steam may start a launcher
    // from a subfolder (DOOM Eternal: launcher/idTechLauncher.exe)
    const char *install = getenv("STEAM_COMPAT_INSTALL_PATH");
    if (*force && install && *install)
        snprintf(dir, sizeof dir, "%s", install);
    if (*force)
        snprintf(exe, sizeof exe, "%s/%s", dir, force);
    else
        snprintf(exe, sizeof exe, "%s", argv[2]);
    if (access(bin, X_OK) != 0) {
        log_line("app missing: %s", bin);
        alert("The native app is missing. Build or install it again, or choose another compatibility tool for this "
              "game in Steam.");
        return 1;
    }
    char *args[argc + 3];
    int arg_count = 0;
    args[arg_count++] = bin;
    if (!strcmp(mode, "yes")) {
        args[arg_count++] = exe;
        args[arg_count++] = dir;
    }
    for (int i = 3; i < argc; i++)
        args[arg_count++] = argv[i];
    args[arg_count] = NULL;

    // the game's environment from games.conf (plugin switches, settings): before the plugins are evaluated
    for (char *setting = strtok(envs, " "); setting; setting = strtok(NULL, " ")) {
        char *equals = strchr(setting, '=');
        if (!equals || equals == setting)
            continue;
        *equals = 0;
        if (!strncmp(setting, "DYLD_", 5)) {
            log_line("games.conf: %s refused (libraries come from the overlay and plugins)", setting);
            continue;
        }
        setenv(setting, equals + 1, 1);
        log_line("games.conf: %s=%s", setting, equals + 1);
    }
    // libraries for the game: what was already there, Steam's overlay, then switched-on NotProton plugins
    char plugin_dylibs[8192];
    apply_plugins(plugin_dylibs, sizeof plugin_dylibs);
    char inserted[16384] = "";
    const char *parts[3] = { getenv("DYLD_INSERT_LIBRARIES"), getenv("STEAM_DYLD_INSERT_LIBRARIES"), plugin_dylibs };
    for (int i = 0; i < 3; i++) {
        if (!parts[i] || !*parts[i] || strstr(inserted, parts[i]))
            continue;
        if (*inserted)
            strncat(inserted, ":", sizeof inserted - strlen(inserted) - 1);
        strncat(inserted, parts[i], sizeof inserted - strlen(inserted) - 1);
    }
    if (*inserted)
        setenv("DYLD_INSERT_LIBRARIES", inserted, 1);
    log_line("starting %s (%s) %s, DYLD_INSERT_LIBRARIES=%s", name, appid, bin, *inserted ? inserted : "(none)");
    if (log_file) {
        fclose(log_file);
        log_file = NULL;
    }
    execv(bin, args);
    perror("execv");
    return 1;
}
'''


def die(message):
    sys.exit("nsr: " + message)


def opt(args, name, default=None):
    """The value after option `name` in args, or default."""
    if name in args and args.index(name) + 1 < len(args):
        return args[args.index(name) + 1]
    return default


def tool_dir(args):
    """The tool's ID (--id) and its folder in compatibilitytools.d."""
    tool_id = opt(args, "--id", DEFAULT_ID)
    if not tool_id.replace("_", "").isalnum():
        die("--id: letters, digits and _ only")
    return tool_id, os.path.join(TOOLS, tool_id)


def app_binary(app):
    """The app's executable, from CFBundleExecutable."""
    app = os.path.abspath(app)
    plist = os.path.join(app, "Contents", "Info.plist")
    if not os.path.isfile(plist):
        die("not an app bundle (no Contents/Info.plist): %s" % app)
    with open(plist, "rb") as f:
        name = plistlib.load(f).get("CFBundleExecutable")
    binary = os.path.join(app, "Contents", "MacOS", name or "")
    if not name or not os.access(binary, os.X_OK):
        die("executable not found: %s" % binary)
    return binary


def read_conf(conf):
    """games.conf's rows, each a list of its 7 fields (missing ones empty)."""
    rows = []
    if os.path.isfile(conf):
        for line in open(conf, encoding="utf-8"):
            line = line.rstrip("\r\n")
            if line and not line.startswith("#"):
                rows.append((line.split("\t") + [""] * 7)[:7])
    return rows


def appid_order(row):
    if row[0].isdigit():
        return int(row[0])
    return 0


def write_conf(conf, rows):
    with open(conf, "w", encoding="utf-8") as f:
        f.write("# appid\tapp executable\texe glob\tforce exe\tpass-paths\tname\tenvironment\n")
        for row in sorted(rows, key=appid_order):
            f.write("\t".join(row).rstrip("\t") + "\n")


def cmd_install(args):
    tool_id, tool = tool_dir(args)
    display = opt(args, "--display", DEFAULT_DISPLAY)
    if '"' in display:
        die("--display: no quotes")
    os.makedirs(tool, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "run.c")
        out = os.path.join(tmp, "run")
        open(source, "w").write(LAUNCHER.replace("@ID@", tool_id))
        result = subprocess.run(["clang", "-O2", "-Wall", "-o", out, source], capture_output=True, text=True)
        if result.returncode:
            die("clang failed:\n" + result.stderr)
        shutil.copy2(out, os.path.join(tool, "run"))
    open(os.path.join(tool, "compatibilitytool.vdf"), "w").write(DECLARATION % {"id": tool_id, "display": display})
    open(os.path.join(tool, "toolmanifest.vdf"), "w").write(MANIFEST)
    conf = os.path.join(tool, "games.conf")
    write_conf(conf, read_conf(conf))   # creates it, or keeps the games already there
    print("installed %s (%s)" % (tool, display))
    if tool_id == DEFAULT_ID:
        migrate_legacy(tool)
    print("restart Steam if it is running, then add games with `add`")


def steam_running():
    return subprocess.run(["pgrep", "-x", "steam_osx"], capture_output=True).returncode == 0


def remap_steam(old, new):
    """Point every per-game tool choice in Steam (config.vdf, CompatToolMapping) that names the old tool ID at the new
    one: that tool no longer exists, so Steam could not start those games. Steam rewrites
    config.vdf while it runs, so this only happens with Steam closed. Returns the app IDs changed, or None."""
    if steam_running():
        return None
    vdf = os.path.join(os.environ.get("NSR_STEAM_ROOT") or os.path.dirname(TOOLS), "config", "config.vdf")
    if not os.path.isfile(vdf):
        return []
    lines = open(vdf, encoding="utf-8").read().split("\n")
    changed = []
    depth = 0
    in_map = False
    app = None
    for i, line in enumerate(lines):
        text = line.strip()
        if text == '"CompatToolMapping"':
            in_map = True
            depth = 0
            continue
        if not in_map:
            continue
        if text == "{":
            depth += 1
        elif text == "}":
            depth -= 1
            if depth == 0:
                break
        elif depth == 1 and text.startswith('"') and text.endswith('"') and text.count('"') == 2:
            app = text.strip('"')
        elif depth == 2 and app and text.split() == ['"name"', '"%s"' % old]:
            lines[i] = line.replace('"%s"' % old, '"%s"' % new)
            changed.append(app)
    if changed:
        shutil.copy2(vdf, vdf + ".nsr-backup")
        open(vdf, "w", encoding="utf-8").write("\n".join(lines))
    return changed


def migrate_legacy(tool):
    """Move games from the tool's earlier ID ("nsr") into this one, point Steam's choices of it at this one, and remove
    the old tool. The new tool shows the same name, so nothing changes for the player apart from cloud saves.
    Safe to run again: with Steam running, the old tool is kept until a later run can switch Steam's choices."""
    old = os.path.join(TOOLS, LEGACY_ID)
    if os.path.isdir(old):
        conf = os.path.join(tool, "games.conf")
        rows = read_conf(conf)
        registered = {row[0] for row in rows}
        moved = [row for row in read_conf(os.path.join(old, "games.conf")) if row[0] not in registered]
        write_conf(conf, rows + moved)
        if moved:
            print("copied %d game(s) from the earlier tool ID \"%s\"" % (len(moved), LEGACY_ID))
    remapped = remap_steam(LEGACY_ID, DEFAULT_ID)
    if remapped is None:
        if os.path.isdir(old):   # Steam's choices may still name the old tool: keep it working until they are switched
            print("Steam is running, so the old tool \"%s\" is kept for now: quit Steam and run `install` again to "
                  "finish (or choose NightSight Recomp (NSR) again for each game)" % LEGACY_ID)
        return
    if remapped:
        print("Steam's compatibility choice switched to the new tool for app(s) %s" % ", ".join(sorted(remapped)))
    if os.path.isdir(old):
        shutil.rmtree(old, ignore_errors=True)
        print("removed the old tool %s" % old)


HELPER_EXES = ("unitycrashhandler", "vcredist", "vc_redist", "dxsetup", "dotnet", "unins", "setup", "install",
               "crashreport", "crashpad", "launcher_helper")


def steam_libraries():
    """steamapps folders of every Steam library (libraryfolders.vdf)."""
    root = os.environ.get("NSR_STEAM_ROOT") or os.path.dirname(TOOLS)
    libraries = [os.path.join(root, "steamapps")]
    vdf = os.path.join(root, "steamapps", "libraryfolders.vdf")
    if os.path.isfile(vdf):
        for line in open(vdf, encoding="utf-8", errors="replace"):
            parts = line.split('"')
            if len(parts) >= 4 and parts[1] == "path":
                libraries.append(os.path.join(parts[3].replace("\\\\", "\\"), "steamapps"))
    return libraries


def is_game_exe(file_name):
    """An .exe that isn't a crash handler, installer or other helper."""
    lower = file_name.lower()
    return lower.endswith(".exe") and not any(helper in lower for helper in HELPER_EXES)


def detect_exe(appid):
    """The one game exe in the app's Steam folder, or exit with a clear message."""
    folder = None
    for library in steam_libraries():
        acf = os.path.join(library, "appmanifest_%s.acf" % appid)
        if os.path.isfile(acf):
            for line in open(acf, encoding="utf-8", errors="replace"):
                parts = line.split('"')
                if len(parts) >= 4 and parts[1] == "installdir":
                    folder = os.path.join(library, "common", parts[3])
            break
    if not folder or not os.path.isdir(folder):
        die("--exe not given and app %s is not installed in a Steam library: pass --exe" % appid)
    exes = [file_name for file_name in os.listdir(folder) if is_game_exe(file_name)]
    if not exes:
        die("--exe not given and %s has no exe: pass --exe" % folder)
    if len(exes) > 1:
        die("--exe not given and %s has several exes (%s): pass --exe" % (folder, ", ".join(sorted(exes))))
    print("using exe %s (from %s)" % (exes[0], folder))
    return exes[0]


def cmd_add(args):
    tool_id, tool = tool_dir(args)
    conf = os.path.join(tool, "games.conf")
    if not os.path.isdir(tool):
        die("not installed: run `install` first")
    appid = opt(args, "--appid")
    app = opt(args, "--app")
    exe = opt(args, "--exe")
    if not (appid and appid.isdigit() and app):
        die("--appid (a number) and --app are required")
    if "--pass-paths" in args:
        mode = "yes"
    else:
        mode = "no"
    force = opt(args, "--force-exe", "")
    if force and mode == "no":
        die("--force-exe only applies with --pass-paths")
    binary = app_binary(app)
    exe = exe or detect_exe(appid)
    name = opt(args, "--name", os.path.splitext(os.path.basename(os.path.abspath(app)))[0])
    for value in (binary, exe, force, name):
        if "\t" in value or "\n" in value:
            die("tabs and newlines are not allowed in values")
    old = [row for row in read_conf(conf) if row[0] == appid]
    envs = old[0][6] if old else ""   # re-adding a game keeps its environment
    rows = [row for row in read_conf(conf) if row[0] != appid] + [[appid, binary, exe, force, mode, name, envs]]
    write_conf(conf, rows)
    if mode == "yes":
        started_with = "with the exe path and game folder"
    else:
        started_with = "with the game's arguments"
    print("%s (%s) -> %s, %s" % (name, appid, binary, started_with))
    declaration = open(os.path.join(tool, "compatibilitytool.vdf")).read()
    display = declaration.split('"display_name" "')[1].split('"')[0]
    print("in Steam: %s > Properties > Compatibility > Force the use of a specific Steam Play compatibility tool > %s"
          % (name, display))


def is_env_name(name):
    """A shell variable name: a letter or _, then letters, digits and _."""
    return bool(name) and (name[0].isalpha() or name[0] == "_") and name.replace("_", "").isalnum()


def cmd_set_env(args):
    tool_id, tool = tool_dir(args)
    conf = os.path.join(tool, "games.conf")
    appid = opt(args, "--appid")
    settings = [arg for arg in args if "=" in arg and not arg.startswith("-")]
    for setting in settings:
        name = setting.split("=", 1)[0]
        if not is_env_name(name):
            die("not a NAME=value setting: %s" % setting)
        if name.startswith("DYLD_"):
            die("%s: libraries come from Steam's overlay and NotProton plugins" % name)
        if " " in setting or "\t" in setting:
            die("no spaces or tabs in values: %s" % setting)
    rows = read_conf(conf)
    matching = [row for row in rows if row[0] == appid]
    if not matching:
        die("app %s is not registered" % appid)
    matching[0][6] = " ".join(settings)
    write_conf(conf, rows)
    print("%s (%s): %s" % (matching[0][5], appid, matching[0][6] or "no environment"))


def cmd_remove(args):
    tool_id, tool = tool_dir(args)
    conf = os.path.join(tool, "games.conf")
    appid = opt(args, "--appid")
    rows = read_conf(conf)
    keep = [row for row in rows if row[0] != appid]
    if len(keep) == len(rows):
        die("app %s is not registered" % appid)
    write_conf(conf, keep)
    print("removed", appid)


def cmd_list(args):
    tool_id, tool = tool_dir(args)
    for appid, binary, exe_glob, force, mode, name, envs in read_conf(os.path.join(tool, "games.conf")):
        if mode == "yes":
            mode_text = "pass-paths"
        else:
            mode_text = "-"
        if envs:
            env_text = "  env=" + envs
        else:
            env_text = ""
        print("%-8s %-28s %-11s exe=%s  force=%s%s\n         %s"
              % (appid, name, mode_text, exe_glob, force or "-", env_text, binary))


def cmd_uninstall(args):
    tool_id, tool = tool_dir(args)
    shutil.rmtree(tool, ignore_errors=True)
    print("removed", tool)


COMMANDS = {"install": cmd_install, "add": cmd_add, "set-env": cmd_set_env, "remove": cmd_remove, "list": cmd_list,
            "uninstall": cmd_uninstall}

if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in COMMANDS:
        print(__doc__)
        sys.exit(2)
    COMMANDS[sys.argv[1]](sys.argv[2:])
