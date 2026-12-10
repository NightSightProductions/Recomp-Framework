// BSTRs have a byte-length prefix, UTF-16 payload (which can contain NULs), and a trailing NUL.
#include "rt.h"
#include "oleaut32.h"

uint16_t *rt_bstr_alloc(const uint16_t *src, uint32_t len) {
    if (len > (UINT32_MAX - 6u) / 2u) return NULL;
    uint32_t bytes = len * 2u;
    uint8_t *p = calloc(1, (size_t)bytes + 6);
    if (!p) return NULL;
    memcpy(p, &bytes, 4);
    if (src) memcpy(p + 4, src, bytes);
    return (uint16_t *)(p + 4);
}
void rt_bstr_free(uint16_t *str) { if (str) free((uint8_t *)str - 4); }
void I_oleaut32_dll_SysAllocString(CPU *c) { RET(A0 ? G(rt_bstr_alloc(PTR(A0), (uint32_t)w16len(PTR(A0)))) : 0); }
void I_oleaut32_dll_SysAllocStringLen(CPU *c) { RET(G(rt_bstr_alloc(PTR(A0), (uint32_t)A1))); }
void I_oleaut32_dll_SysFreeString(CPU *c) { rt_bstr_free(PTR(A0)); }
void I_oleaut32_dll_SysStringLen(CPU *c) { RET(A0 ? rd32(A0 - 4) / 2 : 0); }
void I_oleaut32_dll_SysStringByteLen(CPU *c) { RET(A0 ? rd32(A0 - 4) : 0); }
void I_oleaut32_dll_VariantInit(CPU *c) { if (A0) wr16(A0, 0); }
void I_oleaut32_dll_VariantClear(CPU *c) {
    if (!A0) { RET(0x80070057u); return; }
    uint16_t vt = rd16(A0);
    if (!(vt & 0x4000)) {   // VT_BYREF does not own the pointed-to value
        if (vt == 8) rt_bstr_free(PTR(rd64(A0 + 8)));
        else if (vt == 9 || vt == 13) {   // VT_DISPATCH / VT_UNKNOWN
            uint64_t obj = rd64(A0 + 8), val = A0;
            if (obj) guest_call(c, rd64(rd64(obj) + 16), 1, &obj);
            wr16(val, 0); RET(0); return;
        } else if (vt & 0x2000 || vt > 23) { RET(0x80020008u); return; } // unsupported array/value type
    }
    wr16(A0, 0); RET(0);
}
void I_oleaut32_dll__2(CPU *c) { I_oleaut32_dll_SysAllocString(c); }
void I_oleaut32_dll__4(CPU *c) { I_oleaut32_dll_SysAllocStringLen(c); }
void I_oleaut32_dll__6(CPU *c) { I_oleaut32_dll_SysFreeString(c); }
void I_oleaut32_dll__7(CPU *c) { I_oleaut32_dll_SysStringLen(c); }
void I_oleaut32_dll__8(CPU *c) { I_oleaut32_dll_VariantInit(c); }
void I_oleaut32_dll__9(CPU *c) { I_oleaut32_dll_VariantClear(c); }
void I_oleaut32_dll__149(CPU *c) { I_oleaut32_dll_SysStringByteLen(c); }
