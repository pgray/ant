#include <compat.h> // IWYU pragma: keep

#include "graph.h"

#include "cfunc.h"
#include "errors.h"
#include "esm/remote.h"
#include "gc/roots.h"
#include "internal.h"
#include "silver/engine.h"

#include <stdlib.h>
#include <string.h>

// No module has a source representation yet, so there is only the specified failure to report.
ant_value_t esm_load_module_source(ant_t *js, const esm_module_t *mod, const char *specifier) {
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
  if (vtype(mod->deferred_ns) == kTypeUndefined) mod->deferred_ns = make_deferred_namespace(js, mod);
  return mod->deferred_ns;
}
