// Native replacement switch for the win32 target (see rt32.h: natives, CALL_ORIG).
#include <stdlib.h>
#include <string.h>
#include "rt32.h"

// RT_NATIVE_OFF=all or a comma list of guest addresses (hex): those replacements are switched off and the
// translated guest code (F_<addr>__orig) runs instead. For A/B testing a native against the original.
int rt_native_enabled(uint32_t address) {
    const char *switched_off = getenv("RT_NATIVE_OFF");
    if (!switched_off || !*switched_off)
        return 1;
    if (!strcmp(switched_off, "all")) {
        rt_log("[native] 0x%x: using the translated code", address);
        return 0;
    }
    for (const char *cursor = switched_off; *cursor;) {
        char *end;
        unsigned long listed = strtoul(cursor, &end, 16);
        if (end == cursor)
            break;
        if (listed == address) {
            rt_log("[native] 0x%x: using the translated code", address);
            return 0;
        }
        cursor = *end ? end + 1 : end;   // past the comma
    }
    return 1;
}
