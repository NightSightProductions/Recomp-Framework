// Controller-discovery subset of WMI: root\cimv2 / Win32_PNPEntity. DirectInput and WMI use the
// same connected-device snapshot and Windows-facing identity as the XInput backend.
#include "rt.h"
#include "gamepad.h"
#include "oleaut32.h"
#include <pthread.h>
#include <stdatomic.h>
#include <ctype.h>

#define S_OK 0
#define S_FALSE 1
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_OUTOFMEMORY 0x8007000Eu
#define REGDB_E_CLASSNOTREG 0x80040154u
#define WBEM_E_NOT_FOUND 0x80041002u
#define WBEM_E_NOT_SUPPORTED 0x8004100Cu
#define WBEM_E_INVALID_NAMESPACE 0x8004100Eu
#define WBEM_E_INVALID_CLASS 0x80041010u
#define WBEM_E_INVALID_PARAMETER 0x80041008u

typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } Guid;
static const Guid clsid_locator = {0x4590F811,0x1D3A,0x11D0,{0x89,0x1F,0,0xAA,0,0x4B,0x2E,0x24}};
static const Guid iid_unknown = {0,0,0,{0xC0,0,0,0,0,0,0,0x46}};
enum { LOC, SVC, ENM, CLS };
static const Guid iids[] = {
    {0xDC12A687,0x737F,0x11CF,{0x88,0x4D,0,0xAA,0,0x4B,0x2E,0x24}},
    {0x9556DC99,0x828C,0x11CF,{0xA3,0x7E,0,0xAA,0,0x32,0x40,0xC7}},
    {0x027947E1,0xD731,0x11CE,{0xA3,0x57,0,0,0,0,0,1}},
    {0xDC12A681,0x737F,0x11CF,{0x88,0x4D,0,0xAA,0,0x4B,0x2E,0x24}},
};
typedef struct {
    uint64_t vtbl;
    atomic_uint refs;
    int kind, count, pos;
    pthread_mutex_t mu;
    GamepadInfo pads[GAMEPAD_SLOTS];
} WB;
static uint64_t vtables[4][27];
static pthread_once_t once = PTHREAD_ONCE_INIT;
static int guid_is(uint64_t p, const Guid *g) { return p && !memcmp(PTR(p), g, 16); }
static int wide_is(uint64_t p, const char *s) {
    if (!p) return 0;
    for (; *s; s++, p += 2) if (rd16(p) != (unsigned char)*s && rd16(p) != (unsigned char)toupper((unsigned char)*s)) return 0;
    return !rd16(p);
}
static WB *object(int kind) {
    WB *w = calloc(1, sizeof *w);
    if (w) { w->vtbl = G(vtables[kind]); atomic_init(&w->refs, 1); w->kind = kind; pthread_mutex_init(&w->mu, NULL); }
    return w;
}
static void wqi(CPU *c) {
    WB *w = PTR(A0);
    if (!A2) { RET(E_POINTER); return; }
    wr64(A2, 0);
    if (!guid_is(A1, &iid_unknown) && !guid_is(A1, &iids[w->kind])) { RET(E_NOINTERFACE); return; }
    atomic_fetch_add(&w->refs, 1); wr64(A2, A0); RET(S_OK);
}
static void wadd(CPU *c) { WB *w = PTR(A0); RET(atomic_fetch_add(&w->refs, 1) + 1); }
static void wrel(CPU *c) {
    WB *w = PTR(A0); unsigned n = atomic_fetch_sub(&w->refs, 1) - 1;
    if (!n) { pthread_mutex_destroy(&w->mu); free(w); }
    RET(n);
}
static void unsupported(CPU *c) { RET(WBEM_E_NOT_SUPPORTED); }

