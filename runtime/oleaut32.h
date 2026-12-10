#pragma once
#include <stdint.h>
uint16_t *rt_bstr_alloc(const uint16_t *src, uint32_t len);
void rt_bstr_free(uint16_t *str);
