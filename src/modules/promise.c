#include <stdlib.h>
#include <string.h>

#include "cfunc.h"
#include "errors.h"
#include "internal.h"
#include "props.h"
#include "sugar.h"
#include "protectors.h"
#include "gc/roots.h"
#include "silver/call.h"
#include "silver/engine.h"
#include "silver/glue.h"
#include "modules/promise.h"
#include "modules/async_context.h"
#include "modules/process.h"

static const UT_icd promise_handler_icd = {
  .sz = sizeof(promise_handler_t),
  .init = NULL,
  .copy = NULL,
  .dtor = NULL,
};

static inline uint32_t promise_handler_count(const ant_promise_state_t *pd) {
  if (!pd) return 0;
  if (pd->has_inline_handler) return 1;
  return pd->handlers ? utarray_len(pd->handlers) : 0;
}

static inline bool promise_has_handlers(const ant_promise_state_t *pd) {
  return promise_handler_count(pd) != 0;
}

static inline void promise_context_barrier(ant_t *js, ant_value_t promise, ant_value_t context) {
  if (__builtin_expect(context == Ant_Value_Undefined, 1)) return;
  gc_write_barrier(js, js_obj_ptr(js_as_obj(promise)), context);
}

static bool promise_handler_append(ant_promise_state_t *pd, const promise_handler_t *handler) {
  if (!pd || !handler) return false;

  uint32_t count = promise_handler_count(pd);
  if (count == 0) {
    pd->inline_handler = *handler;
    pd->has_inline_handler = true;
    return true;
  }

  if (!pd->handlers) {
    promise_handler_list_t *list = calloc(1, sizeof(*list));
    if (!list) return false;
    utarray_init(&list->items, &promise_handler_icd);
    pd->handlers = &list->items;
  }
  
  if (count == 1) {
    utarray_push_back(pd->handlers, &pd->inline_handler);
    pd->inline_handler = (promise_handler_t){ 0 };
    pd->has_inline_handler = false;
  }
  
  utarray_push_back(pd->handlers, handler);
  return true;
}

static inline promise_handler_t *promise_handler_at(ant_promise_state_t *pd, uint32_t index) {
  if (!pd || index >= promise_handler_count(pd)) return NULL;
  if (pd->has_inline_handler) return &pd->inline_handler;
  return (promise_handler_t *)utarray_eltptr(pd->handlers, (unsigned int)index);
}

static void promise_handler_remove(ant_promise_state_t *pd, promise_handler_t *handler) {
  if (pd->has_inline_handler) {
    pd->inline_handler = (promise_handler_t){ 0 };
    pd->has_inline_handler = false;
    return;
  }

  uint32_t index = (uint32_t)utarray_eltidx(pd->handlers, handler);
  uint32_t *traced = ant_promise_handlers_traced(pd->handlers);
  if (index < *traced) (*traced)--;
  utarray_erase(pd->handlers, index, 1);
  if (utarray_len(pd->handlers) != 1) return;

  pd->inline_handler = *(promise_handler_t *)utarray_front(pd->handlers);
  pd->has_inline_handler = true;
  utarray_clear(pd->handlers);
  *traced = 0;
}

static promise_handler_t *promise_find_waiter(ant_promise_state_t *pd, const coroutine_t *coro) {
  if (pd->has_inline_handler) return promise_handler_waiter(&pd->inline_handler) == coro ? &pd->inline_handler : NULL;
  if (!pd->handlers) return NULL;

  for (promise_handler_t *h = utarray_front(pd->handlers); h; h = utarray_next(pd->handlers, h))
    if (promise_handler_waiter(h) == coro) return h;
  return NULL;
}

static inline void promise_handlers_clear(ant_promise_state_t *pd) {
  if (!pd) return;
  pd->has_inline_handler = false;
  pd->inline_handler = (promise_handler_t){ 0 };
  if (!pd->handlers) return;
  utarray_clear(pd->handlers);
  *ant_promise_handlers_traced(pd->handlers) = 0;
}

ant_promise_state_t *js_promise_data(ant_t *js, ant_value_t promise, bool create) {
  if (vtype(promise) != kTypePromise) return NULL;
  ant_object_t *obj = js_obj_ptr(js_as_obj(promise));
  if (!obj) return NULL;
  
  ant_promise_state_t *existing = ant_object_promise_state(obj);
  if (existing) return existing;
  if (!create) return NULL;

  ant_promise_state_t *entry = gc_promise_state_alloc(js);
  if (!entry) return NULL;
  
  entry->promise_id = ++js->last_promise_id;
  entry->trigger_parent = Ant_Value_Undefined;
  entry->inline_handler = (promise_handler_t){ 0 };
  entry->handlers = NULL;
  entry->has_inline_handler = false;
  entry->state = 0;
  entry->value = Ant_Value_Undefined;
  entry->trigger_queued = false;
  entry->is_handled = false;
  entry->unhandled_reported = false;
  entry->handled_report_pending = false;
  ant_object_make_promise(obj, entry);
  
  return entry;
}

js_promise_settlement_t js_promise_get_settlement(
  ant_t *js, ant_value_t promise, ant_value_t *value_out
) {
  if (value_out) *value_out = Ant_Value_Undefined;
  ant_promise_state_t *pd = js_promise_data(js, promise, false);

  if (!pd) return JS_PROMISE_INVALID;
  if (pd->state == 0) return JS_PROMISE_PENDING;
  if (value_out) *value_out = pd->value;

  return pd->state == 1 ? JS_PROMISE_FULFILLED : JS_PROMISE_REJECTED;
}

uint32_t js_promise_id(ant_t *js, ant_value_t p) {
  ant_promise_state_t *pd = js_promise_data(js, p, false);
  return pd ? pd->promise_id : 0;
}

bool js_mark_promise_trigger_queued(ant_t *js, ant_value_t promise) {
  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd) return true;
  if (pd->trigger_queued) return false;
  pd->trigger_queued = true;
  return true;
}

void js_mark_promise_trigger_dequeued(ant_t *js, ant_value_t promise) {
  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd) return;
  pd->trigger_queued = false;
}

ant_value_t js_mkpromise(ant_t *js) {
  ant_value_t promise_proto = js->sym.promise_proto;
  ant_value_t obj = is_object_type(promise_proto) ? js_mkobj_with_proto(js, promise_proto) : mkobj(js, 0);

  if (is_err(obj)) return obj;
  if (!js_promise_data(js, mkval(kTypePromise, vdata(obj)), true))
    return Ant_Error_CreateOutOfMemory(js);

  return mkval(kTypePromise, vdata(obj));
}

ant_value_t js_mkgenerator(ant_t *js) {
  ant_value_t obj = mkobj(js, 0);
  if (is_err(obj)) return obj;

  ant_object_t *ptr = js_obj_ptr(obj);
  if (!ptr) return js_mkerr(js, "invalid generator object");
  ptr->type_tag = kTypeGenerator;

  ant_value_t gen = mkval(kTypeGenerator, vdata(obj));
  if (is_object_type(js->sym.generator_proto))
    js_set_proto_init(gen, js->sym.generator_proto);

  return gen;
}

void Ant_Promise_Observe(ant_t *js, ant_value_t promise, ant_value_t on_fulfilled, ant_value_t on_rejected) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, on_fulfilled);
  GC_ROOT_PIN(js, on_rejected);

  ant_value_t awaited = is_err(promise) 
    ? promise 
    : js_promise_assimilate_awaitable(js, promise);
  
  GC_ROOT_PIN(js, awaited);
  
  ant_value_t result = is_err(awaited) 
    ? awaited 
    : js_promise_react(js, awaited, on_fulfilled, on_rejected);
  
  if (is_err(result)) {
    ant_value_t reason = Ant_Error_ConsumeMarker(js, result);
    queue_microtask_with_args(js, on_rejected, &reason, 1);
  }
  else js_mark_promise_handled(js, result);
}

static void promise_track_rejection(ant_t *js, ant_value_t promise) {
  if (js->pending_rejections.len >= js->pending_rejections.cap) {
    size_t new_cap = js->pending_rejections.cap ? js->pending_rejections.cap * 2 : 16;
    ant_value_t *ns = realloc(js->pending_rejections.items, new_cap * sizeof(*ns));
    if (ns) { js->pending_rejections.items = ns; js->pending_rejections.cap = new_cap; }
  }

  if (js->pending_rejections.len < js->pending_rejections.cap)
    js->pending_rejections.items[js->pending_rejections.len++] = promise;
}

static __attribute__((noinline)) void promise_capture_rejection_context(ant_t *js, ant_value_t promise) {
  js_set_slot_wb(js, promise, SLOT_ASYNC_CONTEXT, js->async_context);
  js->pending_rejections.contextual = true;
}

