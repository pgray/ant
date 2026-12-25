#pragma once

#include "types.h"

__attribute__((cold, minsize)) 
void init_wasm_module(ant_t *js);
void wasm_isolate_destroy(ant_t *js);
ant_value_t wasm_compile_source(ant_t *js, const uint8_t *bytes, size_t len, const char *name);