// IWbemLocator::ConnectServer(namespace, user, password, locale, flags, authority, context, **services)
static void loc_connect(CPU *c) {
    uint64_t out = AN(8);
    if (!out) { RET(E_POINTER); return; }
    wr64(out, 0);
    if (!wide_is(A1, "root\\cimv2") && !wide_is(A1, "\\\\.\\root\\cimv2")) { RET(WBEM_E_INVALID_NAMESPACE); return; }
    WB *w = object(SVC);
    wr64(out, G(w)); RET(w ? S_OK : E_OUTOFMEMORY);
}
// IWbemServices::CreateInstanceEnum(class, flags, context, **enumerator)
static void svc_enum(CPU *c) {
    uint64_t out = AN(4);
    if (!out) { RET(E_POINTER); return; }
    wr64(out, 0);
    if (!wide_is(A1, "win32_pnpentity")) { RET(WBEM_E_INVALID_CLASS); return; }
    WB *w = object(ENM);
    if (!w) { RET(E_OUTOFMEMORY); return; }
    w->count = gamepad_snapshot(w->pads);
    if (getenv("RT_INPUT_TRACE")) rt_log("[wbem] Win32_PNPEntity snapshot: %d controller(s)\n", w->count);
    wr64(out, G(w)); RET(S_OK);
}
static void enm_reset(CPU *c) {
    WB *w = PTR(A0); pthread_mutex_lock(&w->mu); w->pos = 0; pthread_mutex_unlock(&w->mu); RET(S_OK);
}
// IEnumWbemClassObject::Next(timeout, count, objects[], *returned).
// WBEM_S_FALSE means fewer than count objects, even when the partial batch is nonempty.
static void enm_next(CPU *c) {
    WB *w = PTR(A0); uint32_t want = (uint32_t)A2, got = 0;
    uint64_t out = A3, returned = AN(4);
    if (returned) wr32(returned, 0);
    if (!returned || (want && !out)) { RET(WBEM_E_INVALID_PARAMETER); return; }
    pthread_mutex_lock(&w->mu);
    uint32_t hr = S_OK;
    while (got < want && w->pos < w->count) {
        WB *item = object(CLS);
        if (!item) { hr = E_OUTOFMEMORY; break; }
        item->pads[0] = w->pads[w->pos++];
        wr64(out + 8ull * got++, G(item));
    }
    pthread_mutex_unlock(&w->mu);
    wr32(returned, got);
    if (getenv("RT_INPUT_TRACE")) rt_log("[wbem] Next(%u) -> %u\n", want, got);
    RET(hr ? hr : got == want ? S_OK : S_FALSE);
}
static void enm_clone(CPU *c) {
    WB *w = PTR(A0);
    if (!A1) { RET(E_POINTER); return; }
    wr64(A1, 0);
    WB *copy = object(ENM);
    if (!copy) { RET(E_OUTOFMEMORY); return; }
    pthread_mutex_lock(&w->mu);
    copy->pos = w->pos; copy->count = w->count; memcpy(copy->pads, w->pads, sizeof w->pads);
    pthread_mutex_unlock(&w->mu);
    wr64(A1, G(copy)); RET(S_OK);
}
static void enm_skip(CPU *c) {
    WB *w = PTR(A0); uint32_t want = (uint32_t)A2;
    pthread_mutex_lock(&w->mu);
    uint32_t got = (uint32_t)(w->count - w->pos); if (got > want) got = want;
    w->pos += got; pthread_mutex_unlock(&w->mu); RET(got == want ? S_OK : S_FALSE);
}
// IWbemClassObject::Get(name, flags, VARIANT*, CIMTYPE*, flavor*). Win64 VARIANT is 24 bytes.
static void cls_get(CPU *c) {
    WB *w = PTR(A0); uint64_t val = A3;
    if (!val) { RET(E_POINTER); return; }
    memset(PTR(val), 0, 24);
    const char *text;
    if (wide_is(A1, "deviceid") || wide_is(A1, "pnpdeviceid")) text = w->pads[0].device_id;
    else if (wide_is(A1, "name") || wide_is(A1, "caption")) text = w->pads[0].name;
    else { RET(WBEM_E_NOT_FOUND); return; }
    uint16_t *wide = utf8_to_w16(text);
    if (!wide) { RET(E_OUTOFMEMORY); return; }
    uint16_t *bstr = rt_bstr_alloc(wide, (uint32_t)w16len(wide)); free(wide);
    if (!bstr) { RET(E_OUTOFMEMORY); return; }
    wr16(val, 8); wr64(val + 8, G(bstr));
    if (AN(4)) wr32(AN(4), 8);   // CIM_STRING
    if (AN(5)) wr32(AN(5), 0);
    if (getenv("RT_INPUT_TRACE")) rt_log("[wbem] Get -> %s\n", text);
    RET(S_OK);
}
static void build(void) {
    const int sizes[] = {4, 26, 8, 27};
    for (int k = 0; k < 4; k++) {
        for (int i = 0; i < sizes[k]; i++) vtables[k][i] = rt_host_fn(unsupported, "WBEM::unsupported");
        vtables[k][0] = rt_host_fn(wqi, "WBEM::QueryInterface");
        vtables[k][1] = rt_host_fn(wadd, "WBEM::AddRef");
        vtables[k][2] = rt_host_fn(wrel, "WBEM::Release");
    }
    vtables[LOC][3] = rt_host_fn(loc_connect, "IWbemLocator::ConnectServer");
    vtables[SVC][18] = rt_host_fn(svc_enum, "IWbemServices::CreateInstanceEnum");
    vtables[ENM][3] = rt_host_fn(enm_reset, "IEnumWbemClassObject::Reset");
    vtables[ENM][4] = rt_host_fn(enm_next, "IEnumWbemClassObject::Next");
    vtables[ENM][6] = rt_host_fn(enm_clone, "IEnumWbemClassObject::Clone");
    vtables[ENM][7] = rt_host_fn(enm_skip, "IEnumWbemClassObject::Skip");
    vtables[CLS][4] = rt_host_fn(cls_get, "IWbemClassObject::Get");
}
uint32_t wbem_cocreate(uint64_t clsid, uint64_t iid, uint64_t out) {
    if (!guid_is(clsid, &clsid_locator)) return REGDB_E_CLASSNOTREG;
    if (!out) return E_POINTER;
    wr64(out, 0);
    if (!guid_is(iid, &iids[LOC]) && !guid_is(iid, &iid_unknown)) return E_NOINTERFACE;
    pthread_once(&once, build);
    WB *w = object(LOC); wr64(out, G(w)); return w ? S_OK : E_OUTOFMEMORY;
}