static ant_value_t promise_take_rejection_context(ant_t *js, ant_value_t promise) {
  if (__builtin_expect(!js->pending_rejections.contextual, 1)) return Ant_Value_Undefined;

  ant_value_t context = js_get_slot(promise, SLOT_ASYNC_CONTEXT);
  if (context != Ant_Value_Undefined) js_set_slot(promise, SLOT_ASYNC_CONTEXT, Ant_Value_Undefined);
  return context;
}

void js_mark_promise_handled(ant_t *js, ant_value_t promise) {
  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd || pd->is_handled) return;

  pd->is_handled = true;
  if (!pd->unhandled_reported) return;

  pd->unhandled_reported = false;
  pd->handled_report_pending = true;
  js->pending_rejections.late_handled = true;
  promise_track_rejection(js, promise);
}

static inline ant_value_t js_get_thenable_then(ant_t *js, ant_value_t value) {
  if (!is_object_type(value) && vtype(value) != kTypeBuiltin) return Ant_Value_Undefined;

  if (
    vtype(value) == kTypePromise &&
    ant_protector_intact(js, ANT_PROTECTOR_PROMISE_THEN) &&
    js_get_slot(value, SLOT_PROTO) == js->sym.promise_proto
  ) return js->sym.promise_then;

  if (vtype(value) == kTypeObject && js_then_known_absent(js, js_obj_ptr(js_as_obj(value)))) return Ant_Value_Undefined;
  return js_get_then_property(js, value);
}

ant_value_t js_promise_assimilate_awaitable(ant_t *js, ant_value_t value) {
  if (
    vtype(value) == kTypePromise &&
    ant_protector_intact(js, ANT_PROTECTOR_PROMISE_CONSTRUCTOR) &&
    js_get_slot(value, SLOT_PROTO) == js->sym.promise_proto
  ) return value;

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, value);

  bool is_promise = vtype(value) == kTypePromise;
  ant_value_t ctor = is_promise
    ? js_getprop_fallback(js, value, "constructor")
    : Ant_Value_Undefined;

  if (is_err(ctor)) return ctor;

  if (is_promise && strict_eq_values(js, ctor, js->sym.promise_ctor)) return value;

  ant_value_t promise = js_mkpromise(js);
  GC_ROOT_PIN(js, promise);
  if (is_err(promise)) return promise;

  js_resolve_promise(js, promise, value);

  return promise;
}

ant_value_t js_promise_adopt_thenable_slow(ant_t *js, ant_value_t value) {
  ant_value_t then_fn = js_get_then_property(js, value);
  if (!is_err(then_fn) && !is_callable(then_fn)) return value;

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, value);
  GC_ROOT_PIN(js, then_fn);

  ant_value_t promise = js_mkpromise(js);
  GC_ROOT_PIN(js, promise);
  if (is_err(promise)) return promise;

  if (is_err(then_fn)) js_reject_promise(js, promise, then_fn);
  else if (!queue_promise_thenable_job(js, promise, value, then_fn))
    js_reject_promise(js, promise, js_mkerr(js, "out of memory queuing Promise job"));

  return promise;
}

void Ant_Promise_ClearAwaitCoroutine(ant_t *js, ant_value_t promise, coroutine_t *coro) {
  if (vtype(promise) != kTypePromise || !coro) return;

  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd || promise_handler_count(pd) == 0) return;

  if (pd->has_inline_handler) {
    if (promise_handler_waiter(&pd->inline_handler) == coro) pd->inline_handler.await_coro = NULL;
    return;
  }

  if (!pd->handlers) return;
  promise_handler_t *h = NULL;
  
  while ((h = (promise_handler_t *)utarray_next(pd->handlers, h)))
    if (promise_handler_waiter(h) == coro) h->await_coro = NULL;
}

void Ant_Promise_RemoveWaiter(ant_t *js, ant_value_t promise, coroutine_t *coro) {
  if (!js || vtype(promise) != kTypePromise) return;

  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd || pd->state != 0) return;

  promise_handler_t *waiter = promise_find_waiter(pd, coro);
  if (!waiter) return;

  promise_handler_remove(pd, waiter);
  gc_promise_waiter_removed(js, js_obj_ptr(js_as_obj(promise)));
}

ant_value_t js_promise_tail_await(ant_t *js, ant_value_t value) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, value);
  
  bool primitive = !is_object_type(value) && vtype(value) != kTypeBuiltin;
  if (!primitive) {
    value = js_promise_assimilate_awaitable(js, value);
    if (is_err(value)) return value;
  }

  ant_value_t result = js_mkpromise(js);
  GC_ROOT_PIN(js, result);
  if (is_err(result)) return result;

  if (primitive) {
    bool queued = queue_promise_resolve_job(js, result, value);
    return queued ? result : js_mkerr(js, "out of memory queuing await");
  }

  ant_promise_state_t *pd = js_promise_data(js, value, false);
  bool pending = pd->state == 0;

  promise_handler_t h = {
    Ant_Value_Undefined, Ant_Value_Undefined,
    result, .async_context = js->async_context
  };

  bool queued =
    pending ? promise_handler_append(pd, &h) :
    pd->state == 1 ? queue_promise_resolve_job(js, result, pd->value) :
    queue_promise_reaction_job(js, Ant_Value_Undefined, result, pd->value, false);

  if (!queued) return js_mkerr(js, "out of memory queuing await");

  if (pending) {
    promise_context_barrier(js, value, h.async_context);
    gc_write_barrier(js, js_obj_ptr(js_as_obj(value)), result);
  }

  js_mark_promise_handled(js, value);
  return result;
}

js_await_result_t js_promise_await_coroutine(ant_t *js, ant_value_t promise, coroutine_t *coro, bool deferred) {
  js_await_result_t result = {
    .state = JS_AWAIT_PENDING,
    .value = Ant_Value_Undefined,
  };

  if (vtype(promise) != kTypePromise || !coro) return result;
  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  
  if (!pd) {
    result.state = JS_AWAIT_ERROR;
    result.value = js_mkerr(js, "invalid promise state");
    return result;
  }

  bool pending = pd->state == 0;
  bool rejected = pd->state == 2;

  promise_handler_t h = {
    Ant_Value_Undefined, Ant_Value_Undefined,
    deferred ? PROMISE_AWAIT_DEFER : Ant_Value_Undefined, .await_coro = coro
  };

  bool queued = pending
    ? promise_handler_append(pd, &h) : deferred
    ? queue_await_defer_settle_job(coro, pd->value, rejected)
    : queue_await_settle_job(coro, pd->value, rejected);

  if (!queued) {
    result.state = JS_AWAIT_ERROR;
    result.value = Ant_Error_CreateOutOfMemory(js);
    return result;
  }

  coro->awaited_promise = promise;
  coro->await_registered = true;

  if (pending) {
    coroutine_hold(coro, CORO_HOLD_AWAIT);
    gc_watch_promise_waiter(js, js_obj_ptr(js_as_obj(promise)));
  }

  js_mark_promise_handled(js, promise);

  return result;
}

static ant_value_t promise_call_one(
  ant_t *js, ant_value_t fn, ant_value_t this_val, ant_value_t value
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, fn);
  GC_ROOT_PIN(js, this_val);
  GC_ROOT_PIN(js, value);

  ant_value_t args[] = { value };
  ant_value_t result = sv_vm_call(
    js->vm, js, fn, 
    this_val, args, 1, NULL, Ant_Value_Undefined
  );
  
  return result;
}

void Ant_Promise_SettleAllElement(
  ant_t *js, ant_value_t tracker, ant_value_t index, ant_value_t value, bool fulfilled
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, tracker);
  GC_ROOT_PIN(js, value);
  
  ant_value_t result = js_get_slot(tracker, SLOT_DATA);
  if (!fulfilled) {
    js_reject_promise(js, result, value);
    return;
  }

  ant_value_t results = js_get_slot(tracker, SLOT_ENTRIES);
  js_arr_set_index(js, results, (ant_offset_t)Ant_Value_AsNumberUnchecked(index), value);
  
  int remaining = (int)Ant_Value_AsNumberUnchecked(js_get_slot(tracker, SLOT_MAP)) - 1;
  js_set_slot(tracker, SLOT_MAP, Ant_Value_FromNumber((double)remaining));
  if (remaining == 0) js_resolve_promise(js, result, mkval(kTypeArray, vdata(results)));
  
}

