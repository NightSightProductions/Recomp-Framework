// CoreFoundation bridge (guest handles <-> host CF objects), CoreGraphics display queries on the current API,
// and a Bink stub.
#include "rt.h"
#include "tables.h"
#include "game32.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include "host/mouse.h"
#include "host/time.h"
#include <CoreFoundation/CoreFoundation.h>
#include <ApplicationServices/ApplicationServices.h>

#define S(n) ((char *)G2H(n))
#define RET(v) (c->eax = (uint32_t)(v))
// Display IDs shown to the guest are offset. Apple Silicon's main display is ID 1, and Aspyr's D3D wrapper uses 1 as an
// internal "same display as previous" sentinel (2013 Macs never had ID 1), which made it read garbage before its array.
#define DID_OFS 0x4000u
#define GDID(h) ((uint32_t)(h) + DID_OFS)
#define HDID(g) ((CGDirectDisplayID)((uint32_t)(g) >= DID_OFS ? (uint32_t)(g) - DID_OFS : (uint32_t)(g)))

// The original game's preference domain (rt32_game.prefs_domain), so settings are shared 1:1 with it.
static CFStringRef app_id(void) {
    static CFStringRef id;
    if (!id)
        id = CFStringCreateWithCString(NULL, rt32_game.prefs_domain ? rt32_game.prefs_domain : "local.recomp32",
                                       kCFStringEncodingUTF8);
    return id;
}

// ---------- handles ----------
// guest handle = 16-byte guest block {magic 'CFOB', index}; index into the host table. Handles are reference counted:
// CFRetain/CFRelease on the guest side adjust the count, and a handle whose count reaches zero releases the host object
// and goes back on a free list (its 16-byte guest block is reused). Host object -> slot lookups go through a hash
// table. NCF is 4x the 1<<18 handles a game was seen to need, as headroom; what filled the table was the leak described
// at I__IOServiceAddMatchingNotification. HSZ stays 4x NCF so the hash table is never more than a quarter full.
#define NCF (1 << 20)
#define HSZ (1 << 22)
static CFTypeRef cfobj[NCF];
static uint32_t cfhandle[NCF];
static int32_t cfrc[NCF];
static int ncf = 1;
static int cffree[NCF];
static int ncffree;
static int32_t cfhash[HSZ];   // 0 empty, -1 tombstone, else slot index
static pthread_mutex_t cflock = PTHREAD_MUTEX_INITIALIZER;
extern const uint32_t gcfstr_lo;
extern const uint32_t gcfstr_hi;
#define CF_MAGIC 0x43464F42u
#define CF_FREED 0x44455246u
// a CF handle in guest memory: { CF_MAGIC or CF_FREED, slot index }
#define HANDLE_MAGIC 0
#define HANDLE_SLOT 4
#define HANDLE_SIZE 16
// a compile-time CFSTR("...") constant: { isa, flags, bytes, length }
#define CFSTR_BYTES 8
#define CFSTR_LENGTH 12
#define CFSTR_SIZE 16
static uint32_t cfh(CFTypeRef object) {
    uintptr_t hash = (uintptr_t)object;
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    return (uint32_t)hash & (HSZ - 1);
}
static int cf_lookup(CFTypeRef object) {   // caller holds cflock
    uint32_t bucket = cfh(object);
    for (uint32_t probes = 0; probes < HSZ; bucket = (bucket + 1) & (HSZ - 1), probes++) {
        int32_t slot = cfhash[bucket];
        if (slot == 0)
            return 0;
        if (slot > 0 && cfobj[slot] == object)
            return slot;
    }
    return 0;
}
static void cf_hash_put(CFTypeRef object, int slot) {
    for (uint32_t bucket = cfh(object);; bucket = (bucket + 1) & (HSZ - 1))
        if (cfhash[bucket] <= 0) {
            cfhash[bucket] = slot;
            return;
        }
}
static void cf_hash_del(CFTypeRef object, int slot) {
    uint32_t bucket = cfh(object);
    for (uint32_t probes = 0; probes < HSZ; bucket = (bucket + 1) & (HSZ - 1), probes++) {
        if (cfhash[bucket] == 0)
            return;
        if (cfhash[bucket] == slot) {
            cfhash[bucket] = -1;
            return;
        }
    }
}
// ---- census: report who creates never-released handles (a leak once filled the table after ~105k frames) ----
// How to read the output: every 8192 brand-new slots (reused slots do not count) it prints "new slots by guest caller":
// the game functions whose calls took those slots (identified by return address), and "live objects by type": what
// is sitting in the table right now, with one example of any type above 1000. A healthy game stops printing after
// loading. A line every few minutes means something leaks; the caller list says who. cf_callers is a tiny fixed hash
// table (128 entries, linear probing); it is cleared after each dump.
static struct {
    uint32_t return_address;
    uint32_t count;
} cf_callers[128];
static void cf_census_dump(const char *why) {   // caller holds cflock
    fprintf(stderr, "[cf] census (%s): %d slots used, %d on the free list\n[cf]   new slots by guest caller:", why, ncf,
            ncffree);
    for (int k = 0; k < 8; k++) {
        int busiest = -1;
        for (int j = 0; j < 128; j++)
            if (cf_callers[j].count && (busiest < 0 || cf_callers[j].count > cf_callers[busiest].count))
                busiest = j;
        if (busiest < 0)
            break;
        fprintf(stderr, " %s x%u", rt_func_name(cf_callers[busiest].return_address), cf_callers[busiest].count);
        cf_callers[busiest].count = 0;
    }
    static struct {
        CFTypeID type;
        uint32_t count;
        CFTypeRef example;
    } types[32];
    memset(types, 0, sizeof types);
    for (int i = 1; i < ncf; i++)
        if (cfobj[i]) {
            CFTypeID type = CFGetTypeID(cfobj[i]);
            int j = 0;
            while (j < 31 && types[j].count && types[j].type != type)
                j++;
            types[j].type = type;
            types[j].count++;
            types[j].example = cfobj[i];
        }
    fprintf(stderr, "\n[cf]   live objects by type:");
    for (int j = 0; j < 32 && types[j].count; j++) {
        CFStringRef description = CFCopyTypeIDDescription(types[j].type);
        char type_name[64] = "?";
        if (description) {
            CFStringGetCString(description, type_name, sizeof type_name, kCFStringEncodingUTF8);
            CFRelease(description);
        }
        fprintf(stderr, " %s x%u", type_name, types[j].count);
    }
    fprintf(stderr, "\n");
    for (int j = 0; j < 32 && types[j].count; j++)
        if (types[j].count > 1000) {
            CFStringRef description = CFCopyDescription(types[j].example);
            char text[200] = "?";
            if (description) {
                CFStringGetCString(description, text, sizeof text, kCFStringEncodingUTF8);
                CFRelease(description);
            }
            fprintf(stderr, "[cf]   example of a >1000 type: %.180s\n", text);
        }
    memset(cf_callers, 0, sizeof cf_callers);
}
// Called once per brand-new slot. rd32(esp) is the return address of the import call = the guest code that asked.
static void cf_census_note(void) {   // caller holds cflock; called when a brand-new slot is taken
    extern _Thread_local CPU *rt_cur;
    CPU *cpu = rt_cur;
    uint32_t return_address = cpu ? rd32(cpu->esp) : 0;
    int j = (int)((return_address * 2654435761u) >> 25);
    for (int k = 0; k < 128; k++, j = (j + 1) & 127) {
        if (cf_callers[j].return_address == return_address || !cf_callers[j].count) {
            cf_callers[j].return_address = return_address;
            cf_callers[j].count++;
            break;
        }
    }
    if ((ncf & 8191) == 0)
        cf_census_dump("every 8192 new slots");
}
static uint32_t handle_for(CFTypeRef object) {   // takes ownership of one reference
    if (!object)
        return 0;
    pthread_mutex_lock(&cflock);
    int i = cf_lookup(object);
    if (i) {
        uint32_t existing = cfhandle[i];
        cfrc[i]++;
        pthread_mutex_unlock(&cflock);
        CFRelease(object);
        return existing;
    }
    uint32_t g;
    if (ncffree) {
        i = cffree[--ncffree];
        g = cfhandle[i];
    } else {
        if (ncf >= NCF) {
            cf_census_dump("table full");
            pthread_mutex_unlock(&cflock);
            fprintf(stderr, "[cf] handle table full (%d live CF objects)\n", NCF);
            abort();
        }
        i = ncf++;
        g = gmalloc(HANDLE_SIZE);
        cf_census_note();
    }
    wr32(g + HANDLE_MAGIC, CF_MAGIC);
    wr32(g + HANDLE_SLOT, (uint32_t)i);
    cfobj[i] = object;
    cfhandle[i] = g;
    cfrc[i] = 1;
    cf_hash_put(object, i);
    pthread_mutex_unlock(&cflock);
    return g;
}
static int cf_slot(uint32_t g) {   // valid live handle -> slot, else 0
    if (g < 0x1000 || g >= 0xF0000000u || rd32(g + HANDLE_MAGIC) != CF_MAGIC)
        return 0;
    uint32_t i = rd32(g + HANDLE_SLOT);
    return (i > 0 && i < (uint32_t)ncf && cfobj[i] && cfhandle[i] == g) ? (int)i : 0;
}
static void cf_retain_h(uint32_t g) {
    pthread_mutex_lock(&cflock);
    int i = cf_slot(g);
    if (i)
        cfrc[i]++;
    pthread_mutex_unlock(&cflock);
}
static void cf_release_h(uint32_t g) {
    if (g >= gcfstr_lo && g < gcfstr_hi)
        return;   // compile-time CFSTR constants are never freed
    pthread_mutex_lock(&cflock);
    int i = cf_slot(g);
    CFTypeRef object = NULL;
    if (i && --cfrc[i] <= 0) {
        object = cfobj[i];
        cf_hash_del(object, i);
        cfobj[i] = NULL;
        wr32(g + HANDLE_MAGIC, CF_FREED);
        cffree[ncffree++] = i;
    }
    pthread_mutex_unlock(&cflock);
    if (object)
        CFRelease(object);
}
static CFTypeRef cf(uint32_t g) {
    if (!g)
        return NULL;
    if (g >= gcfstr_lo && g < gcfstr_hi) {   // compile-time CFSTR("...") constant in the guest image
        static CFStringRef consts[64];
        static uint32_t keys[64];
        int slot = (int)((g - gcfstr_lo) / CFSTR_SIZE);
        if (slot < 64 && keys[slot] == g)
            return consts[slot];
        CFStringRef string = CFStringCreateWithBytes(NULL, M + rd32(g + CFSTR_BYTES), rd32(g + CFSTR_LENGTH),
                                                     kCFStringEncodingUTF8, false);
        if (slot < 64) {
            consts[slot] = string;
            keys[slot] = g;
        }
        return string;
    }
    if (rd32(g + HANDLE_MAGIC) == CF_MAGIC) {
        uint32_t i = rd32(g + HANDLE_SLOT);
        if (i < (uint32_t)ncf && cfobj[i])
            return cfobj[i];
    }
    if (rd32(g + HANDLE_MAGIC) == CF_FREED) {
        extern _Thread_local CPU *rt_cur;
        CPU *cpu = rt_cur;
        fprintf(stderr, "[cf] handle 0x%x used after CFRelease (guest caller %s)\n", g,
                cpu ? rt_func_name(rd32(cpu->esp)) : "?");
        return NULL;
    }
    {
        extern _Thread_local CPU *rt_cur;
        CPU *cpu = rt_cur;
        fprintf(stderr, "[cf] unknown CF handle 0x%x (guest caller %s, word0=%08x word1=%08x)\n", g,
                cpu ? rt_func_name(rd32(cpu->esp)) : "?", g < 0xF0000000u ? rd32(g) : 0,
                g < 0xF0000000u ? rd32(g + 4) : 0);
    }
    return NULL;
}

// ---------- strings ----------
void I__CFStringCreateMutable(CPU *c) {
    RET(handle_for(CFStringCreateMutable(NULL, (CFIndex)ARG(1))));
}
void I__CFStringAppendCString(CPU *c) {
    CFStringAppendCString((CFMutableStringRef)cf(ARG(0)), S(ARG(1)), (CFStringEncoding)ARG(2));
}
void I__CFStringGetCString(CPU *c) {
    CFTypeRef object = cf(ARG(0));
    if (!object || CFGetTypeID(object) != CFStringGetTypeID()) {
        RET(0);
        return;
    }
    RET(CFStringGetCString((CFStringRef)object, S(ARG(1)), (CFIndex)ARG(2), (CFStringEncoding)ARG(3)));
}
void I__CFRelease(CPU *c) {   // 0: handles live for the process
    if (rt32_game.cf_release)
        cf_release_h(ARG(0));
}
void I__CFShow(CPU *c) {
    CFShow(cf(ARG(0)));
}

// ---------- numbers / booleans / data ----------
void I__CFNumberGetValue(CPU *c) {
    CFNumberType type = (CFNumberType)ARG(1);
    if (type == kCFNumberLongType || type == kCFNumberSInt32Type || type == kCFNumberIntType) {
        int32_t v = 0;
        RET(CFNumberGetValue((CFNumberRef)cf(ARG(0)), kCFNumberSInt32Type, &v));
        wr32(ARG(2), (uint32_t)v);
    } else if (type == kCFNumberSInt64Type || type == kCFNumberLongLongType) {
        int64_t v = 0;
        RET(CFNumberGetValue((CFNumberRef)cf(ARG(0)), kCFNumberSInt64Type, &v));
        wr64(ARG(2), (uint64_t)v);
    } else if (type == kCFNumberFloatType || type == kCFNumberFloat32Type) {
        float v = 0;
        RET(CFNumberGetValue((CFNumberRef)cf(ARG(0)), kCFNumberFloat32Type, &v));
        wrf(ARG(2), v);
    } else if (type == kCFNumberDoubleType || type == kCFNumberFloat64Type) {
        double v = 0;
        RET(CFNumberGetValue((CFNumberRef)cf(ARG(0)), kCFNumberFloat64Type, &v));
        wrd(ARG(2), v);
    } else {
        int32_t v = 0;
        RET(CFNumberGetValue((CFNumberRef)cf(ARG(0)), kCFNumberSInt32Type, &v));
        wr32(ARG(2), (uint32_t)v);
    }
}
void I__CFBooleanGetValue(CPU *c) {
    RET(CFBooleanGetValue((CFBooleanRef)cf(ARG(0))));
}
void I__CFDataGetBytes(CPU *c) {   // (data, CFRange{loc,len} by value, buf)
    CFDataGetBytes((CFDataRef)cf(ARG(0)), CFRangeMake((CFIndex)(int32_t)ARG(1), (CFIndex)(int32_t)ARG(2)),
                   (UInt8 *)S(ARG(3)));
}

// ---------- arrays / dictionaries (values are guest handles) ----------
void I__CFArrayCreateMutable(CPU *c) {
    RET(handle_for(CFArrayCreateMutable(NULL, (CFIndex)ARG(1), &kCFTypeArrayCallBacks)));
}
void I__CFArrayAppendValue(CPU *c) {
    CFArrayAppendValue((CFMutableArrayRef)cf(ARG(0)), cf(ARG(1)));
}
void I__CFArrayGetCount(CPU *c) {
    RET(CFArrayGetCount((CFArrayRef)cf(ARG(0))));
}
void I__CFArrayGetValueAtIndex(CPU *c) {
    CFTypeRef v = CFArrayGetValueAtIndex((CFArrayRef)cf(ARG(0)), (CFIndex)ARG(1));
    RET(v ? handle_for(CFRetain(v)) : 0);
}
void I__CFDictionaryCreateMutable(CPU *c) {
    RET(handle_for(CFDictionaryCreateMutable(NULL, (CFIndex)ARG(1), &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks)));
}
void I__CFDictionarySetValue(CPU *c) {
    CFDictionarySetValue((CFMutableDictionaryRef)cf(ARG(0)), cf(ARG(1)), cf(ARG(2)));
}
// A NULL dictionary would crash CoreFoundation; report the caller and key instead (a missing resource upstream)
static int null_dict(CPU *c, const char *fn) {
    if (cf(ARG(0)))
        return 0;
    char key_name[256] = "?";
    CFTypeRef key = cf(ARG(1));
    if (key && CFGetTypeID(key) == CFStringGetTypeID())
        CFStringGetCString((CFStringRef)key, key_name, sizeof key_name, kCFStringEncodingUTF8);
    static int reports;
    if (reports++ < 20)
        fprintf(stderr, "[cf] %s on NULL dictionary 0x%x (key \"%s\", from %s)\n", fn, ARG(0), key_name,
                rt_func_name(rd32(c->esp)));
    return 1;
}
void I__CFDictionaryGetValue(CPU *c) {
    if (null_dict(c, "CFDictionaryGetValue")) {
        RET(0);
        return;
    }
    CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)cf(ARG(0)), cf(ARG(1)));
    RET(v ? handle_for(CFRetain(v)) : 0);
}

// ---------- preferences ----------
void I__CFPreferencesCopyAppValue(CPU *c) {
    RET(handle_for(CFPreferencesCopyAppValue((CFStringRef)cf(ARG(0)), app_id())));
}
void I__CFPreferencesSetAppValue(CPU *c) {
    CFPreferencesSetAppValue((CFStringRef)cf(ARG(0)), cf(ARG(1)), app_id());
}
void I__CFPreferencesAppSynchronize(CPU *c) {
    RET(CFPreferencesAppSynchronize(app_id()));
}

// ---------- UUID ----------
void I__CFUUIDCreate(CPU *c) {
    RET(handle_for(CFUUIDCreate(NULL)));
}
void I__CFUUIDCreateString(CPU *c) {
    RET(handle_for(CFUUIDCreateString(NULL, (CFUUIDRef)cf(ARG(1)))));
}

// ---------- CoreGraphics bits that work natively ----------
void I__CGEventSourceKeyState(CPU *c) {
    RET(CGEventSourceKeyState((CGEventSourceStateID)ARG(0), (CGKeyCode)ARG(1)));
}
void I__CGMainDisplayID(CPU *c) {
    RET(GDID(CGMainDisplayID()));
}
void I__CGDisplayCurrentMode(CPU *c);
// Height of the display. In pixel mode this is the current mode's pixel height (2160 on a 4K HiDPI display), not the
// point height (1080) that CGDisplayPixelsHigh returns on a Retina-style desktop.
static int modes_px(void);
void I__CGDisplayPixelsHigh(CPU *c) {
    if (modes_px()) {
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(HDID(ARG(0)));
        if (mode) {
            size_t h = CGDisplayModeGetPixelHeight(mode);
            CGDisplayModeRelease(mode);
            RET((uint32_t)h);
            return;
        }
    }
    RET(CGDisplayPixelsHigh(HDID(ARG(0))));
}
// The game's own Fullscreen option: the host (host.m followEngineFullscreen) reads rt_game_fullscreen each frame and
// toggles macOS fullscreen to match.
// SetSystemUIMode / CGCaptureAllDisplays are how a 2013 Mac game normally goes fullscreen, but the game this was
// written for doesn't call them in a way that tells the two states apart. In Fullscreen it moves its window to the
// screen's top-left corner (SetWindowBounds with top 0, left 0); windowed, it centres the window. So I__SetWindowBounds
// below is what drives this; the other callers of fs_note stay for games that do use those calls.
volatile int rt_game_fullscreen;
static void fs_note(const char *who, int fs) {
    if (fs != rt_game_fullscreen)
        fprintf(stderr, "[cf] game display mode -> %s (%s)\n", fs ? "FULLSCREEN" : "windowed", who);
    rt_game_fullscreen = fs;
}
void I__SetSystemUIMode(CPU *c) {
    fprintf(stderr, "[cf] SetSystemUIMode(mode %u, options 0x%x)\n", ARG(0), ARG(1));
    fs_note("SetSystemUIMode", ARG(0) != 0);
    RET(0);
}

