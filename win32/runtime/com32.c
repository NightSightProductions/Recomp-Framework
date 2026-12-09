#include "com32.h"
#include <time.h>

#define COM_MAGIC 0xC0C0A32Bu
// the guest side of a wrapped object: { vtable +0, COM_MAGIC +4, index into objects +8 } (16 bytes)
#define GUEST_VTABLE 0
#define GUEST_MAGIC 4
#define GUEST_INDEX 8
#define GUEST_SIZE 16
#define E_POINTER 0x80004003u
#define MAX_OBJECTS (1 << 20)
// host objects by guest index; a freed entry holds the index of the next free one (0 ends the list)
static ComObj **objects;
static uint32_t object_count = 1;   // index 0 is never used: it marks "not one of ours" and ends the free list
static uint32_t free_head;
static pthread_mutex_t objects_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    const ComClass *cls;
    int method_index;
} Slot;

// RT_COM_CALLSITES=1: count every COM call by (method, guest return address) and write the histogram to
// <data dir>/com_callsites.txt at exit (tools/callsites.py maps return addresses to the calling functions)
#define CALLSITE_SLOTS (1 << 16)
typedef struct {
    const Slot *slot;
    uint32_t return_address;
    uint64_t count;
} CallSite;
static CallSite *callsites;   // open-addressing hash table of CALLSITE_SLOTS entries
static pthread_mutex_t callsites_mutex = PTHREAD_MUTEX_INITIALIZER;
static void cs_dump(void) {
    char path[1200];
    snprintf(path, sizeof path, "%s/com_callsites.txt", rt_data_dir);
    FILE *file = fopen(path, "w");
    if (!file)
        return;
    pthread_mutex_lock(&callsites_mutex);
    for (int i = 0; i < CALLSITE_SLOTS; i++)
        if (callsites[i].slot)
            fprintf(file, "%llu %08x %s::%s\n", (unsigned long long)callsites[i].count, callsites[i].return_address,
                    callsites[i].slot->cls->name,
                    callsites[i].slot->cls->methods[callsites[i].slot->method_index].name);
    pthread_mutex_unlock(&callsites_mutex);
    fclose(file);
    rt_log("[com] call sites written to %s", path);
}
static void cs_count(const Slot *slot, uint32_t return_address) {
    pthread_mutex_lock(&callsites_mutex);
    if (!callsites) {
        callsites = calloc(CALLSITE_SLOTS, sizeof *callsites);
        atexit(cs_dump);
    }
    // Knuth's multiplicative hash of the return address, mixed with the method
    uint32_t bucket = (return_address * 2654435761u ^ (uint32_t)((uintptr_t)slot >> 3)) & (CALLSITE_SLOTS - 1);
    for (int probe = 0; probe < CALLSITE_SLOTS; probe++, bucket = (bucket + 1) & (CALLSITE_SLOTS - 1)) {
        CallSite *entry = &callsites[bucket];
        if (!entry->slot) {
            entry->slot = slot;
            entry->return_address = return_address;
        }
        if (entry->slot == slot && entry->return_address == return_address) {
            entry->count++;
            break;
        }
    }
    // also write the histogram every 10 seconds or so, for a game that is killed rather than exits
    static uint64_t calls;
    static uint64_t last_dump_time;
    int dump = 0;
    if ((++calls & 0xFFFF) == 0) {
        uint64_t now = (uint64_t)time(NULL);
        if (now - last_dump_time >= 10) {
            last_dump_time = now;
            dump = 1;
        }
    }
    pthread_mutex_unlock(&callsites_mutex);
    if (dump)
        cs_dump();
}
void com_callsites_dump(void) {
    if (callsites)
        cs_dump();
}