// A reaction whose derived promise came from a species constructor carries that
// capability's resolving functions (SLOT_DATA, SLOT_AUX) in place of a promise.
static __attribute__((noinline)) void promise_run_capability_reaction(
  ant_t *js, ant_value_t callback, ant_value_t capability, ant_value_t value, bool fulfilled
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, capability);

  if (is_callable(callback)) {
    ant_value_t result = promise_call_one(js, callback, Ant_Value_Undefined, value);
    fulfilled = !is_err(result);
    value = fulfilled ? result : js_take_thrown(js, result);
  }

  ant_value_t settle = js_get_slot(capability, fulfilled ? SLOT_DATA : SLOT_AUX);
  ant_value_t status = promise_call_one(js, settle, Ant_Value_Undefined, value);
  if (is_err(status)) js_take_thrown(js, status);
}

__attribute__((always_inline)) 
static inline void promise_run_reaction(
  ant_t *js, ant_value_t callback, ant_value_t next_promise, ant_value_t value, bool fulfilled
) {
  if (__builtin_expect(vtype(next_promise) == kTypeObject, 0)) {
    promise_run_capability_reaction(js, callback, next_promise, value, fulfilled);
    return;
  }

  if (!is_callable(callback)) {
    if (fulfilled) js_resolve_promise(js, next_promise, value);
    else js_reject_promise(js, next_promise, value);
    return;
  }

  ant_value_t res = Ant_Value_Undefined;
  if (vtype(callback) == kTypeBuiltin) {
    res = sv_invoke_builtin(js, callback, Ant_Value_Undefined, callback, &value, 1, Ant_Value_Undefined);
  } else {
    ant_value_t call_args[] = { value };
    res = sv_vm_call(js->vm, js, callback, Ant_Value_Undefined, call_args, 1, NULL, Ant_Value_Undefined);
  }

  if (is_err(res)) {
    js_reject_promise(js, next_promise, res);
    return;
  }

  GC_ROOT_PIN(js, res);
  js_resolve_promise(js, next_promise, res);
}

void Ant_Promise_RunReaction(
  ant_t *js, ant_value_t callback, ant_value_t next_promise, ant_value_t value, bool fulfilled
) {
  GC_ROOT_SCOPE(root_mark, js);
  promise_run_reaction(js, callback, next_promise, value, fulfilled);
}

void js_process_promise_handlers(ant_t *js, ant_value_t promise) {
  ant_object_t *pobj = js_obj_ptr(promise);
  ant_promise_state_t *pd = js_promise_data(js, promise, false);
  if (!pd) return;
  
  int state = pd->state;
  ant_value_t val = pd->value;
  
  uint32_t len = promise_handler_count(pd);
  if (len == 0) return;

  bool inline_batch = len == 1;
  promise_handler_t inline_handler = { 0 };
  
  if (inline_batch) {
    inline_handler = pd->inline_handler;
    promise_handlers_clear(pd);
  }
  
  gc_root_pending_promise(js, pobj);

  for (uint32_t i = 0; i < len; i++) {
    promise_handler_t *h = inline_batch
      ? &inline_handler
      : promise_handler_at(pd, i);
    
    if (!h) continue;
    promise_handler_t handler = *h;
    
    if (!promise_handler_has_context(&handler)) {
      coroutine_t *await_coro = handler.await_coro;
      if (!await_coro) continue;
      h->await_coro = NULL;
      
      uint32_t siblings = len - i - 1;
      js->microtask_siblings += siblings;
      js->async_context = await_coro->async_context;
      
      if (handler.nextPromise == PROMISE_AWAIT_DEFER)
        Ant_Coroutine_DeferResume(js, await_coro, val, state != 1);
      else Ant_Coroutine_SettleAndResume(js, await_coro, val, state != 1);
      
      js->microtask_siblings -= siblings;
      continue;
    }
    
    js->async_context = handler.async_context;

    if (handler.nextPromise == PROMISE_ALL_ELEMENT) {
      Ant_Promise_SettleAllElement(js, handler.onFulfilled, handler.onRejected, val, state == 1);
      continue;
    }
    
    ant_value_t callback = state == 1 ? handler.onFulfilled : handler.onRejected;
    GC_ROOT_SCOPE(handler_root_mark, js);
    GC_ROOT_PIN(js, callback);
    GC_ROOT_PIN(js, handler.nextPromise);

    promise_run_reaction(js, callback, handler.nextPromise, val, state == 1);
  }

  if (!inline_batch) promise_handlers_clear(pd);
  gc_unroot_pending_promise(js, js_obj_ptr(promise));
}

void js_resolve_promise(ant_t *js, ant_value_t p, ant_value_t val) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, p);
  GC_ROOT_PIN(js, val);

  ant_promise_state_t *pd = js_promise_data(js, p, false);
  if (!pd || pd->state != 0) return;
  
  if (vtype(val) == kTypePromise && vdata(js_as_obj(val)) == vdata(js_as_obj(p))) {
    ant_value_t err = js_mkerr_typed(js, JS_ERR_TYPE, "Chaining cycle detected for promise #<Promise>");
    GC_ROOT_PIN(js, err);
    js_reject_promise(js, p, err);
    return;
  }

  if (is_object_type(val) || vtype(val) == kTypeBuiltin) {
    ant_value_t then_prop = js_get_thenable_then(js, val);
    GC_ROOT_PIN(js, then_prop);

    if (is_err(then_prop)) {
      js_reject_promise(js, p, then_prop);
      return;
    }

    if (is_callable(then_prop)) {
      if (!queue_promise_thenable_job(js, p, val, then_prop)) {
        ant_value_t err = js_mkerr(js, "out of memory queuing Promise job");
        GC_ROOT_PIN(js, err);
        js_reject_promise(js, p, err);
      }
      
      return;
    }
  }

  js_fulfill_promise(js, p, val);
}

void js_fulfill_promise(ant_t *js, ant_value_t p, ant_value_t val) {
  ant_promise_state_t *pd = js_promise_data(js, p, false);
  if (!pd || pd->state != 0) return;

  pd->state = 1;
  pd->value = val;
  
  gc_write_barrier(js, js_obj_ptr(js_as_obj(p)), val);
  if (promise_has_handlers(pd)) queue_promise_trigger(js, p);
}

void js_reject_promise(ant_t *js, ant_value_t p, ant_value_t val) {
  if (is_err(val)) {
    GC_ROOT_SCOPE(root_mark, js);
    GC_ROOT_PIN(js, p);
    val = Ant_Error_ConsumeMarker(js, val);
  }

  ant_promise_state_t *pd = js_promise_data(js, p, false);
  if (!pd || pd->state != 0) return;

  pd->state = 2;
  pd->value = val;
  gc_write_barrier(js, js_obj_ptr(js_as_obj(p)), val);
  pd->unhandled_reported = false;
  promise_track_rejection(js, p);
  if (__builtin_expect(js->async_context != Ant_Value_Undefined, 0)) promise_capture_rejection_context(js, p);

  if (promise_has_handlers(pd)) queue_promise_trigger(js, p);
}

static ant_value_t builtin_resolve_internal(ant_params_t) {
  if (js_get_slot(call_func, SLOT_SETTLED) == Ant_Value_True) return Ant_Value_Undefined;

  js_set_slot(call_func, SLOT_SETTLED, Ant_Value_True);
  ant_value_t p = js_get_slot(call_func, SLOT_DATA);
  js_resolve_promise(js, p, nargs > 0 ? args[0] : Ant_Value_Undefined);
  
  return Ant_Value_Undefined;
}

static ant_value_t builtin_reject_internal(ant_params_t) {
  ant_value_t resolve_fn = js_get_slot(call_func, SLOT_DATA);
  if (js_get_slot(resolve_fn, SLOT_SETTLED) == Ant_Value_True) return Ant_Value_Undefined;

  js_set_slot(resolve_fn, SLOT_SETTLED, Ant_Value_True);
  ant_value_t p = js_get_slot(resolve_fn, SLOT_DATA);
  js_reject_promise(js, p, nargs > 0 ? args[0] : Ant_Value_Undefined);
  
  return Ant_Value_Undefined;
}

static ant_value_t make_promise_resolving_functions(
  ant_t *js,
  ant_value_t promise,
  ant_value_t *resolve_out,
  ant_value_t *reject_out
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, promise);

  *resolve_out = Ant_Value_Undefined;
  *reject_out = Ant_Value_Undefined;

  ant_value_t resolve_fn = js_make_anonymous_cfunc(js, promise, builtin_resolve_internal, 1);
  GC_ROOT_PIN(js, resolve_fn);
  if (is_err(resolve_fn)) return resolve_fn;
  js_set_slot(resolve_fn, SLOT_SETTLED, Ant_Value_False);

  ant_value_t reject_fn = js_make_anonymous_cfunc(js, resolve_fn, builtin_reject_internal, 1);
  GC_ROOT_PIN(js, reject_fn);
  if (is_err(reject_fn)) return reject_fn;

  *resolve_out = resolve_fn;
  *reject_out = reject_fn;
  
  return Ant_Value_Undefined;
}