// ---------- legacy CGDirectDisplay mode dictionaries (10.6 API) on top of CGDisplayMode ----------
static int modes_px(void);   // defined below: report sizes in real pixels and include HiDPI native modes
// The list of display modes handed to the game. kCGDisplayShowDuplicateLowResolutionModes makes macOS include the
// modes it normally hides on HiDPI displays (the full-pixel-resolution ones), which is where 3840x2160 comes from.
// The block in the middle only logs a one-time summary.
static CFArrayRef modes_copy_all(CGDirectDisplayID d) {
    CFDictionaryRef options = NULL;
    if (modes_px()) {
        const void *keys[1] = { kCGDisplayShowDuplicateLowResolutionModes };
        const void *values[1] = { kCFBooleanTrue };
        options =
            CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, options);
    if (options)
        CFRelease(options);
    {
        static int reports;
        if (reports++ < 2) {
            long largest_width = 0;
            long largest_height = 0;
            long wide_4k = 0;
            char list[600];
            size_t list_length = 0;
            list[0] = 0;
            for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
                CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                long w = (long)CGDisplayModeGetPixelWidth(mode);
                long h = (long)CGDisplayModeGetPixelHeight(mode);
                if (w * h > largest_width * largest_height) {
                    largest_width = w;
                    largest_height = h;
                }
                if (w >= 3840)
                    wide_4k++;
                // The strstr(list, "") test is always true, so the 16:9 list stays empty (a logging bug, left as is).
                if (w * 9 == h * 16 && list_length < sizeof list - 16 &&
                    !strstr(list, (snprintf(list + list_length, 0, ""), ""))) {
                    char size_text[24];
                    snprintf(size_text, sizeof size_text, " %ldx%ld", w, h);
                    if (!strstr(list, size_text))
                        list_length += (size_t)snprintf(list + list_length, sizeof list - list_length, "%s", size_text);
                }
            }
            fprintf(stderr,
                    "[cf] display modes: %ld from macOS (%s), largest %ldx%ld px, %ld at 3840+ wide; 16:9 sizes:%s\n",
                    modes ? (long)CFArrayGetCount(modes) : 0, modes_px() ? "reported in pixels" : "reported in points",
                    largest_width, largest_height, wide_4k, list);
        }
    }
    return modes;
}
static CFDictionaryRef mode_dict(CGDisplayModeRef m) {
    CFMutableDictionaryRef dict =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    long w = (long)(modes_px() ? CGDisplayModeGetPixelWidth(m) : CGDisplayModeGetWidth(m));
    long h = (long)(modes_px() ? CGDisplayModeGetPixelHeight(m) : CGDisplayModeGetHeight(m));
    long bits_per_pixel = 32;
    long io_flags = (long)CGDisplayModeGetIOFlags(m);
    long mode = (long)CGDisplayModeGetIODisplayModeID(m);
    double hz = CGDisplayModeGetRefreshRate(m);
    if (hz <= 0)
        hz = 60;
    CFNumberRef width_number = CFNumberCreate(NULL, kCFNumberLongType, &w);
    CFNumberRef height_number = CFNumberCreate(NULL, kCFNumberLongType, &h);
    CFNumberRef bits_number = CFNumberCreate(NULL, kCFNumberLongType, &bits_per_pixel);
    CFNumberRef rate_number = CFNumberCreate(NULL, kCFNumberDoubleType, &hz);
    CFNumberRef flags_number = CFNumberCreate(NULL, kCFNumberLongType, &io_flags);
    CFNumberRef mode_number = CFNumberCreate(NULL, kCFNumberLongType, &mode);
    CFDictionarySetValue(dict, CFSTR("Width"), width_number);
    CFDictionarySetValue(dict, CFSTR("Height"), height_number);
    CFDictionarySetValue(dict, CFSTR("BitsPerPixel"), bits_number);
    CFDictionarySetValue(dict, CFSTR("RefreshRate"), rate_number);
    CFDictionarySetValue(dict, CFSTR("IOFlags"), flags_number);
    CFDictionarySetValue(dict, CFSTR("Mode"), mode_number);
    CFDictionarySetValue(dict, CFSTR("UsableForDesktopGUI"),
                         CGDisplayModeIsUsableForDesktopGUI(m) ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(dict, CFSTR("kCGDisplayModeIsSafeForHardware"), kCFBooleanTrue);
    CFRelease(width_number);
    CFRelease(height_number);
    CFRelease(bits_number);
    CFRelease(rate_number);
    CFRelease(flags_number);
    CFRelease(mode_number);
    return dict;
}
void I__CGDisplayAvailableModes(CPU *c) {
    CFArrayRef modes = modes_copy_all(HDID(ARG(0)));   // legacy list: this is the one the game's resolution menu reads
    CFMutableArrayRef out = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
        CFDictionaryRef dict = mode_dict((CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i));
        CFArrayAppendValue(out, dict);
        CFRelease(dict);
    }
    {
        static int once;
        if (!once++) {
            long largest_width = 0;
            long largest_height = 0;
            for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
                CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                long w = (long)(modes_px() ? CGDisplayModeGetPixelWidth(mode) : CGDisplayModeGetWidth(mode));
                long h = (long)(modes_px() ? CGDisplayModeGetPixelHeight(mode) : CGDisplayModeGetHeight(mode));
                if (w * h > largest_width * largest_height) {
                    largest_width = w;
                    largest_height = h;
                }
            }
            fprintf(stderr, "[cf] CGDisplayAvailableModes: %ld modes reported to the game, largest %ldx%ld (%s)\n",
                    modes ? (long)CFArrayGetCount(modes) : 0, largest_width, largest_height,
                    modes_px() ? "pixels" : "points");
        }
    }
    if (modes)
        CFRelease(modes);
    RET(handle_for(out));
}
void I__CGDisplayCurrentMode(CPU *c) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(HDID(ARG(0)));
    if (!mode) {
        RET(0);
        return;
    }
    CFDictionaryRef dict = mode_dict(mode);
    CGDisplayModeRelease(mode);
    RET(handle_for(dict));
}
void I__CGDisplayBestModeForParameters(CPU *c) {   // (display, bpp, width, height, boolean_t *exactMatch)
    if (ARG(4))
        wr32(ARG(4), 0);
    I__CGDisplayCurrentMode(c);
}
// the port never changes the desktop resolution
void I__CGDisplaySwitchToMode(CPU *c) {
    static int reports;
    if (reports++ < 20)
        fprintf(stderr, "[cf] CGDisplaySwitchToMode(display %u, mode 0x%x) ignored\n", ARG(0), ARG(1));
    RET(0);
}
void I__CGDisplayIDToOpenGLDisplayMask(CPU *c) {
    RET(CGDisplayIDToOpenGLDisplayMask(HDID(ARG(0))));
}
void I__CGCaptureAllDisplays(CPU *c) {
    fprintf(stderr, "[cf] CGCaptureAllDisplays\n");
    fs_note("CGCaptureAllDisplays", 1);
    RET(0);
}
void I__CGReleaseAllDisplays(CPU *c) {
    fprintf(stderr, "[cf] CGReleaseAllDisplays\n");
    fs_note("CGReleaseAllDisplays", 0);
    RET(0);
}
void I__CGDisplayMoveCursorToPoint(CPU *c) {
    RET(0);
}

// CFArrayReplaceValues(array, CFRange{loc,len}, const void **newValues, CFIndex newCount)
void I__CFArrayReplaceValues(CPU *c) {
    CFIndex count = (CFIndex)(int32_t)ARG(4);
    const void **values = count > 0 ? calloc((size_t)count, sizeof *values) : NULL;
    for (CFIndex i = 0; i < count; i++)
        values[i] = cf(rd32(ARG(3) + 4 * (uint32_t)i));
    CFArrayReplaceValues((CFMutableArrayRef)cf(ARG(0)), CFRangeMake((CFIndex)(int32_t)ARG(1), (CFIndex)(int32_t)ARG(2)),
                         values, count);
    free(values);
}
// CFArraySortValues(array, CFRange, CFComparatorFunction (guest), void *context)
typedef struct {
    CPU *c;
    uint32_t fn;   // the guest comparator
    uint32_t ctx;   // its context argument
} SortCtx;
static CFComparisonResult guest_cmp(const void *a, const void *b, void *context) {
    SortCtx *sort = context;
    uint32_t args[3] = { handle_for(CFRetain(a)), handle_for(CFRetain(b)), sort->ctx };
    return (CFComparisonResult)(int32_t)guest_call(sort->c, sort->fn, 3, args);
}
void I__CFArraySortValues(CPU *c) {
    SortCtx sort = { c, ARG(3), ARG(4) };
    CFArraySortValues((CFMutableArrayRef)cf(ARG(0)), CFRangeMake((CFIndex)(int32_t)ARG(1), (CFIndex)(int32_t)ARG(2)),
                      guest_cmp, &sort);
}

// ---------- Bink: see bink.c ----------

// ---- added for BioShock Infinite: core CoreFoundation surface used by the Aspyr wrapper ----
// Objects are host CF objects reached through guest handles (handle_for / cf above). CFRange and CFIndex are 32-bit in
// the guest, so a CFRange argument arrives as two stack words (loc, len) and a returned CFRange comes back in eax:edx.
#define CFR(a) CFRangeMake((CFIndex)(int32_t)ARG(a), (CFIndex)(int32_t)ARG((a) + 1))
void I__CFRetain(CPU *c) {
    cf_retain_h(ARG(0));
    RET(ARG(0));
}
void I__CFMakeCollectable(CPU *c) {
    RET(ARG(0));
}
void I__CFAllocatorGetDefault(CPU *c) {
    RET(0);
}
void I__CFGetTypeID(CPU *c) {
    CFTypeRef object = cf(ARG(0));
    RET(object ? (uint32_t)CFGetTypeID(object) : 0);
}
void I__CFStringGetTypeID(CPU *c) {
    RET((uint32_t)CFStringGetTypeID());
}
void I__CFArrayGetTypeID(CPU *c) {
    RET((uint32_t)CFArrayGetTypeID());
}
void I__CFDictionaryGetTypeID(CPU *c) {
    RET((uint32_t)CFDictionaryGetTypeID());
}
void I__CFNumberGetTypeID(CPU *c) {
    RET((uint32_t)CFNumberGetTypeID());
}
void I__CFDataGetTypeID(CPU *c) {
    RET((uint32_t)CFDataGetTypeID());
}

void I__CFStringCreateWithCString(CPU *c) {
    RET(handle_for(CFStringCreateWithCString(NULL, ARG(1) ? S(ARG(1)) : "", (CFStringEncoding)ARG(2))));
}
void I__CFStringCreateWithCharacters(CPU *c) {
    RET(handle_for(CFStringCreateWithCharacters(NULL, (const UniChar *)S(ARG(1)), (CFIndex)ARG(2))));
}
void I__CFStringCreateWithBytes(CPU *c) {   // (alloc, bytes, numBytes, encoding, isExternalRepresentation)
    RET(handle_for(CFStringCreateWithBytes(NULL, (const UInt8 *)S(ARG(1)), (CFIndex)ARG(2), (CFStringEncoding)ARG(3),
                                           (Boolean)(ARG(4) & 0xFF))));
}
void I__CFStringCreateCopy(CPU *c) {
    RET(handle_for(CFStringCreateCopy(NULL, (CFStringRef)cf(ARG(1)))));
}
void I__CFStringCreateMutableCopy(CPU *c) {
    RET(handle_for(CFStringCreateMutableCopy(NULL, (CFIndex)ARG(1), (CFStringRef)cf(ARG(2)))));
}
void I__CFStringGetLength(CPU *c) {
    CFTypeRef object = cf(ARG(0));
    RET(object ? (uint32_t)CFStringGetLength((CFStringRef)object) : 0);
}
void I__CFStringGetCharacters(CPU *c) {   // (str, CFRange, UniChar *buffer)
    // Old CoreFoundation clamped an over-long range; modern macOS throws an NSException for it (the game asks for
    // len+1 chars, expecting the terminator). Clamp to the string and zero-fill the rest.
    CFStringRef str = (CFStringRef)cf(ARG(0));
    CFRange range = CFR(1);
    CFIndex len = CFStringGetLength(str);
    UniChar *buf = (UniChar *)S(ARG(3));
    CFIndex avail =
        range.location >= len ? 0 : (range.location + range.length > len ? len - range.location : range.length);
    if (avail > 0)
        CFStringGetCharacters(str, CFRangeMake(range.location, avail), buf);
    for (CFIndex i = (avail > 0 ? avail : 0); i < range.length; i++)
        buf[i] = 0;
}
// (str, CFRange, enc, lossByte, isExternalRep, buffer, maxBufLen, CFIndex *usedBufLen)
void I__CFStringGetBytes(CPU *c) {
    CFIndex used = 0;
    CFIndex converted =
        CFStringGetBytes((CFStringRef)cf(ARG(0)), CFR(1), (CFStringEncoding)ARG(3), (UInt8)(ARG(4) & 0xFF),
                         (Boolean)(ARG(5) & 0xFF), ARG(6) ? (UInt8 *)S(ARG(6)) : NULL, (CFIndex)ARG(7), &used);
    if (ARG(8))
        wr32(ARG(8), (uint32_t)used);
    RET(converted);
}
void I__CFStringGetMaximumSizeForEncoding(CPU *c) {
    RET((uint32_t)CFStringGetMaximumSizeForEncoding((CFIndex)ARG(0), (CFStringEncoding)ARG(1)));
}
void I__CFStringGetSystemEncoding(CPU *c) {
    RET(kCFStringEncodingMacRoman);
}
void I__CFStringGetIntValue(CPU *c) {
    RET((uint32_t)CFStringGetIntValue((CFStringRef)cf(ARG(0))));
}
void I__CFStringCompare(CPU *c) {
    RET((uint32_t)CFStringCompare((CFStringRef)cf(ARG(0)), (CFStringRef)cf(ARG(1)), (CFStringCompareFlags)ARG(2)));
}
void I__CFStringFind(CPU *c) {   // returns CFRange by value in eax:edx
    CFRange found = CFStringFind((CFStringRef)cf(ARG(0)), (CFStringRef)cf(ARG(1)), (CFStringCompareFlags)ARG(2));
    c->eax = (uint32_t)found.location;
    c->edx = (uint32_t)found.length;
}
void I__CFStringAppend(CPU *c) {
    CFStringAppend((CFMutableStringRef)cf(ARG(0)), (CFStringRef)cf(ARG(1)));
}
void I__CFStringReplace(CPU *c) {
    CFStringReplace((CFMutableStringRef)cf(ARG(0)), CFR(1), (CFStringRef)cf(ARG(3)));
}
void I__CFStringTrimWhitespace(CPU *c) {
    CFStringTrimWhitespace((CFMutableStringRef)cf(ARG(0)));
}

void I__CFNumberCreate(CPU *c) {   // (alloc, type, const void *value); guest long is 32-bit
    CFNumberType type = (CFNumberType)ARG(1);
    uint32_t value_addr = ARG(2);
    if (type == kCFNumberLongType || type == kCFNumberSInt32Type || type == kCFNumberIntType ||
        type == kCFNumberCFIndexType || type == kCFNumberNSIntegerType) {
        int32_t v = (int32_t)rd32(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberSInt32Type, &v)));
    } else if (type == kCFNumberSInt64Type || type == kCFNumberLongLongType) {
        int64_t v = (int64_t)rd64(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberSInt64Type, &v)));
    } else if (type == kCFNumberFloatType || type == kCFNumberFloat32Type) {
        float v = rdf(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberFloat32Type, &v)));
    } else if (type == kCFNumberDoubleType || type == kCFNumberFloat64Type) {
        double v = rdd(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberFloat64Type, &v)));
    } else if (type == kCFNumberSInt8Type || type == kCFNumberCharType) {
        int8_t v = (int8_t)rd8(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberSInt8Type, &v)));
    } else if (type == kCFNumberSInt16Type || type == kCFNumberShortType) {
        int16_t v = (int16_t)rd16(value_addr);
        RET(handle_for(CFNumberCreate(NULL, kCFNumberSInt16Type, &v)));
    } else {
        fprintf(stderr, "[cf] CFNumberCreate: unsupported type %d\n", (int)type);
        RET(0);
    }
}
void I__CFDataCreate(CPU *c) {
    RET(handle_for(CFDataCreate(NULL, (const UInt8 *)S(ARG(1)), (CFIndex)ARG(2))));
}
void I__CFDataGetLength(CPU *c) {
    CFTypeRef object = cf(ARG(0));
    RET(object ? (uint32_t)CFDataGetLength((CFDataRef)object) : 0);
}

void I__CFArrayCreate(CPU *c) {   // (alloc, const void **values (guest handles), count, callbacks)
    CFIndex count = (CFIndex)ARG(2);
    CFTypeRef *values = malloc((count ? count : 1) * sizeof *values);
    for (CFIndex i = 0; i < count; i++)
        values[i] = cf(rd32(ARG(1) + 4 * (uint32_t)i));
    CFArrayRef array = CFArrayCreate(NULL, (const void **)values, count, &kCFTypeArrayCallBacks);
    free(values);
    RET(handle_for(array));
}
void I__CFArraySetValueAtIndex(CPU *c) {
    CFArraySetValueAtIndex((CFMutableArrayRef)cf(ARG(0)), (CFIndex)ARG(1), cf(ARG(2)));
}
void I__CFDictionaryCreate(CPU *c) {   // (alloc, keys**, values**, count, keyCallbacks, valueCallbacks)
    CFIndex count = (CFIndex)ARG(3);
    CFTypeRef *keys = malloc((count ? count : 1) * sizeof *keys);
    CFTypeRef *values = malloc((count ? count : 1) * sizeof *values);
    for (CFIndex i = 0; i < count; i++) {
        keys[i] = cf(rd32(ARG(1) + 4 * (uint32_t)i));
        values[i] = cf(rd32(ARG(2) + 4 * (uint32_t)i));
    }
    CFDictionaryRef dict = CFDictionaryCreate(NULL, (const void **)keys, (const void **)values, count,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    free(keys);
    free(values);
    RET(handle_for(dict));
}
void I__CFDictionaryAddValue(CPU *c) {
    CFDictionaryAddValue((CFMutableDictionaryRef)cf(ARG(0)), cf(ARG(1)), cf(ARG(2)));
}
void I__CFDictionaryGetCount(CPU *c) {
    if (null_dict(c, "CFDictionaryGetCount")) {
        RET(0);
        return;
    }
    RET((uint32_t)CFDictionaryGetCount((CFDictionaryRef)cf(ARG(0))));
}
void I__CFDictionaryGetValueIfPresent(CPU *c) {   // (dict, key, const void **value)
    const void *value = NULL;
    Boolean ok = CFDictionaryGetValueIfPresent((CFDictionaryRef)cf(ARG(0)), cf(ARG(1)), &value);
    if (ok && ARG(2))
        wr32(ARG(2), value ? handle_for(CFRetain(value)) : 0);
    RET(ok);
}
// ---- end additions ----

// ---------- CoreGraphics display/mouse batch (BioShock Infinite) ----------
// Simple answers (single display, no mirroring, never captured); untested at runtime.
void I__CGDisplayIsInMirrorSet(CPU *c) {
    RET(0);
}
void I__CGDisplayIsCaptured(CPU *c) {
    RET(0);
}
void I__CGDisplayIOServicePort(CPU *c) {
    RET(0);
}
void I__CGDisplayRegisterReconfigurationCallback(CPU *c) {
    RET(0);
}
void I__CGDisplayRemoveReconfigurationCallback(CPU *c) {
    RET(0);
}
// (seconds(double: 2 words)? -> token*)
void I__CGAcquireDisplayFadeReservation(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), 1);
    RET(0);
}
void I__CGReleaseDisplayFadeReservation(CPU *c) {
    RET(0);
}
void I__CGDisplayFade(CPU *c) {
    RET(0);
}
void I__CGCursorIsVisible(CPU *c) {
    RET(1);
}
volatile int rt_mouse_detached;   // read by the host: while set, it keeps the pointer inside the game window
void I__CGAssociateMouseAndMouseCursorPosition(CPU *c) {   // false while the game uses the mouse for looking
    static int last = -1;
    int on = ARG(0) & 1;
    rt_mouse_detached = !on;
    if (on != last) {
        fprintf(stderr, "[mouse] cursor %s\n", on ? "follows the mouse" : "detached (mouse look)");
        last = on;
    }
    RET(host_mouse_follow(on));
}
void I__CGWarpMouseCursorPosition(CPU *c) {
    RET(host_mouse_warp(ARGF(0), ARGF(1)));
}
void I__CGSetLocalEventsSuppressionInterval(CPU *c) {
    RET(0);
}
void I__CGGetDisplayTransferByTable(CPU *c) {   // kCGErrorFailure: no gamma tables
    RET(1001);
}
void I__CGSetDisplayTransferByTable(CPU *c) {
    RET(1001);
}
// 32-bit CGRect = 4 floats, returned through a hidden pointer that the callee pops.
void I__CGDisplayBounds(CPU *c) {
    uint32_t out = ARG(0);
    CGRect bounds = CGDisplayBounds(HDID(ARG(1)));
    // the game caps its resolution list at the desktop size it reads here; report pixels, not points
    if (modes_px()) {
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(HDID(ARG(1)));
        if (mode) {
            double scale = bounds.size.width > 0 ? (double)CGDisplayModeGetPixelWidth(mode) / bounds.size.width : 1;
            CGDisplayModeRelease(mode);
            if (scale > 1.01) {
                bounds.origin.x *= scale;
                bounds.origin.y *= scale;
                bounds.size.width *= scale;
                bounds.size.height *= scale;
            }
            static int once;
            if (!once++)
                fprintf(stderr, "[cf] CGDisplayBounds: reporting %gx%g (pixel scale %.2f)\n", bounds.size.width,
                        bounds.size.height, scale);
        }
    }
    float rect[4] = { (float)bounds.origin.x, (float)bounds.origin.y, (float)bounds.size.width,
                      (float)bounds.size.height };
    memcpy(G2H(out), rect, 16);
    c->esp += 4;
    RET(out);
}
static void display_list(CPU *c) {   // (maxDisplays, CGDirectDisplayID *ids, uint32_t *count)
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    uint32_t max = ARG(0);
    if (max > 16)
        max = 16;
    CGGetActiveDisplayList(max, ids, &count);
    if (ARG(1))
        for (uint32_t i = 0; i < count; i++)
            wr32(ARG(1) + 4 * i, GDID(ids[i]));
    if (ARG(2))
        wr32(ARG(2), count);
    RET(0);
}
void I__CGGetActiveDisplayList(CPU *c) {
    display_list(c);
}
void I__CGGetOnlineDisplayList(CPU *c) {
    display_list(c);
}
void I__CGGetDisplaysWithOpenGLDisplayMask(CPU *c) {   // (mask, maxDisplays, ids*, count*)
    CGDirectDisplayID id = CGMainDisplayID();
    if (ARG(2))
        wr32(ARG(2), GDID(id));
    if (ARG(3))
        wr32(ARG(3), 1);
    RET(0);
}
// (display, bpp, w, h, refresh(double), boolean_t *exact)
void I__CGDisplayBestModeForParametersAndRefreshRate(CPU *c) {
    if (ARG(6))
        wr32(ARG(6), 0);
    I__CGDisplayCurrentMode(c);
}

