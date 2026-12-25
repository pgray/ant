#pragma once

#include "types.h"

__attribute__((cold, minsize)) 
void init_atomics_module(ant_t *js);
void cleanup_atomics_module(ant_t *js);
void atomics_wake_isolate(ant_t *js);