void js_process_promise_thenable_job(
  ant_t *js, ant_value_t promise, ant_value_t thenable, ant_value_t then_fn
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, thenable);
  GC_ROOT_PIN(js, then_fn);

  if (
    vtype(thenable) == kTypePromise &&
    then_fn == js->sym.promise_then &&
    ant_protector_intact(js, ANT_PROTECTOR_PROMISE_SPECIES) &&
    js_get_slot(thenable, SLOT_PROTO) == js->sym.promise_proto
  ) {
    ant_promise_state_t *source = js_promise_data(js, thenable, false);
    bool pending = source->state == 0;
    
    promise_handler_t handler = {
      Ant_Value_Undefined, Ant_Value_Undefined,
      promise, .async_context = js->async_context
    };

    bool queued = pending
      ? promise_handler_append(source, &handler)
      : queue_promise_reaction_job(js, Ant_Value_Undefined, promise, source->value, source->state == 1);

    if (!queued) {
      ant_value_t err = js_mkerr(js, "out of memory adopting Promise");
      GC_ROOT_PIN(js, err);
      js_reject_promise(js, promise, err);
      return;
    }

    if (pending) {
      promise_context_barrier(js, thenable, handler.async_context);
      gc_write_barrier(js, js_obj_ptr(js_as_obj(thenable)), promise);
    }

    js_mark_promise_handled(js, thenable);
    return;
  }

  ant_value_t resolve_fn = Ant_Value_Undefined;
  ant_value_t reject_fn = Ant_Value_Undefined;
  
  ant_value_t pair_result = make_promise_resolving_functions(
    js, promise, 
    &resolve_fn, &reject_fn
  );
  
  GC_ROOT_PIN(js, pair_result);
  GC_ROOT_PIN(js, resolve_fn);
  GC_ROOT_PIN(js, reject_fn);
  
  if (is_err(pair_result)) {
    js_reject_promise(js, promise, pair_result);
    return;
  }

  ant_value_t then_args[] = { resolve_fn, reject_fn };
  ant_value_t result = sv_vm_call(
    js->vm, js, then_fn, thenable,
    then_args, 2, NULL, Ant_Value_Undefined
  );
  
  if (is_err(result) || Ant_Exception_Pending(js)) {
    ant_value_t reject_val = js_take_thrown(js, result);
    GC_ROOT_PIN(js, reject_val);
    ant_value_t reject_args[] = { reject_val };
    sv_vm_call(
      js->vm, js, reject_fn, Ant_Value_Undefined, 
      reject_args, 1, NULL, Ant_Value_Undefined
    );
  }

}

static ant_value_t builtin_Promise(ant_params_t) {
  if (vtype(call_new_target) == kTypeUndefined) {
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise constructor cannot be invoked without 'new'");
  }
  
  if (nargs == 0 || !is_callable(args[0])) {
    const char *val_str = nargs == 0 ? "undefined" : js_str(js, args[0]);
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise resolver %s is not a function", val_str);
  }

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t executor = args[0];
  GC_ROOT_PIN(js, executor);

  ant_value_t p = js_mkpromise(js);
  if (is_err(p)) return p;
  GC_ROOT_PIN(js, p);

  ant_value_t p_obj = js_as_obj(p);

  ant_value_t promise_proto = js->sym.promise_proto;
  ant_value_t instance_proto = js_instance_proto_from_new_target(js, promise_proto, call_new_target);
  GC_ROOT_PIN(js, instance_proto);

  if (vtype(call_new_target) == kTypeFunction || vtype(call_new_target) == kTypeBuiltin) js_set_slot(p_obj, SLOT_CTOR, call_new_target);
  if (is_object_type(instance_proto)) js_set_proto_init(p_obj, instance_proto);

  ant_value_t res_fn = Ant_Value_Undefined;
  ant_value_t rej_fn = Ant_Value_Undefined;
  ant_value_t pair_result = make_promise_resolving_functions(js, p, &res_fn, &rej_fn);
  
  GC_ROOT_PIN(js, pair_result);
  GC_ROOT_PIN(js, res_fn);
  GC_ROOT_PIN(js, rej_fn);
  
  if (is_err(pair_result)) return pair_result;

  ant_value_t exec_args[] = { res_fn, rej_fn };
  ant_value_t exec_result = sv_vm_call(js->vm, js, executor, Ant_Value_Undefined, exec_args, 2, NULL, Ant_Value_Undefined);
  
  if (js_terminating_error(js, exec_result)) return exec_result;
  
  if (is_err(exec_result) || Ant_Exception_Pending(js)) {
    ant_value_t reject_val = js_take_thrown(js, exec_result);
    ant_value_t reject_args[] = { reject_val };
    sv_vm_call(js->vm, js, rej_fn, Ant_Value_Undefined, reject_args, 1, NULL, Ant_Value_Undefined);
  }

  return p;
}

static ant_value_t builtin_promise_capability_executor(ant_params_t) {
  if (js_get_slot(call_func, SLOT_DATA) != Ant_Value_Undefined || js_get_slot(call_func, SLOT_AUX) != Ant_Value_Undefined)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise capability executor has already been called");

  js_set_slot_wb(js, call_func, SLOT_DATA, nargs > 0 ? args[0] : Ant_Value_Undefined);
  js_set_slot_wb(js, call_func, SLOT_AUX, nargs > 1 ? args[1] : Ant_Value_Undefined);
  
  return Ant_Value_Undefined;
}

static ant_value_t new_promise_capability(
  ant_t *js,
  ant_value_t ctor,
  ant_value_t *promise_out,
  ant_value_t *resolve_out,
  ant_value_t *reject_out
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, ctor);

  *promise_out = Ant_Value_Undefined;
  *resolve_out = Ant_Value_Undefined;
  *reject_out = Ant_Value_Undefined;

  if (ctor == js->sym.promise_ctor) {
    ant_value_t promise = js_mkpromise(js);
    if (is_err(promise)) return promise;
    *promise_out = promise;
    return make_promise_resolving_functions(js, promise, resolve_out, reject_out);
  }
  
  if (!js_is_constructor(ctor)) return js_mkerr_typed(js, JS_ERR_TYPE, "Promise capability receiver is not a constructor");
  ant_value_t executor = js_make_anonymous_cfunc(js, Ant_Value_Undefined, builtin_promise_capability_executor, 2);
  
  GC_ROOT_PIN(js, executor);
  if (is_err(executor)) return executor;
  js_set_slot(executor, SLOT_AUX, Ant_Value_Undefined);
  
  ant_value_t ctor_args[] = { executor };
  ant_value_t promise = jit_helper_new(js->vm, js, ctor, ctor, ctor_args, 1);
  if (is_err(promise)) return promise;

  ant_value_t resolve = js_get_slot(executor, SLOT_DATA);
  ant_value_t reject = js_get_slot(executor, SLOT_AUX);
  
  if (!is_callable(resolve) || !is_callable(reject)) {
    ant_value_t err = js_mkerr_typed(
      js, JS_ERR_TYPE, 
      "Promise constructor did not provide callable resolve and reject functions"
    );
    return err;
  }

  *promise_out = promise;
  *resolve_out = resolve;
  *reject_out = reject;
  
  return Ant_Value_Undefined;
}

static ant_value_t promise_resolve_with_ctor(ant_t *js, ant_value_t ctor, ant_value_t val) {
  if (strict_eq_values(js, ctor, js->sym.promise_ctor)) return js_promise_assimilate_awaitable(js, val);
  if (!js_is_constructor(ctor)) return js_mkerr_typed(js, JS_ERR_TYPE, "Promise.resolve receiver is not a constructor");

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, ctor);
  GC_ROOT_PIN(js, val);

  bool val_is_promise = vtype(val) == kTypePromise;
  ant_value_t val_ctor = val_is_promise
    ? js_getprop_fallback(js, val, "constructor")
    : Ant_Value_Undefined;
  
  if (is_err(val_ctor)) return val_ctor;
  
  if (val_is_promise && strict_eq_values(js, val_ctor, ctor)) return val;

  ant_value_t promise = Ant_Value_Undefined;
  ant_value_t resolve = Ant_Value_Undefined;
  ant_value_t reject = Ant_Value_Undefined;

  ant_value_t capability_result = new_promise_capability(
    js, ctor, &promise,
    &resolve, &reject
  );

  if (is_err(capability_result)) return capability_result;
  
  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, resolve);

  ant_value_t resolve_args[] = { val };
  ant_value_t resolve_result = sv_vm_call(
    js->vm, js, resolve, Ant_Value_Undefined, 
    resolve_args, 1, NULL, Ant_Value_Undefined
  );
  
  if (is_err(resolve_result)) return resolve_result;

  return promise;
}