// ---------- CFPreferences getters, CFBundle, CFURL (BioShock Infinite) ----------
// Untested at runtime. The "main bundle" is the user's real BioShock3.app (found via host_resources_dir()),
// not our recomp executable, so Info.plist keys and Resources lookups behave like the original.
void I__CFPreferencesGetAppIntegerValue(CPU *c) {   // (key, appID, Boolean *validFormat) -> CFIndex
    Boolean ok = false;
    CFIndex v = CFPreferencesGetAppIntegerValue((CFStringRef)cf(ARG(0)), app_id(), &ok);
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = ok;
    RET((uint32_t)v);
}
void I__CFPreferencesGetAppBooleanValue(CPU *c) {
    Boolean ok = false;
    Boolean v = CFPreferencesGetAppBooleanValue((CFStringRef)cf(ARG(0)), app_id(), &ok);
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = ok;
    RET(v ? 1 : 0);
}
static CFBundleRef game_bundle(void) {
    static CFBundleRef bundle;
    if (!bundle) {
        char path[2048];
        snprintf(path, sizeof path, "%s", host_resources_dir());
        char *resources = strstr(path, "/Contents/Resources");
        if (resources)
            *resources = 0;
        CFStringRef path_string = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
        CFURLRef url = CFURLCreateWithFileSystemPath(NULL, path_string, kCFURLPOSIXPathStyle, true);
        bundle = CFBundleCreate(NULL, url);
        CFRelease(url);
        CFRelease(path_string);
    }
    return bundle;
}
static uint32_t hret(CFTypeRef object) {   // for "Get" (unretained) results
    if (object)
        CFRetain(object);
    return handle_for(object);
}
void I__CFBundleGetMainBundle(CPU *c) {
    RET(hret(game_bundle()));
}
void I__CFBundleCreate(CPU *c) {   // (alloc, url): we only ever have the one bundle
    RET(hret(game_bundle()));
}
void I__CFBundleCopyBundleURL(CPU *c) {
    RET(handle_for(CFBundleCopyBundleURL(game_bundle())));
}
void I__CFBundleCopyResourcesDirectoryURL(CPU *c) {
    RET(handle_for(CFBundleCopyResourcesDirectoryURL(game_bundle())));
}
void I__CFBundleGetIdentifier(CPU *c) {
    RET(hret(CFBundleGetIdentifier(game_bundle())));
}
void I__CFBundleGetDevelopmentRegion(CPU *c) {
    RET(hret(CFBundleGetDevelopmentRegion(game_bundle())));
}
void I__CFBundleGetValueForInfoDictionaryKey(CPU *c) {
    RET(hret(CFBundleGetValueForInfoDictionaryKey(game_bundle(), (CFStringRef)cf(ARG(1)))));
}
void I__CFBundleCopyResourceURL(CPU *c) {   // (bundle, name, type, subDirName)
    RET(handle_for(CFBundleCopyResourceURL(game_bundle(), (CFStringRef)cf(ARG(1)), (CFStringRef)cf(ARG(2)),
                                           (CFStringRef)cf(ARG(3)))));
}
void I__CFURLCopyFileSystemPath(CPU *c) {
    RET(handle_for(CFURLCopyFileSystemPath((CFURLRef)cf(ARG(0)), (CFURLPathStyle)ARG(1))));
}
void I__CFURLGetFileSystemRepresentation(CPU *c) {   // (url, Boolean resolveAgainstBase, UInt8 *buf, CFIndex maxLen)
    RET(CFURLGetFileSystemRepresentation((CFURLRef)cf(ARG(0)), (ARG(1) & 0xFF) != 0, (UInt8 *)G2H(ARG(2)),
                                         (CFIndex)ARG(3))
            ? 1
            : 0);
}
void I__CFURLCreateWithFileSystemPath(CPU *c) {   // (alloc, path, style, isDirectory)
    RET(handle_for(
        CFURLCreateWithFileSystemPath(NULL, (CFStringRef)cf(ARG(1)), (CFURLPathStyle)ARG(2), (ARG(3) & 0xFF) != 0)));
}
void I__CFURLCreateWithString(CPU *c) {
    RET(handle_for(CFURLCreateWithString(NULL, (CFStringRef)cf(ARG(1)), (CFURLRef)cf(ARG(2)))));
}
void I__CFURLCreateCopyAppendingPathComponent(CPU *c) {   // (alloc, url, component, isDirectory)
    RET(handle_for(CFURLCreateCopyAppendingPathComponent(NULL, (CFURLRef)cf(ARG(1)), (CFStringRef)cf(ARG(2)),
                                                         (ARG(3) & 0xFF) != 0)));
}
void I__CFURLCreateCopyDeletingLastPathComponent(CPU *c) {
    RET(handle_for(CFURLCreateCopyDeletingLastPathComponent(NULL, (CFURLRef)cf(ARG(1)))));
}
void I__CFURLGetString(CPU *c) {
    RET(hret(CFURLGetString((CFURLRef)cf(ARG(0)))));
}

// ---------- CGRect helpers (32-bit CGRect = 4 floats; by-value args are 4 stack words, results via hidden ptr)
// Untested at runtime.
typedef struct {
    float x;
    float y;
    float w;
    float h;
} R32;
static R32 rarg(CPU *c, int slot) {
    R32 rect = { ARGF(slot), ARGF(slot + 1), ARGF(slot + 2), ARGF(slot + 3) };
    return rect;
}
static R32 rstd(R32 rect) {
    if (rect.w < 0) {
        rect.x += rect.w;
        rect.w = -rect.w;
    }
    if (rect.h < 0) {
        rect.y += rect.h;
        rect.h = -rect.h;
    }
    return rect;
}
static void rret(CPU *c, R32 rect) {
    uint32_t out = ARG(0);
    memcpy(G2H(out), &rect, 16);
    c->esp += 4;
    RET(out);
}
void I__CGRectGetMinX(CPU *c) {
    R32 rect = rstd(rarg(c, 0));
    FPUSH(rect.x);
}
void I__CGRectGetMaxX(CPU *c) {
    R32 rect = rstd(rarg(c, 0));
    FPUSH(rect.x + rect.w);
}
void I__CGRectGetMinY(CPU *c) {
    R32 rect = rstd(rarg(c, 0));
    FPUSH(rect.y);
}
void I__CGRectGetMaxY(CPU *c) {
    R32 rect = rstd(rarg(c, 0));
    FPUSH(rect.y + rect.h);
}
void I__CGRectContainsPoint(CPU *c) {   // (rect, point)
    R32 rect = rstd(rarg(c, 0));
    float point_x = ARGF(4);
    float point_y = ARGF(5);
    RET((point_x >= rect.x && point_x < rect.x + rect.w && point_y >= rect.y && point_y < rect.y + rect.h) ? 1 : 0);
}
void I__CGRectContainsRect(CPU *c) {
    R32 outer = rstd(rarg(c, 0));
    R32 inner = rstd(rarg(c, 4));
    RET((inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
         inner.y + inner.h <= outer.y + outer.h)
            ? 1
            : 0);
}
void I__CGRectUnion(CPU *c) {   // (hidden ret, r1, r2)
    R32 first = rstd(rarg(c, 1));
    R32 second = rstd(rarg(c, 5));
    float x0 = first.x < second.x ? first.x : second.x;
    float y0 = first.y < second.y ? first.y : second.y;
    float x1 = first.x + first.w > second.x + second.w ? first.x + first.w : second.x + second.w;
    float y1 = first.y + first.h > second.y + second.h ? first.y + first.h : second.y + second.h;
    R32 rect = { x0, y0, x1 - x0, y1 - y0 };
    rret(c, rect);
}
void I__CGRectInset(CPU *c) {   // (hidden ret, rect, dx, dy)
    R32 rect = rstd(rarg(c, 1));
    float dx = ARGF(5);
    float dy = ARGF(6);
    rect.x += dx;
    rect.y += dy;
    rect.w -= 2 * dx;
    rect.h -= 2 * dy;
    rret(c, rect);
}
void I__CGRectOffset(CPU *c) {   // (hidden ret, rect, dx, dy)
    R32 rect = rarg(c, 1);
    rect.x += ARGF(5);
    rect.y += ARGF(6);
    rret(c, rect);
}

// ---------- Carbon window / process / time / event-target fakes (BioShock Infinite) ----------
// Untested. The host (host.m) owns the real window and GL view; these only give the engine believable answers.
// Input is NOT delivered through Carbon events here: it will come through the game32_* hooks.
#include <time.h>
#include <sys/time.h>
#define FAKE_WINDOW 0x7100u
#define FAKE_TARGET 0x7200u
#define FAKE_QUEUE 0x7300u
// Installed Carbon handlers (see SendEventToEventTarget)
typedef struct {
    uint32_t target;
    uint32_t handler;
    uint32_t user;
    uint32_t type_count;
    uint32_t types[32][2];   // { event class, event kind }
} CHandler;
static CHandler chand[32];
static int nchand;
static int16_t g_win_rect[4];   // top, left, bottom, right (Carbon Rect order, int16)
static void win_rect_default(void) {
    if (!g_win_rect[3]) {
        g_win_rect[2] = (int16_t)rt32_game.height;
        g_win_rect[3] = (int16_t)rt32_game.width;
    }
}
void I__GetMBarHeight(CPU *c) {
    RET(0);
}
void I__IsMenuBarVisible(CPU *c) {
    RET(1);
}
void I__ShowMenuBar(CPU *c) {
    RET(0);
}
void I__HideMenuBar(CPU *c) {
    RET(0);
}
void I__TickCount(CPU *c) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    RET((uint32_t)(now.tv_sec * 60 + now.tv_nsec / 16666667));
}
void I__GetDateTime(CPU *c) {
    if (ARG(0))
        wr32(ARG(0), (uint32_t)(time(NULL) + 2082844800u));
}
void I__UpdateSystemActivity(CPU *c) {
    RET(0);
}
void I__GetCurrentProcess(CPU *c) {   // kCurrentProcess
    if (ARG(0)) {
        wr32(ARG(0), 0);
        wr32(ARG(0) + 4, 2);
    }
    RET(0);
}
void I__GetFrontProcess(CPU *c) {
    if (ARG(0)) {
        wr32(ARG(0), 0);
        wr32(ARG(0) + 4, 2);
    }
    RET(0);
}
void I__SetFrontProcess(CPU *c) {
    RET(0);
}
void I__GetProcessPID(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), (uint32_t)getpid());
    RET(0);
}
// Polled mouse state from the host window (engine coordinates, top-left origin; buttons 1 left, 2 right, 4 middle)
static volatile float mouse_lx;
static volatile float mouse_ly;
static volatile uint32_t mouse_buttons;
void rt_mouse_state(float lx, float ly, uint32_t buttons) {
    mouse_lx = lx;
    mouse_ly = ly;
    mouse_buttons = buttons;
}
void I__GetGlobalMouse(CPU *c) {   // (Point *out): QuickDraw Point {v, h} in global coordinates
    win_rect_default();
    if (ARG(0)) {
        wr16(ARG(0), (uint16_t)(int16_t)(g_win_rect[0] + (int)mouse_ly));
        wr16(ARG(0) + 2, (uint16_t)(int16_t)(g_win_rect[1] + (int)mouse_lx));
    }
}
// classic KeyMap: bit (code & 7) of byte (code >> 3), by macOS virtual key code
static volatile uint8_t host_keymap[16];
void I__GetKeys(CPU *c) {
    if (ARG(0)) {
        uint8_t keys[16];
        for (int i = 0; i < 16; i++)
            keys[i] = host_keymap[i];
        memcpy(G2H(ARG(0)), keys, 16);
    }
}
void I__GetCurrentButtonState(CPU *c) {
    RET(0);
}
void I__GetCurrentEventButtonState(CPU *c) {
    RET(mouse_buttons);
}
void I__LMGetKbdType(CPU *c) {
    RET(40);
}
void I__LMGetKeyThresh(CPU *c) {
    RET(15);
}
void I__LMGetKeyRepThresh(CPU *c) {
    RET(4);
}
void I__GetCurrentEventTime(CPU *c) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    FPUSH((double)now.tv_sec + now.tv_nsec / 1e9);
}
void I__GetEventTime(CPU *c) {
    I__GetCurrentEventTime(c);
}
void I__GetApplicationEventTarget(CPU *c) {
    RET(FAKE_TARGET);
}
void I__GetEventDispatcherTarget(CPU *c) {
    RET(FAKE_TARGET + 1);
}
void I__GetWindowEventTarget(CPU *c) {
    RET(FAKE_TARGET + 2);
}
void I__GetControlEventTarget(CPU *c) {
    RET(FAKE_TARGET + 3);
}
void I__GetMainEventQueue(CPU *c) {
    RET(FAKE_QUEUE);
}
void I__GetCurrentEventQueue(CPU *c) {
    RET(FAKE_QUEUE);
}
void I__GetCurrentEventLoop(CPU *c) {
    RET(FAKE_QUEUE + 1);
}
// (target, handler, numTypes, typeList, userData, EventHandlerRef *out); recorded in chand for SendEventToEventTarget
void I__InstallEventHandler(CPU *c) {
    fprintf(stderr, "[carbon] InstallEventHandler(target 0x%x, handler %s, user 0x%x):", ARG(0), rt_func_name(ARG(1)),
            ARG(4));
    for (uint32_t i = 0; i < ARG(2) && i < 32; i++) {
        uint32_t event_class = rd32(ARG(3) + 8 * i);
        uint32_t kind = rd32(ARG(3) + 8 * i + 4);
        fprintf(stderr, " %c%c%c%c/%u", event_class >> 24, (event_class >> 16) & 255, (event_class >> 8) & 255,
                event_class & 255, kind);
    }
    fprintf(stderr, "\n");
    if (nchand < 32) {
        CHandler *h = &chand[nchand++];
        h->target = ARG(0);
        h->handler = ARG(1);
        h->user = ARG(4);
        h->type_count = ARG(2) < 32 ? ARG(2) : 32;
        for (uint32_t i = 0; i < h->type_count; i++) {
            h->types[i][0] = rd32(ARG(3) + 8 * i);
            h->types[i][1] = rd32(ARG(3) + 8 * i + 4);
        }
    }
    if (ARG(5))
        wr32(ARG(5), 0x7400u + (uint32_t)nchand);
    RET(0);
}
void I__RemoveEventHandler(CPU *c) {
    RET(0);
}
void I__RemoveEventLoopTimer(CPU *c) {
    RET(0);
}
void I__CreateNewWindow(CPU *c) {   // (class, attributes, const Rect *bounds, WindowRef *out)
    if (ARG(2))
        memcpy(g_win_rect, G2H(ARG(2)), 8);
    win_rect_default();
    if (ARG(3))
        wr32(ARG(3), FAKE_WINDOW);
    RET(0);
}
void I__DisposeWindow(CPU *c) {
}
void I__ShowWindow(CPU *c) {
}
void I__HideWindow(CPU *c) {
}
void I__SelectWindow(CPU *c) {
}
void I__SendBehind(CPU *c) {
}
void I__IsWindowVisible(CPU *c) {
    RET(1);
}
void I__IsWindowActive(CPU *c) {
    RET(1);
}
void I__IsWindowCollapsed(CPU *c) {
    RET(0);
}
void I__GetWindowBounds(CPU *c) {   // (window, region, Rect *out)
    win_rect_default();
    if (ARG(2))
        memcpy(G2H(ARG(2)), g_win_rect, 8);
    RET(0);
}
void I__SetWindowBounds(CPU *c) {
    if (ARG(2)) {
        memcpy(g_win_rect, G2H(ARG(2)), 8);
        static int reports;
        if (reports++ < 20) {
            int16_t rect[4];
            memcpy(rect, G2H(ARG(2)), 8);
            fprintf(stderr, "[cf] SetWindowBounds: top %d left %d bottom %d right %d\n", rect[0], rect[1], rect[2],
                    rect[3]);
        }
        // in Fullscreen the wrapper puts the window at 0,0 (after CGDisplaySwitchToMode); windowed windows are centred
        {
            int16_t rect[4];   // top, left, bottom, right
            memcpy(rect, G2H(ARG(2)), 8);
            if (rect[2] > rect[0] && rect[3] > rect[1])
                fs_note("SetWindowBounds", rect[0] == 0 && rect[1] == 0);
        }
    }
    RET(0);
}
void I__SetWindowTitleWithCFString(CPU *c) {
    RET(0);
}
// Window properties: games store their own per-window data here (BioShock Infinite keeps its Win32-style
// window handle under tag 'HWND', and maps Carbon events back to that handle).
typedef struct {
    uint32_t win;
    uint32_t creator;
    uint32_t tag;
    uint32_t size;
    uint8_t data[64];
} WinProp;
static WinProp wprops[64];
static int nwprops;
static WinProp *wprop(uint32_t win, uint32_t creator, uint32_t tag, int create) {
    for (int i = 0; i < nwprops; i++)
        if (wprops[i].win == win && wprops[i].creator == creator && wprops[i].tag == tag)
            return &wprops[i];
    if (!create || nwprops >= 64)
        return NULL;
    WinProp *prop = &wprops[nwprops++];
    prop->win = win;
    prop->creator = creator;
    prop->tag = tag;
    prop->size = 0;
    return prop;
}
void I__SetWindowProperty(CPU *c) {   // (window, creator, tag, size, const void *data)
    WinProp *prop = wprop(ARG(0), ARG(1), ARG(2), 1);
    uint32_t size = ARG(3) > 64 ? 64 : ARG(3);
    if (!prop) {
        RET((uint32_t)-108);
        return;
    }
    prop->size = size;
    if (ARG(4))
        memcpy(prop->data, G2H(ARG(4)), size);
    fprintf(stderr, "[carbon] SetWindowProperty(win 0x%x, '%c%c%c%c', size %u, first word 0x%x)\n", ARG(0),
            ARG(2) >> 24, (ARG(2) >> 16) & 255, (ARG(2) >> 8) & 255, ARG(2) & 255, size,
            size >= 4 ? *(uint32_t *)prop->data : 0);
    RET(0);
}
void I__GetWindowProperty(CPU *c) {   // (window, creator, tag, bufferSize, ByteCount *actualSize, void *out)
    WinProp *prop = wprop(ARG(0), ARG(1), ARG(2), 0);
    if (!prop) {   // errWindowPropertyNotFound
        RET((uint32_t)-5604);
        return;
    }
    uint32_t size = prop->size < ARG(3) ? prop->size : ARG(3);
    if (ARG(5))
        memcpy(G2H(ARG(5)), prop->data, size);
    if (ARG(4))
        wr32(ARG(4), prop->size);
    RET(0);
}
void I__SetWindowActivationScope(CPU *c) {
    RET(0);
}
void I__SetWindowContentColor(CPU *c) {
    RET(0);
}
void I__SetWindowModified(CPU *c) {
    RET(0);
}
void I__SetWindowProxyCreatorAndType(CPU *c) {
    RET(0);
}

