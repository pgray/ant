#include <compat.h> // IWYU pragma: keep
#include <stdlib.h>
#include <string.h>

#include "cfunc.h"
#include "convert.h"
#include "ptr.h"
#include "esm/remote.h"
#include "esm/import.h"
#include "esm/builtin_bundle.h"
#include "modules/proxy.h"
#include "modules/promise.h"
#include "modules/microtasks.h"
#include "silver/engine.h"

static constexpr uint32_t MODULE_CTX_NATIVE_TAG = Ant_NativeTag("MCTX");

const char *js_module_ctx_filename(ant_value_t module_ctx) {
  if (!is_object_type(module_ctx)) return NULL;
  return js_get_native(module_ctx, MODULE_CTX_NATIVE_TAG);
}

static void module_ctx_finalize(ant_t *js, ant_object_t *obj) {
  ant_value_t value = js_obj_from_ptr(obj);
  free(js_get_native(value, MODULE_CTX_NATIVE_TAG));
  js_clear_native(value, MODULE_CTX_NATIVE_TAG);
}

static ant_value_t js_get_import_func(ant_t *js) {
  ant_value_t glob = js_glob(js);
  ant_prop_loc_t import_off = lkp(js, glob, "import", 6);
  if (!import_off.obj) return Ant_Value_Undefined;
  return js_prop_load(import_off);
}

static ant_value_t js_module_ctx_from_func(ant_value_t func) {
  if (vtype(func) != kTypeFunction) return Ant_Value_Undefined;
  ant_value_t module_ctx = js_get_slot(js_func_obj(func), SLOT_MODULE_CTX);
  return is_object_type(module_ctx) ? module_ctx : Ant_Value_Undefined;
}

static ant_value_t js_get_execution_module_ctx(ant_t *js) {
  sv_vm_t *vm = js->vm;
  if (vm && vm->fp >= 0) {
    ant_value_t module_ctx = js_module_ctx_from_func(vm->frames[vm->fp].callee);
    if (is_object_type(module_ctx)) return module_ctx;
  }

  return js_module_eval_active_ctx(js);
}

static ant_value_t js_get_import_owner_module_ctx(ant_t *js, ant_value_t call_func) {
  ant_value_t module_ctx = js_module_ctx_from_func(call_func);
  if (is_object_type(module_ctx)) return module_ctx;
  return js_get_execution_module_ctx(js);
}

static const char *js_import_base_path(ant_t *js, ant_value_t module_ctx) {
  const char *base_path = js_module_ctx_filename(module_ctx);
  if (!base_path) base_path = js_module_ctx_filename(js_get_execution_module_ctx(js));
  return base_path ? base_path : js->filename;
}

// Copies the enumerable string attributes, so that nothing else of the object is ever read.
static ant_value_t js_import_copy_attributes(ant_t *js, ant_value_t attrs) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, attrs);
  
  ant_value_t keys = is_proxy(attrs)
    ? proxy_enum(js, attrs, OBJ_ENUM_KEYS)
    : js_own_property_keys(js, attrs, false, true);
  
  GC_ROOT_PIN(js, keys);
  if (is_err(keys)) return keys;

  ant_value_t key = Ant_Value_Undefined;
  GC_ROOT_PIN(js, key);
  ant_value_t copy = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, copy);

  ant_offset_t key_count = js_arr_len(js, keys);
  for (ant_offset_t i = 0; i < key_count; i++) {
    key = js_arr_get(js, keys, i);
    if (vtype(key) != kTypeString) continue;

    ant_value_t val = js_get(js, attrs, js_getstr(js, key, NULL));
    if (!is_err(val) && vtype(val) != kTypeString)
      val = js_mkerr_typed(js, JS_ERR_TYPE, "Import attribute values must be strings");
    if (is_err(val)) return val;
    js_setprop(js, copy, key, val);
  }

  return copy;
}

static ant_value_t js_import_attributes(ant_t *js, ant_value_t options) {
  if (vtype(options) == kTypeUndefined) return Ant_Value_Undefined;
  if (!is_object_type(options))
    return js_mkerr_typed(js, JS_ERR_TYPE, "The second argument to import() must be an object");

  ant_value_t attrs = js_get(js, options, "with");
  if (is_err(attrs) || vtype(attrs) == kTypeUndefined) return attrs;
  if (!is_object_type(attrs)) return js_mkerr_typed(js, JS_ERR_TYPE, "The 'with' option must be an object");

  return js_import_copy_attributes(js, attrs);
}

