#pragma once
// LVGL's heap functions (lv_conf.h): plain malloc/realloc (main.cpp).
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif
void *lvMemAlloc(size_t size);
void *lvMemRealloc(void *p, size_t size);
#ifdef __cplusplus
}
#endif