// ---------- FSRef (legacy file references) on top of POSIX paths ----------
// Untested. An FSRef is 80 opaque bytes in the guest; we store {magic, index into a path table}.
#include <sys/stat.h>
#define NFSPATH 8192
static char *fspaths[NFSPATH];
static int nfspaths = 1;
// The table is shared by every guest thread. Without the lock, two threads making FSRefs at once could see the count
// grow before the new slot was filled and compare against a NULL path (a crash at address 0 at startup, when the
// rendering thread and the game thread both open files).
static pthread_mutex_t fslock = PTHREAD_MUTEX_INITIALIZER;
#define FSREF_MAGIC 0x46535246u   // 'FSRF'
#define FSREF_MAGIC_FIELD 0
#define FSREF_INDEX 4
#define FSREF_SIZE 80
static void fsref_set(uint32_t addr, const char *path) {
    int i = 0;
    pthread_mutex_lock(&fslock);
    for (int k = 1; k < nfspaths; k++)
        if (!strcmp(fspaths[k], path)) {
            i = k;
            break;
        }
    if (!i) {
        if (nfspaths >= NFSPATH) {
            fprintf(stderr, "[fs] FSRef table full\n");
            abort();
        }
        i = nfspaths;
        fspaths[i] = strdup(path);
        nfspaths = i + 1;
    }
    pthread_mutex_unlock(&fslock);
    memset(G2H(addr), 0, FSREF_SIZE);
    wr32(addr + FSREF_MAGIC_FIELD, FSREF_MAGIC);
    wr32(addr + FSREF_INDEX, (uint32_t)i);
}
static const char *fsref_path(uint32_t addr) {
    if (!addr || rd32(addr + FSREF_MAGIC_FIELD) != FSREF_MAGIC)
        return NULL;
    uint32_t i = rd32(addr + FSREF_INDEX);
    pthread_mutex_lock(&fslock);
    const char *path = (i > 0 && i < (uint32_t)nfspaths) ? fspaths[i] : NULL;
    pthread_mutex_unlock(&fslock);
    return path;   // never freed, so safe to use after unlocking
}
static void mkdirs(const char *path) {
    char partial[2048];
    snprintf(partial, sizeof partial, "%s", path);
    for (char *cursor = partial + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(partial, 0755);
            *cursor = '/';
        }
    mkdir(partial, 0755);
}
void I__FSFindFolder(CPU *c) {   // (short vRefNum, OSType folderType, Boolean createFolder, FSRef *out)
    uint32_t folder_type = ARG(1);
    int create = (ARG(2) & 0xFF) != 0;
    const char *home = getenv("HOME");
    if (!home)
        home = "/tmp";
    char path[2048];
    switch (folder_type) {
    case 0x61737570:
        snprintf(path, sizeof path, "%s/Library/Application Support", home);
        break;   // 'asup'
    case 0x70726566:
        snprintf(path, sizeof path, "%s/Library/Preferences", home);
        break;   // 'pref'
    case 0x646F6373:
        snprintf(path, sizeof path, "%s/Documents", home);
        break;   // 'docs'
    case 0x64657368:
        snprintf(path, sizeof path, "%s/Desktop", home);
        break;   // 'desk'
    case 0x63616368:
        snprintf(path, sizeof path, "%s/Library/Caches", home);
        break;   // 'cach'
    case 0x6672616D:
        snprintf(path, sizeof path, "/System/Library/Frameworks");
        break;   // 'fram'
    case 0x74656D70:
        snprintf(path, sizeof path, "%s", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
        break;   // 'temp'
    default:
        snprintf(path, sizeof path, "%s", home);
        fprintf(stderr, "[fs] FSFindFolder type 0x%08x -> home (guess)\n", folder_type);
        break;
    }
    if (create)
        mkdirs(path);
    if (ARG(3))
        fsref_set(ARG(3), path);
    RET(0);
}
void I__FSRefMakePath(CPU *c) {   // (const FSRef *, UInt8 *path, UInt32 maxPathSize)
    const char *path = fsref_path(ARG(0));
    if (!path) {
        RET((uint32_t)-43);
        return;
    }
    if (strlen(path) + 1 > ARG(2)) {   // paramErr
        RET((uint32_t)-50);
        return;
    }
    memcpy(G2H(ARG(1)), path, strlen(path) + 1);
    RET(0);
}
void I__FSPathMakeRef(CPU *c) {   // (const UInt8 *path, FSRef *out, Boolean *isDirectory)
    struct stat st;
    const char *path = (const char *)G2H(ARG(0));
    int stat_result = stat(path, &st);
    // RT32_TRACE_FILES=1: log the game's file lookups
    if (getenv("RT32_TRACE_FILES"))
        fprintf(stderr, "[file] FSPathMakeRef %s -> %d\n", path, stat_result);
    if (stat_result != 0) {   // fnfErr
        RET((uint32_t)-43);
        return;
    }
    fsref_set(ARG(1), path);
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = S_ISDIR(st.st_mode) ? 1 : 0;
    RET(0);
}
// (const FSRef *parent, UniCharCount len, const UniChar *name, TextEncoding, FSRef *out)
void I__FSMakeFSRefUnicode(CPU *c) {
    const char *parent = fsref_path(ARG(0));
    if (!parent) {
        RET((uint32_t)-43);
        return;
    }
    uint32_t length = ARG(1);
    char name[1024];
    uint32_t name_length = 0;
    for (uint32_t i = 0; i < length && name_length < sizeof name - 4; i++) {   // UTF-16 -> UTF-8 (BMP only)
        uint16_t unit;
        memcpy(&unit, M + ARG(2) + 2 * i, 2);
        if (unit < 0x80)
            name[name_length++] = (char)unit;
        else if (unit < 0x800) {
            name[name_length++] = (char)(0xC0 | (unit >> 6));
            name[name_length++] = (char)(0x80 | (unit & 0x3F));
        } else {
            name[name_length++] = (char)(0xE0 | (unit >> 12));
            name[name_length++] = (char)(0x80 | ((unit >> 6) & 0x3F));
            name[name_length++] = (char)(0x80 | (unit & 0x3F));
        }
    }
    name[name_length] = 0;
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", parent, name);
    struct stat st;
    if (stat(path, &st) != 0) {
        RET((uint32_t)-43);
        return;
    }
    fsref_set(ARG(4), path);
    RET(0);
}
// empty HFSUniStr255 (data fork name is "")
void I__FSGetDataForkName(CPU *c) {
    if (ARG(0))
        memset(G2H(ARG(0)), 0, 2);
}

// ---------- process bundle location, FSRef <-> CFURL, alias queries ----------
// Untested.
static const char *app_bundle_path(void) {
    static char path[2048];
    if (!path[0]) {
        snprintf(path, sizeof path, "%s", host_resources_dir());
        char *resources = strstr(path, "/Contents/Resources");
        if (resources)
            *resources = 0;
    }
    return path;
}
void I__GetProcessBundleLocation(CPU *c) {   // (const ProcessSerialNumber *, FSRef *location)
    if (ARG(1))
        fsref_set(ARG(1), app_bundle_path());
    RET(0);
}
void I__CFURLCreateFromFSRef(CPU *c) {   // (alloc, const FSRef *)
    const char *path = fsref_path(ARG(1));
    if (!path) {
        RET(0);
        return;
    }
    struct stat st;
    int dir = (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    CFStringRef path_string = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, path_string, kCFURLPOSIXPathStyle, dir);
    CFRelease(path_string);
    RET(handle_for(url));
}
void I__CFURLGetFSRef(CPU *c) {   // (url, FSRef *out) -> Boolean
    char path[2048];
    if (!CFURLGetFileSystemRepresentation((CFURLRef)cf(ARG(0)), true, (UInt8 *)path, sizeof path)) {
        RET(0);
        return;
    }
    if (ARG(1))
        fsref_set(ARG(1), path);
    RET(1);
}
void I__FSIsAliasFile(CPU *c) {   // (const FSRef *, Boolean *isAlias, Boolean *isFolder)
    const char *path = fsref_path(ARG(0));
    struct stat st;
    if (!path || stat(path, &st) != 0) {
        RET((uint32_t)-43);
        return;
    }
    if (ARG(1))
        *(uint8_t *)G2H(ARG(1)) = 0;
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = S_ISDIR(st.st_mode) ? 1 : 0;
    RET(0);
}
void I__FSResolveAliasFile(CPU *c) {   // (FSRef *, Boolean resolveChains, Boolean *targetIsFolder, Boolean *wasAliased)
    const char *path = fsref_path(ARG(0));
    struct stat st;
    if (!path || stat(path, &st) != 0) {
        RET((uint32_t)-43);
        return;
    }
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = S_ISDIR(st.st_mode) ? 1 : 0;
    if (ARG(3))
        *(uint8_t *)G2H(ARG(3)) = 0;
    RET(0);
}

// ---------- CFBundle function lookup (the game fetches libc entry points from System.framework by name) ----------
// Untested. Only the names the game is known to ask for (fopen, open, unlink, stat$INODE64, mkdir, chdir) are mapped.
uint32_t rt_host_fn(gfn f);
void I__fopen(CPU *c);
void I__open_UNIX2003(CPU *c);
void I__unlink(CPU *c);
void I__stat_INODE64(CPU *c);
void I__mkdir(CPU *c);
void I__chdir(CPU *c);
void I__CFBundleLoadExecutable(CPU *c) {
    RET(1);
}
void I__CFBundleGetFunctionPointerForName(CPU *c) {   // (bundle, CFStringRef name) -> void *
    char symbol[128];
    symbol[0] = 0;
    CFStringGetCString((CFStringRef)cf(ARG(1)), symbol, sizeof symbol, kCFStringEncodingUTF8);
    const char *wanted = symbol[0] == '_' ? symbol + 1 : symbol;
    static const struct {
        const char *name;
        gfn fn;
    } table[] = {
        { "fopen", I__fopen },   { "open", I__open_UNIX2003 },
        { "unlink", I__unlink }, { "stat$INODE64", I__stat_INODE64 },
        { "mkdir", I__mkdir },   { "chdir", I__chdir },
    };
    static uint32_t addresses[sizeof table / sizeof table[0]];
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (!strcmp(wanted, table[i].name)) {
            if (!addresses[i])
                addresses[i] = rt_host_fn(table[i].fn);
            RET(addresses[i]);
            return;
        }
    fprintf(stderr, "[cf] CFBundleGetFunctionPointerForName: no mapping for \"%s\"\n", symbol);
    RET(0);
}

// ---------- FSFork (legacy Carbon file I/O) on host file descriptors ----------
// Untested. A fork ref number is simply the host fd (must stay < 32768). Only the data fork exists.
#include <fcntl.h>
#include <errno.h>
#define FS_EOF (-39)
static void put16(uint32_t a, uint16_t v) {
    memcpy(G2H(a), &v, 2);
}
static void put64(uint32_t a, int64_t v) {
    memcpy(G2H(a), &v, 8);
}
// positions the fd; mode: 0 atMark, 1 fromStart, 2 fromLEOF, 3 fromMark
static int fork_seek(int fd, uint32_t mode, int64_t offset, int *ok) {
    *ok = 1;
    mode &= 0xFFFF;
    if (mode == 0)
        return 1;
    off_t position = (mode == 1)   ? lseek(fd, offset, SEEK_SET)
                     : (mode == 2) ? lseek(fd, offset, SEEK_END)
                                   : lseek(fd, offset, SEEK_CUR);
    if (position == (off_t)-1)
        *ok = 0;
    return 1;
}
// fnfErr, permErr, dskFulErr, ioErr
static int32_t fs_errno(void) {
    return errno == ENOENT ? -43 : errno == EACCES || errno == EPERM ? -54 : errno == ENOSPC ? -34 : -36;
}
// (const FSRef *, UniCharCount nameLen, const UniChar *name, SInt8 permissions, FSIORefNum *out)
void I__FSOpenFork(CPU *c) {
    const char *path = fsref_path(ARG(0));
    if (!path) {
        RET((uint32_t)-43);
        return;
    }
    int permission = (int8_t)(ARG(3) & 0xFF);
    int flags = (permission == 1) ? O_RDONLY : (permission == 2) ? O_WRONLY : O_RDWR;
    int fd = open(path, flags);
    if (fd < 0 && permission != 1 && errno == EACCES)
        fd = open(path, O_RDONLY);   // read-only game files opened read/write
    if (getenv("RT32_TRACE_FILES"))
        fprintf(stderr, "[file] FSOpenFork %s -> %d\n", path, fd);
    if (fd < 0) {
        fprintf(stderr, "[file] FSOpenFork %s failed: %s\n", path, strerror(errno));
        RET((uint32_t)fs_errno());
        return;
    }
    if (fd > 32767) {
        close(fd);
        RET((uint32_t)-36);
        return;
    }
    if (ARG(4))
        put16(ARG(4), (uint16_t)fd);
    RET(0);
}
void I__FSCloseFork(CPU *c) {
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    RET(close(fd) == 0 ? 0 : (uint32_t)fs_errno());
}
void I__FSFlushFork(CPU *c) {
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    fsync(fd);
    RET(0);
}
void I__FSGetForkSize(CPU *c) {   // (ref, SInt64 *size)
    struct stat st;
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    if (fstat(fd, &st) != 0) {
        RET((uint32_t)fs_errno());
        return;
    }
    if (ARG(1))
        put64(ARG(1), (int64_t)st.st_size);
    RET(0);
}
void I__FSSetForkSize(CPU *c) {   // (ref, positionMode, SInt64 offset)
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    uint32_t mode = ARG(1) & 0xFFFF;
    int64_t offset = (int64_t)(((uint64_t)ARG(3) << 32) | ARG(2));
    struct stat st;
    if (fstat(fd, &st) != 0) {
        RET((uint32_t)fs_errno());
        return;
    }
    int64_t new_size = mode == 1 ? offset : mode == 2 ? st.st_size + offset : lseek(fd, 0, SEEK_CUR) + offset;
    RET(ftruncate(fd, new_size) == 0 ? 0 : (uint32_t)fs_errno());
}
void I__FSReadFork(CPU *c) {   // (ref, positionMode, SInt64 offset, ByteCount request, void *buf, ByteCount *actual)
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    int64_t offset = (int64_t)(((uint64_t)ARG(3) << 32) | ARG(2));
    uint32_t requested = ARG(4);
    int ok;
    fork_seek(fd, ARG(1), offset, &ok);
    if (!ok) {
        if (ARG(6))
            wr32(ARG(6), 0);
        RET((uint32_t)fs_errno());
        return;
    }
    MC(ARG(5), requested);
    {   // see gl.c: protected GL shadows
        extern void rt_touch_write(uint32_t, uint32_t);
        rt_touch_write(ARG(5), requested);
    }
    uint8_t *buf = (uint8_t *)G2H(ARG(5));
    uint32_t got = 0;
    extern volatile uint64_t rt_hitch_io_ticks;
    extern volatile uint64_t rt_hitch_io_bytes;
    uint64_t io_start = host_uptime_ticks();
    while (got < requested) {
        ssize_t bytes_read = read(fd, buf + got, requested - got);
        if (bytes_read < 0) {
            if (ARG(6))
                wr32(ARG(6), got);
            RET((uint32_t)fs_errno());
            return;
        }
        if (bytes_read == 0)
            break;
        got += (uint32_t)bytes_read;
    }
    rt_hitch_io_ticks += host_uptime_ticks() - io_start;
    rt_hitch_io_bytes += got;
    if (ARG(6))
        wr32(ARG(6), got);
    RET(got < requested ? (uint32_t)FS_EOF : 0);
}
// (ref, positionMode, SInt64 offset, ByteCount request, const void *buf, ByteCount *actual)
void I__FSWriteFork(CPU *c) {
    int fd = (int16_t)(ARG(0) & 0xFFFF);
    int64_t offset = (int64_t)(((uint64_t)ARG(3) << 32) | ARG(2));
    uint32_t requested = ARG(4);
    int ok;
    fork_seek(fd, ARG(1), offset, &ok);
    if (!ok) {
        if (ARG(6))
            wr32(ARG(6), 0);
        RET((uint32_t)fs_errno());
        return;
    }
    const uint8_t *buf = (const uint8_t *)G2H(ARG(5));
    uint32_t written = 0;
    while (written < requested) {
        ssize_t bytes_written = write(fd, buf + written, requested - written);
        if (bytes_written <= 0)
            break;
        written += (uint32_t)bytes_written;
    }
    if (ARG(6))
        wr32(ARG(6), written);
    RET(written < requested ? (uint32_t)fs_errno() : 0);
}

// ---------- CFTimeZone / absolute time / Gregorian date ----------
// Untested. 32-bit CFGregorianDate = {int32 year; int8 month,day,hour,minute; double seconds} (16 bytes, same layout
// as arm64); CFGregorianUnits = {int32 years,months,days,hours,minutes; double seconds} is 28 bytes in the guest vs 32
// on the host, so it is converted.
void I__CFAbsoluteTimeGetCurrent(CPU *c) {
    FPUSH(CFAbsoluteTimeGetCurrent());
}
void I__CFTimeZoneCopyDefault(CPU *c) {
    RET(handle_for(CFTimeZoneCopyDefault()));
}
void I__CFTimeZoneGetSecondsFromGMT(CPU *c) {   // (tz, CFAbsoluteTime at) -> double
    FPUSH((double)CFTimeZoneGetSecondsFromGMT((CFTimeZoneRef)cf(ARG(0)), ARGD(1)));
}
void I__CFAbsoluteTimeGetGregorianDate(CPU *c) {   // (hidden ret, at, tz) -> CFGregorianDate by hidden pointer
    uint32_t out = ARG(0);
    CFGregorianDate date = CFAbsoluteTimeGetGregorianDate(ARGD(1), (CFTimeZoneRef)cf(ARG(3)));
    memcpy(G2H(out), &date, 16);
    c->esp += 4;
    RET(out);
}
void I__CFAbsoluteTimeGetDayOfWeek(CPU *c) {
    RET((uint32_t)CFAbsoluteTimeGetDayOfWeek(ARGD(0), (CFTimeZoneRef)cf(ARG(2))));
}
void I__CFGregorianDateGetAbsoluteTime(CPU *c) {   // (CFGregorianDate by value (4 words), tz) -> double
    CFGregorianDate date;
    memcpy(&date, M + c->esp + 4, 16);
    FPUSH(CFGregorianDateGetAbsoluteTime(date, (CFTimeZoneRef)cf(ARG(4))));
}
void I__CFAbsoluteTimeAddGregorianUnits(CPU *c) {   // (at, tz, CFGregorianUnits by value: 5 x int32 + double)
    CFGregorianUnits units;
    units.years = (int32_t)ARG(3);
    units.months = (int32_t)ARG(4);
    units.days = (int32_t)ARG(5);
    units.hours = (int32_t)ARG(6);
    units.minutes = (int32_t)ARG(7);
    units.seconds = ARGD(8);
    FPUSH(CFAbsoluteTimeAddGregorianUnits(ARGD(0), (CFTimeZoneRef)cf(ARG(2)), units));
}
void I__CFLocaleCreateCanonicalLanguageIdentifierFromString(CPU *c) {
    RET(handle_for(CFLocaleCreateCanonicalLanguageIdentifierFromString(NULL, (CFStringRef)cf(ARG(1)))));
}

// ---------- FSCreateFileUnicode / FSDeleteObject ----------
// Untested. Catalog info (type/creator, dates, permissions) is ignored: an empty file is created.
static void u16_to_u8(uint32_t addr, uint32_t count, char *out, size_t cap) {
    size_t out_length = 0;
    for (uint32_t i = 0; i < count && out_length + 4 < cap; i++) {   // BMP only
        uint16_t unit;
        memcpy(&unit, M + addr + 2 * i, 2);
        if (unit < 0x80)
            out[out_length++] = (char)unit;
        else if (unit < 0x800) {
            out[out_length++] = (char)(0xC0 | (unit >> 6));
            out[out_length++] = (char)(0x80 | (unit & 0x3F));
        } else {
            out[out_length++] = (char)(0xE0 | (unit >> 12));
            out[out_length++] = (char)(0x80 | ((unit >> 6) & 0x3F));
            out[out_length++] = (char)(0x80 | (unit & 0x3F));
        }
    }
    out[out_length] = 0;
}
// (const FSRef *parent, UniCharCount len, const UniChar *name, bitmap, const FSCatalogInfo *,
// FSRef *newRef, FSSpec *newSpec)
void I__FSCreateFileUnicode(CPU *c) {
    const char *parent = fsref_path(ARG(0));
    if (!parent) {
        RET((uint32_t)-43);
        return;
    }
    char name[1024];
    u16_to_u8(ARG(2), ARG(1), name, sizeof name);
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", parent, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    // dupFNErr, permErr, ioErr
    if (fd < 0) {
        RET((uint32_t)(errno == EEXIST ? -48 : (errno == EACCES ? -54 : -36)));
        return;
    }
    close(fd);
    if (ARG(5))
        fsref_set(ARG(5), path);
    RET(0);
}
void I__FSDeleteObject(CPU *c) {
    const char *path = fsref_path(ARG(0));
    if (!path) {
        RET((uint32_t)-43);
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        RET((uint32_t)-43);
        return;
    }
    int result = S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
    RET(result == 0 ? 0 : (uint32_t)(errno == EACCES ? -54 : -36));
}

// ---------- FSIterator (directory listing) and FSGetCatalogInfo ----------
// Untested. FSCatalogInfo layout (144 bytes) and bitmap values were written from the Carbon headers' layout without a
// game to check them against. Offsets: nodeFlags 0, volume 2, parentDirID 4, nodeID 8, sharingFlags 12, userPrivs 13,
// createDate 16, contentModDate 24, attributeModDate 32, accessDate 40, backupDate 48, permissions 56 (uid, gid, .,
// access, ., mode@68), finderInfo 72, extFinderInfo 88, dataLogicalSize 104, dataPhysicalSize 112, rsrcLogicalSize 120,
// rsrcPhysicalSize 128, valence 136, textEncodingHint 140.
#include <dirent.h>
// UTCDateTime: seconds since 1904 as a 48-bit count split 16 + 32, then a 16-bit fraction
#define UTCDATE_HIGH_SECONDS 0
#define UTCDATE_LOW_SECONDS 2
#define UTCDATE_FRACTION 6
#define SECONDS_1904_TO_1970 2082844800ull
static void put_utcdate(uint32_t a, time_t unix_time) {
    uint64_t seconds = (uint64_t)unix_time + SECONDS_1904_TO_1970;
    wr16(a + UTCDATE_HIGH_SECONDS, (uint16_t)(seconds >> 32));
    wr32(a + UTCDATE_LOW_SECONDS, (uint32_t)seconds);
    wr16(a + UTCDATE_FRACTION, 0);
}
// the FSCatalogInfoBitmap bits fill_catinfo fills
#define CATINFO_NODE_FLAGS 0x2
#define CATINFO_VOLUME 0x4
#define CATINFO_PARENT_DIR_ID 0x8
#define CATINFO_NODE_ID 0x10
#define CATINFO_CREATE_DATE 0x20
#define CATINFO_CONTENT_MOD_DATE 0x40
#define CATINFO_ATTRIBUTE_MOD_DATE 0x80
#define CATINFO_ACCESS_DATE 0x100
#define CATINFO_PERMISSIONS 0x400
#define CATINFO_VALENCE 0x2000
#define CATINFO_DATA_SIZES 0x4000
#define NODE_IS_DIRECTORY 0x10   // kFSNodeIsDirectoryMask
// FSCatalogInfo field offsets (see the layout above)
#define CAT_NODE_FLAGS 0
#define CAT_VOLUME 2
#define CAT_PARENT_DIR_ID 4
#define CAT_NODE_ID 8
#define CAT_CREATE_DATE 16
#define CAT_CONTENT_MOD_DATE 24
#define CAT_ATTRIBUTE_MOD_DATE 32
#define CAT_ACCESS_DATE 40
#define CAT_PERMISSIONS_UID 56
#define CAT_PERMISSIONS_GID 60
#define CAT_PERMISSIONS_MODE 68
#define CAT_DATA_LOGICAL_SIZE 104
#define CAT_DATA_PHYSICAL_SIZE 112
#define CAT_VALENCE 136
#define CAT_SIZE 144
static void fill_catinfo(const char *path, const struct stat *st, uint32_t bitmap, uint32_t info) {
    memset(G2H(info), 0, CAT_SIZE);
    if (bitmap & CATINFO_NODE_FLAGS)
        wr16(info + CAT_NODE_FLAGS, S_ISDIR(st->st_mode) ? NODE_IS_DIRECTORY : 0);
    if (bitmap & CATINFO_VOLUME)
        wr16(info + CAT_VOLUME, 0);
    if (bitmap & CATINFO_PARENT_DIR_ID)
        wr32(info + CAT_PARENT_DIR_ID, 2);
    if (bitmap & CATINFO_NODE_ID)
        wr32(info + CAT_NODE_ID, (uint32_t)st->st_ino);
    if (bitmap & CATINFO_CREATE_DATE)
        put_utcdate(info + CAT_CREATE_DATE, st->st_birthtime);
    if (bitmap & CATINFO_CONTENT_MOD_DATE)
        put_utcdate(info + CAT_CONTENT_MOD_DATE, st->st_mtime);
    if (bitmap & CATINFO_ATTRIBUTE_MOD_DATE)
        put_utcdate(info + CAT_ATTRIBUTE_MOD_DATE, st->st_ctime);
    if (bitmap & CATINFO_ACCESS_DATE)
        put_utcdate(info + CAT_ACCESS_DATE, st->st_atime);
    if (bitmap & CATINFO_PERMISSIONS) {
        wr32(info + CAT_PERMISSIONS_UID, st->st_uid);
        wr32(info + CAT_PERMISSIONS_GID, st->st_gid);
        wr32(info + CAT_PERMISSIONS_MODE, st->st_mode);
    }
    if (bitmap & CATINFO_VALENCE)
        wr32(info + CAT_VALENCE, 0);
    if (bitmap & CATINFO_DATA_SIZES) {
        uint64_t data_size = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
        memcpy(G2H(info + CAT_DATA_LOGICAL_SIZE), &data_size, 8);
        memcpy(G2H(info + CAT_DATA_PHYSICAL_SIZE), &data_size, 8);
    }
    (void)path;
}
static void put_unistr(uint32_t a, const char *utf8) {   // HFSUniStr255: UInt16 length + UniChar[255]
    uint16_t buf[255];
    int length = 0;
    const unsigned char *cursor = (const unsigned char *)utf8;
    while (*cursor && length < 255) {
        uint32_t code_point;
        if (*cursor < 0x80) {
            code_point = *cursor++;
        } else if ((*cursor & 0xE0) == 0xC0 && cursor[1]) {
            code_point = ((cursor[0] & 0x1F) << 6) | (cursor[1] & 0x3F);
            cursor += 2;
        } else if ((*cursor & 0xF0) == 0xE0 && cursor[1] && cursor[2]) {
            code_point = ((cursor[0] & 0x0F) << 12) | ((cursor[1] & 0x3F) << 6) | (cursor[2] & 0x3F);
            cursor += 3;
        } else {
            code_point = '?';
            cursor++;
            while ((*cursor & 0xC0) == 0x80)
                cursor++;
        }
        buf[length++] = (uint16_t)code_point;
    }
    wr16(a, (uint16_t)length);
    memcpy(G2H(a + 2), buf, (size_t)length * 2);
}
void I__FSGetCatalogInfo(CPU *c) {   // (ref, whichInfo, FSCatalogInfo *, HFSUniStr255 *name, FSSpec *, FSRef *parent)
    const char *path = fsref_path(ARG(0));
    struct stat st;
    int stat_result = path ? stat(path, &st) : -1;
    if (getenv("RT32_TRACE_FILES"))
        fprintf(stderr, "[file] FSGetCatalogInfo %s -> %d\n", path ? path : "(bad ref)", stat_result);
    if (stat_result != 0) {
        RET((uint32_t)-43);
        return;
    }
    if (ARG(2))
        fill_catinfo(path, &st, ARG(1), ARG(2));
    if (ARG(3)) {
        const char *slash = strrchr(path, '/');
        put_unistr(ARG(3), slash ? slash + 1 : path);
    }
    if (ARG(5)) {
        char parent[2048];
        snprintf(parent, sizeof parent, "%s", path);
        char *parent_end = strrchr(parent, '/');
        if (parent_end && parent_end != parent)
            *parent_end = 0;
        fsref_set(ARG(5), parent);
    }
    RET(0);
}
void I__FSSetCatalogInfo(CPU *c) {   // dates/permissions are not changed
    RET(0);
}
#define NITER 256
static struct {
    DIR *dir;
    char path[2048];
} iters[NITER];
void I__FSOpenIterator(CPU *c) {   // (const FSRef *container, FSIteratorFlags, FSIterator *out)
    const char *path = fsref_path(ARG(0));
    if (!path) {
        RET((uint32_t)-43);
        return;
    }
    for (int i = 1; i < NITER; i++)
        if (!iters[i].dir) {
            iters[i].dir = opendir(path);
            if (!iters[i].dir) {
                RET((uint32_t)-43);
                return;
            }
            snprintf(iters[i].path, sizeof iters[i].path, "%s", path);
            if (getenv("RT32_TRACE_FILES"))
                fprintf(stderr, "[file] FSOpenIterator %s -> it %d\n", path, i);
            if (ARG(2))
                wr32(ARG(2), 0x7500u + (uint32_t)i);
            RET(0);
            return;
        }
    RET((uint32_t)-108);   // memFullErr
}
void I__FSCloseIterator(CPU *c) {
    uint32_t i = ARG(0) - 0x7500u;
    if (i > 0 && i < NITER && iters[i].dir) {
        closedir(iters[i].dir);
        iters[i].dir = NULL;
    }
    RET(0);
}
// (iter, maxObjects, ItemCount *actual, Boolean *changed, bitmap, FSCatalogInfo *infos, FSRef *refs,
// FSSpec *specs, HFSUniStr255 *names)
void I__FSGetCatalogInfoBulk(CPU *c) {
    uint32_t i = ARG(0) - 0x7500u;
    if (!(i > 0 && i < NITER && iters[i].dir)) {
        RET((uint32_t)-50);
        return;
    }
    uint32_t max = ARG(1);
    uint32_t count = 0;
    int eof = 0;
    if (ARG(3))
        *(uint8_t *)G2H(ARG(3)) = 0;
    while (count < max) {
        struct dirent *entry = readdir(iters[i].dir);
        if (!entry) {
            eof = 1;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", iters[i].path, entry->d_name);
        struct stat st;
        if (stat(path, &st) != 0)
            continue;
        if (ARG(5))
            fill_catinfo(path, &st, ARG(4), ARG(5) + 144 * count);
        if (ARG(6))
            fsref_set(ARG(6) + 80 * count, path);
        if (ARG(8))
            put_unistr(ARG(8) + 512 * count, entry->d_name);
        count++;
    }
    if (getenv("RT32_TRACE_FILES"))
        fprintf(stderr,
                "[file] FSGetCatalogInfoBulk it %u max %u -> %u items%s (bitmap 0x%x info %x refs %x names %x)\n", i,
                max, count, eof ? " +eof" : "", ARG(4), ARG(5), ARG(6), ARG(8));
    if (ARG(2))
        wr32(ARG(2), count);
    // Items found in this call are returned with noErr; errFSNoMoreItems only comes on an empty call. (Returning both
    // at once made callers that loop "while (err == noErr)" drop the last batch of every directory.)
    RET(eof && count == 0 ? (uint32_t)-1417 : 0);   // errFSNoMoreItems
}

// ---------- IOKit: power sources, registry, HID (BioShock Infinite) ----------
// Untested. Everything answers "nothing here": no battery, no matching services, no HID devices (so no gamepad yet).
#define IORET_ERROR 0xE00002BCu
void I__IOPSCopyPowerSourcesInfo(CPU *c) {
    RET(0);
}
void I__IOPSCopyPowerSourcesList(CPU *c) {
    RET(0);
}
void I__IOPSGetPowerSourceDescription(CPU *c) {
    RET(0);
}
void I__IOMasterPort(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), 0x7600u);
    RET(0);
}
static uint32_t empty_dict(void) {
    return handle_for(
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}
// What the game asks IOKit for: these calls log who asked and for what (first 12 of each), and the matching
// dictionaries carry the class or name like the real ones do, so a dump of the dictionary shows the complete question
// (vendor/product ids ...).
static const char *io_caller(CPU *c) {
    return rt_func_name(rd32(C.esp));
}
static int io_log_ok(int *reports) {
    return (*reports)++ < 12;
}
static void io_log_cf(const char *what, uint32_t h) {
    CFTypeRef object = h ? cf(h) : NULL;
    char text[900] = "(null)";
    if (object) {
        CFStringRef description = CFCopyDescription(object);
        if (description) {
            CFStringGetCString(description, text, sizeof text, kCFStringEncodingUTF8);
            CFRelease(description);
        }
    }
    for (char *cursor = text; *cursor; cursor++)
        if (*cursor == '\n')
            *cursor = ' ';
    fprintf(stderr, "[iokit]   %s: %s\n", what, text);
}
static uint32_t matching_dict(const char *key, const char *val) {
    CFMutableDictionaryRef dict =
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef key_string = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFStringRef value_string = CFStringCreateWithCString(NULL, val ? val : "", kCFStringEncodingUTF8);
    if (key_string && value_string)
        CFDictionarySetValue(dict, key_string, value_string);
    if (key_string)
        CFRelease(key_string);
    if (value_string)
        CFRelease(value_string);
    return handle_for(dict);
}
void I__IOServiceMatching(CPU *c) {
    const char *name = ARG(0) ? (const char *)G2H(ARG(0)) : "";
    static int reports;
    if (io_log_ok(&reports))
        fprintf(stderr, "[iokit] IOServiceMatching(\"%s\") from %s\n", name, io_caller(c));
    RET(matching_dict("IOProviderClass", name));
}
void I__IOServiceNameMatching(CPU *c) {
    const char *name = ARG(0) ? (const char *)G2H(ARG(0)) : "";
    static int reports;
    if (io_log_ok(&reports))
        fprintf(stderr, "[iokit] IOServiceNameMatching(\"%s\") from %s\n", name, io_caller(c));
    RET(matching_dict("IONameMatch", name));
}
// empty iterator; like the real call, consumes one reference to the matching dictionary (it leaked ~1.3 handles per
// frame and filled the table after ~105k frames)
void I__IOServiceGetMatchingServices(CPU *c) {
    {
        static int reports;
        if (io_log_ok(&reports)) {
            fprintf(stderr, "[iokit] IOServiceGetMatchingServices from %s\n", io_caller(c));
            io_log_cf("matching", ARG(1));
        }
    }
    cf_release_h(ARG(1));
    if (ARG(2))
        wr32(ARG(2), 0);
    RET(0);
}
void I__IOIteratorNext(CPU *c) {
    RET(0);
}
void I__IOObjectRelease(CPU *c) {
    RET(0);
}
void I__IOObjectConformsTo(CPU *c) {
    RET(0);
}
void I__IORegistryEntryCreateCFProperty(CPU *c) {
    RET(0);
}
void I__IORegistryEntryCreateCFProperties(CPU *c) {
    RET(IORET_ERROR);
}
void I__IORegistryEntryFromPath(CPU *c) {
    static int reports;
    if (io_log_ok(&reports))
        fprintf(stderr, "[iokit] IORegistryEntryFromPath(\"%s\") from %s\n", ARG(1) ? (const char *)G2H(ARG(1)) : "",
                io_caller(c));
    RET(0);
}
void I__IORegistryEntryGetChildEntry(CPU *c) {
    RET(IORET_ERROR);
}
void I__IORegistryEntryGetParentEntry(CPU *c) {
    RET(IORET_ERROR);
}
void I__IOServiceAddInterestNotification(CPU *c) {
    RET(IORET_ERROR);
}
void I__IOServiceAddMatchingNotification(CPU *c) {   // (port, type, matching, callback, refcon, io_iterator_t *out)
    // An error here makes the game's USB-device watcher (sub_5bd36f) retry forever, and each retry leaked its matching
    // dictionary (the real call consumes one reference). So: consume the reference and report "registered, nothing
    // matched" (empty iterator), like a Mac with no such device plugged in.
    {
        static int reports;
        if (io_log_ok(&reports)) {
            fprintf(stderr, "[iokit] IOServiceAddMatchingNotification(type \"%s\", callback %s) from %s\n",
                    ARG(1) ? (const char *)G2H(ARG(1)) : "", rt_func_name(ARG(3)), io_caller(c));
            io_log_cf("matching", ARG(2));
        }
    }
    cf_release_h(ARG(2));
    if (ARG(5))
        wr32(ARG(5), 0);
    RET(0);
}
void I__IONotificationPortCreate(CPU *c) {
    RET(0x7610u);
}
void I__IONotificationPortDestroy(CPU *c) {
}
void I__IONotificationPortGetRunLoopSource(CPU *c) {
    RET(0);
}
void I__IOCreatePlugInInterfaceForService(CPU *c) {
    static int reports;
    if (io_log_ok(&reports)) {
        fprintf(stderr, "[iokit] IOCreatePlugInInterfaceForService(service 0x%x) from %s\n", ARG(0), io_caller(c));
        io_log_cf("plug-in type", ARG(1));
        io_log_cf("interface type", ARG(2));
    }
    RET(IORET_ERROR);
}
void I__IODestroyPlugInInterface(CPU *c) {
    RET(0);
}
// ---------- IOHIDManager: keyboard from the host window as HID values ----------
// The host reports key presses (macOS virtual key codes); rt_hid_pump(), called on the game thread before
// each frame, hands them to the game's registered input-value callback as (usage page 7, usage, 1/0).
// IOHIDValueRef/IOHIDElementRef are small fake handles that index a ring of recent events.
static uint32_t hid_cb;
static uint32_t hid_ctx;
static uint32_t hid_mgr;
typedef struct {
    uint32_t page;
    uint32_t usage;
    int32_t value;
} HidEv;
static HidEv hid_ring[256];
static uint32_t hid_ring_n;
static HidEv hid_q[256];
static volatile uint32_t hid_q_head;
static volatile uint32_t hid_q_tail;
static pthread_mutex_t hid_lock = PTHREAD_MUTEX_INITIALIZER;
#define HID_VAL 0x77000000u
#define HID_ELEM 0x78000000u
// macOS virtual key code -> USB HID keyboard usage (page 7)
static const uint8_t mac2hid[128] = {
    // 0x00 a s d f h g z x c v § b q w e r
    0x04,
    0x16,
    0x07,
    0x09,
    0x0B,
    0x0A,
    0x1D,
    0x1B,
    0x06,
    0x19,
    0x64,
    0x05,
    0x14,
    0x1A,
    0x08,
    0x15,
    // 0x10 y t 1 2 3 4 6 5 = 9 7 - 8 0 ] o
    0x1C,
    0x17,
    0x1E,
    0x1F,
    0x20,
    0x21,
    0x23,
    0x22,
    0x2E,
    0x26,
    0x24,
    0x2D,
    0x25,
    0x27,
    0x30,
    0x12,
    // 0x20 u [ i p ret l j ' k ; \ , / n m .
    0x18,
    0x2F,
    0x0C,
    0x13,
    0x28,
    0x0F,
    0x0D,
    0x34,
    0x0E,
    0x33,
    0x31,
    0x36,
    0x38,
    0x11,
    0x10,
    0x37,
    // 0x30 tab space ` bksp - esc - cmd shift caps opt ctrl rshift ropt rctrl fn
    0x2B,
    0x2C,
    0x35,
    0x2A,
    0x00,
    0x29,
    0x00,
    0xE3,
    0xE1,
    0x39,
    0xE2,
    0xE0,
    0xE5,
    0xE6,
    0xE4,
    0x00,
    // 0x40 f17 kp. - kp* - kp+ - numlock volup voldn mute kp/ kpenter - kp- f18
    0x6C,
    0x63,
    0x00,
    0x55,
    0x00,
    0x57,
    0x00,
    0x53,
    0x80,
    0x81,
    0x7F,
    0x54,
    0x58,
    0x00,
    0x56,
    0x6D,
    // 0x50 f19 kp= kp0..kp7 f20 kp8 kp9
    0x6E,
    0x67,
    0x62,
    0x59,
    0x5A,
    0x5B,
    0x5C,
    0x5D,
    0x5E,
    0x5F,
    0x6F,
    0x60,
    0x61,
    0x00,
    0x00,
    0x00,
    // 0x60 f5 f6 f7 f3 f8 f9 - f11 f13 prtsc f16 scroll - f10 - f12
    0x3E,
    0x3F,
    0x40,
    0x3C,
    0x41,
    0x42,
    0x00,
    0x44,
    0x68,
    0x46,
    0x6A,
    0x47,
    0x00,
    0x43,
    0x00,
    0x45,
    // 0x70 - pause help/ins home pgup del f4 end f2 pgdn f1 left right down up
    0x00,
    0x48,
    0x49,
    0x4A,
    0x4B,
    0x4C,
    0x3D,
    0x4D,
    0x3B,
    0x4E,
    0x3A,
    0x50,
    0x4F,
    0x51,
    0x52,
    0x00,
};
void rt_hid_key_event(uint16_t mac_keycode, int down) {   // host thread
    if (mac_keycode < 128) {
        if (down)
            host_keymap[mac_keycode >> 3] |= (uint8_t)(1u << (mac_keycode & 7));
        else
            host_keymap[mac_keycode >> 3] &= (uint8_t)~(1u << (mac_keycode & 7));
    }
    if (mac_keycode >= 128 || !mac2hid[mac_keycode])
        return;
    pthread_mutex_lock(&hid_lock);
    uint32_t next_tail = (hid_q_tail + 1) & 255;
    if (next_tail != hid_q_head) {
        hid_q[hid_q_tail] = (HidEv){ 7, mac2hid[mac_keycode], down ? 1 : 0 };
        hid_q_tail = next_tail;
    }
    pthread_mutex_unlock(&hid_lock);
}
void rt_hid_pump(CPU *c) {   // game thread
    if (!hid_cb)
        return;
    for (;;) {
        pthread_mutex_lock(&hid_lock);
        if (hid_q_head == hid_q_tail) {
            pthread_mutex_unlock(&hid_lock);
            break;
        }
        HidEv event = hid_q[hid_q_head];
        hid_q_head = (hid_q_head + 1) & 255;
        pthread_mutex_unlock(&hid_lock);
        uint32_t slot = hid_ring_n++ & 255;
        hid_ring[slot] = event;
        static int logged;
        // RT32_HID_DEBUG=1: log every HID key event (otherwise only the first three)
        if (getenv("RT32_HID_DEBUG") || logged++ < 3)
            fprintf(stderr, "[hid] key usage 0x%x %s\n", event.usage, event.value ? "down" : "up");
        uint32_t args[4] = { hid_ctx, 0, hid_mgr, HID_VAL | slot };
        guest_call(c, hid_cb, 4, args);
    }
}
void I__IOHIDManagerCreate(CPU *c) {
    static uint32_t created;
    fprintf(stderr, "[hid] IOHIDManagerCreate (from %s)\n", rt_func_name(rd32(c->esp)));
    RET(0x7620u + created++);
}
void I__IOHIDManagerOpen(CPU *c) {
    RET(0);
}
void I__IOHIDManagerClose(CPU *c) {
    RET(0);
}
void I__IOHIDManagerRegisterInputValueCallback(CPU *c) {
    fprintf(stderr, "[hid] RegisterInputValueCallback(mgr 0x%x, cb %s, ctx 0x%x)\n", ARG(0), rt_func_name(ARG(1)),
            ARG(2));
    hid_mgr = ARG(0);
    hid_cb = ARG(1);
    hid_ctx = ARG(2);
}
void I__IOHIDManagerScheduleWithRunLoop(CPU *c) {
}
void I__IOHIDManagerUnscheduleFromRunLoop(CPU *c) {
}
void I__IOHIDManagerSetDeviceMatchingMultiple(CPU *c) {
    static int reports;
    if (io_log_ok(&reports)) {
        fprintf(stderr, "[hid] IOHIDManagerSetDeviceMatchingMultiple from %s\n", io_caller(c));
        io_log_cf("device types asked for", ARG(1));
    }
}
void I__IOHIDValueGetElement(CPU *c) {
    RET((ARG(0) & 0xFF000000u) == HID_VAL ? HID_ELEM | (ARG(0) & 255) : 0);
}
void I__IOHIDElementGetUsage(CPU *c) {
    RET((ARG(0) & 0xFF000000u) == HID_ELEM ? hid_ring[ARG(0) & 255].usage : 0);
}
void I__IOHIDElementGetUsagePage(CPU *c) {
    RET((ARG(0) & 0xFF000000u) == HID_ELEM ? hid_ring[ARG(0) & 255].page : 0);
}
void I__IOHIDValueGetIntegerValue(CPU *c) {   // CFIndex (32-bit)
    RET((ARG(0) & 0xFF000000u) == HID_VAL ? (uint32_t)hid_ring[ARG(0) & 255].value : 0);
}

// ---------- CGL: the engine tries to create its own context; we hand it the host's (guest handle 1, see gl.c)
// Untested. Renderer info is passed through to the real GPU so VRAM/renderer queries see real values.
#include <OpenGL/OpenGL.h>
#define NREND 16
static CGLRendererInfoObj rendtab[NREND];
void I__CGLQueryRendererInfo(CPU *c) {   // (GLuint displayMask, CGLRendererInfoObj *rend, GLint *nrend)
    CGLRendererInfoObj info = NULL;
    GLint renderer_count = 0;
    CGLError err = CGLQueryRendererInfo(ARG(0), &info, &renderer_count);
    if (err != kCGLNoError) {
        RET((uint32_t)err);
        return;
    }
    for (int i = 1; i < NREND; i++)
        if (!rendtab[i]) {
            rendtab[i] = info;
            if (ARG(1))
                wr32(ARG(1), 0x7700u + (uint32_t)i);
            if (ARG(2))
                wr32(ARG(2), (uint32_t)renderer_count);
            RET(0);
            return;
        }
    CGLDestroyRendererInfo(info);
    RET((uint32_t)kCGLBadAlloc);
}
void I__CGLDescribeRenderer(CPU *c) {   // (rend, GLint rend_num, CGLRendererProperty, GLint *value)
    uint32_t i = ARG(0) - 0x7700u;
    GLint value = 0;
    if (!(i > 0 && i < NREND && rendtab[i])) {
        RET((uint32_t)kCGLBadRendererInfo);
        return;
    }
    CGLError err = CGLDescribeRenderer(rendtab[i], (GLint)ARG(1), (CGLRendererProperty)ARG(2), &value);
    // Video-memory answers from a modern GPU can overflow a 2013 32-bit game's arithmetic (bytes above 2 GiB go
    // negative in an int): report at most 2047 MB, and never zero or negative. Logged twice per property.
    // BioShock Infinite's texture budget doesn't come from this call: its engine uses its own "detected video memory"
    // figure (768 MB) unless told to read the ini (the game project's -ReadTexturePoolFromIni). The clamp is for
    // other games.
    GLint raw = value;
    CGLRendererProperty property = (CGLRendererProperty)ARG(2);
    if (property == kCGLRPVideoMemory || property == kCGLRPTextureMemory) {
        if (err != kCGLNoError || value <= 0 || value > 2047 * 1048576) {
            value = 2047 * 1048576;
            err = kCGLNoError;
        }
    } else if (property == kCGLRPVideoMemoryMegabytes || property == kCGLRPTextureMemoryMegabytes) {
        if (err != kCGLNoError || value <= 0 || value > 2047) {
            value = 2047;
            err = kCGLNoError;
        }
    }
    {
        static int seen[512];
        unsigned seen_index = (unsigned)property & 511;
        if (seen[seen_index]++ < 2)
            fprintf(stderr,
                    "[cf] CGLDescribeRenderer(renderer %d, property %d) -> macOS said %d, game gets %d (err %d)\n",
                    (int)ARG(1), (int)property, (int)raw, (int)value, (int)err);
    }
    if (ARG(3))
        wr32(ARG(3), (uint32_t)value);
    RET((uint32_t)err);
}
void I__CGLDestroyRendererInfo(CPU *c) {
    uint32_t i = ARG(0) - 0x7700u;
    if (i > 0 && i < NREND && rendtab[i]) {
        CGLDestroyRendererInfo(rendtab[i]);
        rendtab[i] = NULL;
    }
    RET(0);
}
void I__CGLChoosePixelFormat(CPU *c) {
    {
        uint32_t attributes = ARG(0);
        fprintf(stderr, "[gl] CGLChoosePixelFormat attributes:");
        for (int i = 0; attributes && i < 64; i++) {
            uint32_t attribute = rd32(attributes + 4 * i);
            if (!attribute)
                break;
            fprintf(stderr, " %u", attribute);
        }
        fprintf(stderr, "\n");
    }
    if (ARG(1))
        wr32(ARG(1), 0x7710u);
    if (ARG(2))
        wr32(ARG(2), 1);
    RET(0);
}
void I__CGLDestroyPixelFormat(CPU *c) {
    RET(0);
}
void I__CGLCreateContext(CPU *c) {   // the host's context is already current
    if (ARG(2))
        wr32(ARG(2), 1);
    RET(0);
}
void *host_cgl_context(void);
// guest handle 1 == the host's context; bind it on this thread (the render thread)
void I__CGLSetCurrentContext(CPU *c) {
    extern void host_note_gl_bind(void);
    if (ARG(0))
        host_note_gl_bind();
    CGLError err = CGLSetCurrentContext(ARG(0) ? (CGLContextObj)host_cgl_context() : NULL);
    static int once;
    if (!once++)
        fprintf(stderr, "[gl] CGLSetCurrentContext(%u) on a guest thread -> %d\n", ARG(0), (int)err);
    RET(err);
}
void I__CGLDestroyContext(CPU *c) {
    RET(0);
}
void I__CGLEnable(CPU *c) {
    RET(0);
}
void I__CGLDisable(CPU *c) {
    RET(0);
}
void I__CGLIsEnabled(CPU *c) {   // (ctx, cap, GLint *enable)
    GLint enabled = 0;
    CGLError err = CGLIsEnabled(CGLGetCurrentContext(), (CGLContextEnable)ARG(1), &enabled);
    if (ARG(2))
        wr32(ARG(2), (uint32_t)enabled);
    RET((uint32_t)err);
}
void I__CGLSetOption(CPU *c) {
    RET(0);
}

// ---------- CGDisplayMode (10.6+ API) passthrough: real host objects behind guest handles ----------
// report display modes in real pixels (and include the native-resolution modes of HiDPI displays),
// so a 4K monitor offers 3840x2160 in the game's list. The engine's resolution is already treated as backing pixels
// by the host window code. RT32_MODES_POINTS=1 restores the old behaviour (sizes in points).
static int modes_px(void) {
    static int in_pixels = -1;
    if (in_pixels < 0)
        in_pixels = getenv("RT32_MODES_POINTS") == NULL;
    return in_pixels;
}
void I__CGDisplayCopyAllDisplayModes(CPU *c) {
    RET(handle_for(modes_copy_all(HDID(ARG(0)))));
}
void I__CGDisplayModeGetWidth(CPU *c) {
    CGDisplayModeRef mode = (CGDisplayModeRef)cf(ARG(0));
    RET((uint32_t)(modes_px() ? CGDisplayModeGetPixelWidth(mode) : CGDisplayModeGetWidth(mode)));
}
void I__CGDisplayModeGetHeight(CPU *c) {
    CGDisplayModeRef mode = (CGDisplayModeRef)cf(ARG(0));
    RET((uint32_t)(modes_px() ? CGDisplayModeGetPixelHeight(mode) : CGDisplayModeGetHeight(mode)));
}
void I__CGDisplayModeGetIOFlags(CPU *c) {
    RET(CGDisplayModeGetIOFlags((CGDisplayModeRef)cf(ARG(0))));
}
void I__CGDisplayModeGetRefreshRate(CPU *c) {
    FPUSH(CGDisplayModeGetRefreshRate((CGDisplayModeRef)cf(ARG(0))));
}
// Deprecated; modern macOS may return NULL or a different string than 10.7 did
void I__CGDisplayModeCopyPixelEncoding(CPU *c) {
    CFStringRef encoding = CGDisplayModeCopyPixelEncoding((CGDisplayModeRef)cf(ARG(0)));
    RET(encoding ? handle_for(encoding) : 0);
}
void I__CFArrayGetFirstIndexOfValue(CPU *c) {   // (array, CFRange{loc,len} by value, value)
    RET((uint32_t)CFArrayGetFirstIndexOfValue(
        (CFArrayRef)cf(ARG(0)), CFRangeMake((CFIndex)(int32_t)ARG(1), (CFIndex)(int32_t)ARG(2)), cf(ARG(3))));
}
void I__CFDictionaryCreateMutableCopy(CPU *c) {
    RET(handle_for(CFDictionaryCreateMutableCopy(NULL, (CFIndex)ARG(1), (CFDictionaryRef)cf(ARG(2)))));
}

// ---------- CFStringCreateWithFormat: printf-style formatting with %@ (CF object description) ----------
// Arguments are read from guest memory (i386 cdecl varargs: ints 4 bytes, long long / double 8 bytes).
typedef struct {
    char *data;
    size_t length;
    size_t cap;
} SB;
static void sb_put(SB *b, const char *bytes, size_t count) {
    if (b->length + count + 1 > b->cap) {
        b->cap = (b->length + count + 1) * 2;
        b->data = realloc(b->data, b->cap);
    }
    memcpy(b->data + b->length, bytes, count);
    b->length += count;
    b->data[b->length] = 0;
}
static void sb_cf(SB *b, CFTypeRef object) {
    if (!object) {
        sb_put(b, "(null)", 6);
        return;
    }
    CFStringRef description =
        CFGetTypeID(object) == CFStringGetTypeID() ? (CFStringRef)CFRetain(object) : CFCopyDescription(object);
    char tmp[4096];
    if (!CFStringGetCString(description, tmp, sizeof tmp, kCFStringEncodingUTF8))
        tmp[0] = 0;
    sb_put(b, tmp, strlen(tmp));
    CFRelease(description);
}
static uint32_t cf_vformat(uint32_t fmt_h, uint32_t va) {
    char fmt[4096];
    CFTypeRef format_object = cf(fmt_h);
    if (!format_object || !CFStringGetCString((CFStringRef)format_object, fmt, sizeof fmt, kCFStringEncodingUTF8))
        return 0;
    SB buffer = { 0 };
    sb_put(&buffer, "", 0);
    for (const char *cursor = fmt; *cursor;) {
        if (*cursor != '%') {
            const char *next_percent = strchr(cursor, '%');
            size_t literal_length = next_percent ? (size_t)(next_percent - cursor) : strlen(cursor);
            sb_put(&buffer, cursor, literal_length);
            cursor += literal_length;
            continue;
        }
        const char *spec_start = cursor++;
        if (*cursor == '%') {
            sb_put(&buffer, "%", 1);
            cursor++;
            continue;
        }
        while (*cursor && strchr("-+ #0'", *cursor))
            cursor++;   // flags
        if (*cursor == '*') {
            cursor++;
        } else
            while (*cursor >= '0' && *cursor <= '9')
                cursor++;   // width (* not supported: rare)
        if (*cursor == '.') {
            cursor++;
            while (*cursor >= '0' && *cursor <= '9')
                cursor++;
        }
        int is_64bit = 0;
        char length_modifier[4] = { 0 };
        int modifier_count = 0;
        while (*cursor && strchr("hlqLzjt", *cursor)) {
            if (*cursor == 'q' || (*cursor == 'l' && cursor[1] == 'l'))
                is_64bit = 1;
            if (*cursor == 'j')
                is_64bit = 1;
            if (modifier_count < 3)
                length_modifier[modifier_count++] = *cursor;
            cursor++;
        }
        char conv = *cursor ? *cursor++ : 0;
        char spec[64];
        size_t spec_length = (size_t)(cursor - spec_start);
        if (spec_length > 60)
            spec_length = 60;
        // rebuild spec without the guest length modifier; add the host one we need
        char base[64];
        size_t base_length = 0;
        for (const char *spec_char = spec_start; spec_char < cursor - 1 && base_length < 50; spec_char++)
            if (!strchr("hlqLzjt", *spec_char))
                base[base_length++] = *spec_char;
        base[base_length] = 0;
        char out[512];
        int written = 0;
        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'c': {
            if (is_64bit) {
                uint64_t v = (uint64_t)rd32(va) | ((uint64_t)rd32(va + 4) << 32);
                va += 8;
                snprintf(spec, sizeof spec, "%sll%c", base, conv);
                written = snprintf(out, sizeof out, spec, v);
            } else {
                uint32_t v = rd32(va);
                va += 4;
                if (conv == 'd' || conv == 'i') {
                    snprintf(spec, sizeof spec, "%s%c", base, conv);
                    written = snprintf(out, sizeof out, spec, (int32_t)v);
                } else {
                    snprintf(spec, sizeof spec, "%s%c", base, conv);
                    written = snprintf(out, sizeof out, spec, v);
                }
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            double v;
            uint64_t bits = (uint64_t)rd32(va) | ((uint64_t)rd32(va + 4) << 32);
            memcpy(&v, &bits, 8);
            va += 8;
            snprintf(spec, sizeof spec, "%s%c", base, conv);
            written = snprintf(out, sizeof out, spec, v);
            break;
        }
        case 's': {
            uint32_t address = rd32(va);
            va += 4;
            snprintf(spec, sizeof spec, "%ss", base);
            written = snprintf(out, sizeof out, spec, address ? S(address) : "(null)");
            break;
        }
        case 'p': {
            uint32_t address = rd32(va);
            va += 4;
            written = snprintf(out, sizeof out, "0x%x", address);
            break;
        }
        case '@': {
            uint32_t handle = rd32(va);
            va += 4;
            sb_cf(&buffer, handle ? cf(handle) : NULL);
            written = 0;
            break;
        }
        case 'S': {
            uint32_t address = rd32(va);
            va += 4;   // UTF-16 string
            if (address) {
                size_t length = 0;
                while (rd16(address + 2 * length))
                    length++;
                CFStringRef string = CFStringCreateWithCharacters(NULL, (const UniChar *)G2H(address), (CFIndex)length);
                sb_cf(&buffer, string);
                CFRelease(string);
            }
            break;
        }
        case 'C': {
            uint32_t unit = rd32(va) & 0xFFFF;
            va += 4;
            UniChar ch = (UniChar)unit;
            CFStringRef string = CFStringCreateWithCharacters(NULL, &ch, 1);
            sb_cf(&buffer, string);
            CFRelease(string);
            break;
        }
        default:
            fprintf(stderr, "[cf] CFStringCreateWithFormat: unsupported conversion '%%%c' in \"%s\"\n", conv, fmt);
            va += 4;
            break;
        }
        if (written > 0)
            sb_put(&buffer, out, (size_t)written < sizeof out ? (size_t)written : sizeof out - 1);
    }
    CFStringRef result = CFStringCreateWithCString(NULL, buffer.data, kCFStringEncodingUTF8);
    free(buffer.data);
    return result ? handle_for(result) : 0;
}
// (alloc, options, format, ...)
void I__CFStringCreateWithFormat(CPU *c) {
    RET(cf_vformat(ARG(2), c->esp + 4 + 12));
}
// (alloc, options, format, va_list)
void I__CFStringCreateWithFormatAndArguments(CPU *c) {
    RET(cf_vformat(ARG(2), ARG(3)));
}

// ---------- streams + property lists (settings / save metadata files) ----------
void I__CFReadStreamCreateWithFile(CPU *c) {
    RET(handle_for(CFReadStreamCreateWithFile(NULL, (CFURLRef)cf(ARG(1)))));
}
void I__CFReadStreamOpen(CPU *c) {
    RET(CFReadStreamOpen((CFReadStreamRef)cf(ARG(0))));
}
void I__CFReadStreamClose(CPU *c) {
    CFReadStreamClose((CFReadStreamRef)cf(ARG(0)));
}
void I__CFWriteStreamCreateWithFile(CPU *c) {
    RET(handle_for(CFWriteStreamCreateWithFile(NULL, (CFURLRef)cf(ARG(1)))));
}
void I__CFWriteStreamOpen(CPU *c) {
    RET(CFWriteStreamOpen((CFWriteStreamRef)cf(ARG(0))));
}
void I__CFWriteStreamClose(CPU *c) {
    CFWriteStreamClose((CFWriteStreamRef)cf(ARG(0)));
}
// (alloc, stream, len, options, CFPropertyListFormat *fmt, CFErrorRef *err)
void I__CFPropertyListCreateWithStream(CPU *c) {
    CFPropertyListFormat fmt = 0;
    CFErrorRef err = NULL;
    CFPropertyListRef plist = CFPropertyListCreateWithStream(
        NULL, (CFReadStreamRef)cf(ARG(1)), (CFIndex)(int32_t)ARG(2), (CFOptionFlags)ARG(3), &fmt, &err);
    if (ARG(4))
        wr32(ARG(4), (uint32_t)fmt);
    if (ARG(5))
        wr32(ARG(5), err ? handle_for(err) : 0);
    else if (err)
        CFRelease(err);
    RET(plist ? handle_for(plist) : 0);
}
void I__CFPropertyListWrite(CPU *c) {   // (plist, stream, format, options, CFErrorRef *err) -> bytes written
    CFErrorRef err = NULL;
    CFIndex written = CFPropertyListWrite(cf(ARG(0)), (CFWriteStreamRef)cf(ARG(1)), (CFPropertyListFormat)ARG(2),
                                          (CFOptionFlags)ARG(3), &err);
    if (ARG(4))
        wr32(ARG(4), err ? handle_for(err) : 0);
    else if (err)
        CFRelease(err);
    RET((uint32_t)written);
}
void I__CFPropertyListCreateFromXMLData(CPU *c) {   // (alloc, data, mutability, CFStringRef *errorString)
    CFStringRef error_string = NULL;
    CFPropertyListRef plist =
        CFPropertyListCreateFromXMLData(NULL, (CFDataRef)cf(ARG(1)), (CFOptionFlags)ARG(2), &error_string);
    if (ARG(3))
        wr32(ARG(3), error_string ? handle_for(error_string) : 0);
    else if (error_string)
        CFRelease(error_string);
    RET(plist ? handle_for(plist) : 0);
}
// CFDataGetBytePtr: host bytes live outside guest memory, so hand back a guest copy (refreshed on every call).
void I__CFDataGetBytePtr(CPU *c) {
    static uint32_t keys[256];
    static uint32_t bufs[256];
    static uint32_t caps[256];
    static int nkeys;
    CFDataRef data = (CFDataRef)cf(ARG(0));
    if (!data) {
        RET(0);
        return;
    }
    uint32_t len = (uint32_t)CFDataGetLength(data);
    int i;
    for (i = 0; i < nkeys; i++)
        if (keys[i] == ARG(0))
            break;
    if (i == nkeys) {
        if (nkeys == 256)
            i = 0;
        else
            nkeys++;
        keys[i] = ARG(0);
        bufs[i] = 0;
        caps[i] = 0;
    }
    if (caps[i] < len + 1) {
        bufs[i] = gmalloc(len + 1);
        caps[i] = len + 1;
    }
    memcpy(G2H(bufs[i]), CFDataGetBytePtr(data), len);
    ((uint8_t *)G2H(bufs[i]))[len] = 0;
    RET(bufs[i]);
}
void I__CFStringGetCStringPtr(CPU *c) {   // allowed by the API: callers must fall back to CFStringGetCString
    RET(0);
}
void I__CFStringConvertEncodingToNSStringEncoding(CPU *c) {
    RET(CFStringConvertEncodingToNSStringEncoding((CFStringEncoding)ARG(0)));
}
void I__CFStringConvertNSStringEncodingToEncoding(CPU *c) {
    RET(CFStringConvertNSStringEncodingToEncoding((unsigned long)ARG(0)));
}
void I__CFStringConvertEncodingToIANACharSetName(CPU *c) {
    RET(hret(CFStringConvertEncodingToIANACharSetName((CFStringEncoding)ARG(0))));
}
void I__CFStringConvertIANACharSetNameToEncoding(CPU *c) {
    RET(CFStringConvertIANACharSetNameToEncoding((CFStringRef)cf(ARG(0))));
}
void I__CFStringCreateWithPascalString(CPU *c) {   // (alloc, ConstStr255Param, encoding)
    uint32_t pascal_string = ARG(1);
    uint8_t length = pascal_string ? *(uint8_t *)G2H(pascal_string) : 0;
    RET(handle_for(CFStringCreateWithBytes(NULL,
                                           pascal_string ? (const UInt8 *)G2H(pascal_string + 1) : (const UInt8 *)"",
                                           length, (CFStringEncoding)ARG(2), false)));
}
void I__CFUUIDGetUUIDBytes(CPU *c) {   // CFUUIDBytes (16 bytes) returned through a hidden pointer the callee pops
    uint32_t out = ARG(0);
    CFUUIDBytes bytes = CFUUIDGetUUIDBytes((CFUUIDRef)cf(ARG(1)));
    memcpy(G2H(out), &bytes, 16);
    c->esp += 4;
    RET(out);
}
void I__CFUUIDGetConstantUUIDWithBytes(CPU *c) {   // (alloc, 16 bytes each promoted to an int)
    uint8_t bytes[16];
    for (int i = 0; i < 16; i++)
        bytes[i] = (uint8_t)ARG(1 + i);
    RET(hret(CFUUIDGetConstantUUIDWithBytes(NULL, bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6],
                                            bytes[7], bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13],
                                            bytes[14], bytes[15])));
}
void I__CFURLCreateWithFileSystemPathRelativeToBase(CPU *c) {   // (alloc, path, style, isDir, base)
    RET(handle_for(CFURLCreateWithFileSystemPathRelativeToBase(NULL, (CFStringRef)cf(ARG(1)), (CFURLPathStyle)ARG(2),
                                                               (Boolean)ARG(3), (CFURLRef)cf(ARG(4)))));
}
void I__CFURLCreateStringByAddingPercentEscapes(CPU *c) {   // (alloc, str, leaveUnescaped, legalToEscape, encoding)
    RET(handle_for(CFURLCreateStringByAddingPercentEscapes(NULL, (CFStringRef)cf(ARG(1)), (CFStringRef)cf(ARG(2)),
                                                           (CFStringRef)cf(ARG(3)), (CFStringEncoding)ARG(4))));
}
// (alloc, url, CFDataRef *data, CFDictionaryRef *props, desired, SInt32 *err)
void I__CFURLCreateDataAndPropertiesFromResource(CPU *c) {
    CFDataRef data = NULL;
    CFDictionaryRef properties = NULL;
    SInt32 error_code = 0;
    Boolean ok =
        CFURLCreateDataAndPropertiesFromResource(NULL, (CFURLRef)cf(ARG(1)), ARG(2) ? &data : NULL,
                                                 ARG(3) ? &properties : NULL, (CFArrayRef)cf(ARG(4)), &error_code);
    if (ARG(2))
        wr32(ARG(2), data ? handle_for(data) : 0);
    if (ARG(3))
        wr32(ARG(3), properties ? handle_for(properties) : 0);
    if (ARG(5))
        wr32(ARG(5), (uint32_t)error_code);
    RET(ok);
}
void I__CFURLWriteDataAndPropertiesToResource(CPU *c) {   // (url, data, props, SInt32 *err)
    SInt32 error_code = 0;
    Boolean ok = CFURLWriteDataAndPropertiesToResource((CFURLRef)cf(ARG(0)), (CFDataRef)cf(ARG(1)),
                                                       (CFDictionaryRef)cf(ARG(2)), &error_code);
    if (ARG(3))
        wr32(ARG(3), (uint32_t)error_code);
    RET(ok);
}
void I__CFDictionaryGetKeysAndValues(CPU *c) {   // (dict, const void **keys, const void **values): unretained ("Get")
    CFDictionaryRef dict = (CFDictionaryRef)cf(ARG(0));
    CFIndex count = dict ? CFDictionaryGetCount(dict) : 0;
    const void **keys = calloc((size_t)count + 1, sizeof *keys);
    const void **values = calloc((size_t)count + 1, sizeof *values);
    if (dict)
        CFDictionaryGetKeysAndValues(dict, keys, values);
    for (CFIndex i = 0; i < count; i++) {
        if (ARG(1))
            wr32(ARG(1) + 4 * (uint32_t)i, hret(keys[i]));
        if (ARG(2))
            wr32(ARG(2) + 4 * (uint32_t)i, hret(values[i]));
    }
    free(keys);
    free(values);
}
void I__CFBundleCopyLocalizedString(CPU *c) {   // (bundle, key, value, table)
    RET(handle_for(CFBundleCopyLocalizedString(game_bundle(), (CFStringRef)cf(ARG(1)), (CFStringRef)cf(ARG(2)),
                                               (CFStringRef)cf(ARG(3)))));
}
void I__CFBundleGetPackageInfo(CPU *c) {   // (bundle, UInt32 *type, UInt32 *creator)
    UInt32 type = 0;
    UInt32 creator = 0;
    CFBundleGetPackageInfo(game_bundle(), &type, &creator);
    if (ARG(1))
        wr32(ARG(1), type);
    if (ARG(2))
        wr32(ARG(2), creator);
}