static ant_value_t builtin_Promise_resolve(ant_params_t) {
  ant_value_t val = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return promise_resolve_with_ctor(js, call_this, val);
}

ant_value_t js_promise_reject_with_ctor(
  ant_t *js, ant_value_t ctor, ant_value_t val
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, ctor);
  GC_ROOT_PIN(js, val);

  ant_value_t promise = Ant_Value_Undefined;
  ant_value_t resolve = Ant_Value_Undefined;
  ant_value_t reject = Ant_Value_Undefined;
  
  ant_value_t capability_result = new_promise_capability(
    js, ctor, &promise, 
    &resolve, &reject
  );
  
  if (is_err(capability_result)) return capability_result;

  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, reject);

  ant_value_t reject_result = promise_call_one(
    js, reject, Ant_Value_Undefined, val
  );

  return is_err(reject_result) ? reject_result : promise;
}

static ant_value_t builtin_Promise_reject(ant_params_t) {
  ant_value_t val = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return js_promise_reject_with_ctor(js, call_this, val);
}

static ant_value_t promise_then_species_ctor(ant_t *js, ant_value_t promise, ant_value_t *out) {
  *out = js->sym.promise_ctor;
  
  if (
    vtype(promise) == kTypePromise &&
    ant_protector_intact(js, ANT_PROTECTOR_PROMISE_SPECIES) && 
    js_get_slot(promise, SLOT_PROTO) == js->sym.promise_proto
  ) return Ant_Value_Undefined;

  GC_ROOT_SAVE(root_mark, js);
  ant_value_t ctor = js_getprop_fallback(js, promise, "constructor");
  
  GC_ROOT_PIN(js, ctor);
  if (is_err(ctor)) {
    GC_ROOT_RESTORE(js, root_mark);
    return ctor;
  }
  
  if (vtype(ctor) == kTypeUndefined) {
    GC_ROOT_RESTORE(js, root_mark);
    return Ant_Value_Undefined;
  }
  
  if (!is_object_type(ctor) && vtype(ctor) != kTypeBuiltin) {
    GC_ROOT_RESTORE(js, root_mark);
    return js_mkerr_typed(js, JS_ERR_TYPE, "The .constructor property of a Promise is not an object");
  }
  
  ant_value_t species = get_ctor_species_value(js, ctor);
  
  GC_ROOT_RESTORE(js, root_mark);
  if (is_err(species)) return species;

  if (js_is_constructor(species)) *out = species;
  else if (vtype(species) != kTypeNull && vtype(species) != kTypeUndefined)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise species is not a constructor");

  return Ant_Value_Undefined;
}

static ant_value_t promise_reaction_capability(ant_t *js, ant_value_t ctor, ant_value_t *promise_out) {
  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t resolve, reject;
  ant_value_t status = new_promise_capability(js, ctor, promise_out, &resolve, &reject);
  if (is_err(status)) return status;
  
  GC_ROOT_PIN(js, *promise_out);
  GC_ROOT_PIN(js, resolve);
  GC_ROOT_PIN(js, reject);
  ant_value_t capability = mkobj(js, 0);
  if (is_err(capability)) return capability;

  js_set_slot_wb(js, capability, SLOT_DATA, resolve);
  js_set_slot_wb(js, capability, SLOT_AUX, reject);
  return capability;
}

static ant_value_t promise_perform_then(
  ant_t *js, ant_value_t call_this, ant_value_t species_ctor,
  ant_value_t onFulfilled, ant_value_t onRejected
) {
  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t returned = Ant_Value_Undefined;
  ant_value_t nextP = species_ctor == js->sym.promise_ctor
    ? returned = js_mkpromise(js)
    : promise_reaction_capability(js, species_ctor, &returned);
  
  if (is_err(nextP)) return nextP;
  GC_ROOT_PIN(js, nextP);
  GC_ROOT_PIN(js, returned);
  
  GC_ROOT_PIN(js, onFulfilled);
  GC_ROOT_PIN(js, onRejected);

  ant_promise_state_t *next_pd = js_promise_data(js, nextP, false);
  if (next_pd) next_pd->trigger_parent = call_this;

  ant_promise_state_t *pd = js_promise_data(js, call_this, false);
  if (!pd) return returned;

  if (pd->state != 0) {
    bool fulfilled = pd->state == 1;
    if (!queue_promise_reaction_job(js, fulfilled ? onFulfilled : onRejected, nextP, pd->value, fulfilled)) return Ant_Error_CreateOutOfMemory(js);
  } else {
    promise_handler_t h = { onFulfilled, onRejected, nextP, .async_context = js->async_context };
    if (!promise_handler_append(pd, &h)) return Ant_Error_CreateOutOfMemory(js);

    promise_context_barrier(js, call_this, h.async_context);
    gc_write_barrier(js, js_obj_ptr(js_as_obj(call_this)), nextP);
    gc_write_barrier(js, js_obj_ptr(js_as_obj(call_this)), onFulfilled);
    gc_write_barrier(js, js_obj_ptr(js_as_obj(call_this)), onRejected);
  }

  js_mark_promise_handled(js, call_this);
  return returned;
}

static ant_value_t builtin_promise_then(ant_params_t) {
  if (vtype(call_this) != kTypePromise) return js_mkerr(js, "not a promise");

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, call_this);

  ant_value_t species_ctor = js->sym.promise_ctor;
  GC_ROOT_PIN(js, species_ctor);

  ant_value_t species_err = promise_then_species_ctor(js, call_this, &species_ctor);
  ant_value_t result = is_err(species_err) ? species_err : promise_perform_then(
    js, call_this, species_ctor,
    nargs > 0 ? args[0] : Ant_Value_Undefined,
    nargs > 1 ? args[1] : Ant_Value_Undefined
  );

  return result;
}

ant_value_t js_promise_react(ant_t *js, ant_value_t promise, ant_value_t on_fulfilled, ant_value_t on_rejected) {
  if (vtype(promise) != kTypePromise) return js_mkerr_typed(js, JS_ERR_TYPE, "not a promise");
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, promise);
  return promise_perform_then(js, promise, js->sym.promise_ctor, on_fulfilled, on_rejected);
}

ant_value_t js_promise_then(ant_t *js, ant_value_t promise, ant_value_t on_fulfilled, ant_value_t on_rejected) {
  ant_value_t args_then[2] = { on_fulfilled, on_rejected };
  return sv_call_native_this(js, builtin_promise_then, promise, args_then, 2);
}

static ant_value_t promise_invoke_then(
  ant_t *js, ant_value_t receiver, ant_value_t on_fulfilled, ant_value_t on_rejected
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, receiver);
  GC_ROOT_PIN(js, on_fulfilled);
  GC_ROOT_PIN(js, on_rejected);

  ant_value_t then_args[] = { on_fulfilled, on_rejected };
  if (
    vtype(receiver) == kTypePromise &&
    ant_protector_intact(js, ANT_PROTECTOR_PROMISE_THEN) &&
    js_get_slot(receiver, SLOT_PROTO) == js->sym.promise_proto
  ) return builtin_promise_then(js, then_args, 2, Ant_Value_Undefined, receiver, js->sym.promise_then);

  ant_value_t then = js_getprop_fallback(js, receiver, "then");
  if (is_err(then)) return then;
  if (!is_callable(then)) return js_mkerr_typed(js, JS_ERR_TYPE, "Promise then is not callable");
  
  GC_ROOT_PIN(js, then);
  return sv_vm_call(js->vm, js, then, receiver, then_args, 2, NULL, Ant_Value_Undefined);
}

static ant_value_t builtin_promise_catch(ant_params_t) {
  return promise_invoke_then(js, call_this, Ant_Value_Undefined, nargs > 0 ? args[0] : Ant_Value_Undefined);
}

static ant_value_t finally_value_thunk(ant_params_t) {
  return js_get_slot(call_func, SLOT_DATA);
}

static ant_value_t finally_thrower(ant_params_t) {
  return js_throw(js, js_get_slot(call_func, SLOT_DATA));
}

