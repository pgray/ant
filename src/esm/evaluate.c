#include <compat.h> // IWYU pragma: keep

#include "graph.h"

#include "ant/promise.h"
#include "cfunc.h"
#include "errors.h"
#include "gc/roots.h"
#include "internal.h"
#include "loader_cache.h"
#include "modules/async_context.h"
#include "silver/engine.h"
#include "sugar.h"

#include <stdlib.h>

typedef struct {
  esm_module_list_t stack;
  ant_value_t require_module;
  uint32_t id;
  int index;
} esm_evaluation_t;

static ant_value_t throw_cached_error(ant_t *js, const esm_module_t *mod) {
  return js_throw(js, mod->error);
}

static void module_fail(esm_module_t *mod, ant_value_t error) {
  mod->status = ESM_MODULE_LOADED;
  mod->failed = true;
  mod->error = error;
  if (!mod->cycle_root) mod->cycle_root = mod;
}

static void module_finish(ant_t *js, esm_module_t *mod) {
  mod->status = ESM_MODULE_LOADED;
  esm_finish_namespace(js, mod);
}

static bool module_add_async_parent(esm_module_t *mod, esm_module_t *parent) {
  if (mod->async_parent_count == mod->async_parent_cap) {
    int cap = mod->async_parent_cap ? mod->async_parent_cap * 2 : 4;
    esm_module_t **parents = realloc(mod->async_parents, (size_t)cap * sizeof(*parents));
    if (!parents) return false;
    mod->async_parents = parents;
    mod->async_parent_cap = cap;
  }
  mod->async_parents[mod->async_parent_count++] = parent;
  return true;
}

static ant_value_t resume_parked_module(ant_t *js, esm_record_t *record) {
  coroutine_t *parked = record->parked;
  record->parked = NULL;

  if (parked) {
    bool draining = js->microtasks_draining;
    js->microtasks_draining = true;
    Ant_Coroutine_SettleAndResume(js, parked, Ant_Value_Undefined, false);
    js->microtasks_draining = draining;
    coroutine_release(parked);
  }

  if (record->has_tla) return record->started;
  ant_value_t value = Ant_Value_Undefined;
  bool rejected = js_promise_get_settlement(js, record->started, &value) == JS_PROMISE_REJECTED;
  return rejected ? js_throw(js, value) : value;
}

typedef struct {
  ant_module_t ctx;
  ant_async_scope_t scope;
  const char *filename;
} module_run_t;

static void module_run_enter(ant_t *js, const esm_module_t *mod, module_run_t *run) {
  run->ctx = (ant_module_t){
    .module_ns = mod->namespace_obj,
    .module_ctx = mod->module_ctx,
    .prev_import_meta_prop = Ant_Value_Undefined,
    .format = MODULE_EVAL_FORMAT_ESM,
    .record = mod->record,
  };
  run->filename = js->filename;
  js_set_filename(js, js_module_ctx_filename(mod->module_ctx));
  js_module_eval_ctx_push(js, &run->ctx);
  Ant_AsyncContext_Enter(js, &run->scope, Ant_Value_Undefined);
}

static void module_run_leave(ant_t *js, module_run_t *run) {
  Ant_AsyncContext_Leave(js, &run->scope);
  js_module_eval_ctx_pop(js, &run->ctx);
  js_set_filename(js, run->filename);
}

// Runs a module on a cycle up to the point where its functions exist.
ant_value_t esm_instantiate_module(ant_t *js, esm_module_t *mod) {
  esm_record_t *record = mod->record;
  record->gate = js_mkpromise(js);

  module_run_t run;
  module_run_enter(js, mod, &run);
  record->started = js_start_compiled_module(js, record->func, &record->parked);
  module_run_leave(js, &run);

  if (is_err(record->started)) return record->started;
  if (!record->has_tla) js_mark_promise_handled(js, record->started);
  return Ant_Value_Undefined;
}

static ant_value_t run_module(ant_t *js, esm_module_t *mod) {
  esm_record_t *record = mod->record;
  module_run_t run;
  module_run_enter(js, mod, &run);

  ant_value_t result = esm_link_dynamic_exports(js, mod);
  if (!is_err(result)) result = vtype(record->started) == kTypePromise
    ? resume_parked_module(js, record)
    : js_execute_compiled_module(js, record->func);

  module_run_leave(js, &run);
  return result;
}

static void module_settled(ant_t *js, esm_module_t *mod, ant_value_t value);
static void module_rejected(ant_t *js, esm_module_t *mod, ant_value_t error);

