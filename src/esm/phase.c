#include <compat.h> // IWYU pragma: keep

#include "graph.h"

#include "cfunc.h"
#include "errors.h"
#include "esm/remote.h"
#include "gc/roots.h"
#include "internal.h"
#include "silver/engine.h"
#include "vfs_bundle.h"
#ifdef ANT_HAVE_WASM
#include "wasm/wasm.h"
#endif

#include <stdlib.h>
#include <string.h>

static ant_value_t source_missing_error(ant_t *js, const esm_module_t *mod, const char *specifier) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t props = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, props);
  js_set(js, props, "code", Ant_String_FromLiteral(js, "ERR_SOURCE_PHASE_NOT_DEFINED"));

  const char *path = mod ? mod->resolved_path : specifier;
  char *url = mod && !esm_is_url(path) && !esm_is_data_url(path) && !esm_has_builtin_scheme(path) ? esm_path_to_file_url(path) : NULL;
  ant_value_t error = js_mkerr_props(
    js, JS_ERR_SYNTAX, props,
    "Source phase import object is not defined for module '%s'", url ? url : path
  );
  free(url);
  return error;
}

#ifdef ANT_HAVE_WASM
static bool is_wasm_data_url(const char *url) {
  static constexpr char mime[] = "data:application/wasm";
  return strncasecmp(url, mime, sizeof(mime) - 1) == 0 && (url[sizeof(mime) - 1] == ',' || url[sizeof(mime) - 1] == ';');
}

static ant_value_t compile_wasm(ant_t *js, const esm_module_t *mod, const void *bytes, size_t len) {
  return wasm_compile_source(js, bytes, len, mod->resolved_path);
}

static ant_value_t load_wasm(ant_t *js, const esm_module_t *mod) {
  const char *path = mod->resolved_path;
  if (mod->embedded_code) return compile_wasm(js, mod, mod->embedded_code, mod->embedded_code_len);

  const ant_bundle_t *bundle = js_esm_bundle(js);
  const ant_bundle_module_t *asset = bundle ? ant_bundle_get(bundle, path) : NULL;
  if (asset) return compile_wasm(js, mod, asset->data, (size_t)asset->data_len);

  if (js->modules.sealed) return source_missing_error(js, mod, path);

  esm_file_data_t file = {0};
  if (esm_is_data_url(path)) {
    file.data = esm_parse_data_url(path, &file.size);
    if (!file.data) return js_mkerr(js, "Cannot parse data URL module");
  } else if (esm_is_url(path)) {
    char *reason = NULL;
    file.data = esm_fetch_url(js, path, &file.size, &reason);
    ant_value_t error = file.data ? Ant_Value_Undefined : js_mkerr(js, "Cannot fetch module %s: %s", path, reason ? reason : "unknown error");
    free(reason);
    if (is_err(error)) return error;
  } else {
    ant_value_t error = esm_read_file(js, path, "module", &file);
    if (is_err(error)) return error;
  }

  ant_value_t module = compile_wasm(js, mod, file.data, file.size);
  free(file.data);
  return module;
}

// Only WebAssembly has a source representation, the module that `new WebAssembly.Module()` gives.
ant_value_t esm_load_module_source(ant_t *js, esm_module_t *mod, const char *specifier) {
  if (!mod || (!esm_is_wasm(mod->resolved_path) && !is_wasm_data_url(mod->resolved_path)))
    return source_missing_error(js, mod, specifier);
  if (vtype(mod->source_object) != kTypeUndefined) return mod->source_object;

  ant_value_t module = load_wasm(js, mod);
  if (!is_err(module)) mod->source_object = module;
  return module;
}
#else
ant_value_t esm_load_module_source(ant_t *js, esm_module_t *mod, const char *specifier) {
  return source_missing_error(js, mod, specifier);
}
#endif

static const char *const deferred_traps[] = {
  "get", "set", "has", "getOwnPropertyDescriptor", "defineProperty", "deleteProperty", "ownKeys",
};