// SLOT_DATA holds the onFinally callback and SLOT_AUX the species constructor.
static ant_value_t finally_run(ant_t *js, ant_value_t call_func, ant_value_t completion, ant_cfunc_t thunk) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, call_func);
  GC_ROOT_PIN(js, completion);

  ant_value_t callback = js_get_slot(call_func, SLOT_DATA);
  ant_value_t result = sv_vm_call(js->vm, js, callback, Ant_Value_Undefined, NULL, 0, NULL, Ant_Value_Undefined);
  if (is_err(result)) return result;

  ant_value_t promise = promise_resolve_with_ctor(js, js_get_slot(call_func, SLOT_AUX), result);
  if (is_err(promise)) return promise;
  GC_ROOT_PIN(js, promise);

  ant_value_t on_fulfilled = js_make_anonymous_cfunc(js, completion, thunk, 0);
  if (is_err(on_fulfilled)) return on_fulfilled;

  ant_value_t then = js_get_thenable_then(js, promise);
  if (is_err(then)) return then;
  if (!is_callable(then)) return js_mkerr_typed(js, JS_ERR_TYPE, "Promise then is not callable");
  return promise_call_one(js, then, promise, on_fulfilled);
}

static ant_value_t finally_fulfilled_wrapper(ant_params_t) {
  return finally_run(js, call_func, nargs > 0 ? args[0] : Ant_Value_Undefined, finally_value_thunk);
}

static ant_value_t finally_rejected_wrapper(ant_params_t) {
  return finally_run(js, call_func, nargs > 0 ? args[0] : Ant_Value_Undefined, finally_thrower);
}

static ant_value_t builtin_promise_finally(ant_params_t) {
  if (!is_object_type(call_this) && vtype(call_this) != kTypeBuiltin)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise.prototype.finally called on a non-object");

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, call_this);
  ant_value_t callback = nargs > 0 ? args[0] : Ant_Value_Undefined;
  GC_ROOT_PIN(js, callback);

  ant_value_t species = js->sym.promise_ctor;
  ant_value_t status = promise_then_species_ctor(js, call_this, &species);
  if (is_err(status)) return status;
  if (!is_callable(callback)) return promise_invoke_then(js, call_this, callback, callback);
  GC_ROOT_PIN(js, species);

  ant_value_t fulfilled_fn = js_make_anonymous_cfunc(js, callback, finally_fulfilled_wrapper, 1);
  if (is_err(fulfilled_fn)) return fulfilled_fn;
  GC_ROOT_PIN(js, fulfilled_fn);
  js_set_slot_wb(js, fulfilled_fn, SLOT_AUX, species);

  ant_value_t rejected_fn = js_make_anonymous_cfunc(js, callback, finally_rejected_wrapper, 1);
  if (is_err(rejected_fn)) return rejected_fn;
  js_set_slot_wb(js, rejected_fn, SLOT_AUX, species);

  return promise_invoke_then(js, call_this, fulfilled_fn, rejected_fn);
}

static ant_value_t promise_reject_abrupt(
  ant_t *js, ant_value_t promise, ant_value_t reject, ant_value_t abrupt
) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, reject);

  ant_value_t reason = js_take_thrown(js, abrupt);
  ant_value_t status = promise_call_one(js, reject, Ant_Value_Undefined, reason);
  return is_err(status) ? status : promise;
}

static ant_value_t builtin_Promise_try(ant_params_t) {
  if (!is_object_type(call_this) && vtype(call_this) != kTypeBuiltin)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise.try called on non-object");

  ant_value_t fn = nargs > 0 ? args[0] : Ant_Value_Undefined;
  ant_value_t result = sv_vm_call(
    js->vm, js, fn, Ant_Value_Undefined,
    nargs > 1 ? &args[1] : NULL, nargs > 1 ? nargs - 1 : 0, NULL, Ant_Value_Undefined
  );
  
  if (js_terminating_error(js, result)) return result;
  return is_err(result)
    ? js_promise_reject_with_ctor(js, call_this, js_take_thrown(js, result))
    : promise_resolve_with_ctor(js, call_this, result);
}

static ant_value_t builtin_Promise_withResolvers(ant_params_t) {
  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t promise, resolve, reject;
  ant_value_t status = new_promise_capability(js, call_this, &promise, &resolve, &reject);
  if (is_err(status)) return status;
  
  GC_ROOT_PIN(js, promise);
  GC_ROOT_PIN(js, resolve);
  GC_ROOT_PIN(js, reject);

  ant_value_t result = Ant_Object_Create(js);
  if (is_err(result)) return result;
  mkprop_define_data(js, result, "promise", 7, promise);
  mkprop_define_data(js, result, "resolve", 7, resolve);
  mkprop_define_data(js, result, "reject", 6, reject);

  return result;
}

static bool promise_all_fast_eligible(ant_t *js, ant_value_t ctor, ant_value_t iterable) {
  if (ctor != js->sym.promise_ctor) return false;
  
  if (!ant_protector_intact(js,
    ANT_PROTECTOR_PROMISE_CONSTRUCTOR | ANT_PROTECTOR_PROMISE_RESOLVE_LOOKUP |
    ANT_PROTECTOR_PROMISE_SPECIES | ANT_PROTECTOR_PROMISE_THEN
  )) return false;

  if (vtype(iterable) != kTypeArray || !js_array_iteration_default(js, iterable)) return false;

  ant_object_t *arr = js_dense_array_obj(iterable);
  if (!arr) return false;

  for (ant_offset_t i = 0; i < arr->u.array.len; i++) {
    ant_value_t v = arr->u.array.data[i];
    if (is_empty_slot(v)) return false;
    
    if (vtype(v) == kTypePromise) {
      if (js_get_slot(v, SLOT_PROTO) != js->sym.promise_proto) return false;
      continue;
    }
    
    if (is_object_type(v) || vtype(v) == kTypeBuiltin) return false;
  }
  
  return true;
}

static ant_value_t promise_all_fast(ant_t *js, ant_value_t iterable) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, iterable);
  
  ant_object_t *arr = js_dense_array_obj(iterable);
  uint32_t len = (uint32_t)arr->u.array.len;

  ant_value_t result = js_mkpromise(js);
  GC_ROOT_PIN(js, result);
  
  ant_value_t results = js_mkarr_dense_literal(js, arr->u.array.data, len);
  GC_ROOT_PIN(js, results);
  
  ant_value_t tracker = mkobj(js, 0);
  GC_ROOT_PIN(js, tracker);
  
  if (is_err(result) || is_err(results) || is_err(tracker)) {
    return is_err(result) ? result : is_err(results) ? results : tracker;
  }

  js_obj_extra_reserve(js_obj_ptr(tracker), 3);
  js_set_slot_wb(js, tracker, SLOT_DATA, result);
  js_set_slot_wb(js, tracker, SLOT_ENTRIES, results);
  js_set_slot(tracker, SLOT_MAP, Ant_Value_FromNumber((double)len));

  if (len == 0) {
    js_resolve_promise(js, result, mkval(kTypeArray, vdata(results)));
    return result;
  }

  ant_value_t context = js->async_context;
  for (uint32_t i = 0; i < len; i++) {
    ant_value_t item = js_dense_array_obj(iterable)->u.array.data[i];
    GC_ROOT_SCOPE(item_mark, js);
    
    if (vtype(item) != kTypePromise) {
      GC_ROOT_PIN(js, item);
      ant_value_t wrapped = js_mkpromise(js);
      if (is_err(wrapped)) return wrapped;
      js_resolve_promise(js, wrapped, item);
      item = wrapped;
    }

    ant_promise_state_t *pd = js_promise_data(js, item, false);
    if (!pd) return Ant_Error_CreateOutOfMemory(js);

    ant_value_t index = Ant_Value_FromNumber((double)i);
    if (pd->state != 0) {
      if (!queue_promise_all_element_job(js, tracker, index, pd->value, pd->state == 1)) return Ant_Error_CreateOutOfMemory(js);
    } else {
      promise_handler_t handler = { tracker, index, PROMISE_ALL_ELEMENT, .async_context = context };
      if (!promise_handler_append(pd, &handler)) return Ant_Error_CreateOutOfMemory(js);
      promise_context_barrier(js, item, handler.async_context);
      gc_write_barrier(js, js_obj_ptr(js_as_obj(item)), tracker);
    }

    js_mark_promise_handled(js, item);
  }

  return result;
}

typedef enum {
  PROMISE_COMBINE_ALL,
  PROMISE_COMBINE_ALL_SETTLED,
  PROMISE_COMBINE_ANY,
  PROMISE_COMBINE_RACE,
} promise_combine_t;

typedef struct {
  promise_combine_t kind;
  ant_value_t ctor;
  ant_value_t promise;
  ant_value_t resolve;
  ant_value_t reject;
  ant_value_t promise_resolve;
  ant_value_t tracker;
  uint32_t count;
} promise_combinator_t;

