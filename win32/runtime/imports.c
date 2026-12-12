// Import binding: every IAT slot gets the guest-callable address of its shim, so `call [slot]` through a register
// (mov esi, [__imp_X] ; call esi -- MSVC x86 does that for repeated calls) reaches the same native code as the
// direct calls the translator emits. GetProcAddress resolves names through the same tables.
#include "rt32.h"
#include <ctype.h>
#include <strings.h>

void rt_bind_crt_data(void);   // crt.c: MSVCR data exports (_acmdln, _commode, _fmode, _iob)
void rt_bind_imports(void) {
    for (int i = 0; i < ngimports; i++)
        wr32(gimports[i].slot, rt_host_fn(gimports[i].fn, gimports[i].name));
    // A data export is a variable: the game reads through its slot (mov eax, [_fmode]) instead of calling it. The loop
    // above gives those slots a host function's synthetic address like any import (0xFF000000 and up, where no
    // variable is), so the game read whatever is there; for every game, they now point at a variable holding what the
    // CRT's would. This corrects a wrong binding rather than changing a behaviour a game could rely on.
    rt_bind_crt_data();
}

// extra exports that the game only reaches through GetProcAddress (registered by the API modules)
typedef struct {
    const char *dll, *name;
    gfn fn;
} ExtraExport;
#define MAX_EXTRA_EXPORTS 512
static ExtraExport extra_exports[MAX_EXTRA_EXPORTS];
static int extra_export_count;
void rt_register_export(const char *dll, const char *name, gfn fn) {
    if (extra_export_count < MAX_EXTRA_EXPORTS)
        extra_exports[extra_export_count++] = (ExtraExport){ dll, name, fn };
}

// import_name: "KERNEL32.dll!Name"; dll: "kernel32" or "kernel32.dll" (either case)
static int import_from_dll(const char *import_name, const char *dll) {
    size_t module_length = strcspn(import_name, "!");
    size_t dll_length = strlen(dll);
    if (dll_length > 4 && !strcasecmp(dll + dll_length - 4, ".dll"))
        dll_length -= 4;
    size_t module_base_length = module_length;
    if (module_base_length > 4 && !strncasecmp(import_name + module_base_length - 4, ".dll", 4))
        module_base_length -= 4;
    return module_base_length == dll_length && !strncasecmp(import_name, dll, dll_length);
}

gfn rt_import_by_name(const char *dll, const char *name) {
    for (int i = 0; i < ngimports; i++) {
        const char *bang = strchr(gimports[i].name, '!');
        if (bang && !strcmp(bang + 1, name) && (!dll || import_from_dll(gimports[i].name, dll)))
            return gimports[i].fn;
    }
    for (int i = 0; i < extra_export_count; i++)
        if (!strcmp(extra_exports[i].name, name) &&
            (!dll || !strncasecmp(extra_exports[i].dll, dll, strlen(extra_exports[i].dll))))
            return extra_exports[i].fn;
    return NULL;
}

// ---- UTF-16 helpers ----
size_t w_len(const uint16_t *s) {
    size_t n = 0;
    if (s)
        while (s[n])
            n++;
    return n;
}
void w_to_utf8(const uint16_t *s, char *out, size_t n) {
    size_t used = 0;
    for (; s && *s && used + 4 < n; s++) {
        uint32_t ch = *s;
        if (ch >= 0xD800 && ch < 0xDC00 && s[1] >= 0xDC00 && s[1] < 0xE000) {
            ch = 0x10000 + ((ch - 0xD800) << 10) + (s[1] - 0xDC00);
            s++;
        }
        if (ch < 0x80)
            out[used++] = (char)ch;
        else if (ch < 0x800) {
            out[used++] = (char)(0xC0 | ch >> 6);
            out[used++] = (char)(0x80 | (ch & 63));
        } else if (ch < 0x10000) {
            out[used++] = (char)(0xE0 | ch >> 12);
            out[used++] = (char)(0x80 | ((ch >> 6) & 63));
            out[used++] = (char)(0x80 | (ch & 63));
        } else {
            out[used++] = (char)(0xF0 | ch >> 18);
            out[used++] = (char)(0x80 | ((ch >> 12) & 63));
            out[used++] = (char)(0x80 | ((ch >> 6) & 63));
            out[used++] = (char)(0x80 | (ch & 63));
        }
    }
    if (n)
        out[used] = 0;
}
void utf8_to_w(const char *s, uint16_t *out, size_t n) {
    size_t used = 0;
    const uint8_t *bytes = (const uint8_t *)s;
    while (bytes && *bytes && used + 2 < n) {
        uint32_t ch = *bytes++;
        if (ch >= 0xF0 && bytes[0] && bytes[1] && bytes[2]) {
            ch = ((ch & 7) << 18) | ((bytes[0] & 63) << 12) | ((bytes[1] & 63) << 6) | (bytes[2] & 63);
            bytes += 3;
        } else if (ch >= 0xE0 && bytes[0] && bytes[1]) {
            ch = ((ch & 15) << 12) | ((bytes[0] & 63) << 6) | (bytes[1] & 63);
            bytes += 2;
        } else if (ch >= 0xC0 && bytes[0]) {
            ch = ((ch & 31) << 6) | (bytes[0] & 63);
            bytes += 1;
        }
        if (ch >= 0x10000) {
            ch -= 0x10000;
            out[used++] = (uint16_t)(0xD800 + (ch >> 10));
            out[used++] = (uint16_t)(0xDC00 + (ch & 0x3FF));
        } else
            out[used++] = (uint16_t)ch;
    }
    if (n)
        out[used] = 0;
}