static ant_value_t builtin_import_evaluated(ant_params_t) {
  js_resolve_promise(js, js_get_slot(call_func, SLOT_DATA), js_get_slot(call_func, SLOT_AUX));
  return Ant_Value_Undefined;
}

static ant_value_t builtin_import_failed(ant_params_t) {
  js_reject_promise(js, js_get_slot(call_func, SLOT_DATA), nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static void js_import_settle_with(ant_t *js, ant_value_t promise, ant_value_t ns, ant_value_t evaluation) {
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, ns);
  GC_ROOT_PIN(js, evaluation);
  ant_value_t evaluated = js_make_data_cfunc(js, promise, builtin_import_evaluated);
  GC_ROOT_PIN(js, evaluated);
  js_set_slot_wb(js, evaluated, SLOT_AUX, ns);
  ant_value_t failed = js_make_data_cfunc(js, promise, builtin_import_failed);
  GC_ROOT_PIN(js, failed);
  Ant_Promise_Observe(js, evaluation, evaluated, failed);
}

enum {
  IMPORT_JOB_PROMISE,
  IMPORT_JOB_SPECIFIER,
  IMPORT_JOB_ATTRS,
  IMPORT_JOB_BASE,
  IMPORT_JOB_PHASE,
  IMPORT_JOB_FIELD_COUNT,
};

static const char *js_import_job_base_path(ant_t *js, ant_value_t base) {
  return vtype(base) == kTypeString ? js_getstr(js, base, NULL) : js_module_ctx_filename(base);
}

enum {
  IMPORT_SETTLE_PROMISE,
  IMPORT_SETTLE_NAMESPACE,
  IMPORT_SETTLE_TURNS,
  IMPORT_SETTLE_FIELD_COUNT,
};

static ant_value_t builtin_import_settle(ant_params_t);

static void js_import_settle_after(ant_t *js, ant_value_t promise, ant_value_t ns, int turns) {
  ant_value_t fields[IMPORT_SETTLE_FIELD_COUNT] = {
    [IMPORT_SETTLE_PROMISE] = promise,
    [IMPORT_SETTLE_NAMESPACE] = ns,
    [IMPORT_SETTLE_TURNS] = Ant_Value_FromNumber(turns),
  };
  queue_microtask_with_args(js, Ant_Function_Create(builtin_import_settle), fields, IMPORT_SETTLE_FIELD_COUNT);
}

static ant_value_t builtin_import_settle(ant_params_t) {
  if (nargs < IMPORT_SETTLE_FIELD_COUNT) return Ant_Value_Undefined;
  
  int turns = (int)Ant_Value_AsNumberUnchecked(args[IMPORT_SETTLE_TURNS]);
  if (turns > 1) js_import_settle_after(js, args[IMPORT_SETTLE_PROMISE], args[IMPORT_SETTLE_NAMESPACE], turns - 1);
  else js_resolve_promise(js, args[IMPORT_SETTLE_PROMISE], args[IMPORT_SETTLE_NAMESPACE]);
  
  return Ant_Value_Undefined;
}

static ant_value_t builtin_import_job(ant_params_t) {
  if (nargs < IMPORT_JOB_FIELD_COUNT) return Ant_Value_Undefined;
  
  ant_value_t promise = args[IMPORT_JOB_PROMISE];
  ant_value_t base = args[IMPORT_JOB_BASE];
  
  esm_phase_t phase = (esm_phase_t)Ant_Value_AsNumberUnchecked(args[IMPORT_JOB_PHASE]);
  ant_value_t evaluation = Ant_Value_Undefined;
  ant_value_t ns = js_esm_import_dynamic_ex(
    js, args[IMPORT_JOB_SPECIFIER], js_import_job_base_path(js, base),
    args[IMPORT_JOB_ATTRS], phase, &evaluation
  );

  if (is_err(ns)) js_reject_promise(js, promise, js_take_thrown(js, ns));
  else if (vtype(evaluation) != kTypePromise) js_import_settle_after(js, promise, ns, 1);
  else js_import_settle_with(js, promise, ns, evaluation);
  
  return Ant_Value_Undefined;
}

static ant_value_t js_import_job_base(ant_t *js, ant_value_t call_func) {
  ant_value_t module_ctx = js_get_import_owner_module_ctx(js, call_func);
  if (js_module_ctx_filename(module_ctx)) return module_ctx;
  
  module_ctx = js_get_execution_module_ctx(js);
  if (js_module_ctx_filename(module_ctx)) return module_ctx;
  
  return js->filename ? js_mkstr(js, js->filename, strlen(js->filename)) : Ant_Value_Undefined;
}

// `import.source(x)` and `import.defer(x, options)` compile to import() calls marked in their options.
esm_phase_t js_import_phase(ant_t *js, ant_value_t *options) {
  bool listed = vtype(*options) == kTypeArray && js_arr_len(js, *options) == 2;
  ant_value_t marker = listed ? js_arr_get(js, *options, 0) : *options;
  if (vtype(marker) != kTypeString) return ESM_PHASE_EVALUATION;

  size_t len = 0;
  const char *str = js_getstr(js, marker, &len);
  bool source = len == SV_IMPORT_SOURCE_PHASE_LEN && memcmp(str, SV_IMPORT_SOURCE_PHASE, len) == 0;
  bool defer = len == SV_IMPORT_DEFER_PHASE_LEN && memcmp(str, SV_IMPORT_DEFER_PHASE, len) == 0;
  if (!source && !defer) return ESM_PHASE_EVALUATION;

  *options = listed ? js_arr_get(js, *options, 1) : Ant_Value_Undefined;
  return source ? ESM_PHASE_SOURCE : ESM_PHASE_DEFER;
}

ant_value_t js_builtin_import(ant_params_t) {
  if (nargs < 1) return js_mkerr(js, "import() requires a string specifier");
  GC_ROOT_SCOPE(root_mark, js);

  ant_value_t specifier = vtype(args[0]) == kTypeString ? args[0] : coerce_to_str_hint(js, args[0], 1);
  if (specifier != args[0]) GC_ROOT_PIN(js, specifier);
  
  ant_value_t options = nargs >= 2 ? args[1] : Ant_Value_Undefined;
  esm_phase_t phase = js_import_phase(js, &options);
  ant_value_t attrs = is_err(specifier) ? specifier
    : js_import_attributes(js, options);
  if (is_object_type(attrs)) GC_ROOT_PIN(js, attrs);
  
  if (is_err(attrs)) {
    ant_value_t rejected = js_promise_reject_with_ctor(js, js->sym.promise_ctor, js_take_thrown(js, attrs));
    return rejected;
  }

  ant_value_t base = js_import_job_base(js, call_func);
  if (vtype(base) == kTypeString) GC_ROOT_PIN(js, base);
  
  ant_value_t promise = js_mkpromise(js);
  ant_value_t fields[IMPORT_JOB_FIELD_COUNT] = {
    [IMPORT_JOB_PROMISE] = promise,
    [IMPORT_JOB_SPECIFIER] = specifier,
    [IMPORT_JOB_ATTRS] = attrs,
    [IMPORT_JOB_BASE] = base,
    [IMPORT_JOB_PHASE] = Ant_Value_FromNumber(phase),
  };
  
  queue_microtask_with_args(js, Ant_Function_Create(builtin_import_job), fields, IMPORT_JOB_FIELD_COUNT);
  
  return promise;
}

static ant_value_t js_get_module_ctx_import_meta(ant_value_t module_ctx) {
  return js_get_slot(module_ctx, SLOT_IMPORT_META);
}

static void js_set_import_module_ctx(ant_t *js, ant_value_t module_ctx) {
  if (!is_object_type(module_ctx)) return;
  ant_value_t import_fn = js_get_import_func(js);
  if (vtype(import_fn) != kTypeFunction) return;
  js_set_slot_wb(js, js_func_obj(import_fn), SLOT_MODULE_CTX, module_ctx);
}

bool js_try_import_meta(ant_t *js, ant_value_t func_obj, ant_value_t *out) {
  ant_value_t cfunc = js_get_slot(func_obj, SLOT_CFUNC);
  if (vtype(cfunc) != kTypeBuiltin) return false;
  if (!js_cfunc_same_entrypoint(cfunc, js_builtin_import)) return false;

  ant_value_t meta = js_get_module_ctx_import_meta(js_get_execution_module_ctx(js));
  if (vtype(meta) == kTypeUndefined) meta = js_get_module_ctx_import_meta(js_get_slot(func_obj, SLOT_MODULE_CTX));
  if (vtype(meta) == kTypeUndefined) meta = js->modules.import_meta;
  if (vtype(meta) == kTypeUndefined) return false;

  *out = meta;
  return true;
}

static ant_value_t builtin_import_meta_resolve(ant_params_t) {
  if (nargs < 1) return js_mkerr(js, "import.meta.resolve() requires a string specifier");

  ant_value_t module_ctx = Ant_Value_Undefined;
  if (is_object_type(call_this)) module_ctx = js_get_slot(call_this, SLOT_MODULE_CTX);

  if (!is_object_type(module_ctx))
    module_ctx = js_get_import_owner_module_ctx(js, call_func);

  return js_esm_resolve_specifier(js, args[0], js_import_base_path(js, module_ctx));
}

static inline void js_set_import_meta_special_dirname(
  ant_t *js, ant_value_t import_meta, const char *filename, bool is_builtin
) {
  char *filename_copy = strdup(filename);
  if (!filename_copy) return;

  char *last_slash = strrchr(filename_copy, '/');
  char *scheme_end = strstr(filename_copy, "://");

  if ((is_builtin && last_slash) || (!is_builtin && last_slash && scheme_end && last_slash > scheme_end + 2)) {
    *last_slash = '\0';
    ant_value_t dirname_val = js_mkstr(js, filename_copy, strlen(filename_copy));
    if (!is_err(dirname_val)) setprop_cstr(js, import_meta, "dirname", 7, dirname_val);
  }

  free(filename_copy);
}

static inline void js_set_import_meta_path_dirname(
  ant_t *js, ant_value_t import_meta, const char *filename
) {
  char *filename_copy = strdup(filename);
  if (!filename_copy) return;

  char *dir = dirname(filename_copy);
  if (dir) {
    ant_value_t dirname_val = js_mkstr(js, dir, strlen(dir));
    if (!is_err(dirname_val)) setprop_cstr(js, import_meta, "dirname", 7, dirname_val);
  }

  free(filename_copy);
}

static ant_value_t js_create_import_meta_for_context(
  ant_t *js, ant_value_t module_ctx, const char *filename, bool is_main
) {
  ant_value_t import_meta = mkobj(js, 0);
  if (is_err(import_meta)) return import_meta;
  js_set_slot_wb(js, import_meta, SLOT_MODULE_CTX, module_ctx);

  bool is_url = esm_is_url(filename) || esm_is_data_url(filename);
  bool is_builtin = esm_has_builtin_scheme(filename);

  ant_value_t url_val = (is_url || is_builtin)
    ? js_mkstr(js, filename, strlen(filename))
    : js_esm_make_file_url(js, filename);
  if (!is_err(url_val)) setprop_cstr(js, import_meta, "url", 3, url_val);

  ant_value_t filename_val = js_mkstr(js, filename, strlen(filename));
  if (!is_err(filename_val)) {
    setprop_cstr(js, import_meta, "filename", 8, filename_val);
    setprop_cstr(js, import_meta, "path", 4, filename_val);
  }

  if (is_url || is_builtin) js_set_import_meta_special_dirname(js, import_meta, filename, is_builtin);
  else js_set_import_meta_path_dirname(js, import_meta, filename);

  ant_value_t dirname_val = js_get(js, import_meta, "dirname");
  if (vtype(dirname_val) == kTypeString)
    setprop_cstr(js, import_meta, "dir", 3, dirname_val);

  char *filename_copy = strdup(filename);
  if (filename_copy) {
    char *file = (is_url || is_builtin) ? strrchr(filename_copy, '/') : NULL;
    file = (is_url || is_builtin) ? (file ? file + 1 : filename_copy) : basename(filename_copy);
    if (file) {
      ant_value_t file_val = js_mkstr(js, file, strlen(file));
      if (!is_err(file_val)) setprop_cstr(js, import_meta, "file", 4, file_val);
    }
    free(filename_copy);
  }

  setprop_cstr(js, import_meta, "env", 3, js->builtins.process_env);
  setprop_cstr(js, import_meta, "main", 4, is_main ? Ant_Value_True : Ant_Value_False);

  ant_value_t resolve_fn = js_heavy_mkfun(js, builtin_import_meta_resolve, Ant_Value_Undefined);
  if (vtype(resolve_fn) == kTypeFunction)
    js_set_slot_wb(js, js_func_obj(resolve_fn), SLOT_MODULE_CTX, module_ctx);
  setprop_cstr(js, import_meta, "resolve", 7, resolve_fn);

  return import_meta;
}

ant_value_t js_create_module_context(ant_t *js, const char *filename, bool is_main) {
  if (!filename || !filename[0]) return Ant_Value_Undefined;

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t module_ctx = Ant_Object_CreateBare(js);
  if (is_err(module_ctx)) return module_ctx;
  GC_ROOT_PIN(js, module_ctx);

  char *filename_copy = strdup(filename);
  if (!filename_copy) return Ant_Error_CreateOutOfMemory(js);

  js_set_native(module_ctx, filename_copy, MODULE_CTX_NATIVE_TAG);
  js_set_finalizer(module_ctx, module_ctx_finalize);

  ant_value_t import_meta = js_create_import_meta_for_context(js, module_ctx, filename, is_main);
  if (is_err(import_meta)) return import_meta;
  
  GC_ROOT_PIN(js, import_meta);
  js_set_slot_wb(js, module_ctx, SLOT_IMPORT_META, import_meta);
  
  return module_ctx;
}

ant_value_t js_get_module_import_binding(ant_t *js, ant_value_t call_func) {
  GC_ROOT_SCOPE(root_mark, js);
  
  ant_value_t module_ctx = js_get_import_owner_module_ctx(js, call_func);
  ant_value_t import_meta = js_get_module_ctx_import_meta(module_ctx);

  GC_ROOT_PIN(js, module_ctx);
  GC_ROOT_PIN(js, import_meta);

  if (!is_object_type(module_ctx) || vtype(import_meta) != kTypeObject) return Ant_Value_Undefined;

  ant_value_t import_obj = Ant_Object_CreateBare(js);
  if (is_err(import_obj)) return import_obj;

  GC_ROOT_PIN(js, import_obj);
  ant_value_t function_proto = js->sym.function_proto;
  GC_ROOT_PIN(js, function_proto);

  if (is_object_type(function_proto)) js_set_proto_wb(js, import_obj, function_proto);
  js_set_slot(import_obj, SLOT_CFUNC, Ant_Function_Create(js_builtin_import));
  
  js_set_slot_wb(js, import_obj, SLOT_MODULE_CTX, module_ctx);
  setprop_cstr(js, import_obj, "meta", 4, import_meta);

  ant_value_t import_fn = js_obj_to_func(js, import_obj);
  
  return import_fn;
}

void js_setup_import_meta(ant_t *js, const char *filename) {
  ant_value_t module_ctx = js_create_module_context(js, filename, true);
  ant_value_t import_meta = js_get_module_ctx_import_meta(module_ctx);
  if (is_err(import_meta) || vtype(import_meta) == kTypeUndefined) return;

  js_set_import_module_ctx(js, module_ctx);
  js->modules.import_meta = import_meta;
}

void js_module_eval_ctx_push(ant_t *js, ant_module_t *ctx) {
  if (!js || !ctx) return;

  ctx->prev = js->modules.module_stack;
  ctx->prev_import_meta_prop = js->modules.import_meta;
  js->modules.module_stack = ctx;

  ant_value_t import_meta = js_get_module_ctx_import_meta(ctx->module_ctx);
  if (vtype(import_meta) != kTypeUndefined) js->modules.import_meta = import_meta;
}

void js_module_eval_ctx_pop(ant_t *js, ant_module_t *ctx) {
  if (!js || !ctx) return;

  if (js->modules.module_stack == ctx) {
    js->modules.import_meta = ctx->prev_import_meta_prop;
    js->modules.module_stack = ctx->prev;
  }
}