static ant_value_t mk_aggregate_error(ant_t *js, ant_value_t errors) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, errors);
  
  ant_value_t args[] = { errors, js_mkstr(js, "All promises were rejected", 26) };
  ant_prop_loc_t off = lkp(js, js_glob(js), "AggregateError", 14);
  
  ant_value_t ctor = off.obj ? js_prop_load(off) : Ant_Value_Undefined;
  GC_ROOT_PIN(js, ctor);
  
  return sv_vm_call(js->vm, js, ctor, Ant_Value_Undefined, args, 2, NULL, Ant_Value_Undefined);
}

static ant_value_t promise_keyed_result(ant_t *js, ant_value_t keys, ant_value_t values) {
  ant_value_t result = Ant_Object_CreateBare(js);
  if (is_err(result)) return result;
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, result);
  js_set_proto_init(result, Ant_Value_Null);

  ant_offset_t count = js_arr_len(js, keys);
  for (ant_offset_t i = 0; i < count; i++) {
    ant_value_t status = js_create_data_property_or_throw(js, result, js_arr_get(js, keys, i), js_arr_get(js, values, i));
    if (is_err(status)) return status;
  }
  return result;
}

/*
 * The tracker object shared by a combinator's element functions:
 *   SLOT_DATA     capability function to call once every element settled
 *   SLOT_ENTRIES  array of values (or rejection reasons for any)
 *   SLOT_AUX      keys array for the keyed variants, true for any
 *   SLOT_MAP      elements still outstanding, plus one while iterating
 */
static ant_value_t promise_tracker_countdown(ant_t *js, ant_value_t tracker) {
  double remaining = Ant_Value_AsNumberUnchecked(js_get_slot(tracker, SLOT_MAP)) - 1;
  js_set_slot(tracker, SLOT_MAP, Ant_Value_FromNumber(remaining));
  if (remaining != 0) return Ant_Value_Undefined;

  ant_value_t aux = js_get_slot(tracker, SLOT_AUX);
  ant_value_t result = js_get_slot(tracker, SLOT_ENTRIES);
  if (vtype(aux) == kTypeArray) result = promise_keyed_result(js, aux, result);
  else if (aux == Ant_Value_True) result = mk_aggregate_error(js, result);
  if (is_err(result)) return result;
  
  return promise_call_one(js, js_get_slot(tracker, SLOT_DATA), Ant_Value_Undefined, result);
}

// Element state lives on the element function: SLOT_DATA the tracker, SLOT_AUX
// the index and SLOT_SETTLED the [[AlreadyCalled]] flag. The rejecting half of an
// allSettled pair stores its fulfilling half in SLOT_DATA to share that state.
static ant_value_t promise_element_settle(ant_t *js, ant_value_t element, ant_value_t value) {
  js_set_slot(element, SLOT_SETTLED, Ant_Value_True);
  ant_value_t tracker = js_get_slot(element, SLOT_DATA);
  
  js_arr_set_index(
    js, js_get_slot(tracker, SLOT_ENTRIES),
    (ant_offset_t)Ant_Value_AsNumberUnchecked(js_get_slot(element, SLOT_AUX)), value
  );
  return promise_tracker_countdown(js, tracker);
}

static ant_value_t promise_element_store(ant_params_t) {
  if (js_get_slot(call_func, SLOT_SETTLED) == Ant_Value_True) return Ant_Value_Undefined;
  return promise_element_settle(js, call_func, nargs > 0 ? args[0] : Ant_Value_Undefined);
}

static ant_value_t promise_settled_entry(ant_t *js, bool fulfilled, ant_value_t value) {
  ant_value_t entry = Ant_Object_Create(js);
  if (is_err(entry)) return entry;

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, entry);
  mkprop_define_data(js, entry, "status", 6, js_mkstr(js, fulfilled ? "fulfilled" : "rejected", fulfilled ? 9 : 8));
  mkprop_define_data(js, entry, fulfilled ? "value" : "reason", fulfilled ? 5 : 6, value);
  return entry;
}

static ant_value_t promise_element_fulfilled(ant_params_t) {
  if (js_get_slot(call_func, SLOT_SETTLED) == Ant_Value_True) return Ant_Value_Undefined;
  ant_value_t entry = promise_settled_entry(js, true, nargs > 0 ? args[0] : Ant_Value_Undefined);
  return is_err(entry) ? entry : promise_element_settle(js, call_func, entry);
}

static ant_value_t promise_element_rejected(ant_params_t) {
  ant_value_t element = js_get_slot(call_func, SLOT_DATA);
  if (js_get_slot(element, SLOT_SETTLED) == Ant_Value_True) return Ant_Value_Undefined;
  ant_value_t entry = promise_settled_entry(js, false, nargs > 0 ? args[0] : Ant_Value_Undefined);
  return is_err(entry) ? entry : promise_element_settle(js, element, entry);
}

static ant_value_t promise_combinator_add(ant_t *js, promise_combinator_t *pc, ant_value_t value) {
  GC_ROOT_SCOPE(root_mark, js);
  if (pc->kind != PROMISE_COMBINE_RACE) js_arr_push(js, js_get_slot(pc->tracker, SLOT_ENTRIES), Ant_Value_Undefined);

  ant_value_t item = promise_call_one(js, pc->promise_resolve, pc->ctor, value);
  if (is_err(item)) return item;
  GC_ROOT_PIN(js, item);

  ant_value_t on_fulfilled = pc->resolve, on_rejected = pc->reject;
  GC_ROOT_PIN(js, on_fulfilled);
  GC_ROOT_PIN(js, on_rejected);

  if (pc->kind != PROMISE_COMBINE_RACE) {
    bool settled = pc->kind == PROMISE_COMBINE_ALL_SETTLED;
    ant_value_t element = js_make_anonymous_cfunc(js, pc->tracker, settled ? promise_element_fulfilled : promise_element_store, 1);
    if (is_err(element)) return element;
    
    js_set_slot(element, SLOT_AUX, Ant_Value_FromNumber((double)pc->count));
    js_set_slot(element, SLOT_SETTLED, Ant_Value_False);
    if (pc->kind == PROMISE_COMBINE_ANY) on_rejected = element;
    else on_fulfilled = element;

    if (settled) {
      on_rejected = js_make_anonymous_cfunc(js, element, promise_element_rejected, 1);
      if (is_err(on_rejected)) return on_rejected;
    }

    double remaining = Ant_Value_AsNumberUnchecked(js_get_slot(pc->tracker, SLOT_MAP)) + 1;
    js_set_slot(pc->tracker, SLOT_MAP, Ant_Value_FromNumber(remaining));
    pc->count++;
  }

  return promise_invoke_then(js, item, on_fulfilled, on_rejected);
}

static iter_action_t promise_combinator_iter(ant_t *js, ant_value_t value, void *ctx, ant_value_t *out) {
  ant_value_t status = promise_combinator_add(js, ctx, value);
  if (!is_err(status)) return ITER_CONTINUE;
  *out = status;
  return ITER_ERROR;
}

static ant_value_t promise_combinator_add_keyed(ant_t *js, promise_combinator_t *pc, ant_value_t promises, ant_value_t keys) {
  if (!is_object_type(promises) && vtype(promises) != kTypeBuiltin)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Promise.%s requires an object", pc->kind == PROMISE_COMBINE_ALL ? "allKeyed" : "allSettledKeyed");

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t own = js_own_property_keys(js, promises, true, false);
  if (is_err(own)) return own;
  GC_ROOT_PIN(js, own);

  ant_offset_t count = js_arr_len(js, own);
  for (ant_offset_t i = 0; i < count; i++) {
    ant_value_t key = js_arr_get(js, own, i);
    ant_value_t enumerable = Ant_Object_PropertyIsEnumerable(js, promises, key);
    if (is_err(enumerable)) return enumerable;
    if (enumerable != Ant_Value_True) continue;

    ant_value_t value = js_get_key(js, promises, key);
    if (is_err(value)) return value;
    js_arr_push(js, keys, key);
    
    ant_value_t status = promise_combinator_add(js, pc, value);
    if (is_err(status)) return status;
  }
  return Ant_Value_Undefined;
}

