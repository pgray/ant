#pragma once

#include "types.h"
#include <stddef.h>

ant_value_t esm_export_value(ant_t *js, ant_value_t ns, const char *name, size_t len, ant_value_t value);

// Throws while the export, or with no name any export, of a module namespace is uninitialized.
ant_value_t esm_check_initialized(ant_t *js, ant_value_t ns, const char *interned);