// ---------- Apply functions: call a guest callback per element (keys/values passed as unretained handles) ----------
void I__CFDictionaryApplyFunction(CPU *c) {   // (dict, applier(key, value, ctx), ctx)
    if (null_dict(c, "CFDictionaryApplyFunction"))
        return;
    CFDictionaryRef dict = (CFDictionaryRef)cf(ARG(0));
    uint32_t fn = ARG(1);
    uint32_t ctx = ARG(2);
    if (!dict || !fn)
        return;
    CFIndex count = CFDictionaryGetCount(dict);
    const void **keys = calloc((size_t)count + 1, sizeof *keys);
    const void **values = calloc((size_t)count + 1, sizeof *values);
    CFDictionaryGetKeysAndValues(dict, keys, values);
    for (CFIndex i = 0; i < count; i++) {
        uint32_t args[3] = { hret(keys[i]), hret(values[i]), ctx };
        guest_call(c, fn, 3, args);
    }
    free(keys);
    free(values);
}
void I__CFArrayApplyFunction(CPU *c) {   // (array, CFRange{loc,len} by value, applier(value, ctx), ctx)
    CFArrayRef arr = (CFArrayRef)cf(ARG(0));
    CFIndex loc = (CFIndex)(int32_t)ARG(1);
    CFIndex len = (CFIndex)(int32_t)ARG(2);
    uint32_t fn = ARG(3);
    uint32_t ctx = ARG(4);
    if (!arr || !fn)
        return;
    for (CFIndex i = loc; i < loc + len && i < CFArrayGetCount(arr); i++) {
        uint32_t args[2] = { hret(CFArrayGetValueAtIndex(arr, i)), ctx };
        guest_call(c, fn, 2, args);
    }
}

