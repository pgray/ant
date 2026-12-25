#pragma once

#include "types.h"
#include <stddef.h>
#include <stdbool.h>

typedef enum {
  MODULE_EVAL_FORMAT_UNKNOWN = 0,
  MODULE_EVAL_FORMAT_ESM,
  MODULE_EVAL_FORMAT_CJS,
} ant_module_format_t;

typedef struct ant_module_t {
  ant_value_t module_ns;
  ant_value_t module_ctx;
  ant_value_t prev_import_meta_prop;
  ant_module_format_t format;
  struct esm_record *record;
  struct ant_module_t *prev;
} ant_module_t;

typedef struct ant_module_loader {
  ant_value_t (*resolve)(ant_t *js, const char *specifier, const char *referrer, void *data);
  ant_value_t (*load)(ant_t *js, const char *key, void *data);
  void *data;
} ant_module_loader_t;

struct ant_bundle;
struct sv_atom;
#define ANT_INTERNAL_RUN_ENV "ANT_INTERNAL_RUN"
const struct ant_bundle *js_esm_bundle(ant_t *js);

void Ant_Module_SetLoader(ant_t *js, const ant_module_loader_t *loader);
ant_value_t Ant_Module_ImportBuiltin(ant_t *js, const char *specifier);

void js_esm_cleanup_module_cache(ant_t *js);
void js_esm_invalidate_files(ant_t *js);

bool js_esm_entry_pending(ant_t *js);
bool js_esm_bundle_active(ant_t *js);
bool js_esm_bundle_activate(ant_t *js, const struct ant_bundle *bundle);
bool js_esm_is_node_builtin(const char *specifier, size_t spec_len);

const char *esm_platform_condition(ant_t *js);
ant_value_t esm_node_module_paths(ant_t *js, const char *directory);

char *esm_make_absolute_path(const char *path);
char *esm_file_url_to_path(ant_t *js, const char *specifier);

ant_value_t js_esm_make_file_url(ant_t *js, const char *path);
ant_value_t js_esm_import_sync(ant_t *js, ant_value_t specifier);
ant_value_t js_esm_compile_only(ant_t *js, const char *source, size_t len, const char *filename);
ant_value_t js_esm_import_declared(ant_t *js, ant_value_t specifier, const struct sv_atom *type);
ant_value_t js_esm_import_sync_cstr(ant_t *js, const char *specifier, size_t spec_len);
ant_value_t js_esm_import_sync_from(ant_t *js, ant_value_t specifier, const char *base_path);
ant_value_t js_esm_resolve_specifier(ant_t *js, ant_value_t specifier, const char *base_path);
ant_value_t js_esm_resolve_specifier_require(ant_t *js, ant_value_t specifier, const char *base_path);
ant_value_t js_esm_eval_module_source(ant_t *js, const char *resolved_path, const char *js_code, size_t js_len, ant_value_t ns);
typedef enum: uint8_t {
  ESM_PHASE_EVALUATION,
  ESM_PHASE_DEFER,
  ESM_PHASE_SOURCE,
} esm_phase_t;

ant_value_t js_esm_import_dynamic_ex(ant_t *js, ant_value_t specifier, const char *base_path, ant_value_t attrs, esm_phase_t phase, ant_value_t *out_tla_promise);
ant_value_t js_esm_load_node_builtin(ant_t *js, const char *specifier, size_t spec_len, bool *found);
