// msdmo.dll's media type helpers (DirectX Media Objects), for a game that imports them (FW_OPTIONAL += msdmo).
#include <stdlib.h>
#include <string.h>
#include "rt.h"

// DMO_MEDIA_TYPE
#define DMO_MEDIA_TYPE_SIZE 88
#define DMO_MEDIA_TYPE_FORMAT_SIZE 72      // cbFormat
#define DMO_MEDIA_TYPE_FORMAT_POINTER 80   // pbFormat
#define E_OUTOFMEMORY 0x8007000E

// HRESULT MoInitMediaType(DMO_MEDIA_TYPE *type, DWORD format_size): a cleared type with a zeroed format block
void I_msdmo_dll_MoInitMediaType(CPU *c) {
    uint8_t *type = PTR(A0);
    uint32_t format_size = (uint32_t)A1;
    memset(type, 0, DMO_MEDIA_TYPE_SIZE);
    *(uint32_t *)(type + DMO_MEDIA_TYPE_FORMAT_SIZE) = format_size;
    if (format_size) {
        void *format = calloc(1, format_size);
        if (!format) {
            RET(E_OUTOFMEMORY);
            return;
        }
        *(uint64_t *)(type + DMO_MEDIA_TYPE_FORMAT_POINTER) = G(format);
    }
    RET(0);
}

// HRESULT MoFreeMediaType(DMO_MEDIA_TYPE *type): frees the format block MoInitMediaType made
void I_msdmo_dll_MoFreeMediaType(CPU *c) {
    uint8_t *type = PTR(A0);
    free(PTR(*(uint64_t *)(type + DMO_MEDIA_TYPE_FORMAT_POINTER)));
    *(uint64_t *)(type + DMO_MEDIA_TYPE_FORMAT_POINTER) = 0;
    *(uint32_t *)(type + DMO_MEDIA_TYPE_FORMAT_SIZE) = 0;
    RET(0);
}