// ---------- Aspyr app init (sub_2cd0) support ----------
// The game's nib (Carbon menus/dialogs) is optional: report "not found" and leave the out-ref 0, so it is skipped.
// (bundle, name, IBNibRef *out)
void I__CreateNibReferenceWithCFBundle(CPU *c) {
    if (ARG(2))
        wr32(ARG(2), 0);
    RET((uint32_t)-1);
}
void I__DisposeNibReference(CPU *c) {
    RET(0);
}
void I__CFBundleCopyResourceURLForLocalization(CPU *c) {   // (bundle, name, type, subDir, localizationName)
    RET(handle_for(CFBundleCopyResourceURLForLocalization(game_bundle(), (CFStringRef)cf(ARG(1)),
                                                          (CFStringRef)cf(ARG(2)), (CFStringRef)cf(ARG(3)),
                                                          (CFStringRef)cf(ARG(4)))));
}
// Run loops: handed to (faked) IOHIDManagerScheduleWithRunLoop and similar; real objects behind guest handles.
void I__CFRunLoopGetMain(CPU *c) {
    RET(hret(CFRunLoopGetMain()));
}
void I__CFRunLoopGetCurrent(CPU *c) {
    RET(hret(CFRunLoopGetCurrent()));
}
// HIWindowCreate(class, const int *attrs, const HIWindowDef *def, HICoordinateSpace, const HIRect *bounds, WindowRef
// *out) The host owns the real window; the game gets the fake window ref. HIRect here is 4 floats (32-bit CGFloat).
void I__HIWindowCreate(CPU *c) {
    if (ARG(4)) {
        float frame[4];   // x, y, width, height
        memcpy(frame, G2H(ARG(4)), 16);
        fprintf(stderr, "[cf] HIWindowCreate: game asks for %gx%g at (%g,%g)\n", frame[2], frame[3], frame[0],
                frame[1]);
        // Rect: top,left,bottom,right
        int16_t rect[4] = { (int16_t)frame[1], (int16_t)frame[0], (int16_t)(frame[1] + frame[3]),
                            (int16_t)(frame[0] + frame[2]) };
        memcpy(g_win_rect, rect, 8);
    }
    win_rect_default();
    if (ARG(5))
        wr32(ARG(5), FAKE_WINDOW);
    RET(0);
}