// Evaluates the module behind a deferred namespace, which then needs no traps any more.
static ant_value_t deferred_evaluate(ant_t *js, ant_value_t handler, ant_value_t ns) {
  esm_module_t *mod = (esm_module_t *)(uintptr_t)Ant_Value_AsNumberUnchecked(js_get_slot(ns, SLOT_DATA));
  ant_value_t evaluated = esm_evaluate_sync(js, mod);
  if (!is_err(evaluated) && !is_object_type(mod->namespace_obj))
    evaluated = js_mkerr_typed(js, JS_ERR_TYPE, "Deferred module '%s' was reloaded before it was evaluated", mod->resolved_path);
  if (is_err(evaluated) || js_get_slot(ns, SLOT_MODULE_LOADING) != Ant_Value_True) return evaluated;

  ant_object_t *ptr = js_obj_ptr(js_as_obj(ns));
  ptr->flags.extensible = 1;
  ant_value_t mirrored = esm_mirror_namespace(js, mod, ns);
  ptr->flags.extensible = 0;
  if (is_err(mirrored)) return mirrored;

  js_set_slot(ns, SLOT_MODULE_LOADING, Ant_Value_Undefined);
  for (size_t i = 0; i < sizeof(deferred_traps) / sizeof(*deferred_traps); i++)
    js_delete_prop(js, handler, deferred_traps[i], strlen(deferred_traps[i]));
  return Ant_Value_Undefined;
}

static ant_value_t deferred_evaluate_for(ant_t *js, ant_value_t handler, const ant_value_t *args) {
  if (vtype(args[1]) == kTypeSymbol) return Ant_Value_Undefined;
  size_t len = 0;
  const char *key = js_getstr(js, args[1], &len);
  return len == 4 && memcmp(key, "then", 4) == 0 ? Ant_Value_Undefined : deferred_evaluate(js, handler, args[0]);
}

static ant_value_t deferred_get(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate_for(js, call_this, args);
  if (is_err(evaluated)) return evaluated;
  return vtype(args[1]) == kTypeSymbol ? js_get_sym(js, args[0], args[1]) : js_get(js, args[0], js_getstr(js, args[1], NULL));
}

static ant_value_t deferred_set(ant_params_t) {
  return Ant_Value_False;
}

static ant_value_t deferred_has(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate_for(js, call_this, args);
  return is_err(evaluated) ? evaluated : do_in(js, args[1], args[0]);
}

static ant_value_t deferred_descriptor(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate_for(js, call_this, args);
  if (is_err(evaluated)) return evaluated;
  return builtin_object_getOwnPropertyDescriptor(js, args, 2, Ant_Value_Undefined, Ant_Value_Undefined, Ant_Value_Undefined);
}

static ant_value_t deferred_define(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate_for(js, call_this, args);
  return is_err(evaluated) ? evaluated : js_define_property(js, args[0], args[1], args[2], true);
}

static ant_value_t deferred_delete(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate_for(js, call_this, args);
  return is_err(evaluated) ? evaluated : Ant_Object_DeleteProperty(js, args[0], args[1]);
}

static ant_value_t deferred_own_keys(ant_params_t) {
  ant_value_t evaluated = deferred_evaluate(js, call_this, args[0]);
  return is_err(evaluated) ? evaluated : js_own_property_keys(js, args[0], true, false);
}

static ant_value_t make_deferred_namespace(ant_t *js, esm_module_t *mod) {
  static const ant_cfunc_t traps[] = {
    deferred_get, deferred_set, deferred_has, deferred_descriptor, deferred_define, deferred_delete, deferred_own_keys,
  };
  static_assert(sizeof(traps) / sizeof(*traps) == sizeof(deferred_traps) / sizeof(*deferred_traps));

  GC_ROOT_SCOPE(mark, js);
  ant_value_t ns = esm_make_namespace_object(js, "Deferred Module");
  GC_ROOT_PIN(js, ns);
  js_set_slot(ns, SLOT_DATA, Ant_Value_FromNumber((double)(uintptr_t)mod));
  js_obj_ptr(js_as_obj(ns))->flags.extensible = 0;

  ant_value_t handler = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, handler);
  for (size_t i = 0; i < sizeof(traps) / sizeof(*traps); i++)
    js_set(js, handler, deferred_traps[i], js_mkfun_dyn(traps[i]));

  ant_value_t proxy = js_mkproxy(js, ns, handler);
  if (!is_err(proxy)) js_set_slot(proxy, SLOT_BRAND, Ant_Value_FromNumber(BRAND_MODULE_NAMESPACE));
  return proxy;
}

ant_value_t esm_phase_object(ant_t *js, esm_module_t *mod, esm_phase_t phase) {
  if (phase == ESM_PHASE_EVALUATION) return mod->namespace_obj;
  if (phase == ESM_PHASE_SOURCE) return mod->source_object;
  if (vtype(mod->deferred_ns) == kTypeUndefined) mod->deferred_ns = make_deferred_namespace(js, mod);
  return mod->deferred_ns;
}
