// Standalone COM contract regression: no game, controller, or window required.
// cc -O1 -g -fsanitize=address -Iruntime tests/controller_wbem_test.c \
//    runtime/wbem.c runtime/oleaut32.c runtime/gamepad_identity.c -o /tmp/controller_wbem_test
#include "rt.h"
#include "gamepad.h"
#include "oleaut32.h"
#include <assert.h>
#include <stdarg.h>

static gfn funcs[256]; static unsigned nf;
uint64_t rt_host_fn(gfn fn, const char *name) { funcs[nf] = fn; return HOSTFN_BASE + 16 * nf++; }
void rt_log(const char *fmt, ...) { }
size_t w16len(const uint16_t *s) { size_t n = 0; while (s[n]) n++; return n; }
uint16_t *utf8_to_w16(const char *s) {
    size_t n = strlen(s); uint16_t *w = calloc(n + 1, 2);
    for (size_t i = 0; i < n; i++) w[i] = (unsigned char)s[i];
    return w;
}
static int connected;
int gamepad_snapshot(GamepadInfo out[4]) {
    for (int i = 0; i < connected; i++) gamepad_identity(i, "Test pad", out + i);
    return connected;
}
uint64_t guest_call(CPU *c, uint64_t addr, int n, const uint64_t *args) {
    assert(n == 1); c->rcx = args[0]; funcs[(addr - HOSTFN_BASE) / 16](c); return c->rax;
}
uint32_t wbem_cocreate(uint64_t, uint64_t, uint64_t);
static uint64_t invoke(uint64_t obj, int slot, uint64_t a, uint64_t b, uint64_t d, uint64_t e, uint64_t f, uint64_t h, uint64_t i, uint64_t j) {
    uint64_t stack[12] = {0}; stack[5] = e; stack[6] = f; stack[7] = h; stack[8] = i; stack[9] = j;
    CPU c = {0}; c.rcx = obj; c.rdx = a; c.r8 = b; c.r9 = d; c.rsp = G(stack);
    uint64_t fn = rd64(rd64(obj) + slot * 8);
    funcs[(fn - HOSTFN_BASE) / 16](&c); return c.rax;
}
#define CALL(o,s,a,b,d,e) invoke(o,s,a,b,d,e,0,0,0,0)
#define RELEASE(o) CALL(o,2,0,0,0,0)
int main(void) {
    uint8_t clsid[16] = {0x11,0xF8,0x90,0x45,0x3A,0x1D,0xD0,0x11,0x89,0x1F,0,0xAA,0,0x4B,0x2E,0x24};
    uint8_t iid[16] = {0x87,0xA6,0x12,0xDC,0x7F,0x73,0xCF,0x11,0x88,0x4D,0,0xAA,0,0x4B,0x2E,0x24};
    uint64_t loc = 0, svc = 0, en = 0, other = 0, clone = 0, items[4] = {0};
    assert(wbem_cocreate(G(clsid), G(iid), G(&loc)) == 0);
    assert(invoke(loc,3,G(u"\\\\.\\root\\cimv2"),0,0,0,0,0,0,G(&svc)) == 0);
    connected = 2;
    assert(CALL(svc,18,G(u"Win32_PNPEntity"),0,0,G(&en)) == 0);
    assert(CALL(svc,18,G(u"Win32_PNPEntity"),0,0,G(&other)) == 0);
    uint32_t count = 99;
    assert(CALL(en,4,0,1,G(items),G(&count)) == 0 && count == 1);
    uint8_t variant[24] = {0}; uint32_t type = 0;
    assert(CALL(items[0],4,G(u"DeviceID"),0,G(variant),G(&type)) == 0 && type == 8);
    uint16_t *str = PTR(rd64(G(variant) + 8));
    assert(rd16(G(variant)) == 8 && rd32(G(str) - 4) == w16len(str) * 2);
    assert(str[0] == 'H'); rt_bstr_free(str); RELEASE(items[0]);
    assert(CALL(en,6,G(&clone),0,0,0) == 0);
    assert(CALL(en,4,0,20,G(items),G(&count)) == 1 && count == 1); RELEASE(items[0]);
    assert(CALL(en,4,0,20,G(items),G(&count)) == 1 && count == 0);
    assert(CALL(clone,4,0,1,G(items),G(&count)) == 0 && count == 1); RELEASE(items[0]);
    assert(CALL(other,4,0,4,G(items),G(&count)) == 1 && count == 2);
    RELEASE(items[0]); RELEASE(items[1]);
    assert(CALL(en,3,0,0,0,0) == 0);
    assert(CALL(en,7,0,2,0,0) == 0);
    assert(CALL(en,4,0,1,G(items),G(&count)) == 1 && count == 0);
    connected = 0;
    uint64_t empty = 0;
    assert(CALL(svc,18,G(u"Win32_PNPEntity"),0,0,G(&empty)) == 0);
    assert(CALL(empty,4,0,1,G(items),G(&count)) == 1 && count == 0);
    RELEASE(empty); RELEASE(clone); RELEASE(other); RELEASE(en); RELEASE(svc); RELEASE(loc);
    uint16_t embedded[] = {'a',0,'b'};
    str = rt_bstr_alloc(embedded, 3);
    assert(rd32(G(str) - 4) == 6 && str[2] == 'b' && str[3] == 0); rt_bstr_free(str);
    puts("PASS: WMI batches, end-of-enumeration, independent enumerators, clone/reset/skip, disconnected snapshot, BSTR ownership");
}