static void trampoline(CPU *c, uintptr_t ctx) {
    const Slot *slot = (const Slot *)ctx;
    const ComMethod *method = &slot->cls->methods[slot->method_index];
    ComObj *self = com_host(ARG(0));
    uint32_t result;
    static int count_callsites = -1;
    if (count_callsites < 0)
        count_callsites = getenv("RT_COM_CALLSITES") != NULL;
    if (count_callsites)
        cs_count(slot, rd32(c->esp));
    if (!self) {
        rt_log("[com] %s::%s on a foreign object 0x%x", slot->cls->name, method->name, ARG(0));
        result = E_POINTER;
    } else if (method->fn)
        result = method->fn(c, self, method);
    else {
        static const char *seen[1024];
        static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++)
            if (seen[i] == method->name)
                known = 1;
        if (!known && nseen < 1024) {
            seen[nseen++] = method->name;
            rt_log("[com] unimplemented %s::%s -> 0x%x", slot->cls->name, method->name, method->dflt);
        }
        result = method->dflt;
    }
    // RT_TRACE_COM=1: log every COM method call
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_TRACE_COM") != NULL;
    if (trace) {
        char args[96] = "";
        size_t length = 0;
        for (int i = 1; i < method->nargs && length < sizeof args - 12; i++)
            length += (size_t)snprintf(args + length, sizeof args - length, "%s%x", i > 1 ? "," : "", ARG(i));
        rt_log("[com] %s::%s(%s) -> 0x%x", slot->cls->name, method->name, args, result);
    }
    c->eax = result;
    c->esp += 4u * method->nargs;
}

static uint32_t build_vtable(const ComClass *cls) {
    uint32_t vtable = gcalloc((uint32_t)cls->nmethods, 4);
    Slot *slots = calloc((size_t)cls->nmethods, sizeof *slots);
    for (int i = 0; i < cls->nmethods; i++) {
        slots[i] = (Slot){ cls, i };
        char *method_name = malloc(128);
        snprintf(method_name, 128, "%s::%s", cls->name, cls->methods[i].name);
        wr32(vtable + 4u * (uint32_t)i, rt_host_fn_ctx(trampoline, (uintptr_t)&slots[i], method_name));
    }
    return vtable;
}

uint32_t com_wrap(ComObj *o, const ComClass *cls) {
    pthread_mutex_lock(&objects_mutex);
    if (!objects)
        objects = calloc(MAX_OBJECTS, sizeof *objects);
    if (!cls->vtable)
        ((ComClass *)cls)->vtable = build_vtable(cls);
    uint32_t index;
    if (free_head) {
        index = free_head;
        free_head = (uint32_t)(uintptr_t)objects[index];
    } else {
        if (object_count >= MAX_OBJECTS)
            rt_fatal("too many COM objects");
        index = object_count++;
    }
    objects[index] = o;
    pthread_mutex_unlock(&objects_mutex);
    o->cls = cls;
    o->refs = 1;
    o->guest = gcalloc(1, GUEST_SIZE);
    wr32(o->guest + GUEST_VTABLE, cls->vtable);
    wr32(o->guest + GUEST_MAGIC, COM_MAGIC);
    wr32(o->guest + GUEST_INDEX, index);
    return o->guest;
}

ComObj *com_host(uint32_t guest) {
    if (!guest || rd32(guest + GUEST_MAGIC) != COM_MAGIC)
        return NULL;
    uint32_t index = rd32(guest + GUEST_INDEX);
    return index && index < object_count ? objects[index] : NULL;
}

uint32_t com_addref(ComObj *o) {
    return (uint32_t)__atomic_add_fetch(&o->refs, 1, __ATOMIC_SEQ_CST);
}
uint32_t com_release(ComObj *o) {
    int refs = __atomic_sub_fetch(&o->refs, 1, __ATOMIC_SEQ_CST);
    if (refs == 0) {
        uint32_t guest = o->guest;
        uint32_t index = rd32(guest + GUEST_INDEX);
        if (o->cls->destroy)
            o->cls->destroy(o);
        pthread_mutex_lock(&objects_mutex);
        objects[index] = (ComObj *)(uintptr_t)free_head;
        free_head = index;
        pthread_mutex_unlock(&objects_mutex);
        wr32(guest + GUEST_MAGIC, 0);
        gfree(guest);
    }
    return (uint32_t)(refs < 0 ? 0 : refs);
}
void com_unwrap_free(ComObj *o) {
    uint32_t guest = o->guest;
    uint32_t index = rd32(guest + GUEST_INDEX);
    pthread_mutex_lock(&objects_mutex);
    objects[index] = (ComObj *)(uintptr_t)free_head;
    free_head = index;
    pthread_mutex_unlock(&objects_mutex);
    wr32(guest + GUEST_MAGIC, 0);
    gfree(guest);
}
uint32_t com_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    // the game asks for the interface it already has (or a base): hand back this object
    if (M(2)) {
        wr32(M(2), self->guest);
        com_addref(self);
    }
    return 0;
}
uint32_t com_AddRef(CPU *c, ComObj *self, const ComMethod *m) {
    return com_addref(self);
}
uint32_t com_Release(CPU *c, ComObj *self, const ComMethod *m) {
    return com_release(self);
}