RtGame32 rt_game = { "Game", "game.exe", "C:\\Games\\Game", "C:\\Users\\Player\\Documents", "orig.exe", 0 };

// ---- paths ----
// Windows paths are in the game's ANSI code page; macOS file names must be UTF-8. Valid UTF-8 (ASCII included) is
// kept; otherwise bytes map as Shift-JIS's full-width space (0x81 0x40, which Japanese-made games put in folder names)
// and Latin-1 for the rest, the same way every time (reads find what writes made).
// how many continuation bytes follow a UTF-8 lead byte, or -1 when it can't start a character
static int utf8_continuation_bytes(unsigned char lead) {
    if (lead < 0x80)
        return 0;
    if ((lead >> 5) == 6)   // 110xxxxx
        return 1;
    if ((lead >> 4) == 14)   // 1110xxxx
        return 2;
    if ((lead >> 3) == 30)   // 11110xxx
        return 3;
    return -1;
}
static int valid_utf8(const unsigned char *p) {
    while (*p) {
        int continuation = utf8_continuation_bytes(*p);
        if (continuation < 0)
            return 0;
        p++;
        for (int i = 0; i < continuation; i++, p++)
            if ((*p & 0xC0) != 0x80)   // 10xxxxxx
                return 0;
    }
    return 1;
}
static void ansi_to_utf8(const char *in, char *out, size_t n) {
    const unsigned char *bytes = (const unsigned char *)in;
    if (valid_utf8(bytes)) {
        snprintf(out, n, "%s", in);
        return;
    }
    size_t used = 0;
    for (; *bytes && used + 4 < n; bytes++) {
        if (*bytes < 0x80)
            out[used++] = (char)*bytes;
        else if (bytes[0] == 0x81 && bytes[1] == 0x40) {   // U+3000
            out[used++] = (char)0xE3;
            out[used++] = (char)0x80;
            out[used++] = (char)0x80;
            bytes++;
        } else {
            out[used++] = (char)(0xC0 | (*bytes >> 6));
            out[used++] = (char)(0x80 | (*bytes & 0x3F));
        }
    }
    out[used] = 0;
}
// RT_F_GUARD_FILE_MODIFY: deleting or renaming files is only allowed under the game's content folder, the save folder
// (rt_data_dir) and the temp folder: a Windows path the runtime maps somewhere unexpected must never cost the user files
// elsewhere. Refusals and deletions are logged.
#include <limits.h>
// path is root or inside it; root is resolved first (a root that doesn't exist holds nothing)
static int path_is_under(const char *path, const char *root) {
    char resolved_root[PATH_MAX];
    if (!root || !root[0] || !realpath(root, resolved_root))
        return 0;
    size_t root_length = strlen(resolved_root);
    if (strncmp(path, resolved_root, root_length))
        return 0;
    return path[root_length] == '/' || path[root_length] == 0;
}
// The game's content folder, for a game whose exe is in Unreal Engine 3's <install>/Binaries/Win32 (it sets
// RT_F_PATH_ABOVE_WINDIR for that layout): <install>/<the exe's name up to its first '-' or '.'>, which holds its logs,
// configuration and caches (FoxGame-win32-Shipping.exe: <install>/FoxGame). Never Binaries/, which holds the exe and
// the DLLs the port needs. 0 when the game has no such folder.
static int content_folder(char *folder, size_t size) {
    if (!(rt_game.features & RT_F_PATH_ABOVE_WINDIR) || !rt_game.exe)
        return 0;
    size_t name_length = strcspn(rt_game.exe, "-.");
    if (!name_length)
        return 0;
    snprintf(folder, size, "%s/../../%.*s", rt_game_dir, (int)name_length, rt_game.exe);
    return 1;
}
// host with its folder resolved (symbolic links, "..") and its last component as it is
static int resolve_parent(const char *host, char *resolved, size_t size) {
    char folder[PATH_MAX];
    char leaf[PATH_MAX];
    snprintf(folder, sizeof folder, "%s", host);
    char *slash = strrchr(folder, '/');
    if (slash) {
        snprintf(leaf, sizeof leaf, "%s", slash + 1);
        *slash = 0;
    } else {
        snprintf(leaf, sizeof leaf, "%s", folder);
        snprintf(folder, sizeof folder, ".");
    }
    char resolved_folder[PATH_MAX];
    if (!realpath(folder[0] ? folder : "/", resolved_folder))
        return 0;
    snprintf(resolved, size, "%s/%s", resolved_folder, leaf);
    return 1;
}
static int may_modify_path(const char *path) {
    char content[1200];
    if (content_folder(content, sizeof content) && path_is_under(path, content))
        return 1;
    if (path_is_under(path, rt_data_dir))
        return 1;
    return path_is_under(path, "/tmp") || path_is_under(path, "/private/tmp") || path_is_under(path, getenv("TMPDIR"));
}
int rt_may_modify(const char *host, const char *what) {
    if (!(rt_game.features & RT_F_GUARD_FILE_MODIFY))
        return 1;   // off: every delete/rename allowed (as before)
    char path[PATH_MAX];
    if (!resolve_parent(host, path, sizeof path))
        return 1;   // a parent that does not exist: nothing there to lose
    if (may_modify_path(path)) {
        rt_log("[file] %s %s", what, path);
        return 1;
    }
    rt_log("[file] REFUSED %s %s (outside the game, save and temp folders)", what, path);
    return 0;
}