static esm_module_t *callback_module(ant_value_t callback) {
  return (esm_module_t *)(uintptr_t)Ant_Value_AsNumberUnchecked(js_get_slot(callback, SLOT_DATA));
}

static ant_value_t on_module_settled(ant_params_t) {
  module_settled(js, callback_module(call_func), nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static ant_value_t on_module_rejected(ant_params_t) {
  module_rejected(js, callback_module(call_func), nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static void run_async_module(ant_t *js, esm_module_t *mod) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t promise = run_module(js, mod);
  GC_ROOT_PIN(js, promise);

  if (is_err(promise)) {
    ant_value_t error = js_take_thrown(js, promise);
    promise = js_mkpromise(js);
    js_reject_promise(js, promise, error);
  }

  ant_value_t data = Ant_Value_FromNumber((double)(uintptr_t)mod);
  ant_value_t settled = js_make_data_cfunc(js, data, on_module_settled);
  GC_ROOT_PIN(js, settled);
  ant_value_t rejected = js_make_data_cfunc(js, data, on_module_rejected);
  GC_ROOT_PIN(js, rejected);
  Ant_Promise_Observe(js, promise, settled, rejected);
}

static bool gather_available_ancestors(esm_module_t *mod, esm_module_list_t *available) {
  for (int i = 0; i < mod->async_parent_count; i++) {
    esm_module_t *parent = mod->async_parents[i];
    if (parent->status == ESM_MODULE_LOADED || parent->pending_dependencies == 0) continue;
    if (parent->cycle_root && parent->cycle_root->failed) continue;
    if (--parent->pending_dependencies > 0) continue;

    if (!esm_module_list_push(available, parent)) return false;
    if (!parent->record->has_tla && !gather_available_ancestors(parent, available)) return false;
  }
  return true;
}

static int async_order_compare(const void *left, const void *right) {
  uint64_t a = (*(esm_module_t *const *)left)->async_order;
  uint64_t b = (*(esm_module_t *const *)right)->async_order;
  return (a > b) - (a < b);
}

static void module_settled(ant_t *js, esm_module_t *mod, ant_value_t value) {
  if (mod->status == ESM_MODULE_LOADED) return;

  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, value);
  module_finish(js, mod);
  if (vtype(mod->promise) == kTypePromise) js_resolve_promise(js, mod->promise, value);

  esm_module_list_t available = {0};
  bool gathered = gather_available_ancestors(mod, &available);
  if (available.count > 1) qsort(available.items, (size_t)available.count, sizeof(*available.items), async_order_compare);

  for (int i = 0; gathered && i < available.count; i++) {
    esm_module_t *parent = available.items[i];
    if (parent->status == ESM_MODULE_LOADED) continue;
    if (parent->record->has_tla) {
      run_async_module(js, parent);
      continue;
    }

    ant_value_t result = run_module(js, parent);
    if (is_err(result)) {
      module_rejected(js, parent, js_take_thrown(js, result));
      continue;
    }
    GC_ROOT_SCOPE(parent_mark, js);
    GC_ROOT_PIN(js, result);
    module_finish(js, parent);
    if (vtype(parent->promise) == kTypePromise) js_resolve_promise(js, parent->promise, result);
  }

  free(available.items);
}

static void module_rejected(ant_t *js, esm_module_t *mod, ant_value_t error) {
  if (mod->status == ESM_MODULE_LOADED) return;
  module_fail(mod, error);

  if (vtype(mod->promise) == kTypePromise) js_reject_promise(js, mod->promise, error);
  for (int i = 0; i < mod->async_parent_count; i++) module_rejected(js, mod->async_parents[i], error);
}

static ant_value_t evaluate_module(ant_t *js, esm_evaluation_t *evaluation, esm_module_t *mod);

static ant_value_t evaluate_dependency(ant_t *js, esm_evaluation_t *evaluation, esm_module_t *mod, esm_module_t *required) {
  ant_value_t result = evaluate_module(js, evaluation, required);
  if (is_err(result) || !required->record) return result;

  if (required->status == ESM_MODULE_EVALUATING) {
    if (required->evaluation != evaluation->id) return Ant_Value_Undefined;
    if (required->dfs_ancestor < mod->dfs_ancestor) mod->dfs_ancestor = required->dfs_ancestor;
  } else if (required->cycle_root) {
    required = required->cycle_root;
    if (required->failed) return throw_cached_error(js, required);
  }

  if (!required->async_order || required->status == ESM_MODULE_LOADED) return Ant_Value_Undefined;
  mod->pending_dependencies++;
  return module_add_async_parent(required, mod) ? Ant_Value_Undefined : js_mkerr(js, "oom");
}

static ant_value_t evaluate_module(ant_t *js, esm_evaluation_t *evaluation, esm_module_t *mod) {
  if (mod->failed) return throw_cached_error(js, mod);
  if (!mod->record) return esm_evaluate_synthetic(js, mod, evaluation->stack.count ? Ant_Value_Undefined : evaluation->require_module);
  if (mod->status != ESM_MODULE_LINKED) return Ant_Value_Undefined;

  if (!esm_module_list_push(&evaluation->stack, mod)) return js_mkerr(js, "oom");
  mod->status = ESM_MODULE_EVALUATING;
  mod->evaluation = evaluation->id;
  mod->dfs_index = mod->dfs_ancestor = evaluation->index++;
  mod->pending_dependencies = 0;

  const esm_record_t *record = mod->record;
  for (int i = 0; i < record->request_count; i++) {
    esm_module_t *required = record->requests[i].module;
    if (!required) continue;
    ant_value_t result = evaluate_dependency(js, evaluation, mod, required);
    if (is_err(result)) return result;
  }

  ant_value_t result = Ant_Value_Undefined;
  if (mod->pending_dependencies > 0 || record->has_tla) {
    mod->async_order = ++js->modules.state->async_order;
    if (mod->pending_dependencies == 0) run_async_module(js, mod);
  } else {
    result = run_module(js, mod);
    if (is_err(result)) return result;
  }

  if (mod->dfs_ancestor != mod->dfs_index) return result;

  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, result);
  esm_module_t *member;
  do {
    member = evaluation->stack.items[--evaluation->stack.count];
    member->cycle_root = mod;
    if (member->status != ESM_MODULE_EVALUATING) continue;
    if (member->async_order) member->status = ESM_MODULE_EVALUATING_ASYNC;
    else module_finish(js, member);
  } while (member != mod);

  return result;
}

ant_value_t esm_module_promise(const esm_module_t *mod) {
  if (mod->cycle_root) mod = mod->cycle_root;
  return mod->promise;
}

static ant_value_t observe_evaluation(ant_t *js, esm_module_t *mod) {
  esm_module_t *root = mod->cycle_root ? mod->cycle_root : mod;
  if (root->status != ESM_MODULE_EVALUATING_ASYNC) return Ant_Value_Undefined;
  if (vtype(root->promise) != kTypePromise) root->promise = js_mkpromise(js);

  js_set_slot_wb(js, mod->namespace_obj, SLOT_MODULE_EVALUATION, root->promise);
  return root->promise;
}

// Returns the completion value of the module, or a promise while the graph awaits.
ant_value_t esm_evaluate(ant_t *js, esm_module_t *mod, ant_value_t require_module) {
  esm_evaluation_t evaluation = { .require_module = require_module, .id = ++js->modules.state->graph_visit };

  GC_ROOT_SCOPE(mark, js);
  ant_value_t result = evaluate_module(js, &evaluation, mod);
  GC_ROOT_PIN(js, result);

  if (is_err(result)) {
    if (evaluation.stack.count) {
      ant_value_t error = js_take_thrown(js, result);
      GC_ROOT_PIN(js, error);
      for (int i = 0; i < evaluation.stack.count; i++) module_fail(evaluation.stack.items[i], error);
      result = js_throw(js, error);
    }
    free(evaluation.stack.items);
    return result;
  }
  free(evaluation.stack.items);

  ant_value_t pending = observe_evaluation(js, mod);
  return vtype(pending) == kTypePromise ? pending : result;
}

static bool graph_is_async(esm_module_t *mod, uint32_t visit) {
  if (mod->visit == visit) return false;
  mod->visit = visit;

  if (!mod->record) return false;
  if (mod->record->has_tla || mod->async_order) return true;
  if (mod->status != ESM_MODULE_LINKED) return false;

  for (int i = 0; i < mod->record->request_count; i++) {
    esm_module_t *required = mod->record->requests[i].module;
    if (required && graph_is_async(required, visit)) return true;
  }
  return false;
}

bool esm_graph_is_async(ant_t *js, esm_module_t *mod) {
  return graph_is_async(mod, ++js->modules.state->graph_visit);
}