// ---------- Carbon windows / HIView / events / alerts: fakes on top of the host-owned window ----------
// Untested. Event delivery goes through game32_* hooks, not Carbon, so Carbon event calls report "nothing".
#define FAKE_VIEW 0x7500u
#define FAKE_EVENT 0x7600u
#define FAKE_DIALOG 0x7800u
#define FAKE_TIMER 0x7900u
static void win_size(float *w, float *h) {
    win_rect_default();
    *w = (float)(g_win_rect[3] - g_win_rect[1]);
    *h = (float)(g_win_rect[2] - g_win_rect[0]);
}
void I__FrontNonFloatingWindow(CPU *c) {
    RET(FAKE_WINDOW);
}
void I__GetNextWindow(CPU *c) {
    RET(0);
}
void I__CopyWindowTitleAsCFString(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), handle_for(CFStringCreateWithCString(NULL, rt32_game.name, kCFStringEncodingUTF8)));
    RET(0);
}
void I__InvalWindowRect(CPU *c) {
    RET(0);
}
void I__ValidWindowRect(CPU *c) {
    RET(0);
}
void I__HIWindowGetGreatestAreaDisplay(CPU *c) {   // (win, region, space, CGDirectDisplayID *out, HIRect *outRect)
    CGDirectDisplayID display = CGMainDisplayID();
    CGRect bounds = CGDisplayBounds(display);
    if (ARG(3))
        wr32(ARG(3), GDID(display));
    if (ARG(4)) {
        float rect[4] = { (float)bounds.origin.x, (float)bounds.origin.y, (float)bounds.size.width,
                          (float)bounds.size.height };
        memcpy(G2H(ARG(4)), rect, 16);
    }
    RET(0);
}
static void view_rect(uint32_t out) {
    if (!out)
        return;
    float w;
    float h;
    win_size(&w, &h);
    float rect[4] = { 0, 0, w, h };
    memcpy(G2H(out), rect, 16);
}
void I__HIViewGetRoot(CPU *c) {
    RET(FAKE_VIEW);
}
// (view, HIViewID{sig,id} by value, HIViewRef *out)
void I__HIViewFindByID(CPU *c) {
    if (ARG(3))
        wr32(ARG(3), FAKE_VIEW + 1);
    RET(0);
}
void I__HIViewGetWindow(CPU *c) {
    RET(FAKE_WINDOW);
}
void I__HIViewGetBounds(CPU *c) {
    view_rect(ARG(1));
    RET(0);
}
void I__HIViewGetFrame(CPU *c) {
    view_rect(ARG(1));
    RET(0);
}
void I__HIViewSetFrame(CPU *c) {
    RET(0);
}
void I__HIViewSetBoundsOrigin(CPU *c) {
    RET(0);
}
void I__HIViewSetVisible(CPU *c) {
    RET(0);
}
void I__HIViewSetEnabled(CPU *c) {
    RET(0);
}
void I__HIViewSetNeedsDisplay(CPU *c) {
    RET(0);
}
void I__HIViewAddSubview(CPU *c) {
    RET(0);
}
void I__HIViewSetID(CPU *c) {
    RET(0);
}
void I__HIViewSetLayoutInfo(CPU *c) {
    RET(0);
}
void I__HIViewGetLayoutInfo(CPU *c) {
    RET(0);
}
void I__GetControlByID(CPU *c) {   // errUnknownControl
    if (ARG(2))
        wr32(ARG(2), 0);
    RET((uint32_t)-30598);
}
void I__GetControlBounds(CPU *c) {
    if (ARG(1))
        memset(G2H(ARG(1)), 0, 8);
    RET(ARG(1));
}
void I__SetControlData(CPU *c) {
    RET(0);
}
void I__SetControlID(CPU *c) {
    RET(0);
}
void I__HIThemeDrawTextBox(CPU *c) {
    RET(0);
}
void I__HIThemeGetTextDimensions(CPU *c) {
    RET(0);
}
// events
// (alloc, class, kind, double when (2 slots), attrs, EventRef *out)
void I__CreateEvent(CPU *c) {
    if (ARG(6))
        wr32(ARG(6), FAKE_EVENT);
    RET(0);
}
void I__SetEventParameter(CPU *c) {
    RET(0);
}
// ---------- Carbon event queue: key events from the host window ----------
// The host queues raw keyboard events (keyb/1 down, keyb/3 up); ReceiveNextEvent hands them out as fake
// EventRefs and GetEventParameter serves kcod (UInt32 keycode), kmod (UInt32 modifiers), kchr (1-byte char),
// wind (the fake window) and mloc (QD point 0,0). Games with a Win32-style pump convert events that
// SendEventToEventTarget reports as not handled, so that keeps returning eventNotHandledErr.
typedef struct {
    uint32_t cls;   // event class
    uint32_t kind;
    uint32_t kcod;   // key code
    uint32_t kmod;   // modifiers
    uint8_t kchr;   // character
    // mouse: local position, delta, button, wheel axis, click count, wheel delta
    float lx;
    float ly;
    float dx;
    float dy;
    uint16_t btn;
    uint16_t axis;
    uint32_t ccnt;
    int32_t wheel;
} CEv;
static CEv cev_ring[256];
static uint32_t cev_ring_n;
static CEv cev_q[256];
static uint32_t cev_head;
static uint32_t cev_tail;
static pthread_mutex_t cev_lock = PTHREAD_MUTEX_INITIALIZER;
#define CEV_H 0x79000000u
void rt_carbon_key(uint16_t keycode, uint8_t ch, uint32_t mods, int down) {   // host thread
    pthread_mutex_lock(&cev_lock);
    uint32_t next_tail = (cev_tail + 1) & 255;
    if (next_tail != cev_head) {
        cev_q[cev_tail] = (CEv){ .cls = 'keyb', .kind = down ? 1u : 3u, .kcod = keycode, .kmod = mods, .kchr = ch };
        cev_tail = next_tail;
    }
    pthread_mutex_unlock(&cev_lock);
}
// Mouse: kind 1 down, 2 up, 5 moved, 6 dragged, 10 wheel. (lx, ly) in engine/window coordinates, top-left origin.
// host thread
void rt_carbon_mouse(uint32_t kind, float lx, float ly, float dx, float dy, int button, int clicks, int wheel,
                     uint32_t mods) {
    pthread_mutex_lock(&cev_lock);
    if (kind == 5 || kind == 6) {   // coalesce moves: extend a queued move instead of flooding the queue
        uint32_t last = (cev_tail - 1) & 255;
        if (cev_head != cev_tail && cev_q[last].cls == 'mous' && cev_q[last].kind == kind) {
            cev_q[last].lx = lx;
            cev_q[last].ly = ly;
            cev_q[last].dx += dx;
            cev_q[last].dy += dy;
            pthread_mutex_unlock(&cev_lock);
            return;
        }
    }
    uint32_t next_tail = (cev_tail + 1) & 255;
    if (next_tail != cev_head) {
        cev_q[cev_tail] = (CEv){ .cls = 'mous',
                                 .kind = kind,
                                 .kmod = mods,
                                 .lx = lx,
                                 .ly = ly,
                                 .dx = dx,
                                 .dy = dy,
                                 .btn = (uint16_t)(button + 1),
                                 .axis = 1,
                                 .ccnt = (uint32_t)clicks,
                                 .wheel = wheel };
        cev_tail = next_tail;
    }
    pthread_mutex_unlock(&cev_lock);
}
// Window activation (kEventWindowActivated 5 / Deactivated 6, FocusAcquired 200 / FocusRelinquish 201) for the
// game's window: games enable their mouse devices only while their window is active.
void rt_carbon_window(int active) {   // host thread
    pthread_mutex_lock(&cev_lock);
    uint32_t kinds[2] = { active ? 5u : 6u, active ? 200u : 201u };
    for (int i = 0; i < 2; i++) {
        uint32_t next_tail = (cev_tail + 1) & 255;
        if (next_tail == cev_head)
            break;
        cev_q[cev_tail] = (CEv){ .cls = 'wind', .kind = kinds[i] };
        cev_tail = next_tail;
    }
    pthread_mutex_unlock(&cev_lock);
    fprintf(stderr, "[carbon] window %s\n", active ? "activated" : "deactivated");
}
static CEv *cev_of(uint32_t h) {
    return (h & 0xFF000000u) == CEV_H ? &cev_ring[h & 255] : NULL;
}
void I__GetEventParameter(CPU *c) {   // (event, name, type, *actualType, size, *actualSize, *data)
    CEv *event = cev_of(ARG(0));
    uint32_t name = ARG(1);
    uint32_t size = ARG(4);
    uint32_t out = ARG(6);
    uint32_t type = 0;
    uint32_t value_size = 0;
    uint32_t value = 0;
    if (!event) {   // eventParameterNotFoundErr
        RET((uint32_t)-9870);
        return;
    }
    switch (name) {
    case 'kcod':
        type = 'magn';
        value_size = 4;
        value = event->kcod;
        break;
    case 'kmod':
        type = 'magn';
        value_size = 4;
        value = event->kmod;
        break;
    case 'kchr':
        type = 'TEXT';
        value_size = 1;
        value = event->kchr;
        break;
    // '----' (kEventParamDirectObject): the window a 'wind' event is about
    case 'wind':
    case '----':
        type = 'wind';
        value_size = 4;
        value = FAKE_WINDOW;
        break;
    case 'mloc': {
        win_rect_default();   // QD Point {v, h}, global coordinates
        int16_t point_v = (int16_t)(g_win_rect[0] + (int)event->ly);
        int16_t point_h = (int16_t)(g_win_rect[1] + (int)event->lx);
        type = 'QDpt';
        value_size = 4;
        value = (uint32_t)(uint16_t)point_v | ((uint32_t)(uint16_t)point_h << 16);
        break;
    }
    case 'wmou':
    case 'mdta': {   // HIPoint {float x, y}: window-relative location / delta
        float xy[2] = { name == 'wmou' ? event->lx : event->dx, name == 'wmou' ? event->ly : event->dy };
        if (ARG(3))
            wr32(ARG(3), 'hipt');
        if (ARG(5))
            wr32(ARG(5), 8);
        if (out && size >= 8) {
            wrf(out, xy[0]);
            wrf(out + 4, xy[1]);
        }
        RET(0);
        return;
    }
    case 'mbtn':
        type = 'mbtn';
        value_size = 2;
        value = event->btn;
        break;
    case 'mwax':
        type = 'mwax';
        value_size = 2;
        value = event->axis;
        break;
    case 'ccnt':
        type = 'magn';
        value_size = 4;
        value = event->ccnt;
        break;
    case 'mwdl':
        type = 'long';
        value_size = 4;
        value = (uint32_t)event->wheel;
        break;
    default: {
        static int logged;
        if (name != 'QUED' && name != 'evnt' && logged++ < 8)
            fprintf(stderr, "[carbon] GetEventParameter %c%c%c%c not served\n", name >> 24, (name >> 16) & 255,
                    (name >> 8) & 255, name & 255);
    }
        RET((uint32_t)-9870);
        return;
    }
    if (ARG(3))
        wr32(ARG(3), type);
    if (ARG(5))
        wr32(ARG(5), value_size);
    if (out) {
        if (value_size == 1) {
            if (size >= 1)
                wr8(out, (uint8_t)value);
        } else if (value_size == 2) {
            if (size >= 2)
                wr16(out, (uint16_t)value);
        } else if (size >= 4)
            wr32(out, value);
    }
    RET(0);
}
void I__GetEventClass(CPU *c) {
    CEv *event = cev_of(ARG(0));
    RET(event ? event->cls : 0);
}
void I__GetEventKind(CPU *c) {
    CEv *event = cev_of(ARG(0));
    RET(event ? event->kind : 0);
}
void I__ReleaseEvent(CPU *c) {
    extern uint32_t rt_msg_capture_ptr;
    CEv *event = cev_of(ARG(0));
    if (event && rt_msg_capture_ptr &&
        getenv("RT32_MSG_CAPTURE")) {   // the converted Win32-style message for this event
        static int reports;
        uint32_t msg = rt_msg_capture_ptr;
        if (reports++ < 400)
            fprintf(stderr,
                    "[msg] %c%c%c%c/%u at (%.0f,%.0f) -> hwnd 0x%x msg 0x%x wParam 0x%x lParam 0x%x (x %d y %d)\n",
                    event->cls >> 24, (event->cls >> 16) & 255, (event->cls >> 8) & 255, event->cls & 255, event->kind,
                    event->lx, event->ly, rd32(msg), rd32(msg + 4), rd32(msg + 8), rd32(msg + 12),
                    (int16_t)rd16(msg + 12), (int16_t)rd16(msg + 14));
        rt_msg_capture_ptr = 0;
    }
}
void I__GetEventRetainCount(CPU *c) {
    RET(1);
}
void I__PostEventToQueue(CPU *c) {
    RET(0);
}
// Installed Carbon handlers: SendEventToEventTarget runs the ones for the event's class/kind
// (window target first, then application), stopping at the first that returns noErr.
void I__SendEventToEventTarget(CPU *c) {   // (event, target): our events go to matching installed handlers
    CEv *event = cev_of(ARG(0));
    if (event) {
        static const uint32_t order[2] = { 0x7202u, 0x7200u };   // window target (FAKE_TARGET + 2), then application
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < nchand; i++) {
                CHandler *h = &chand[i];
                if (h->target != order[pass])
                    continue;
                int match = 0;
                for (uint32_t k = 0; k < h->type_count; k++)
                    if (h->types[k][0] == event->cls && h->types[k][1] == event->kind) {
                        match = 1;
                        break;
                    }
                if (!match)
                    continue;
                uint32_t event_ref = ARG(0);
                uint32_t args[3] = { 0x7A00u, event_ref, h->user };
                uint32_t result = guest_call(c, h->handler, 3, args);
                // RT32_CARBON_DEBUG=1: log each Carbon event handler an event goes to, and what it returned
                if (getenv("RT32_CARBON_DEBUG"))
                    fprintf(stderr, "[carbon] %c%c%c%c/%u -> handler %s returned %d\n", event->cls >> 24,
                            (event->cls >> 16) & 255, (event->cls >> 8) & 255, event->cls & 255, event->kind,
                            rt_func_name(h->handler), (int)result);
                if (result == 0) {
                    RET(0);
                    return;
                }
            }
    }
    RET((uint32_t)-9874);   // eventNotHandledErr
}
void I__CallNextEventHandler(CPU *c) {
    RET((uint32_t)-9874);
}
void I__ReceiveNextEvent(CPU *c) {   // (numTypes, list, double timeout (2 slots), pull, EventRef *out)
    uint32_t ntypes = ARG(0);
    uint32_t list = ARG(1);
    uint32_t pull = ARG(4) & 255;
    uint32_t out = ARG(5);
    pthread_mutex_lock(&cev_lock);
    if (cev_head != cev_tail) {
        CEv event = cev_q[cev_head];
        int ok = ntypes == 0;
        for (uint32_t i = 0; i < ntypes && !ok; i++)
            if (rd32(list + 8 * i) == event.cls && rd32(list + 8 * i + 4) == event.kind)
                ok = 1;
        if (ok) {
            if (pull)
                cev_head = (cev_head + 1) & 255;
            pthread_mutex_unlock(&cev_lock);
            uint32_t slot = cev_ring_n++ & 255;
            cev_ring[slot] = event;
            static int logged;
            if (getenv("RT32_CARBON_DEBUG") || logged++ < 4)
                fprintf(stderr, "[carbon] ReceiveNextEvent (from %s) -> %c%c%c%c/%u kcod %u kchr 0x%x\n",
                        rt_func_name(rd32(c->esp)), event.cls >> 24, (event.cls >> 16) & 255, (event.cls >> 8) & 255,
                        event.cls & 255, event.kind, event.kcod, event.kchr);
            if (out)
                wr32(out, CEV_H | slot);
            RET(0);
            return;
        }
    }
    pthread_mutex_unlock(&cev_lock);
    if (out)
        wr32(out, 0);
    RET((uint32_t)-9875);   // eventLoopTimedOutErr
}
// (loop, double delay, double interval, proc, userData, EventLoopTimerRef *out)
void I__InstallEventLoopTimer(CPU *c) {
    static int once;
    if (!once++)
        fprintf(stderr, "[cf] InstallEventLoopTimer: proc 0x%x will NOT fire (timers not implemented)\n", ARG(5));
    if (ARG(7))
        wr32(ARG(7), FAKE_TIMER);
    RET(0);
}
void I__QuitApplicationEventLoop(CPU *c) {
    (void)c;
}
void I__RunApplicationEventLoop(CPU *c) {
    fprintf(stderr, "[cf] RunApplicationEventLoop called: the host owns the event loop\n");
    abort();
}
void I__AEInstallEventHandler(CPU *c) {
    RET(0);
}
// dialogs / alerts: log the text and answer "OK"
void I__GetStandardAlertDefaultParams(CPU *c) {
    RET(0);
}
void I__CreateStandardAlert(CPU *c) {   // (type, CFString error, CFString explanation, params, DialogRef *out)
    char error_text[1024] = "";
    char explanation_text[2048] = "";
    CFTypeRef error = cf(ARG(1));
    CFTypeRef explanation = cf(ARG(2));
    if (error)
        CFStringGetCString((CFStringRef)error, error_text, sizeof error_text, kCFStringEncodingUTF8);
    if (explanation)
        CFStringGetCString((CFStringRef)explanation, explanation_text, sizeof explanation_text, kCFStringEncodingUTF8);
    fprintf(stderr, "[ALERT] %s | %s\n", error_text, explanation_text);
    if (ARG(4))
        wr32(ARG(4), FAKE_DIALOG);
    RET(0);
}
// (dialog, filter, DialogItemIndex *outHit) -> default button
void I__RunStandardAlert(CPU *c) {
    if (ARG(2))
        wr16(ARG(2), 1);
    RET(0);
}
void I__GetDialogWindow(CPU *c) {
    RET(FAKE_WINDOW);
}
void I__AutoSizeDialog(CPU *c) {
    RET(0);
}
void I__RunAppModalLoopForWindow(CPU *c) {
    RET(0);
}
void I__QuitAppModalLoopForWindow(CPU *c) {
    RET(0);
}
void I__CreateWindowFromNib(CPU *c) {
    if (ARG(2))
        wr32(ARG(2), 0);
    RET((uint32_t)-1);
}