// RT_F_PATH_ABOVE_WINDIR: a folder above the exe's (the install root when the exe lives in Binaries\Win32). Each
// level up in win_dir is one "/.." from rt_game_dir, so C:\...\Game\Content resolves next to the real Binaries.
// Returns 1 with host_path filled when win is under one of the four folders above win_dir.
static int path_above_game_dir(const char *win, char *host_path, size_t size) {
    char up[64] = "";
    size_t parent_length = strlen(rt_game.win_dir);
    for (int level = 0; level < 4; level++) {
        while (parent_length > 3 && rt_game.win_dir[parent_length - 1] != '\\' &&
               rt_game.win_dir[parent_length - 1] != '/')
            parent_length--;
        if (parent_length <= 3)
            break;
        parent_length--;   // drop the separator: win_dir[0..parent_length) is the parent folder
        strlcat(up, "/..", sizeof up);
        if (strncasecmp(win, rt_game.win_dir, parent_length))
            continue;
        char after = win[parent_length];
        if (after == '\\' || after == '/' || !after) {
            snprintf(host_path, size, "%s%s%s", rt_game_dir, up, win + parent_length);
            return 1;
        }
    }
    return 0;
}

// The game opens files relative to its folder (nativePC\...), and its saves through SHGetFolderPath; drive
// letters map to the game folder (C:\ -> /) only for absolute paths the game built from GetCurrentDirectory.
const char *rt_host_path(const char *win, char *out, size_t n) {
    char host_path[1024];
    size_t length = 0;
    const char *rest = win;   // what's still to copy, or NULL once host_path is complete
    if (isalpha((unsigned char)rest[0]) && rest[1] == ':') {
        size_t game_dir_length = strlen(rt_game.win_dir);
        size_t docs_dir_length = strlen(rt_game.docs_dir);
        if (!strncasecmp(rest, rt_game.win_dir, game_dir_length)) {
            snprintf(host_path, sizeof host_path, "%s%s", rt_game_dir, rest + game_dir_length);
            rest = NULL;
        } else if (!strncasecmp(rest, rt_game.docs_dir, docs_dir_length)) {
            snprintf(host_path, sizeof host_path, "%s%s", rt_data_dir, rest + docs_dir_length);
            rest = NULL;
        } else if ((rt_game.features & RT_F_PATH_ABOVE_WINDIR) &&
                   path_above_game_dir(rest, host_path, sizeof host_path))
            rest = NULL;
        else
            rest += 2;   // the drive letter
    }
    if (rest) {
        for (; *rest && length + 1 < sizeof host_path; rest++)
            host_path[length++] = *rest;
        host_path[length] = 0;
    }
    for (char *p = host_path; *p; p++)
        if (*p == '\\')
            *p = '/';
    ansi_to_utf8(host_path, out, n);
    return out;
}
