#pragma once

#include "internal.h"
#include "esm/loader.h"

bool js_try_import_meta(ant_t *js, ant_value_t func_obj, ant_value_t *out);
esm_phase_t js_import_phase(ant_t *js, ant_value_t *options);