static ant_value_t promise_combinator_perform(ant_t *js, promise_combinator_t *pc, ant_value_t input, bool keyed) {
  pc->promise_resolve = js_getprop_fallback(js, pc->ctor, "resolve");
  if (is_err(pc->promise_resolve)) return pc->promise_resolve;
  if (!is_callable(pc->promise_resolve)) return js_mkerr_typed(js, JS_ERR_TYPE, "Promise resolve is not callable");
  if (pc->kind == PROMISE_COMBINE_RACE) return js_iter_foreach(js, input, promise_combinator_iter, pc);

  bool any = pc->kind == PROMISE_COMBINE_ANY;
  pc->tracker = mkobj(js, 0);
  if (is_err(pc->tracker)) return pc->tracker;
  js_obj_extra_reserve(js_obj_ptr(pc->tracker), 4);
  js_set_slot_wb(js, pc->tracker, SLOT_DATA, any ? pc->reject : pc->resolve);
  js_set_slot(pc->tracker, SLOT_MAP, Ant_Value_FromNumber(1.0));

  ant_value_t entries = Ant_Array_Create(js);
  if (is_err(entries)) return entries;
  js_set_slot_wb(js, pc->tracker, SLOT_ENTRIES, entries);

  ant_value_t aux = keyed ? Ant_Array_Create(js) : any ? Ant_Value_True : Ant_Value_Undefined;
  if (is_err(aux)) return aux;
  js_set_slot_wb(js, pc->tracker, SLOT_AUX, aux);

  ant_value_t status = keyed
    ? promise_combinator_add_keyed(js, pc, input, aux)
    : js_iter_foreach(js, input, promise_combinator_iter, pc);
  return is_err(status) ? status : promise_tracker_countdown(js, pc->tracker);
}

static ant_value_t promise_combinator_run(ant_t *js, ant_value_t ctor, promise_combine_t kind, ant_value_t input, bool keyed) {
  promise_combinator_t pc = {
    .kind = kind, .ctor = ctor,
    .promise_resolve = Ant_Value_Undefined, .tracker = Ant_Value_Undefined
  };
  
  ant_value_t status = new_promise_capability(js, ctor, &pc.promise, &pc.resolve, &pc.reject);
  if (is_err(status)) return status;

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, input);
  GC_ROOT_PIN(js, pc.ctor);
  GC_ROOT_PIN(js, pc.promise);
  GC_ROOT_PIN(js, pc.resolve);
  GC_ROOT_PIN(js, pc.reject);
  GC_ROOT_PIN(js, pc.promise_resolve);
  GC_ROOT_PIN(js, pc.tracker);

  status = promise_combinator_perform(js, &pc, input, keyed);
  if (js_terminating_error(js, status)) return status;
  return is_err(status) ? promise_reject_abrupt(js, pc.promise, pc.reject, status) : pc.promise;
}

static ant_value_t builtin_Promise_all(ant_params_t) {
  ant_value_t input = nargs > 0 ? args[0] : Ant_Value_Undefined;
  if (promise_all_fast_eligible(js, call_this, input)) return promise_all_fast(js, input);
  return promise_combinator_run(js, call_this, PROMISE_COMBINE_ALL, input, false);
}

#define PROMISE_COMBINATOR(name, kind, keyed) \
  static ant_value_t builtin_Promise_##name(ant_params_t) { \
    return promise_combinator_run(js, call_this, kind, nargs > 0 ? args[0] : Ant_Value_Undefined, keyed); \
  }

PROMISE_COMBINATOR(allSettled, PROMISE_COMBINE_ALL_SETTLED, false)
PROMISE_COMBINATOR(allKeyed, PROMISE_COMBINE_ALL, true)
PROMISE_COMBINATOR(allSettledKeyed, PROMISE_COMBINE_ALL_SETTLED, true)
PROMISE_COMBINATOR(any, PROMISE_COMBINE_ANY, false)
PROMISE_COMBINATOR(race, PROMISE_COMBINE_RACE, false)
#undef PROMISE_COMBINATOR

bool js_is_promise_ctor_cfunc(ant_cfunc_t fn) {
  return fn == builtin_Promise;
}

void js_promise_init_prototype(ant_t *js, ant_value_t promise_proto) {
  js->sym.promise_then = defmethod(js, promise_proto, "then", 4, Ant_Function_CreateWithArity(builtin_promise_then, 2));
  defmethod(js, promise_proto, "catch", 5, Ant_Function_CreateWithArity(builtin_promise_catch, 1));
  defmethod(js, promise_proto, "finally", 7, Ant_Function_CreateWithArity(builtin_promise_finally, 1));
}

void js_promise_init_constructor(ant_t *js, ant_value_t ctor_obj) {
  js_set_slot(ctor_obj, SLOT_CFUNC, Ant_Function_CreateWithArity(builtin_Promise, 1));
  
  js->sym.promise_resolve = defmethod(js, ctor_obj, "resolve", 7, Ant_Function_CreateWithArity(builtin_Promise_resolve, 1));
  defmethod(js, ctor_obj, "reject", 6, Ant_Function_CreateWithArity(builtin_Promise_reject, 1));
  defmethod(js, ctor_obj, "try", 3, Ant_Function_CreateWithArity(builtin_Promise_try, 1));
  defmethod(js, ctor_obj, "withResolvers", 13, Ant_Function_Create(builtin_Promise_withResolvers));
  defmethod(js, ctor_obj, "all", 3, Ant_Function_CreateWithArity(builtin_Promise_all, 1));
  defmethod(js, ctor_obj, "allSettled", 10, Ant_Function_CreateWithArity(builtin_Promise_allSettled, 1));
  defmethod(js, ctor_obj, "allKeyed", 8, Ant_Function_CreateWithArity(builtin_Promise_allKeyed, 1));
  defmethod(js, ctor_obj, "allSettledKeyed", 15, Ant_Function_CreateWithArity(builtin_Promise_allSettledKeyed, 1));
  defmethod(js, ctor_obj, "race", 4, Ant_Function_CreateWithArity(builtin_Promise_race, 1));
  defmethod(js, ctor_obj, "any", 3, Ant_Function_CreateWithArity(builtin_Promise_any, 1));
}

static void report_unhandled_rejection(ant_t *js, ant_value_t promise, ant_value_t reason) {
  if (process_report_unhandled_rejection(js, promise, reason)) return;
  if (js->uncaught_hook && js->uncaught_hook(js, promise, reason)) return;
  print_unhandled_promise_rejection(js, reason);
  if (!js->uncaught_nonfatal) process_exit_with(js, EXIT_FAILURE);
}

static void promise_report_late_handled(ant_t *js) {
  js->pending_rejections.late_handled = false;

  for (size_t i = 0; i < js->pending_rejections.len; i++) {
    ant_value_t p = js->pending_rejections.items[i];
    ant_promise_state_t *pd = js_promise_data(js, p, false);
    if (!pd || !pd->handled_report_pending) continue;

    GC_ROOT_SCOPE(root_mark, js);
    ant_value_t reason = pd->value;
    GC_ROOT_PIN(js, p); GC_ROOT_PIN(js, reason);

    ant_async_scope_t async_scope;
    Ant_AsyncContext_Enter(js, &async_scope, Ant_Value_Undefined);
    pd->handled_report_pending = false;
    process_report_rejection_handled(js, p, reason);
    Ant_AsyncContext_Leave(js, &async_scope);
  }
}

static size_t promise_keep_late_handled(ant_t *js) {
  size_t keep = 0;

  for (size_t i = 0; i < js->pending_rejections.len; i++) {
    ant_value_t p = js->pending_rejections.items[i];
    ant_promise_state_t *pd = js_promise_data(js, p, false);
    if (pd && pd->handled_report_pending) js->pending_rejections.items[keep++] = p;
  }

  return keep;
}

void js_check_unhandled_rejections(ant_t *js) {
  if (__builtin_expect(js->pending_rejections.late_handled, 0)) promise_report_late_handled(js);

  for (size_t i = 0; i < js->pending_rejections.len; i++) {
    ant_value_t p = js->pending_rejections.items[i];
    ant_value_t context = promise_take_rejection_context(js, p);
    ant_promise_state_t *pd = js_promise_data(js, p, false);
    if (!pd || pd->is_handled || pd->unhandled_reported) continue;
    
    if (js->fatal_error) {
      js_throw(js, pd->value);
      print_uncaught_throw(js);
      int status = process_run_exit_handlers(js, EXIT_FAILURE);
      js->process_exiting = true;
      Ant_Destroy(js); exit(status);
    }

    if (js_is_termination(pd->value)) continue;

    GC_ROOT_SCOPE(root_mark, js);
    ant_value_t reason = pd->value;
    GC_ROOT_PIN(js, p); GC_ROOT_PIN(js, reason); GC_ROOT_PIN(js, context);

    ant_async_scope_t async_scope;
    Ant_AsyncContext_Enter(js, &async_scope, context);
    pd->unhandled_reported = true;
    report_unhandled_rejection(js, p, reason);
    Ant_AsyncContext_Leave(js, &async_scope);
  }

  js->pending_rejections.len = js->pending_rejections.late_handled ? promise_keep_late_handled(js) : 0;
  js->pending_rejections.traced = 0;
  js->pending_rejections.contextual = false;
}