// ---------- CoreAudio HAL queries (pass-through) + a fake AUGraph (Wwise output) ----------
// The graph and its nodes are fakes; its output is a real default-output AudioUnit (see ca_render below).
#include <CoreAudio/CoreAudio.h>
#include <AudioToolbox/AudioToolbox.h>
// properties whose value is a CFStringRef (pointer-sized on the host)
static int ca_is_cf(AudioObjectPropertySelector selector) {
    return selector == kAudioObjectPropertyName || selector == kAudioObjectPropertyManufacturer ||
           selector == kAudioDevicePropertyDeviceUID || selector == kAudioDevicePropertyModelUID ||
           selector == kAudioObjectPropertyElementName || selector == kAudioDevicePropertyConfigurationApplication;
}
static AudioObjectPropertyAddress ca_addr(uint32_t g) {
    AudioObjectPropertyAddress address;
    memcpy(&address, G2H(g), 12);
    return address;
}
void I__AudioObjectGetPropertyDataSize(CPU *c) {   // (obj, addr*, qualSize, qual*, UInt32 *outSize)
    AudioObjectPropertyAddress address = ca_addr(ARG(1));
    UInt32 size = 0;
    OSStatus status = AudioObjectGetPropertyDataSize(ARG(0), &address, ARG(2), ARG(3) ? G2H(ARG(3)) : NULL, &size);
    if (ca_is_cf(address.mSelector))
        size = 4;
    if (ARG(4))
        wr32(ARG(4), size);
    RET(status);
}
void I__AudioObjectGetPropertyData(CPU *c) {   // (obj, addr*, qualSize, qual*, UInt32 *ioSize, void *out)
    AudioObjectPropertyAddress address = ca_addr(ARG(1));
    UInt32 size = ARG(4) ? rd32(ARG(4)) : 0;
    OSStatus status;
    if (ca_is_cf(address.mSelector)) {
        CFStringRef string = NULL;
        UInt32 host_size = sizeof string;
        status = AudioObjectGetPropertyData(ARG(0), &address, ARG(2), ARG(3) ? G2H(ARG(3)) : NULL, &host_size, &string);
        if (ARG(5))
            wr32(ARG(5), (status == 0 && string) ? handle_for(string) : 0);
        if (ARG(4))
            wr32(ARG(4), 4);
    } else {
        status = AudioObjectGetPropertyData(ARG(0), &address, ARG(2), ARG(3) ? G2H(ARG(3)) : NULL, &size,
                                            ARG(5) ? G2H(ARG(5)) : NULL);
        if (ARG(4))
            wr32(ARG(4), size);
    }
    if (status) {
        static int reports;
        if (reports++ < 10)
            fprintf(stderr, "[audio] AudioObjectGetPropertyData(obj %u, '%c%c%c%c' scope %u el %u) -> %d\n", ARG(0),
                    address.mSelector >> 24, (address.mSelector >> 16) & 255, (address.mSelector >> 8) & 255,
                    address.mSelector & 255, (unsigned)address.mScope, (unsigned)address.mElement, (int)status);
    }
    RET(status);
}
// (obj, addr*, qualSize, qual*, dataSize, data*): let the game set buffer sizes etc.
void I__AudioObjectSetPropertyData(CPU *c) {
    AudioObjectPropertyAddress address = ca_addr(ARG(1));
    if (ca_is_cf(address.mSelector)) {
        RET(0);
        return;
    }
    // CFRunLoopRef is pointer-sized on the host; NULL = the HAL's own thread
    if (address.mSelector == kAudioHardwarePropertyRunLoop) {
        CFRunLoopRef run_loop = NULL;
        uint32_t handle = ARG(5) ? rd32(ARG(5)) : 0;
        if (handle)
            run_loop = (CFRunLoopRef)cf(handle);
        RET(AudioObjectSetPropertyData(ARG(0), &address, 0, NULL, sizeof run_loop, &run_loop));
        return;
    }
    OSStatus status = AudioObjectSetPropertyData(ARG(0), &address, ARG(2), ARG(3) ? G2H(ARG(3)) : NULL, ARG(4),
                                                 ARG(5) ? G2H(ARG(5)) : NULL);
    {
        static int reports;
        if (reports++ < 10)
            fprintf(stderr,
                    "[audio] AudioObjectSetPropertyData(obj %u, '%c%c%c%c' scope %u, %u bytes, first word %u) -> %d\n",
                    ARG(0), address.mSelector >> 24, (address.mSelector >> 16) & 255, (address.mSelector >> 8) & 255,
                    address.mSelector & 255, (unsigned)address.mScope, ARG(4), ARG(5) ? rd32(ARG(5)) : 0, (int)status);
    }
    RET(status);
}
void I__AudioDeviceSetProperty(CPU *c) {   // deprecated HAL call; accepted and ignored
    RET(0);
}
static uint32_t aug_next = 1;
void I__NewAUGraph(CPU *c) {
    if (ARG(0))
        wr32(ARG(0), 0x7A000000u);
    RET(0);
}
void I__DisposeAUGraph(CPU *c) {
    RET(0);
}
void I__AUGraphAddNode(CPU *c) {   // (graph, desc*, AUNode *out)
    if (ARG(2))
        wr32(ARG(2), aug_next++);
    RET(0);
}
void I__AUGraphNodeInfo(CPU *c) {   // (graph, node, AudioComponentDescription *outDesc, AudioUnit *outUnit)
    if (ARG(2))
        memset(G2H(ARG(2)), 0, 20);
    if (ARG(3))
        wr32(ARG(3), 0x7A100000u + ARG(1));
    RET(0);
}
void I__AUGraphOpen(CPU *c) {
    RET(0);
}
void I__AUGraphClose(CPU *c) {
    RET(0);
}
void I__AUGraphInitialize(CPU *c) {
    RET(0);
}
// The game's mixer (Wwise) feeds its graph through a render callback. A real default-output AudioUnit
// stands in for the whole graph: CoreAudio's IO thread calls ca_render, which runs the guest callback on a
// guest CPU of its own with guest-memory buffers in the 32-bit AudioBufferList layout, then copies the
// samples out. The stream format is the one the game set on its units (or float32 stereo 48 kHz).
#include <AudioToolbox/AudioToolbox.h>
// the 32-bit AudioTimeStamp (64 bytes)
#define TIMESTAMP_SAMPLE_TIME 0
#define TIMESTAMP_HOST_TIME 8
#define TIMESTAMP_FLAGS 56
#define TIMESTAMP_SIZE 64
// the 32-bit AudioBufferList: { mNumberBuffers, AudioBuffer[] } with AudioBuffer { channels, byte size, data }
#define ABL_NUMBER_BUFFERS 0
#define ABL_BUFFERS 4
#define ABL_MAX_BUFFERS 8
#define AUDIOBUFFER_CHANNELS 0
#define AUDIOBUFFER_BYTE_SIZE 4
#define AUDIOBUFFER_DATA 8
#define AUDIOBUFFER_SIZE 12
// the guest's AudioStreamBasicDescription (40 bytes)
#define ASBD_SAMPLE_RATE 0
#define ASBD_FORMAT_ID 8
#define ASBD_FORMAT_FLAGS 12
#define ASBD_BYTES_PER_PACKET 16
#define ASBD_FRAMES_PER_PACKET 20
#define ASBD_BYTES_PER_FRAME 24
#define ASBD_CHANNELS_PER_FRAME 28
#define ASBD_BITS_PER_CHANNEL 32
#define ASBD_SIZE 40
// AURenderCallbackStruct: { inputProc, inputProcRefCon }
#define CALLBACK_PROC 0
#define CALLBACK_REFCON 4
static uint32_t ca_proc;
static uint32_t ca_ref;
static AudioStreamBasicDescription ca_fmt;
static int ca_have_fmt;
static AudioUnit ca_out;
static OSStatus ca_render(void *refcon, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                          UInt32 frames, AudioBufferList *io) {
    (void)refcon;
    (void)bus;
    static CPU *audio_cpu;
    static uint32_t g_flags;
    static uint32_t g_ts;
    static uint32_t g_abl;
    static uint32_t g_data;
    static uint32_t g_cap;
    uint32_t buffer_count = io->mNumberBuffers;
    uint32_t bytes = io->mBuffers[0].mDataByteSize;
    if (!audio_cpu) {
        audio_cpu = cpu_new(1u << 20);
        g_flags = gmalloc(16);
        g_ts = gmalloc(TIMESTAMP_SIZE);
        g_abl = gmalloc(ABL_BUFFERS + AUDIOBUFFER_SIZE * ABL_MAX_BUFFERS);
    }
    if (bytes * buffer_count > g_cap) {
        if (g_data)
            gfree(g_data);
        g_cap = bytes * buffer_count;
        g_data = gmalloc(g_cap);
    }
    wr32(g_flags, *flags);
    memset(G2H(g_ts), 0, TIMESTAMP_SIZE);
    if (ts) {
        wrd(g_ts + TIMESTAMP_SAMPLE_TIME, ts->mSampleTime);
        wr64(g_ts + TIMESTAMP_HOST_TIME, ts->mHostTime);
        wr32(g_ts + TIMESTAMP_FLAGS, ts->mFlags & ~kAudioTimeStampWordClockTimeValid);
    }
    wr32(g_abl + ABL_NUMBER_BUFFERS, buffer_count);
    for (uint32_t i = 0; i < buffer_count && i < ABL_MAX_BUFFERS; i++) {
        wr32(g_abl + ABL_BUFFERS + AUDIOBUFFER_CHANNELS + AUDIOBUFFER_SIZE * i, io->mBuffers[i].mNumberChannels);
        wr32(g_abl + ABL_BUFFERS + AUDIOBUFFER_BYTE_SIZE + AUDIOBUFFER_SIZE * i, bytes);
        wr32(g_abl + ABL_BUFFERS + AUDIOBUFFER_DATA + AUDIOBUFFER_SIZE * i, g_data + i * bytes);
    }
    memset(G2H(g_data), 0, bytes * buffer_count);
    uint32_t args[6] = { ca_ref, g_flags, g_ts, 0, frames, g_abl };
    uint32_t result = guest_call(audio_cpu, ca_proc, 6, args);
    for (uint32_t i = 0; i < buffer_count && i < ABL_MAX_BUFFERS; i++) {
        uint32_t guest_data = rd32(g_abl + ABL_BUFFERS + AUDIOBUFFER_DATA + AUDIOBUFFER_SIZE * i);
        uint32_t guest_bytes = rd32(g_abl + ABL_BUFFERS + AUDIOBUFFER_BYTE_SIZE + AUDIOBUFFER_SIZE * i);
        if (guest_bytes > io->mBuffers[i].mDataByteSize)
            guest_bytes = io->mBuffers[i].mDataByteSize;
        memcpy(io->mBuffers[i].mData, G2H(guest_data), guest_bytes);
    }
    *flags = rd32(g_flags);
    static int renders;
    if (renders++ == 0)
        fprintf(stderr, "[audio] first render: %u frames, %u buffers of %u bytes, guest returned %d\n", frames,
                buffer_count, bytes, (int)result);
    return 0;
}
void I__AUGraphStart(CPU *c) {
    if (!ca_proc) {
        fprintf(stderr, "[audio] AUGraphStart without a render callback: silent\n");
        RET(0);
        return;
    }
    // RT32_NO_AUDIO=1: AUGraphStart starts nothing: the game runs silent
    if (getenv("RT32_NO_AUDIO")) {
        fprintf(stderr, "[audio] RT32_NO_AUDIO: silent\n");
        RET(0);
        return;
    }
    if (!ca_out) {
        AudioComponentDescription description = { kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput,
                                                  kAudioUnitManufacturer_Apple, 0, 0 };
        AudioComponent comp = AudioComponentFindNext(NULL, &description);
        if (!comp || AudioComponentInstanceNew(comp, &ca_out)) {
            fprintf(stderr, "[audio] no default output unit\n");
            RET(0);
            return;
        }
        if (!ca_have_fmt) {
            ca_fmt = (AudioStreamBasicDescription){ 48000,
                                                    kAudioFormatLinearPCM,
                                                    kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                                                        kAudioFormatFlagIsNonInterleaved,
                                                    4,
                                                    1,
                                                    4,
                                                    2,
                                                    32,
                                                    0 };
        }
        OSStatus format_status = AudioUnitSetProperty(ca_out, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0,
                                                      &ca_fmt, sizeof ca_fmt);
        AURenderCallbackStruct callback = { ca_render, NULL };
        OSStatus callback_status = AudioUnitSetProperty(ca_out, kAudioUnitProperty_SetRenderCallback,
                                                        kAudioUnitScope_Input, 0, &callback, sizeof callback);
        OSStatus init_status = AudioUnitInitialize(ca_out);
        fprintf(stderr, "[audio] output: %.0f Hz, %u ch, %u bits, flags 0x%x (format %d, callback %d, init %d)\n",
                ca_fmt.mSampleRate, (unsigned)ca_fmt.mChannelsPerFrame, (unsigned)ca_fmt.mBitsPerChannel,
                (unsigned)ca_fmt.mFormatFlags, (int)format_status, (int)callback_status, (int)init_status);
    }
    OSStatus start_status = AudioOutputUnitStart(ca_out);
    fprintf(stderr, "[audio] AUGraphStart -> real output %s (%d)\n", start_status ? "FAILED" : "started",
            (int)start_status);
    RET(0);
}
void I__AUGraphStop(CPU *c) {
    if (ca_out)
        AudioOutputUnitStop(ca_out);
    RET(0);
}
void I__AUGraphConnectNodeInput(CPU *c) {
    RET(0);
}
void I__AUGraphSetNodeInputCallback(CPU *c) {   // (graph, node, bus, const AURenderCallbackStruct *{proc, refCon})
    if (ARG(3)) {
        ca_proc = rd32(ARG(3) + CALLBACK_PROC);
        ca_ref = rd32(ARG(3) + CALLBACK_REFCON);
        fprintf(stderr, "[audio] render callback proc=%s refCon=0x%x (node %u bus %u)\n", rt_func_name(ca_proc), ca_ref,
                ARG(1), ARG(2));
    }
    RET(0);
}
void I__AudioUnitSetProperty(CPU *c) {   // (unit, prop, scope, element, data*, size)
    uint32_t prop = ARG(1);
    uint32_t scope = ARG(2);
    uint32_t element = ARG(3);
    uint32_t data = ARG(4);
    uint32_t size = ARG(5);
    if (prop == kAudioUnitProperty_StreamFormat && data && size >= ASBD_SIZE) {
        AudioStreamBasicDescription format;
        format.mSampleRate = rdd(data + ASBD_SAMPLE_RATE);
        format.mFormatID = rd32(data + ASBD_FORMAT_ID);
        format.mFormatFlags = rd32(data + ASBD_FORMAT_FLAGS);
        format.mBytesPerPacket = rd32(data + ASBD_BYTES_PER_PACKET);
        format.mFramesPerPacket = rd32(data + ASBD_FRAMES_PER_PACKET);
        format.mBytesPerFrame = rd32(data + ASBD_BYTES_PER_FRAME);
        format.mChannelsPerFrame = rd32(data + ASBD_CHANNELS_PER_FRAME);
        format.mBitsPerChannel = rd32(data + ASBD_BITS_PER_CHANNEL);
        format.mReserved = 0;
        fprintf(stderr,
                "[audio] SetProperty StreamFormat unit 0x%x scope %u el %u: %.0f Hz, %u ch, %u bits, flags 0x%x, %u "
                "bytes/frame\n",
                ARG(0), scope, element, format.mSampleRate, (unsigned)format.mChannelsPerFrame,
                (unsigned)format.mBitsPerChannel, (unsigned)format.mFormatFlags, (unsigned)format.mBytesPerFrame);
        if (scope == kAudioUnitScope_Input && format.mFormatID == kAudioFormatLinearPCM) {
            ca_fmt = format;
            ca_have_fmt = 1;
        }
    } else if (prop == kAudioUnitProperty_SetRenderCallback && data) {
        ca_proc = rd32(data + CALLBACK_PROC);
        ca_ref = rd32(data + CALLBACK_REFCON);
        fprintf(stderr, "[audio] SetRenderCallback proc=%s refCon=0x%x\n", rt_func_name(ca_proc), ca_ref);
    } else {
        static int reports;
        if (reports++ < 12)
            fprintf(stderr, "[audio] SetProperty %u scope %u el %u size %u (ignored)\n", prop, scope, element, size);
    }
    RET(0);
}
void I__AudioUnitSetParameter(CPU *c) {
    RET(0);
}
void I__AudioUnitUninitialize(CPU *c) {
    RET(0);
}
void I__AudioOutputUnitStop(CPU *c) {
    if (ca_out)
        AudioOutputUnitStop(ca_out);
    RET(0);
}

// ---------- keyboard layout (Text Input Sources + UCKeyTranslate) ----------
#include <Carbon/Carbon.h>
uint32_t rt_import_addr(const char *name);
// data imports start as zeroed blocks: store real keys in them before the game reads them
static void tis_consts(void) {
    static int done;
    if (done)
        return;
    done = 1;
    wr32(rt_import_addr("_kTISPropertyInputSourceLanguages"), hret(kTISPropertyInputSourceLanguages));
    wr32(rt_import_addr("_kTISPropertyUnicodeKeyLayoutData"), hret(kTISPropertyUnicodeKeyLayoutData));
}
void I__TISCopyCurrentKeyboardLayoutInputSource(CPU *c) {
    tis_consts();
    RET(handle_for(TISCopyCurrentKeyboardLayoutInputSource()));
}
void I__TISGetInputSourceProperty(CPU *c) {   // (source, key) -> unretained ("Get")
    tis_consts();
    CFTypeRef key = cf(ARG(1));
    if (!key) {
        fprintf(stderr, "[cf] TISGetInputSourceProperty: key 0x%x unknown (placeholder not filled in time?)\n", ARG(1));
        RET(0);
        return;
    }
    RET(hret(TISGetInputSourceProperty((TISInputSourceRef)cf(ARG(0)), (CFStringRef)key)));
}
// (layout*, vkey, action, modifiers, kbdType, options, UInt32 *deadKeyState, UniCharCount max,
// UniCharCount *actual, UniChar *out)
void I__UCKeyTranslate(CPU *c) {
    UInt32 dead = ARG(6) ? rd32(ARG(6)) : 0;
    UniCharCount length = 0;
    OSStatus status = UCKeyTranslate((const UCKeyboardLayout *)G2H(ARG(0)), (UInt16)ARG(1), (UInt16)ARG(2), ARG(3),
                                     ARG(4), ARG(5), &dead, (UniCharCount)ARG(7), &length, (UniChar *)G2H(ARG(9)));
    if (ARG(6))
        wr32(ARG(6), dead);
    if (ARG(8))
        wr32(ARG(8), (uint32_t)length);
    RET(status);
}

// ---------- run loop: the host owns the real one. Sources are accepted and ignored; pumping reports "timed out".
#define FAKE_RLSOURCE 0x7A800000u
void I__CFRunLoopAddSource(CPU *c) {
    (void)c;
}
void I__CFRunLoopRemoveSource(CPU *c) {
    (void)c;
}
void I__CFRunLoopContainsSource(CPU *c) {
    RET(0);
}
void I__CFRunLoopSourceCreate(CPU *c) {
    static int once;
    if (!once++)
        fprintf(stderr, "[cf] CFRunLoopSourceCreate: custom run-loop sources are never signalled\n");
    RET(FAKE_RLSOURCE);
}
void I__CFRunLoopRunInMode(CPU *c) {   // kCFRunLoopRunTimedOut
    RET(3);
}
void I__CFRunLoopStop(CPU *c) {
    (void)c;
}
void I__CFRunLoopRun(CPU *c) {
    fprintf(stderr, "[cf] CFRunLoopRun called from %s: would block forever\n", rt_func_name(rd32(c->esp)));
    abort();
}

// ---------- Carbon odds and ends (BioShock Infinite) ----------
void I__BeginUpdate(CPU *c) {
    (void)c;
}
void I__EndUpdate(CPU *c) {
    (void)c;
}
void I__HLock(CPU *c) {
    (void)c;
}
void I__HUnlock(CPU *c) {
    (void)c;
}
void I__DisposeHandle(CPU *c) {
    (void)c;
}
void I__ReleaseResource(CPU *c) {
    (void)c;
}
void I__GetIntlResource(CPU *c) {
    RET(0);
}
// only one process exists for the game
void I__SameProcess(CPU *c) {
    if (ARG(2))
        *(uint8_t *)G2H(ARG(2)) = 1;
    RET(0);
}
// procNotFound: no process information is given out
void I__GetProcessInformation(CPU *c) {
    RET((uint32_t)-600);
}
void I__CSCopyMachineName(CPU *c) {
    RET(handle_for(CSCopyMachineName()));
}
void I__CSCopyUserName(CPU *c) {
    RET(handle_for(CSCopyUserName((Boolean)ARG(0))));
}
// Foundation C functions returning toll-free bridged objects (NSArray/NSString == CFArray/CFString)
extern CFArrayRef NSSearchPathForDirectoriesInDomains(unsigned long dir, unsigned long mask, signed char expand);
extern CFStringRef NSTemporaryDirectory(void);
void I__NSSearchPathForDirectoriesInDomains(CPU *c) {
    CFArrayRef array = NSSearchPathForDirectoriesInDomains(ARG(0), ARG(1), (signed char)ARG(2));
    RET(array ? handle_for(CFRetain(array)) : 0);
}
void I__NSTemporaryDirectory(CPU *c) {
    CFStringRef path = NSTemporaryDirectory();
    RET(path ? handle_for(CFRetain(path)) : 0);
}

// ---------- exports for objc.c: Cocoa objects that are toll-free bridged to CF live in the CF handle table ----------
uint32_t cf_export_handle(const void *o) {   // takes ownership of one reference
    return handle_for((CFTypeRef)o);
}
const void *cf_export_obj(uint32_t h) {
    return cf(h);
}
int cf_is_handle(uint32_t h) {
    return h >= 0x1000 && h < 0xF0000000u && rd32(h) == CF_MAGIC;
}
void cf_export_retain(uint32_t h) {
    cf_retain_h(h);
}
void cf_export_release(uint32_t h) {
    cf_release_h(h);
}

// ---------- Quartz images (the game builds its mouse-cursor image from raw pixels) ----------
// the name is usually a data import (kCGColorSpaceGenericRGB...) we don't map: use sRGB
void I__CGColorSpaceCreateWithName(CPU *c) {
    CFTypeRef name = cf(ARG(0));
    CGColorSpaceRef space = name ? CGColorSpaceCreateWithName((CFStringRef)name) : NULL;
    if (!space)
        space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    RET(handle_for(space));
}
void I__CGDataProviderCreateWithCFData(CPU *c) {
    CFTypeRef data = cf(ARG(0));
    RET(data ? handle_for(CGDataProviderCreateWithCFData((CFDataRef)data)) : 0);
}
// (w, h, bitsPerComponent, bitsPerPixel, bytesPerRow, space, bitmapInfo, provider, decode*, interpolate, intent)
void I__CGImageCreate(CPU *c) {
    CGImageRef image =
        CGImageCreate(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), (CGColorSpaceRef)cf(ARG(5)), (CGBitmapInfo)ARG(6),
                      (CGDataProviderRef)cf(ARG(7)), NULL, (bool)(ARG(9) & 1), (CGColorRenderingIntent)ARG(10));
    static int reports;
    if (reports++ < 3)
        fprintf(stderr, "[cg] CGImageCreate %ux%u bpp %u -> %s\n", ARG(0), ARG(1), ARG(3), image ? "ok" : "failed");
    RET(image ? handle_for(image) : 0);
}
void I__CGColorSpaceRelease(CPU *c) {
    if (cf(ARG(0)))
        I__CFRelease(c);
}
void I__CGDataProviderRelease(CPU *c) {
    if (cf(ARG(0)))
        I__CFRelease(c);
}
void I__CGImageRelease(CPU *c) {
    if (cf(ARG(0)))
        I__CFRelease(c);
}
void I__CGImageGetWidth(CPU *c) {
    CFTypeRef image = cf(ARG(0));
    RET(image ? (uint32_t)CGImageGetWidth((CGImageRef)image) : 0);
}
void I__CGImageGetHeight(CPU *c) {
    CFTypeRef image = cf(ARG(0));
    RET(image ? (uint32_t)CGImageGetHeight((CGImageRef)image) : 0);
}

// ---------- CGContext drawing: real only when the context is a real CG object; the fake NSGraphicsContext's
// graphicsPort is 0, so cursor-image drawing into it is a no-op (the game draws its own cursor in-engine) ----------
#define CGX ((CGContextRef)cf(ARG(0)))
#define RECT(i) CGRectMake(ARGF(i), ARGF((i) + 1), ARGF((i) + 2), ARGF((i) + 3))
// (ctx, CGRect, image)
void I__CGContextDrawImage(CPU *c) {
    if (CGX && cf(ARG(5)))
        CGContextDrawImage(CGX, RECT(1), (CGImageRef)cf(ARG(5)));
}
void I__CGContextClipToRect(CPU *c) {
    if (CGX)
        CGContextClipToRect(CGX, RECT(1));
}
void I__CGContextFillRect(CPU *c) {
    if (CGX)
        CGContextFillRect(CGX, RECT(1));
}
void I__CGContextStrokeRect(CPU *c) {
    if (CGX)
        CGContextStrokeRect(CGX, RECT(1));
}
void I__CGContextStrokeRectWithWidth(CPU *c) {
    if (CGX)
        CGContextStrokeRectWithWidth(CGX, RECT(1), ARGF(5));
}
void I__CGContextSaveGState(CPU *c) {
    if (CGX)
        CGContextSaveGState(CGX);
}
void I__CGContextRestoreGState(CPU *c) {
    if (CGX)
        CGContextRestoreGState(CGX);
}
void I__CGContextSetRGBFillColor(CPU *c) {
    if (CGX)
        CGContextSetRGBFillColor(CGX, ARGF(1), ARGF(2), ARGF(3), ARGF(4));
}
void I__CGContextSetRGBStrokeColor(CPU *c) {
    if (CGX)
        CGContextSetRGBStrokeColor(CGX, ARGF(1), ARGF(2), ARGF(3), ARGF(4));
}
void I__CGContextSetTextMatrix(CPU *c) {
    if (CGX)
        CGContextSetTextMatrix(CGX, CGAffineTransformMake(ARGF(1), ARGF(2), ARGF(3), ARGF(4), ARGF(5), ARGF(6)));
}
void I__CGContextRelease(CPU *c) {
    if (CGX)
        I__CFRelease(c);
}
void I__GetWindowPropertySize(CPU *c) {
    WinProp *prop = wprop(ARG(0), ARG(1), ARG(2), 0);
    if (!prop) {
        RET((uint32_t)-5604);
        return;
    }
    if (ARG(3))
        wr32(ARG(3), prop->size);
    RET(0);
}
void I__RemoveWindowProperty(CPU *c) {
    WinProp *prop = wprop(ARG(0), ARG(1), ARG(2), 0);
    if (prop)
        prop->win = 0;
    RET(0);
}
