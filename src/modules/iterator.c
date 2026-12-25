#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <stdio.h>

#include "utf8.h"
#include "gc/roots.h"
#include "gc/modules.h"

#include "cfunc.h"
#include "builder.h"
#include "errors.h"
#include "index.h"
#include "internal.h"
#include "protectors.h"
#include "ptr.h"
#include "silver/call.h"
#include "descriptors.h"

#include "modules/assert.h"
#include "modules/buffer.h"
#include "modules/iterator.h"
#include "modules/generator.h"
#include "modules/symbol.h"

static constexpr uint32_t STRING_ITERATOR_NATIVE_TAG = Ant_NativeTag("STRI");

ant_value_t Ant_Iterator_CreateResult(ant_t *js, ant_value_t value, bool done) {
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, value);

  ant_value_t seed = js->mutable_roots.iterator_result_template;
  if (vtype(seed) != kTypeObject) {
    seed = Ant_Object_Create(js);
    if (is_err(seed)) return seed;

    GC_ROOT_PIN(js, seed);
    js_mkprop_fast(js, seed, "value", 5, Ant_Value_Undefined);
    js_mkprop_fast(js, seed, "done", 4, Ant_Value_False);

    if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);

    js->mutable_roots.iterator_result_template = seed;
  }

  ant_value_t result = js_mkobj_from_template(js, seed);
  if (!is_err(result)) {
    ant_object_t *obj = js_obj_ptr(result);
    ant_object_prop_set_unchecked(obj, 0, value);
    ant_object_prop_set_unchecked(obj, 1, Ant_Value_FromBool(done));
    gc_write_barrier(js, obj, value);
  }

  return result;
}

ant_value_t js_iter_result(ant_t *js, bool has_value, ant_value_t value) {
  return Ant_Iterator_CreateResult(js, has_value ? value : Ant_Value_Undefined, !has_value);
}

static ant_value_t get_iterator_prototype(ant_t *js) {
  if (vtype(js->sym.iterator_proto) == kTypeObject) return js->sym.iterator_proto;

  js->sym.iterator_proto = Ant_Object_CreateBare(js);
  js_set_proto_init(js->sym.iterator_proto, js->sym.object_proto);
  
  defmethod_sym(js, js->sym.iterator_proto, js->sym.iterator_sym, Ant_Function_Create(js_return_this));
  ant_iterator_protector_holder_mark(js->sym.iterator_proto);

  return js->sym.iterator_proto;
}

// TODO: optimize?
static inline ant_value_t iter_get_element(ant_t *js, ant_value_t obj, uint32_t idx) {
  if (vtype(obj) == kTypeArray) return js_arr_get(js, obj, (ant_offset_t)idx);
  char buf[16]; snprintf(buf, sizeof(buf), "%u", idx);
  return js_get(js, obj, buf);
}

static inline bool iter_read_element(ant_t *js, ant_value_t obj, const TypedArrayData *view, uint32_t idx, ant_value_t *out) {
  if (view) return buffer_typedarray_data_read_index(js, view, idx, out);
  *out = iter_get_element(js, obj, idx);
  return !Ant_Exception_Pending(js);
}

// TODO: optimize?
static inline ant_offset_t iter_get_length(ant_t *js, ant_value_t obj) {
  if (vtype(obj) == kTypeArray) return js_arr_len(js, obj);
  ant_value_t v = js_get(js, obj, "length");
  double len = vtype(v) == kTypeNumber ? Ant_Value_AsNumberUnchecked(v) : js_to_number(js, v);
  if (!(len > 0)) return 0;
  return len > 9007199254740991.0 ? (ant_offset_t)9007199254740991.0 : (ant_offset_t)len;
}

static bool advance_array(ant_t *js, iterator_t *it, ant_value_t *out) {
  ant_value_t iter = it->iterator;
  ant_value_t array = js_get_slot(iter, SLOT_DATA);
  ant_value_t state_v = js_get_slot(iter, SLOT_ITER_STATE);

  uint32_t state = (vtype(state_v) == kTypeNumber) 
    ? (uint32_t)Ant_Value_AsNumberUnchecked(state_v) : 0;
  
  uint32_t kind = iter_state_kind(state);
  uint32_t idx = iter_state_index(state);
  
  // an exhausted iterator has let go of its array
  if (vtype(array) == kTypeUndefined) {
    if (vtype(state_v) != kTypeNumber) js_mkerr_typed(js, JS_ERR_TYPE, "Array Iterator next called on incompatible receiver");
    return false;
  }

  const TypedArrayData *view = vtype(array) == kTypeArray ? NULL : buffer_get_typedarray_data(array);
  if (view && !buffer_typedarray_iterable(js, array, view)) return false;

  // array-likes read through getters, which may throw; a pending exception
  // ends the iteration instead of passing the error on as a value
  ant_offset_t len = view ? (ant_offset_t)view->length : iter_get_length(js, array);
  if (!view && Ant_Exception_Pending(js)) return false;
  if ((ant_offset_t)idx >= len) {
    js_set_slot(iter, SLOT_DATA, Ant_Value_Undefined);
    return false;
  }

  switch (kind) {
    case ARR_ITER_KEYS:
      *out = Ant_Value_FromNumber((double)idx);
      break;
    case ARR_ITER_ENTRIES: {
      ant_value_t elem;
      if (!iter_read_element(js, array, view, idx, &elem)) return false;
      GC_ROOT_SAVE(mark, js);
      GC_ROOT_PIN(js, elem);
      ant_value_t pair = Ant_Array_Create(js);
      js_arr_push(js, pair, Ant_Value_FromNumber((double)idx));
      js_arr_push(js, pair, elem);
      GC_ROOT_RESTORE(js, mark);
      *out = pair;
      break;
    }
    default: {
      ant_value_t elem;
      if (!iter_read_element(js, array, view, idx, &elem)) return false;
      *out = elem;
      break;
    }
  }

  js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, idx + 1)));
  
  return true;
}

static bool string_iter_step(ant_t *js, iterator_t *it, ant_value_t *out) {
  ant_value_t iter = it->iterator;
  ant_object_t *obj = js_obj_ptr(iter);
  size_t idx = (size_t)(uintptr_t)js_get_native(iter, STRING_ITERATOR_NATIVE_TAG);

  size_t slen;
  char *s = js_getstr(js, obj->u.data.value, &slen);
  if (idx >= slen) return false;

  size_t char_bytes = (unsigned char)s[idx] < 0x80 ? 1 : utf8_char_len_at(s, slen, idx);
  *out = char_bytes == 1 && (unsigned char)s[idx] < 0x80
    ? js_string_from_utf16_code_unit(js, (unsigned char)s[idx])
    : js_mkstr(js, s + idx, (ant_offset_t)char_bytes);
  
  js_set_native(iter, (void *)(uintptr_t)(idx + char_bytes), STRING_ITERATOR_NATIVE_TAG);
  return true;
}

static bool advance_string(ant_t *js, iterator_t *it, ant_value_t *out) {
  if (js_check_native_tag(it->iterator, STRING_ITERATOR_NATIVE_TAG)) return string_iter_step(js, it, out);
  js_mkerr_typed(js, JS_ERR_TYPE, "String Iterator next called on incompatible receiver");
  return false;
}

static ant_value_t arr_iter_next(ant_params_t) {
  return js_iter_next_result(js, call_this, advance_array);
}

// TODO: cleanup
bool js_iter_is_array_values(ant_value_t iterator, ant_value_t next, ant_value_t source) {
  return vtype(source) == kTypeArray && vtype(iterator) == kTypeObject &&
    vtype(next) == kTypeBuiltin && js_as_cfunc(next) == arr_iter_next &&
    js_get_slot(iterator, SLOT_DATA) == source &&
    js_get_slot(iterator, SLOT_ITER_STATE) == Ant_Value_FromNumber(iter_state_pack(ARR_ITER_VALUES, 0));
}

static ant_value_t get_array_iterator_prototype(ant_t *js) {
  if (vtype(js->sym.array_iterator_proto) == kTypeObject) return js->sym.array_iterator_proto;

  ant_value_t iterator_proto = get_iterator_prototype(js);
  js->sym.array_iterator_proto = Ant_Object_CreateBare(js);
  
  bool iteration_intact = ant_protector_intact(js, ANT_PROTECTOR_ARRAY_ITERATION);
  js->sym.array_iterator_next = defmethod(js, js->sym.array_iterator_proto, "next", 4, Ant_Function_Create(arr_iter_next));
  
  if (iteration_intact) ant_protector_rearm(js, ANT_PROTECTOR_ARRAY_ITERATION);
  ant_iterator_protector_holder_mark(js->sym.array_iterator_proto);
  
  mkprop(js, js->sym.array_iterator_proto, js->sym.toStringTag_sym, Ant_String_FromLiteral(js, "Array Iterator"), ANT_PROP_ATTR_CONFIGURABLE);
  js_set_proto_init(js->sym.array_iterator_proto, iterator_proto);

  return js->sym.array_iterator_proto;
}

ant_value_t make_array_iterator(ant_t *js, ant_value_t array, array_iter_kind_t kind) {
  ant_value_t iter = Ant_Object_CreateBare(js);
  
  js_set_slot_wb(js, iter, SLOT_DATA, array);
  js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, 0)));
  js_set_proto_init(iter, get_array_iterator_prototype(js));
  
  return iter;
}

ant_value_t js_array_iterator_at(ant_t *js, ant_value_t array, uint32_t index) {
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, array);
  
  ant_value_t iter = make_array_iterator(js, array, ARR_ITER_VALUES);
  if (!is_err(iter)) js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(ARR_ITER_VALUES, index)));
  
  return iter;
}

static ant_value_t str_iter_next(ant_params_t) {
  if (!js_check_native_tag(call_this, STRING_ITERATOR_NATIVE_TAG))
    return js_mkerr_typed(js, JS_ERR_TYPE, "String Iterator next called on incompatible receiver");
  return js_iter_next_result(js, call_this, string_iter_step);
}

static ant_value_t get_string_iterator_prototype(ant_t *js) {
  if (vtype(js->sym.string_iterator_proto) == kTypeObject) return js->sym.string_iterator_proto;

  ant_value_t iterator_proto = get_iterator_prototype(js);
  js->sym.string_iterator_proto = Ant_Object_CreateBare(js);
  
  bool iteration_intact = ant_protector_intact(js, ANT_PROTECTOR_STRING_ITERATION);
  defmethod(js, js->sym.string_iterator_proto, "next", 4, Ant_Function_Create(str_iter_next));
  
  if (iteration_intact) ant_protector_rearm(js, ANT_PROTECTOR_STRING_ITERATION);
  mkprop(js, js->sym.string_iterator_proto, js->sym.toStringTag_sym, Ant_String_FromLiteral(js, "String Iterator"), ANT_PROP_ATTR_CONFIGURABLE);
  
  js_set_proto_init(js->sym.string_iterator_proto, iterator_proto);
  ant_iterator_protector_holder_mark(js->sym.string_iterator_proto);

  return js->sym.string_iterator_proto;
}

static ant_value_t string_iterator(ant_params_t) {
  if (is_null(call_this) || is_undefined(call_this)) return js_mkerr_typed(
    js, JS_ERR_TYPE, "String.prototype[Symbol.iterator] called on null or undefined"
  );

  ant_value_t str = js_template_to_string(js, call_this);
  if (is_err(str)) return str;

  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, str);
  ant_value_t iter = Ant_Object_CreateBare(js);

  js_set_native(iter, (void *)(uintptr_t)0, STRING_ITERATOR_NATIVE_TAG);
  js_set_slot_wb(js, iter, SLOT_DATA, str);
  js_set_proto_init(iter, get_string_iterator_prototype(js));

  return iter;
}

ant_value_t js_string_iterator_at(ant_t *js, ant_value_t str, uint32_t offset) {
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, str);
  ant_value_t iter = Ant_Object_CreateBare(js);
  
  if (!is_err(iter)) {
    js_set_native(iter, (void *)(uintptr_t)offset, STRING_ITERATOR_NATIVE_TAG);
    js_set_slot_wb(js, iter, SLOT_DATA, str);
    js_set_proto_init(iter, get_string_iterator_prototype(js));
  }
  
  return iter;
}

typedef struct ant_iterator_entry {
  ant_value_t proto;
  ant_value_t next;
  js_iter_advance_fn advance;
} ant_iterator_entry_t;

void js_iter_register_advance(ant_t *js, ant_value_t proto, js_iter_advance_fn fn) {
  ant_value_t next = js_get(js, proto, "next");
  if (is_err(next)) return;

  for (size_t i = 0; i < js->iterators.len; i++) {
    if (js->iterators.entries[i].proto != proto) continue;
    js->iterators.entries[i] = (ant_iterator_entry_t){proto, next, fn};
    return;
  }

  if (js->iterators.len == js->iterators.cap) {
    size_t cap = js->iterators.cap ? js->iterators.cap * 2 : 8;
    if (cap < js->iterators.cap || cap > SIZE_MAX / sizeof(ant_iterator_entry_t)) return;

    ant_iterator_entry_t *entries = realloc(js->iterators.entries, cap * sizeof(*entries));
    if (!entries) return;

    js->iterators.entries = entries;
    js->iterators.cap = cap;
  }

  js->iterators.entries[js->iterators.len++] = (ant_iterator_entry_t){proto, next, fn};
}

void gc_mark_iterator_registry(ant_t *js, const ant_iterator_registry_t *registry, gc_mark_fn mark) {
  for (size_t i = 0; i < registry->len; i++) {
    mark(js, registry->entries[i].proto);
    mark(js, registry->entries[i].next);
  }
}

void gc_mark_iterators(ant_t *js, gc_mark_fn mark) {
  gc_mark_iterator_registry(js, &js->iterators, mark);
}

void cleanup_iterator_module(ant_t *js) {
  free(js->iterators.entries);
  js->iterators.entries = NULL;
  js->iterators.len = js->iterators.cap = 0;
}

static inline ant_value_t iterator_get_interned(
  ant_t *js, ant_value_t iterator, const char *key, const char *name, size_t len
) {
  ant_value_t current = iterator;

  for (int depth = 0; depth < MAX_PROTO_CHAIN_DEPTH; depth++) {
    if (vtype(current) != kTypeObject) break;
    ant_object_t *obj = js_obj_ptr(current);
    if (!obj || obj->flags.is_exotic) break;

    int32_t slot = key ? ant_shape_lookup_interned(obj->shape, key) : -1;
    if (slot >= 0) {
      const ant_shape_prop_t *prop = ant_shape_prop_at(obj->shape, (uint32_t)slot);
      if (!prop || prop->has_getter || prop->has_setter || (uint32_t)slot >= obj->prop_count) break;
      return ant_object_prop_get_unchecked(obj, (uint32_t)slot);
    }

    current = ant_object_proto(obj);
    if (is_null(current) || is_undefined(current)) return Ant_Value_Undefined;
  }

  return js_getprop_fallback_len(js, iterator, name, len);
}

static inline ant_value_t iterator_get_method(
  ant_t *js, ant_value_t iterator, const char *name, size_t len
) {
  return iterator_get_interned(js, iterator, intern_find(js, name, len), name, len);
}

bool js_iter_open(ant_t *js, ant_value_t iterable, iterator_t *it) {
  memset(it, 0, sizeof(*it));

  ant_value_t iter_fn = vtype(iterable) == kTypeArray && js_array_iteration_default(js, iterable)
    ? js->sym.array_values_fn
    : js_get_sym(js, iterable, js->sym.iterator_sym);
  
  if (!is_callable(iter_fn)) {
    if (!is_err(iter_fn) && !is_undefined(iter_fn) && !is_null(iter_fn))
      js_mkerr_typed(js, JS_ERR_TYPE, "iterator method is not callable");
    return false;
  }

  return js_iter_open_method(js, iterable, iter_fn, it);
}

bool js_iter_open_method(ant_t *js, ant_value_t iterable, ant_value_t iter_fn, iterator_t *it) {
  memset(it, 0, sizeof(*it));

  ant_value_t iterator = iter_fn == js->sym.array_values_fn && vtype(iterable) == kTypeArray
    ? make_array_iterator(js, iterable, ARR_ITER_VALUES)
    : sv_vm_call(js->vm, js, iter_fn, iterable, NULL, 0, NULL, Ant_Value_Undefined);
  
  if (is_err(iterator)) return false;
  
  if (!is_object_type(iterator) && vtype(iterator) != kTypeBuiltin) {
    js_mkerr_typed(js, JS_ERR_TYPE, "iterator method must return an object");
    return false;
  }

  it->iterator = iterator;
  it->next_fn = iterator_get_method(js, iterator, "next", 4);
  
  if (is_err(it->next_fn)) return false;
  it->advance = js_iter_find_advance(js, iterator, it->next_fn);

  return true;
}

js_iter_advance_fn js_iter_find_advance(ant_t *js, ant_value_t iterator, ant_value_t next_fn) {
  js_iter_advance_fn advance = Ant_Generator_IterAdvance(iterator, next_fn);
  if (advance) return advance;

  ant_value_t proto = (vtype(iterator) == kTypeObject) ? js_get_proto(js, iterator) : Ant_Value_Undefined;
  for (size_t i = 0; i < js->iterators.len; i++) {
    const ant_iterator_entry_t *entry = &js->iterators.entries[i];
    if (proto == entry->proto && next_fn == entry->next) return entry->advance;
  }

  return NULL;
}

ant_value_t Ant_Iterator_ToList(ant_t *js, ant_value_t iterable, const char *not_iterable) {
  ant_value_t list = Ant_Array_Create(js);
  if (is_err(list)) return list;
  
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, list);
  
  iterator_t it;
  if (!js_iter_open(js, iterable, &it)) {
    return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : js_mkerr_typed(js, JS_ERR_TYPE, "%s", not_iterable);
  }
  
  GC_ROOT_PIN(js, it.iterator);
  GC_ROOT_PIN(js, it.next_fn);
  
  ant_value_t value;
  while (js_iter_next(js, &it, &value)) js_arr_push(js, list, value);
  
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : list;
}

bool js_iter_next(ant_t *js, iterator_t *it, ant_value_t *out) {
  if (it->advance) return it->advance(js, it, out);

  ant_value_t next_fn = it->next_fn;
  if (!is_callable(next_fn)) {
    js_mkerr_typed(js, JS_ERR_TYPE, "iterator next is not callable");
    return false;
  }

  ant_value_t result = sv_call_value(js, next_fn, it->iterator, NULL, 0);
  if (is_err(result)) return false;
  
  if (!is_object_type(result) && vtype(result) != kTypeBuiltin) {
    js_mkerr_typed(js, JS_ERR_TYPE, "iterator next must return an object");
    return false;
  }
  
  ant_value_t done = js_getprop_fallback(js, result, "done");
  if (is_err(done)) return false;

  if (js_truthy(js, done)) return false;
  *out = js_getprop_fallback(js, result, "value");

  return !is_err(*out);
}

static void js_iter_call_return(ant_t *js, iterator_t *it) {
  ant_value_t return_fn = iterator_get_method(js, it->iterator, "return", 6);
  if (is_err(return_fn) || (is_undefined(return_fn) || is_null(return_fn))) return;
  
  if (!is_callable(return_fn)) {
    js_mkerr_typed(js, JS_ERR_TYPE, "iterator return is not callable");
    return;
  }
  
  ant_value_t result = sv_vm_call(js->vm, js, return_fn, it->iterator, NULL, 0, NULL, Ant_Value_Undefined);
  if (!is_err(result) && !is_object_type(result) && vtype(result) != kTypeBuiltin)
    js_mkerr_typed(js, JS_ERR_TYPE, "iterator return must return an object");
}

void js_iter_close(ant_t *js, iterator_t *it) {
  if (!Ant_Exception_Pending(js)) {
    js_iter_call_return(js, it);
    return;
  }

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t completion = Ant_Exception_Peek(js);

  GC_ROOT_PIN(js, completion);
  Ant_Exception_Clear(js);
  js_iter_call_return(js, it);

  Ant_Exception_Set(js, completion);
}

enum {
  WRAP_MAP     = 0,
  WRAP_FILTER  = 1,
  WRAP_TAKE    = 2,
  WRAP_DROP    = 3,
  WRAP_FLATMAP = 4,
  WRAP_PASS    = 5,
  WRAP_FROM_SYNC = 6,
  WRAP_CONCAT  = 7,
  WRAP_CHUNKS  = 8,
  WRAP_WINDOWS = 9,
  WRAP_ZIP     = 10,
  WRAP_CLOSED  = 11,
  WRAP_RUNNING = 12,
};

enum {
  ASYNC_TERM_EVERY   = 0,
  ASYNC_TERM_SOME    = 1,
  ASYNC_TERM_FIND    = 2,
  ASYNC_TERM_FOREACH = 3,
  ASYNC_TERM_REDUCE  = 4,
  ASYNC_TERM_TOARRAY = 5,
};

static constexpr uint32_t ASYNC_TERMINAL_STATE_TAG = Ant_NativeTag("ATIT");

typedef struct {
  double index;
  int mode;
  bool has_acc;
} async_terminal_state_t;

static inline ant_value_t call_indexed_callback(ant_t *js, ant_value_t fn, ant_value_t value, double index) {
  ant_value_t call_args[2] = { value, Ant_Value_FromNumber(index) };
  return sv_vm_call(js->vm, js, fn, Ant_Value_Undefined, call_args, 2, NULL, Ant_Value_Undefined);
}

static constexpr uint32_t WRAP_STATE_CLOSED = (uint32_t)WRAP_CLOSED << ITER_STATE_KIND_SHIFT;
static constexpr uint32_t WRAP_STATE_RUNNING = (uint32_t)WRAP_RUNNING << ITER_STATE_KIND_SHIFT;

static constexpr uint32_t ITERATOR_HELPER_NATIVE_TAG = Ant_NativeTag("ITHL");
static constexpr uint32_t ITERATOR_WRAPPER_NATIVE_TAG = Ant_NativeTag("ITWR");

typedef enum {
  ITER_STEP_VALUE,
  ITER_STEP_DONE,
  ITER_STEP_ERROR,
} iter_step_t;

static inline bool iter_is_object(ant_value_t value) {
  return is_object_type(value) || vtype(value) == kTypeBuiltin;
}

// IteratorStep: *out is the result object, or the error.
static inline iter_step_t wrap_iter_step_result(ant_t *js, ant_value_t iterator, ant_value_t next_fn, ant_value_t *out) {
  ant_value_t step = sv_call_value(js, next_fn, iterator, NULL, 0);
  if (!is_err(step) && __builtin_expect(!iter_is_object(step), 0))
    step = js_mkerr_typed(js, JS_ERR_TYPE, "iterator.next() did not return an object");
  
  *out = step;
  if (is_err(step)) return ITER_STEP_ERROR;

  ant_value_t done = iterator_get_interned(js, step, js->intern.done, "done", 4);
  if (is_err(done)) {
    *out = done;
    return ITER_STEP_ERROR;
  }
  return js_truthy(js, done) ? ITER_STEP_DONE : ITER_STEP_VALUE;
}

// IteratorStepValue: *out is the value, or the error.
static inline iter_step_t wrap_iter_step_value(ant_t *js, ant_value_t iterator, ant_value_t next_fn, ant_value_t *out) {
  iter_step_t step = wrap_iter_step_result(js, iterator, next_fn, out);
  if (step != ITER_STEP_VALUE) return step;
  
  *out = iterator_get_interned(js, *out, js->intern.value, "value", 5);
  return is_err(*out) ? ITER_STEP_ERROR : ITER_STEP_VALUE;
}

static ant_value_t wrap_iter_close(ant_t *js, ant_value_t iterator) {
  if (!iter_is_object(iterator)) return Ant_Value_Undefined;
  ant_value_t return_fn = iterator_get_interned(js, iterator, js->intern.ret, "return", 6);
  if (is_err(return_fn)) return return_fn;
  if (vtype(return_fn) == kTypeUndefined || vtype(return_fn) == kTypeNull) return Ant_Value_Undefined;
  if (!is_callable(return_fn)) return js_mkerr_typed(js, JS_ERR_TYPE, "iterator.return is not a function");

  ant_value_t result = sv_vm_call(js->vm, js, return_fn, iterator, NULL, 0, NULL, Ant_Value_Undefined);
  if (is_err(result)) return result;
  if (!iter_is_object(result)) return js_mkerr_typed(js, JS_ERR_TYPE, "iterator.return() did not return an object");

  return Ant_Value_Undefined;
}

__attribute__((cold, noinline))
static ant_value_t wrap_iter_close_after(ant_t *js, ant_value_t iterator, ant_value_t completion) {
  if (!is_err(completion)) return wrap_iter_close(js, iterator);
  if (Ant_Exception_Pending(js)) completion = Ant_Exception_Peek(js);

  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, completion);

  Ant_Exception_Clear(js);
  wrap_iter_close(js, iterator);
  Ant_Exception_Set(js, completion);

  return completion;
}

static inline ant_value_t wrap_iter_done(ant_t *js) {
  return Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true);
}

// GetIteratorFlattenable: returns the iterator and its next method.
static ant_value_t iter_get_flattenable(ant_t *js, ant_value_t value, bool allow_string, ant_value_t *next_out) {
  if (!iter_is_object(value) && !(allow_string && vtype(value) == kTypeString))
    return js_mkerr_typed(js, JS_ERR_TYPE, "%s is not an iterable object", typestr(vtype(value)));

  ant_value_t method = js_get_sym(js, value, js->sym.iterator_sym);
  if (is_err(method)) return method;

  ant_value_t iterator = value;
  if (vtype(method) != kTypeUndefined && vtype(method) != kTypeNull) {
    if (!is_callable(method)) return js_mkerr_typed(js, JS_ERR_TYPE, "object is not iterable");
    iterator = sv_vm_call(js->vm, js, method, value, NULL, 0, NULL, Ant_Value_Undefined);
    if (is_err(iterator)) return iterator;
    if (!iter_is_object(iterator)) return js_mkerr_typed(js, JS_ERR_TYPE, "iterator is not an object");
  }

  *next_out = iterator_get_interned(js, iterator, js->intern.next, "next", 4);
  return is_err(*next_out) ? *next_out : iterator;
}

static ant_value_t concat_iter_open(ant_t *js, ant_value_t self, ant_value_t items, uint32_t index) {
  ant_value_t iterable = js_arr_get(js, items, 2 * index);
  ant_value_t method = js_arr_get(js, items, 2 * index + 1);

  ant_value_t inner = sv_vm_call(js->vm, js, method, iterable, NULL, 0, NULL, Ant_Value_Undefined);
  if (is_err(inner)) return inner;
  if (!iter_is_object(inner))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.concat: [Symbol.iterator]() did not return an object");

  ant_value_t next_fn = js_getprop_fallback(js, inner, "next");
  if (is_err(next_fn)) return next_fn;

  js_set_slot_wb(js, self, SLOT_ENTRIES, inner);
  js_set_slot_wb(js, self, SLOT_AUX, next_fn);

  return inner;
}

static ant_value_t concat_iter_step(ant_t *js, ant_value_t self, uint32_t index, uint32_t *state) {
  ant_value_t items = js_get_slot(self, SLOT_DATA);
  uint32_t count = (uint32_t)js_arr_len(js, items) / 2;

  for (;;) {
    ant_value_t inner = js_get_slot(self, SLOT_ENTRIES);

    if (vtype(inner) == kTypeUndefined) {
      if (index >= count) return wrap_iter_done(js);
      inner = concat_iter_open(js, self, items, index++);
      if (is_err(inner)) return inner;
    }

    ant_value_t value;
    iter_step_t step = wrap_iter_step_value(js, inner, js_get_slot(self, SLOT_AUX), &value);
    if (step == ITER_STEP_ERROR) return value;
    if (step == ITER_STEP_DONE) {
      js_set_slot(self, SLOT_ENTRIES, Ant_Value_Undefined);
      continue;
    }

    *state = iter_state_pack(WRAP_CONCAT, index);
    return Ant_Iterator_CreateResult(js, value, false);
  }
}

static ant_value_t chunks_iter_step(ant_t *js, ant_value_t self, uint32_t *state) {
  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t chunk = Ant_Array_Create(js);
  if (is_err(chunk)) return chunk;
  GC_ROOT_PIN(js, chunk);

  ant_value_t source = js_get_slot(self, SLOT_DATA), next_fn = js_get_slot(self, SLOT_AUX);
  double size = Ant_Value_AsNumberUnchecked(js_get_slot(self, SLOT_CTOR));

  for (double count = 1;; count++) {
    ant_value_t value;
    iter_step_t step = wrap_iter_step_value(js, source, next_fn, &value);
    if (step == ITER_STEP_ERROR) return value;
    if (step == ITER_STEP_DONE) return count > 1 ? Ant_Iterator_CreateResult(js, chunk, false) : wrap_iter_done(js);

    js_arr_push(js, chunk, value);
    if (count < size) continue;

    *state = iter_state_pack(WRAP_CHUNKS, 1);
    return Ant_Iterator_CreateResult(js, chunk, false);
  }
}

// SLOT_ENTRIES is a ring of the latest elements. SLOT_MAP is its oldest index
// once full; until then it is true if a partial window may be yielded.
static ant_value_t windows_iter_step(ant_t *js, ant_value_t self, uint32_t *state) {
  ant_value_t source = js_get_slot(self, SLOT_DATA), next_fn = js_get_slot(self, SLOT_AUX);
  ant_value_t ring = js_get_slot(self, SLOT_ENTRIES);
  ant_value_t head_v = js_get_slot(self, SLOT_MAP);
  
  double size = Ant_Value_AsNumberUnchecked(js_get_slot(self, SLOT_CTOR));
  ant_offset_t head = 0, count = js_arr_len(js, ring);

  for (;;) {
    ant_value_t value;
    iter_step_t step = wrap_iter_step_value(js, source, next_fn, &value);
    if (step == ITER_STEP_ERROR) return value;
    if (step == ITER_STEP_DONE) return head_v == Ant_Value_True && count > 0
      ? Ant_Iterator_CreateResult(js, ring, false)
      : wrap_iter_done(js);

    if (vtype(head_v) == kTypeNumber) {
      head = (ant_offset_t)Ant_Value_AsNumberUnchecked(head_v);
      js_arr_set_index(js, ring, head, value);
      head = head + 1 == count ? 0 : head + 1;
      break;
    }

    js_arr_push(js, ring, value);
    if ((double)++count >= size) break;
  }

  js_set_slot(self, SLOT_MAP, Ant_Value_FromNumber((double)head));
  ant_value_t window = Ant_Array_Create(js);
  if (is_err(window)) return window;
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, window);
  for (ant_offset_t i = head; i < count; i++) js_arr_push(js, window, js_arr_get(js, ring, i));
  for (ant_offset_t i = 0; i < head; i++) js_arr_push(js, window, js_arr_get(js, ring, i));

  *state = iter_state_pack(WRAP_WINDOWS, 1);
  return Ant_Iterator_CreateResult(js, window, false);
}

typedef enum {
  ZIP_SHORTEST,
  ZIP_LONGEST,
  ZIP_STRICT,
} zip_mode_t;

/*
 * Slots of a zip helper:
 *   SLOT_DATA     [iterator, next] pairs, the iterator undefined once finished
 *   SLOT_ENTRIES  zip_mode_t
 *   SLOT_CTOR     padding values for "longest", or undefined
 *   SLOT_AUX      keys array for zipKeyed, or undefined
 */
static ant_value_t zip_close_all(ant_t *js, ant_value_t iters, ant_value_t completion) {
  for (ant_offset_t i = js_arr_len(js, iters); i >= 2; i -= 2) {
    ant_value_t iterator = js_arr_get(js, iters, i - 2);
    if (vtype(iterator) == kTypeUndefined) continue;
    js_arr_set_index(js, iters, i - 2, Ant_Value_Undefined);
    completion = wrap_iter_close_after(js, iterator, completion);
  }
  return completion;
}

static ant_value_t zip_close_done(ant_t *js, ant_value_t iters) {
  ant_value_t closed = zip_close_all(js, iters, Ant_Value_Undefined);
  return is_err(closed) ? closed : wrap_iter_done(js);
}

static ant_value_t zip_strict_mismatch(ant_t *js, ant_value_t iters) {
  return zip_close_all(js, iters, js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.zip: iterators have different lengths in strict mode"));
}

static ant_value_t zip_strict_finish(ant_t *js, ant_value_t iters, ant_offset_t count) {
  for (ant_offset_t i = 1; i < count; i++) {
    ant_value_t out;
    iter_step_t step = wrap_iter_step_result(js, js_arr_get(js, iters, 2 * i), js_arr_get(js, iters, 2 * i + 1), &out);
    if (step == ITER_STEP_VALUE) return zip_strict_mismatch(js, iters);
    js_arr_set_index(js, iters, 2 * i, Ant_Value_Undefined);
    if (step == ITER_STEP_ERROR) return zip_close_all(js, iters, out);
  }
  return wrap_iter_done(js);
}

static bool zip_any_open(ant_t *js, ant_value_t iters, ant_offset_t count) {
  for (ant_offset_t i = 0; i < count; i++)
    if (vtype(js_arr_get(js, iters, 2 * i)) != kTypeUndefined) return true;
  return false;
}

static ant_value_t zip_iter_step(ant_t *js, ant_value_t self, uint32_t *state) {
  ant_value_t iters = js_get_slot(self, SLOT_DATA);
  ant_value_t padding = js_get_slot(self, SLOT_CTOR);
  ant_value_t keys = js_get_slot(self, SLOT_AUX);
  zip_mode_t mode = (zip_mode_t)Ant_Value_AsNumberUnchecked(js_get_slot(self, SLOT_ENTRIES));

  ant_offset_t count = js_arr_len(js, iters) / 2;
  if (count == 0) return wrap_iter_done(js);

  bool keyed = vtype(keys) == kTypeArray;
  ant_value_t results = keyed ? Ant_Object_CreateBare(js) : Ant_Array_Create(js);
  if (is_err(results)) return results;
  if (keyed) js_set_proto_init(results, Ant_Value_Null);
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, results);

  for (ant_offset_t i = 0; i < count; i++) {
    ant_value_t iterator = js_arr_get(js, iters, 2 * i);
    ant_value_t value = Ant_Value_Undefined;
    
    iter_step_t step = vtype(iterator) == kTypeUndefined
      ? ITER_STEP_DONE
      : wrap_iter_step_value(js, iterator, js_arr_get(js, iters, 2 * i + 1), &value);

    if (step != ITER_STEP_VALUE) {
      js_arr_set_index(js, iters, 2 * i, Ant_Value_Undefined);
      if (step == ITER_STEP_ERROR) return zip_close_all(js, iters, value);
      if (mode == ZIP_SHORTEST) return zip_close_done(js, iters);
      if (mode == ZIP_STRICT) return i == 0 ? zip_strict_finish(js, iters, count) : zip_strict_mismatch(js, iters);
      if (vtype(iterator) != kTypeUndefined && !zip_any_open(js, iters, count)) return wrap_iter_done(js);
      value = vtype(padding) == kTypeArray ? js_arr_get(js, padding, i) : Ant_Value_Undefined;
    }

    if (keyed) js_create_data_property(js, results, js_arr_get(js, keys, i), value);
    else js_arr_push(js, results, value);
  }

  *state = iter_state_pack(WRAP_ZIP, 1);
  return Ant_Iterator_CreateResult(js, results, false);
}

static ant_value_t wrap_iter_step(ant_t *js, ant_value_t self, uint32_t kind, uint32_t count, uint32_t *state) {
  *state = WRAP_STATE_CLOSED;
  
  switch (kind) {
    case WRAP_CONCAT: return concat_iter_step(js, self, count, state);
    case WRAP_CHUNKS: return chunks_iter_step(js, self, state);
    case WRAP_WINDOWS: return windows_iter_step(js, self, state);
    case WRAP_ZIP: return zip_iter_step(js, self, state);
    default: break;
  }

  ant_value_t source = js_get_slot(self, SLOT_DATA);
  ant_value_t cb = js_get_slot(self, SLOT_CTOR);
  ant_value_t next_fn = js_get_slot(self, SLOT_AUX);

  for (;;) {
    ant_value_t value;

    // take and drop keep the number of elements still to take or drop in SLOT_CTOR
    if (kind == WRAP_TAKE) {
      double remaining = Ant_Value_AsNumberUnchecked(js_get_slot(self, SLOT_CTOR));
      if (remaining == 0) {
        ant_value_t closed = wrap_iter_close(js, source);
        return is_err(closed) ? closed : wrap_iter_done(js);
      }
      js_set_slot(self, SLOT_CTOR, Ant_Value_FromNumber(remaining - 1));
    }

    if (kind == WRAP_DROP) {
      double remaining = Ant_Value_AsNumberUnchecked(js_get_slot(self, SLOT_CTOR));
      for (; remaining > 0; remaining--) {
        iter_step_t step = wrap_iter_step_result(js, source, next_fn, &value);
        if (step == ITER_STEP_ERROR) return value;
        if (step == ITER_STEP_DONE) return wrap_iter_done(js);
      }
      if (count == 0) js_set_slot(self, SLOT_CTOR, Ant_Value_FromNumber(0));
    }

    if (kind == WRAP_FLATMAP) {
      ant_value_t inner = js_get_slot(self, SLOT_ENTRIES);
    
      if (vtype(inner) != kTypeUndefined) {
        iter_step_t step = wrap_iter_step_value(js, inner, js_get_slot(self, SLOT_MAP), &value);
        if (step == ITER_STEP_ERROR) return wrap_iter_close_after(js, source, value);
        if (step == ITER_STEP_VALUE) {
          *state = iter_state_pack(kind, count);
          return Ant_Iterator_CreateResult(js, value, false);
        }
        js_set_slot(self, SLOT_ENTRIES, Ant_Value_Undefined);
      }
    }

    iter_step_t step = wrap_iter_step_value(js, source, next_fn, &value);
    if (step == ITER_STEP_ERROR) return value;
    if (step == ITER_STEP_DONE) return wrap_iter_done(js);

    if (kind == WRAP_TAKE || kind == WRAP_DROP) {
      *state = iter_state_pack(kind, 1);
      return Ant_Iterator_CreateResult(js, value, false);
    }

    ant_value_t mapped = call_indexed_callback(js, cb, value, (double)count++);
    if (is_err(mapped)) return wrap_iter_close_after(js, source, mapped);

    switch (kind) {
    case WRAP_MAP:
      *state = iter_state_pack(kind, count);
      return Ant_Iterator_CreateResult(js, mapped, false);

    case WRAP_FILTER:
      if (!js_truthy(js, mapped)) continue;
      *state = iter_state_pack(kind, count);
      return Ant_Iterator_CreateResult(js, value, false);

    default: {
      ant_value_t inner_next;
      ant_value_t inner = iter_get_flattenable(js, mapped, false, &inner_next);
      if (is_err(inner)) return wrap_iter_close_after(js, source, inner);
      js_set_slot_wb(js, self, SLOT_ENTRIES, inner);
      js_set_slot_wb(js, self, SLOT_MAP, inner_next);
      continue;
    }
    }
  }
}

static inline bool wrap_iter_state(ant_value_t iterator, uint32_t *state) {
  if (vtype(iterator) != kTypeObject || !js_check_native_tag(iterator, ITERATOR_HELPER_NATIVE_TAG)) return false;
  *state = (uint32_t)Ant_Value_AsNumberUnchecked(js_get_slot(iterator, SLOT_ITER_STATE));
  return true;
}

static ant_value_t wrap_iter_next(ant_params_t) {
  uint32_t state;
  if (!wrap_iter_state(call_this, &state))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator Helper.prototype.next called on an incompatible receiver");

  uint32_t kind = iter_state_kind(state);
  if (kind == WRAP_CLOSED) return wrap_iter_done(js);
  if (kind == WRAP_RUNNING) return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator helper is already running");

  js_set_slot(call_this, SLOT_ITER_STATE, Ant_Value_FromNumber((double)WRAP_STATE_RUNNING));
  ant_value_t result = wrap_iter_step(js, call_this, kind, iter_state_index(state), &state);
  js_set_slot(call_this, SLOT_ITER_STATE, Ant_Value_FromNumber((double)state));

  return result;
}

static ant_value_t wrap_iter_return(ant_params_t) {
  uint32_t state;
  if (!wrap_iter_state(call_this, &state))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator Helper.prototype.return called on an incompatible receiver");

  uint32_t kind = iter_state_kind(state);
  if (kind == WRAP_CLOSED) return wrap_iter_done(js);
  if (kind == WRAP_RUNNING) return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator helper is already running");

  // a helper that never yielded completes before its iterators are closed
  uint32_t closing = iter_state_index(state) == 0 ? WRAP_STATE_CLOSED : WRAP_STATE_RUNNING;
  js_set_slot(call_this, SLOT_ITER_STATE, Ant_Value_FromNumber((double)closing));

  ant_value_t source = js_get_slot(call_this, SLOT_DATA);
  ant_value_t status = Ant_Value_Undefined;
  
  if (kind == WRAP_ZIP) status = zip_close_all(js, source, status);
  else {
    if (kind == WRAP_FLATMAP || kind == WRAP_CONCAT) status = wrap_iter_close(js, js_get_slot(call_this, SLOT_ENTRIES));
    if (kind != WRAP_CONCAT) status = wrap_iter_close_after(js, source, status);
  }

  js_set_slot(call_this, SLOT_ITER_STATE, Ant_Value_FromNumber((double)WRAP_STATE_CLOSED));
  return is_err(status) ? status : wrap_iter_done(js);
}

static ant_value_t wrap_valid_next(ant_params_t) {
  if (vtype(call_this) != kTypeObject || !js_check_native_tag(call_this, ITERATOR_WRAPPER_NATIVE_TAG))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator wrapper next called on an incompatible receiver");

  return sv_call_value(js, js_get_slot(call_this, SLOT_AUX), js_get_slot(call_this, SLOT_DATA), NULL, 0);
}

static ant_value_t wrap_valid_return(ant_params_t) {
  if (vtype(call_this) != kTypeObject || !js_check_native_tag(call_this, ITERATOR_WRAPPER_NATIVE_TAG))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator wrapper return called on an incompatible receiver");

  ant_value_t source = js_get_slot(call_this, SLOT_DATA);
  ant_value_t return_fn = iterator_get_interned(js, source, js->intern.ret, "return", 6);
  
  if (is_err(return_fn)) return return_fn;
  if (vtype(return_fn) == kTypeUndefined || vtype(return_fn) == kTypeNull) return wrap_iter_done(js);
  if (!is_callable(return_fn)) return js_mkerr_typed(js, JS_ERR_TYPE, "iterator.return is not a function");

  return sv_vm_call(js->vm, js, return_fn, source, NULL, 0, NULL, Ant_Value_Undefined);
}

static ant_value_t make_wrap_iter(
  ant_t *js, ant_value_t proto, uint32_t tag,
  ant_value_t source, ant_value_t next_fn,
  uint32_t state, ant_value_t cb
) {
  ant_value_t iter = Ant_Object_CreateBare(js);
  if (is_err(iter)) return iter;
  obj_extra_reserve(js_obj_ptr(iter), 3);
  
  js_set_native(iter, NULL, tag);
  js_set_proto_init(iter, proto);
  js_set_slot_wb(js, iter, SLOT_DATA, source);
  js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)state));
  js_set_slot_wb(js, iter, SLOT_CTOR, cb);
  js_set_slot_wb(js, iter, SLOT_AUX, next_fn);
  
  return iter;
}

static ant_value_t iter_make_helper(ant_t *js, ant_value_t source, int kind, ant_value_t cb) {
  ant_value_t next_fn = iterator_get_interned(js, source, js->intern.next, "next", 4);
  if (is_err(next_fn)) return next_fn;

  return make_wrap_iter(
    js, js->builtins.wrap_iter_proto, ITERATOR_HELPER_NATIVE_TAG,
    source, next_fn, iter_state_pack((uint32_t)kind, 0), cb
  );
}

static inline ant_value_t iter_require_object(ant_t *js, ant_value_t call_this, const char *method) {
  if (iter_is_object(call_this)) return Ant_Value_Undefined;
  return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.prototype.%s called on non-object", method);
}

// Validates the receiver, then the callback: a bad callback closes the receiver.
static ant_value_t iter_require_callable(ant_native_params_t, ant_value_t call_this, const char *method) {
  ant_value_t status = iter_require_object(js, call_this, method);
  if (is_err(status) || (nargs > 0 && is_callable(args[0]))) return status;
  
  status = js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.prototype.%s requires a callable", method);
  return wrap_iter_close_after(js, call_this, status);
}

static ant_value_t iter_make_callable_helper(
  ant_native_params_t, ant_value_t call_this,
  int kind,
  const char *method
) {
  ant_value_t status = iter_require_callable(js, args, nargs, call_this, method);
  return is_err(status) ? status : iter_make_helper(js, call_this, kind, args[0]);
}

static ant_value_t iter_make_count_helper(
  ant_native_params_t, ant_value_t call_this, int kind,
  const char *method
) {
  ant_value_t status = iter_require_object(js, call_this, method);
  if (is_err(status)) return status;

  double limit = js_to_number(js, nargs > 0 ? args[0] : Ant_Value_Undefined);
  if (Ant_Exception_Pending(js)) return wrap_iter_close_after(js, call_this, Ant_Exception_Current(js));

  double count = trunc(limit);
  if (isnan(limit) || count < 0 || (isfinite(count) && count > MAX_SAFE_INTEGER)) {
    status = js_mkerr_typed(js, JS_ERR_RANGE, "Iterator.prototype.%s requires a non-negative number", method);
    return wrap_iter_close_after(js, call_this, status);
  }
  return iter_make_helper(js, call_this, kind, Ant_Value_FromNumber(count == 0 ? 0 : count));
}

static bool iter_option_is(ant_t *js, ant_value_t value, const char *expected) {
  if (vtype(value) != kTypeString) return false;
  size_t len;
  const char *str = js_getstr(js, value, &len);
  return len == strlen(expected) && memcmp(str, expected, len) == 0;
}

// chunks and windows take their size without coercion
static ant_value_t iter_require_size(ant_native_params_t, ant_value_t call_this, const char *method) {
  ant_value_t status = iter_require_object(js, call_this, method);
  if (is_err(status)) return status;

  double size = nargs > 0 && vtype(args[0]) == kTypeNumber ? Ant_Value_AsNumberUnchecked(args[0]) : (double)NAN;
  if (isfinite(size) && size == trunc(size)) {
    if (size >= 1 && size <= UINT32_MAX) return status;
    status = js_mkerr_typed(js, JS_ERR_RANGE, "Iterator.prototype.%s requires a size between 1 and 4294967295", method);
  } else status = js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.prototype.%s requires an integer size", method);
  
  return wrap_iter_close_after(js, call_this, status);
}

static ant_value_t iter_map(ant_params_t) {
  return iter_make_callable_helper(js, args, nargs, call_this, WRAP_MAP, "map");
}

static ant_value_t iter_filter(ant_params_t) {
  return iter_make_callable_helper(js, args, nargs, call_this, WRAP_FILTER, "filter");
}

static ant_value_t iter_take(ant_params_t) {
  return iter_make_count_helper(js, args, nargs, call_this, WRAP_TAKE, "take");
}

static ant_value_t iter_drop(ant_params_t) {
  return iter_make_count_helper(js, args, nargs, call_this, WRAP_DROP, "drop");
}

static ant_value_t iter_flatMap(ant_params_t) {
  return iter_make_callable_helper(js, args, nargs, call_this, WRAP_FLATMAP, "flatMap");
}

static ant_value_t iter_chunks(ant_params_t) {
  ant_value_t status = iter_require_size(js, args, nargs, call_this, "chunks");
  return is_err(status) ? status : iter_make_helper(js, call_this, WRAP_CHUNKS, args[0]);
}

static ant_value_t iter_windows(ant_params_t) {
  ant_value_t status = iter_require_size(js, args, nargs, call_this, "windows");
  if (is_err(status)) return status;

  ant_value_t undersized = nargs > 1 ? args[1] : Ant_Value_Undefined;
  bool partial = iter_option_is(js, undersized, "allow-partial");
  if (!partial && vtype(undersized) != kTypeUndefined && !iter_option_is(js, undersized, "only-full")) {
    status = js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.prototype.windows: undersized must be \"only-full\" or \"allow-partial\"");
    return wrap_iter_close_after(js, call_this, status);
  }

  ant_value_t helper = iter_make_helper(js, call_this, WRAP_WINDOWS, args[0]);
  if (is_err(helper)) return helper;
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, helper);
  ant_value_t ring = Ant_Array_Create(js);
  if (is_err(ring)) return ring;
  
  js_set_slot_wb(js, helper, SLOT_ENTRIES, ring);
  js_set_slot(helper, SLOT_MAP, Ant_Value_FromBool(partial));
  return helper;
}

// GetIteratorDirect(call_this)
static ant_value_t iter_open_direct(ant_t *js, ant_value_t call_this, iterator_t *it) {
  *it = (iterator_t){ .iterator = call_this };
  it->next_fn = iterator_get_interned(js, call_this, js->intern.next, "next", 4);
  if (is_err(it->next_fn)) return it->next_fn;
  
  it->advance = js_iter_find_advance(js, call_this, it->next_fn);
  return Ant_Value_Undefined;
}

static ant_value_t iter_open_terminal(
  ant_native_params_t, ant_value_t call_this,
  const char *method, iterator_t *it
) {
  ant_value_t status = iter_require_callable(js, args, nargs, call_this, method);
  return is_err(status) ? status : iter_open_direct(js, call_this, it);
}

// The result of a terminal method that stops before its iterator is exhausted.
static ant_value_t iter_finish_early(ant_t *js, iterator_t *it, ant_value_t result) {
  js_iter_close(js, it);
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : result;
}

static ant_value_t iter_every(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_open_terminal(js, args, nargs, call_this, "every", &it);
  if (is_err(status)) return status;

  ant_value_t value;
  double counter = 0;
  while (js_iter_next(js, &it, &value)) {
    ant_value_t test = call_indexed_callback(js, args[0], value, counter++);
    if (is_err(test)) return iter_finish_early(js, &it, test);
    if (!js_truthy(js, test)) return iter_finish_early(js, &it, Ant_Value_False);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : Ant_Value_True;
}

static ant_value_t iter_some(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_open_terminal(js, args, nargs, call_this, "some", &it);
  if (is_err(status)) return status;

  ant_value_t value;
  double counter = 0;
  while (js_iter_next(js, &it, &value)) {
    ant_value_t test = call_indexed_callback(js, args[0], value, counter++);
    if (is_err(test)) return iter_finish_early(js, &it, test);
    if (js_truthy(js, test)) return iter_finish_early(js, &it, Ant_Value_True);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : Ant_Value_False;
}

static ant_value_t iter_find(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_open_terminal(js, args, nargs, call_this, "find", &it);
  if (is_err(status)) return status;

  ant_value_t value;
  double counter = 0;
  while (js_iter_next(js, &it, &value)) {
    ant_value_t test = call_indexed_callback(js, args[0], value, counter++);
    if (is_err(test)) return iter_finish_early(js, &it, test);
    if (js_truthy(js, test)) return iter_finish_early(js, &it, value);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : Ant_Value_Undefined;
}

static ant_value_t iter_forEach(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_open_terminal(js, args, nargs, call_this, "forEach", &it);
  if (is_err(status)) return status;

  ant_value_t value;
  double counter = 0;
  while (js_iter_next(js, &it, &value)) {
    ant_value_t result = call_indexed_callback(js, args[0], value, counter++);
    if (is_err(result)) return iter_finish_early(js, &it, result);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : Ant_Value_Undefined;
}

static ant_value_t iter_reduce(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_open_terminal(js, args, nargs, call_this, "reduce", &it);
  if (is_err(status)) return status;

  bool first = nargs < 2;
  ant_value_t acc = first ? Ant_Value_Undefined : args[1];
  ant_value_t value;
  double counter = 0;

  while (js_iter_next(js, &it, &value)) {
    if (first) { acc = value; first = false; counter++; continue; }
    ant_value_t call_args[3] = { acc, value, Ant_Value_FromNumber(counter++) };
    acc = sv_vm_call(js->vm, js, args[0], Ant_Value_Undefined, call_args, 3, NULL, Ant_Value_Undefined);
    if (is_err(acc)) return iter_finish_early(js, &it, acc);
  }

  if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
  if (first)
    return js_mkerr_typed(js, JS_ERR_TYPE, "reduce of empty iterator with no initial value");
  return acc;
}

static ant_value_t iter_toArray(ant_params_t) {
  iterator_t it;
  ant_value_t status = iter_require_object(js, call_this, "toArray");
  if (!is_err(status)) status = iter_open_direct(js, call_this, &it);
  if (is_err(status)) return status;

  ant_value_t arr = Ant_Array_Create(js);
  ant_value_t value;
  while (js_iter_next(js, &it, &value))
    js_arr_push(js, arr, value);

  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : arr;
}

static ant_value_t iter_includes(ant_params_t) {
  ant_value_t status = iter_require_object(js, call_this, "includes");
  if (is_err(status)) return status;

  ant_value_t search = nargs > 0 ? args[0] : Ant_Value_Undefined;
  ant_value_t skipped = nargs > 1 ? args[1] : Ant_Value_Undefined;
  double to_skip = vtype(skipped) == kTypeUndefined ? 0
    : vtype(skipped) == kTypeNumber ? Ant_Value_AsNumberUnchecked(skipped) : (double)NAN;

  if (isnan(to_skip) || to_skip != trunc(to_skip))
    status = js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.prototype.includes: skippedElements must be an integer or Infinity");
  else if (to_skip < 0 || (isfinite(to_skip) && to_skip > MAX_SAFE_INTEGER))
    status = js_mkerr_typed(js, JS_ERR_RANGE, "Iterator.prototype.includes: skippedElements is out of range");
  if (is_err(status)) return wrap_iter_close_after(js, call_this, status);

  iterator_t it;
  status = iter_open_direct(js, call_this, &it);
  if (is_err(status)) return status;

  ant_value_t value;
  while (js_iter_next(js, &it, &value)) {
    if (to_skip > 0) { to_skip--; continue; }
    bool both_nan = vtype(value) == kTypeNumber && vtype(search) == kTypeNumber &&
      isnan(Ant_Value_AsNumberUnchecked(value)) && isnan(Ant_Value_AsNumberUnchecked(search));
    if (both_nan || strict_eq_values(js, value, search)) return iter_finish_early(js, &it, Ant_Value_True);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : Ant_Value_False;
}

static ant_value_t iter_join(ant_params_t) {
  ant_value_t status = iter_require_object(js, call_this, "join");
  if (is_err(status)) return status;

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t separator = nargs > 0 && vtype(args[0]) != kTypeUndefined
    ? js_template_to_string(js, args[0])
    : js_mkstr(js, ",", 1);
  if (is_err(separator)) return wrap_iter_close_after(js, call_this, separator);
  GC_ROOT_PIN(js, separator);

  iterator_t it;
  status = iter_open_direct(js, call_this, &it);
  if (is_err(status)) return status;

  size_t separator_len;
  const char *separator_str = js_getstr(js, separator, &separator_len);
  char static_buf[256];
  string_builder_t sb;
  string_builder_init(&sb, static_buf, sizeof(static_buf));

  ant_value_t value;
  for (bool first = true; js_iter_next(js, &it, &value); first = false) {
    bool ok = first || string_builder_append(&sb, separator_str, separator_len);
    
    if (ok && vtype(value) != kTypeUndefined && vtype(value) != kTypeNull) {
      value = js_template_to_string(js, value);
      if (is_err(value)) {
        string_builder_dispose(&sb);
        return iter_finish_early(js, &it, value);
      }
      size_t len;
      const char *str = js_getstr(js, value, &len);
      ok = string_builder_append(&sb, str, len);
    }
    
    if (!ok) return iter_finish_early(js, &it, string_builder_fail(js, &sb));
  }

  if (Ant_Exception_Pending(js)) {
    string_builder_dispose(&sb);
    return Ant_Exception_Current(js);
  }
  return string_builder_finalize(js, &sb);
}

static ant_value_t iter_from(ant_params_t) {
  ant_value_t iterator = nargs > 0 ? args[0] : Ant_Value_Undefined;
  ant_value_t next;
  
  iterator = iter_get_flattenable(js, iterator, true, &next);
  if (is_err(iterator)) return iterator;

  ant_value_t inherits = js_object_is_prototype_of(js, js->sym.iterator_proto, iterator, NULL);
  if (is_err(inherits)) return inherits;
  if (inherits == Ant_Value_True) return iterator;
  return make_wrap_iter(js, js->builtins.wrap_valid_iter_proto, ITERATOR_WRAPPER_NATIVE_TAG, iterator, next, 0, Ant_Value_Undefined);
}

typedef struct {
  ant_value_t iters;
  ant_value_t keys;
  ant_value_t padding;
  ant_value_t padding_option;
  zip_mode_t mode;
} zip_builder_t;

static ant_value_t zip_add(ant_t *js, zip_builder_t *zip, ant_value_t value) {
  ant_value_t next_fn;
  ant_value_t iterator = iter_get_flattenable(js, value, false, &next_fn);
  if (is_err(iterator)) return iterator;
  
  js_arr_push(js, zip->iters, iterator);
  js_arr_push(js, zip->iters, next_fn);
  return Ant_Value_Undefined;
}

static ant_value_t zip_read_options(ant_t *js, zip_builder_t *zip, ant_value_t options, const char *name) {
  if (vtype(options) == kTypeUndefined) return Ant_Value_Undefined;
  if (!iter_is_object(options)) return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.%s: options must be an object", name);

  ant_value_t mode = js_getprop_fallback(js, options, "mode");
  if (is_err(mode)) return mode;
  if (iter_option_is(js, mode, "longest")) zip->mode = ZIP_LONGEST;
  else if (iter_option_is(js, mode, "strict")) zip->mode = ZIP_STRICT;
  else if (vtype(mode) != kTypeUndefined && !iter_option_is(js, mode, "shortest"))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.%s: mode must be \"shortest\", \"longest\" or \"strict\"", name);
  if (zip->mode != ZIP_LONGEST) return Ant_Value_Undefined;

  zip->padding_option = js_getprop_fallback(js, options, "padding");
  if (is_err(zip->padding_option)) return zip->padding_option;
  if (vtype(zip->padding_option) != kTypeUndefined && !iter_is_object(zip->padding_option))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.%s: padding must be an object", name);
  return Ant_Value_Undefined;
}

static ant_value_t zip_open_iterator(ant_t *js, ant_value_t iterable, iterator_t *it) {
  if (js_iter_open(js, iterable, it)) return Ant_Value_Undefined;
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : js_mkerr_typed(js, JS_ERR_TYPE, "object is not iterable");
}

static ant_value_t zip_read_padding(ant_t *js, zip_builder_t *zip) {
  ant_offset_t count = js_arr_len(js, zip->iters) / 2;

  if (vtype(zip->keys) == kTypeArray) {
    for (ant_offset_t i = 0; i < count; i++) {
      ant_value_t value = js_get_key(js, zip->padding_option, js_arr_get(js, zip->keys, i));
      if (is_err(value)) return value;
      js_arr_push(js, zip->padding, value);
    }
    return Ant_Value_Undefined;
  }

  iterator_t it;
  ant_value_t status = zip_open_iterator(js, zip->padding_option, &it);
  if (is_err(status)) return status;

  for (ant_offset_t i = 0; i < count; i++) {
    ant_value_t value;
    if (!js_iter_next(js, &it, &value)) return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : status;
    js_arr_push(js, zip->padding, value);
  }
  return iter_finish_early(js, &it, status);
}

static ant_value_t zip_collect(ant_t *js, zip_builder_t *zip, ant_value_t iterables) {
  iterator_t it;
  ant_value_t status = zip_open_iterator(js, iterables, &it);
  if (is_err(status)) return status;

  ant_value_t value;
  while (js_iter_next(js, &it, &value)) {
    status = zip_add(js, zip, value);
    if (!is_err(status)) continue;
    
    // the input iterator is closed last
    status = zip_close_all(js, zip->iters, status);
    return wrap_iter_close_after(js, it.iterator, status);
  }
  return Ant_Exception_Pending(js) ? Ant_Exception_Current(js) : status;
}

static ant_value_t zip_collect_keyed(ant_t *js, zip_builder_t *zip, ant_value_t iterables) {
  ant_value_t own = js_own_property_keys(js, iterables, true, false);
  if (is_err(own)) return own;
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, own);
  ant_offset_t count = js_arr_len(js, own);
  
  for (ant_offset_t i = 0; i < count; i++) {
    ant_value_t key = js_arr_get(js, own, i);
    ant_value_t enumerable = Ant_Object_PropertyIsEnumerable(js, iterables, key);
    if (is_err(enumerable)) return enumerable;
    if (enumerable != Ant_Value_True) continue;

    ant_value_t value = js_get_key(js, iterables, key);
    if (is_err(value)) return value;
    if (vtype(value) == kTypeUndefined) continue;

    js_arr_push(js, zip->keys, key);
    ant_value_t status = zip_add(js, zip, value);
    if (is_err(status)) return status;
  }
  return Ant_Value_Undefined;
}

static ant_value_t iter_zip_with(ant_native_params_t, const char *name, bool keyed) {
  ant_value_t iterables = nargs > 0 ? args[0] : Ant_Value_Undefined;
  if (!iter_is_object(iterables)) return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.%s requires an object", name);

  zip_builder_t zip = {
    .iters = Ant_Array_Create(js), .keys = Ant_Value_Undefined,
    .padding = Ant_Value_Undefined, .padding_option = Ant_Value_Undefined
  };
  
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, zip.iters);
  GC_ROOT_PIN(js, zip.keys);
  GC_ROOT_PIN(js, zip.padding);
  GC_ROOT_PIN(js, zip.padding_option);

  ant_value_t status = zip_read_options(js, &zip, nargs > 1 ? args[1] : Ant_Value_Undefined, name);
  if (is_err(status)) return status;

  if (keyed) zip.keys = Ant_Array_Create(js);
  status = keyed ? zip_collect_keyed(js, &zip, iterables) : zip_collect(js, &zip, iterables);

  if (!is_err(status) && vtype(zip.padding_option) != kTypeUndefined) {
    zip.padding = Ant_Array_Create(js);
    status = zip_read_padding(js, &zip);
  }
  if (is_err(status)) return zip_close_all(js, zip.iters, status);

  ant_value_t helper = make_wrap_iter(
    js, js->builtins.wrap_iter_proto, ITERATOR_HELPER_NATIVE_TAG,
    zip.iters, zip.keys, iter_state_pack(WRAP_ZIP, 0), zip.padding
  );
  if (!is_err(helper)) js_set_slot(helper, SLOT_ENTRIES, Ant_Value_FromNumber((double)zip.mode));
  return helper;
}

static ant_value_t iter_zip(ant_params_t) {
  return iter_zip_with(js, args, nargs, "zip", false);
}

static ant_value_t iter_zipKeyed(ant_params_t) {
  return iter_zip_with(js, args, nargs, "zipKeyed", true);
}

static ant_value_t iter_concat(ant_params_t) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t items = Ant_Array_Create(js);
  GC_ROOT_PIN(js, items);

  for (int i = 0; i < nargs; i++) {
    ant_value_t method = iter_is_object(args[i])
      ? js_get_sym(js, args[i], js->sym.iterator_sym)
      : js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.concat requires iterable objects");

    if (!is_err(method) && !is_callable(method))
      method = js_mkerr_typed(js, JS_ERR_TYPE, "Iterator.concat: object is not iterable");

    if (is_err(method)) return method;

    js_arr_push(js, items, args[i]);
    js_arr_push(js, items, method);
  }

  return make_wrap_iter(
    js, js->builtins.wrap_iter_proto, ITERATOR_HELPER_NATIVE_TAG,
    items, Ant_Value_Undefined, iter_state_pack(WRAP_CONCAT, 0), Ant_Value_Undefined
  );
}

static ant_value_t iter_ctor(ant_params_t) {
  if (vtype(call_new_target) == kTypeUndefined || call_new_target == js->builtins.iterator_ctor)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Iterator is not directly constructable");
    
  ant_value_t obj = Ant_Object_CreateBare(js);
  ant_value_t proto = js_instance_proto_from_new_target(js, js->sym.iterator_proto, call_new_target);
  if (is_object_type(proto)) js_set_proto_init(obj, proto);
  
  return obj;
}

static ant_value_t async_iter_ctor(ant_params_t) {
  if (vtype(call_new_target) == kTypeUndefined)
    return js_mkerr_typed(js, JS_ERR_TYPE, "AsyncIterator constructor requires 'new'");

  ant_value_t obj = Ant_Object_CreateBare(js);
  ant_value_t proto = js_instance_proto_from_new_target(js, js->sym.async_iterator_proto, call_new_target);
  if (is_object_type(proto)) js_set_proto_init(obj, proto);
  
  return obj;
}


static inline ant_value_t fulfilled_promise(ant_t *js, ant_value_t value) {
  ant_value_t promise = js_mkpromise(js);
  js_resolve_promise(js, promise, value);
  return promise;
}

static void async_iter_reject(ant_t *js, ant_value_t promise, ant_value_t reason) {
  if (is_err(reason)) reason = js_take_thrown(js, reason);
  js_reject_promise(js, promise, reason);
}

static inline ant_value_t rejected_promise(ant_t *js, ant_value_t reason) {
  ant_value_t promise = js_mkpromise(js);
  async_iter_reject(js, promise, reason);
  return promise;
}

static inline ant_value_t promise_from_call_result(ant_t *js, ant_value_t result) {
  if (vtype(result) == kTypePromise) return result;
  if (is_err(result)) return rejected_promise(js, result);
  return fulfilled_promise(js, result);
}

static ant_value_t async_iter_call_method(
  ant_t *js, ant_value_t receiver,
  const char *name, ant_args_t, bool *missing
) {
  ant_value_t fn = iterator_get_method(js, receiver, name, strlen(name));
  if (is_err(fn)) {
    if (missing) *missing = false;
    return fn;
  }

  if (missing) *missing = !is_callable(fn);
  if (!is_callable(fn)) return Ant_Value_Undefined;

  return sv_vm_call(js->vm, js, fn, receiver, args, nargs, NULL, Ant_Value_Undefined);
}

static ant_value_t make_async_wrap_iter(ant_t *js, ant_value_t source, int kind, ant_value_t cb) {
  ant_value_t next_fn = iterator_get_interned(js, source, js->intern.next, "next", 4);
  if (is_err(next_fn)) return next_fn;

  ant_value_t iter = Ant_Object_CreateBare(js);
  obj_extra_reserve(js_obj_ptr(iter), 4);

  js_set_proto_init(iter, kind <= WRAP_FLATMAP ? js->builtins.async_wrap_iter_proto : js->builtins.async_wrap_valid_iter_proto);
  js_set_slot_wb(js, iter, SLOT_DATA, source);
  js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, 0)));
  js_set_slot_wb(js, iter, SLOT_CTOR, cb);
  js_set_slot(iter, SLOT_ENTRIES, Ant_Value_Undefined);
  js_set_slot_wb(js, iter, SLOT_AUX, next_fn);
  return iter;
}

static ant_value_t async_wrap_advance(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise
);

static ant_value_t async_wrap_handle_step(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise,
  ant_value_t step
);

static ant_value_t async_wrap_handle_callback_result(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise,
  uint32_t kind,
  ant_value_t value,
  ant_value_t result
);

static inline uint32_t async_wrap_kind(ant_value_t iter) {
  ant_value_t state_v = js_get_slot(iter, SLOT_ITER_STATE);
  return vtype(state_v) == kTypeNumber ? iter_state_kind((uint32_t)Ant_Value_AsNumberUnchecked(state_v)) : WRAP_PASS;
}

static bool async_wrap_mark_closed(ant_value_t iter) {
  if (async_wrap_kind(iter) > WRAP_FLATMAP) return false;
  js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)WRAP_STATE_CLOSED));
  js_set_slot(iter, SLOT_ENTRIES, Ant_Value_Undefined);
  return true;
}

static void async_wrap_fail(ant_t *js, ant_value_t iter, ant_value_t promise, ant_value_t reason) {
  async_wrap_mark_closed(iter);
  async_iter_reject(js, promise, reason);
}

static ant_value_t async_wrap_on_close(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  
  if (js_get_slot(state, SLOT_DATA) == Ant_Value_True) js_reject_promise(js, promise, js_get_slot(state, SLOT_AUX));
  else js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true));
  
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_on_close_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  
  if (js_get_slot(state, SLOT_DATA) == Ant_Value_True) js_reject_promise(js, promise, js_get_slot(state, SLOT_AUX));
  else js_reject_promise(js, promise, nargs > 0 ? args[0] : Ant_Value_Undefined);
  
  return Ant_Value_Undefined;
}

static void async_wrap_close(ant_t *js, ant_value_t source, ant_value_t promise, ant_value_t reason, bool failed) {
  if (failed && is_err(reason)) reason = js_take_thrown(js, reason);

  bool missing = false;
  ant_value_t result = async_iter_call_method(js, source, "return", NULL, 0, &missing);
  result = js_promise_adopt_thenable(js, result);

  if (!missing && is_err(result)) {
    if (!failed) {
      async_iter_reject(js, promise, result);
      return;
    }
    js_take_thrown(js, result);
  } else if (!missing && vtype(result) == kTypePromise) {
    ant_value_t state = Ant_Object_CreateBare(js);
    js_set_slot_wb(js, state, SLOT_CTOR, promise);
    js_set_slot_wb(js, state, SLOT_AUX, reason);
    js_set_slot(state, SLOT_DATA, failed ? Ant_Value_True : Ant_Value_False);
    
    ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_close, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_close_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    return;
  }

  if (failed) js_reject_promise(js, promise, reason);
  else js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true));
}

static void async_wrap_abort(ant_t *js, ant_value_t iter, ant_value_t promise, ant_value_t reason) {
  if (!async_wrap_mark_closed(iter)) {
    async_iter_reject(js, promise, reason);
    return;
  }
  async_wrap_close(js, js_get_slot(iter, SLOT_DATA), promise, reason, true);
}

static ant_value_t async_wrap_on_abort(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  async_wrap_abort(js, js_get_slot(state, SLOT_DATA), js_get_slot(state, SLOT_CTOR), nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_on_step(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  ant_value_t step = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return async_wrap_handle_step(js, iter, promise, step);
}

static ant_value_t async_wrap_on_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  if (is_object_type(iter)) async_wrap_mark_closed(iter);
  async_iter_reject(js, promise, nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_on_callback(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  uint32_t kind = (uint32_t)Ant_Value_AsNumberUnchecked(js_get_slot(state, SLOT_ITER_STATE));
  ant_value_t value = js_get_slot(state, SLOT_AUX);
  ant_value_t result = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return async_wrap_handle_callback_result(js, iter, promise, kind, value, result);
}

static ant_value_t async_wrap_on_sync_value(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  bool done = js_truthy(js, js_get_slot(state, SLOT_AUX));
  ant_value_t value = nargs > 0 ? args[0] : Ant_Value_Undefined;
  js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, done));
  return Ant_Value_Undefined;
}

static bool async_wrap_chain_step(ant_t *js, ant_value_t iter, ant_value_t promise, ant_value_t next_result) {
  if (is_err(next_result)) {
    async_wrap_fail(js, iter, promise, next_result);
    return true;
  }

  next_result = js_promise_adopt_thenable(js, next_result);
  if (vtype(next_result) != kTypePromise) {
    async_wrap_handle_step(js, iter, promise, next_result);
    return true;
  }

  ant_value_t state = Ant_Object_CreateBare(js);
  obj_extra_reserve(js_obj_ptr(state), 1);
  js_set_slot_wb(js, state, SLOT_DATA, iter);
  js_set_slot_wb(js, state, SLOT_CTOR, promise);
  
  ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_step, state);
  ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_reject, state);
  ant_value_t then_result = js_promise_then(js, next_result, on_resolve, on_reject);
  
  if (is_err(then_result)) async_iter_reject(js, promise, then_result);
  else promise_mark_handled(then_result);
  
  return true;
}

static ant_value_t async_wrap_handle_inner_step(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise,
  ant_value_t step
) {
  if (!is_object_type(step)) {
    async_wrap_abort(js, iter, promise, js_mkerr_typed(js, JS_ERR_TYPE, "iterator result is not an object"));
    return Ant_Value_Undefined;
  }

  ant_value_t done = iterator_get_interned(js, step, js->intern.done, "done", 4);
  if (is_err(done)) {
    async_wrap_abort(js, iter, promise, done);
    return Ant_Value_Undefined;
  }

  if (!js_truthy(js, done)) {
    ant_value_t value = iterator_get_interned(js, step, js->intern.value, "value", 5);
    if (is_err(value)) async_wrap_abort(js, iter, promise, value);
    else js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, false));
    return Ant_Value_Undefined;
  }

  js_set_slot(iter, SLOT_ENTRIES, Ant_Value_Undefined);
  async_wrap_advance(js, iter, promise);
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_on_inner_step(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  ant_value_t step = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return async_wrap_handle_inner_step(js, iter, promise, step);
}

static ant_value_t async_wrap_advance_inner(ant_t *js, ant_value_t iter, ant_value_t promise) {
  ant_value_t inner = js_get_slot(iter, SLOT_ENTRIES);
  if (vtype(inner) == kTypeUndefined || vtype(inner) == kTypeNull) return async_wrap_advance(js, iter, promise);

  bool missing = false;
  ant_value_t next_result = async_iter_call_method(js, inner, "next", NULL, 0, &missing);
  if (missing) {
    js_set_slot(iter, SLOT_ENTRIES, Ant_Value_Undefined);
    return async_wrap_advance(js, iter, promise);
  }

  if (is_err(next_result)) {
    async_wrap_abort(js, iter, promise, next_result);
    return Ant_Value_Undefined;
  }

  next_result = js_promise_adopt_thenable(js, next_result);
  if (vtype(next_result) == kTypePromise) {
    ant_value_t state = Ant_Object_CreateBare(js);
    obj_extra_reserve(js_obj_ptr(state), 1);
    js_set_slot_wb(js, state, SLOT_DATA, iter);
    js_set_slot_wb(js, state, SLOT_CTOR, promise);
    
    ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_inner_step, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_abort, state);
    ant_value_t then_result = js_promise_then(js, next_result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return Ant_Value_Undefined;
  }

  return async_wrap_handle_inner_step(js, iter, promise, next_result);
}

static ant_value_t async_wrap_handle_step(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise,
  ant_value_t step
) {
  if (!is_object_type(step)) {
    async_wrap_fail(js, iter, promise, js_mkerr_typed(js, JS_ERR_TYPE, "iterator result is not an object"));
    return Ant_Value_Undefined;
  }

  ant_value_t done_value = iterator_get_interned(js, step, js->intern.done, "done", 4);
  if (is_err(done_value)) {
    async_wrap_fail(js, iter, promise, done_value);
    return Ant_Value_Undefined;
  }

  bool done = js_truthy(js, done_value);
  ant_value_t state_v = js_get_slot(iter, SLOT_ITER_STATE);
  
  uint32_t state = (vtype(state_v) == kTypeNumber) ? (uint32_t)Ant_Value_AsNumberUnchecked(state_v) : 0;
  uint32_t kind = iter_state_kind(state);
  uint32_t count = iter_state_index(state);

  if (kind == WRAP_CLOSED || (done && kind != WRAP_FROM_SYNC)) {
    async_wrap_mark_closed(iter);
    js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true));
    return Ant_Value_Undefined;
  }

  ant_value_t value = iterator_get_interned(js, step, js->intern.value, "value", 5);

  if (is_err(value)) {
    async_wrap_fail(js, iter, promise, value);
    return Ant_Value_Undefined;
  }

  if (kind == WRAP_FROM_SYNC) value = js_promise_adopt_thenable(js, value);
  
  if (kind == WRAP_FROM_SYNC && vtype(value) == kTypePromise) {
    ant_value_t state_obj = Ant_Object_CreateBare(js);
    obj_extra_reserve(js_obj_ptr(state_obj), 2);
    js_set_slot_wb(js, state_obj, SLOT_CTOR, promise);
    js_set_slot_wb(js, state_obj, SLOT_AUX, done ? Ant_Value_True : Ant_Value_False);
    
    ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_sync_value, state_obj);
    ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_reject, state_obj);
    ant_value_t then_result = js_promise_then(js, value, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return Ant_Value_Undefined;
  }

  if (done) {
    js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, true));
    return Ant_Value_Undefined;
  }

  ant_value_t cb = js_get_slot(iter, SLOT_CTOR);

  switch (kind) {
  case WRAP_MAP: {
    ant_value_t mapped = call_indexed_callback(js, cb, value, (double)count);
    if (is_err(mapped)) {
      async_wrap_abort(js, iter, promise, mapped);
      return Ant_Value_Undefined;
    }
    js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, count + 1)));
    return async_wrap_handle_callback_result(js, iter, promise, kind, value, mapped);
  }

  case WRAP_FILTER: {
    ant_value_t test = call_indexed_callback(js, cb, value, (double)count);
    if (is_err(test)) {
      async_wrap_abort(js, iter, promise, test);
      return Ant_Value_Undefined;
    }
    js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, count + 1)));
    return async_wrap_handle_callback_result(js, iter, promise, kind, value, test);
  }

  case WRAP_TAKE:
    js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, count + 1)));
    js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, false));
    return Ant_Value_Undefined;

  case WRAP_DROP: {
    double limit = (vtype(cb) == kTypeNumber) ? Ant_Value_AsNumberUnchecked(cb) : 0;
    js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, count + 1)));
    if ((double)(count + 1) <= limit) async_wrap_advance(js, iter, promise);
    else js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, false));
    return Ant_Value_Undefined;
  }

  case WRAP_FLATMAP: {
    ant_value_t mapped = call_indexed_callback(js, cb, value, (double)count);
    if (is_err(mapped)) {
      async_wrap_abort(js, iter, promise, mapped);
      return Ant_Value_Undefined;
    }
    js_set_slot(iter, SLOT_ITER_STATE, Ant_Value_FromNumber((double)iter_state_pack(kind, count + 1)));
    return async_wrap_handle_callback_result(js, iter, promise, kind, value, mapped);
  }

  default:
    js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, false));
    return Ant_Value_Undefined;
  }
}

static ant_value_t async_wrap_handle_callback_result(
  ant_t *js,
  ant_value_t iter,
  ant_value_t promise,
  uint32_t kind,
  ant_value_t value,
  ant_value_t result
) {
  result = js_promise_adopt_thenable(js, result);
  if (vtype(result) == kTypePromise) {
    ant_value_t state = Ant_Object_CreateBare(js);
    obj_extra_reserve(js_obj_ptr(state), 3);
    
    js_set_slot_wb(js, state, SLOT_DATA, iter);
    js_set_slot_wb(js, state, SLOT_CTOR, promise);
    js_set_slot_wb(js, state, SLOT_ITER_STATE, Ant_Value_FromNumber((double)kind));
    js_set_slot_wb(js, state, SLOT_AUX, value);
    
    ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_callback, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_abort, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return Ant_Value_Undefined;
  }

  if (kind == WRAP_MAP) {
    js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, result, false));
    return Ant_Value_Undefined;
  }

  if (kind == WRAP_FILTER) {
    if (js_truthy(js, result)) js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, value, false));
    else async_wrap_advance(js, iter, promise);
    return Ant_Value_Undefined;
  }

  if (kind == WRAP_FLATMAP) {
    ant_value_t iter_fn = js_get_sym(js, result, js->sym.asyncIterator_sym);
    if (!is_callable(iter_fn)) iter_fn = js_get_sym(js, result, js->sym.iterator_sym);
    if (!is_callable(iter_fn)) {
      js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, result, false));
      return Ant_Value_Undefined;
    }

    ant_value_t inner = sv_vm_call(js->vm, js, iter_fn, result, NULL, 0, NULL, Ant_Value_Undefined);
    if (is_err(inner)) {
      async_wrap_abort(js, iter, promise, inner);
      return Ant_Value_Undefined;
    }
    js_set_slot_wb(js, iter, SLOT_ENTRIES, inner);
    return async_wrap_advance_inner(js, iter, promise);
  }

  js_resolve_promise(js, promise, Ant_Iterator_CreateResult(js, result, false));
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_advance(ant_t *js, ant_value_t iter, ant_value_t promise) {
  ant_value_t state_v = js_get_slot(iter, SLOT_ITER_STATE);
  uint32_t state = (vtype(state_v) == kTypeNumber) ? (uint32_t)Ant_Value_AsNumberUnchecked(state_v) : 0;
  uint32_t kind = iter_state_kind(state);
  ant_value_t cb = js_get_slot(iter, SLOT_CTOR);

  if (kind == WRAP_TAKE) {
    double limit = (vtype(cb) == kTypeNumber) ? Ant_Value_AsNumberUnchecked(cb) : 0;
    if ((double)iter_state_index(state) >= limit) {
      async_wrap_mark_closed(iter);
      async_wrap_close(js, js_get_slot(iter, SLOT_DATA), promise, Ant_Value_Undefined, false);
      return Ant_Value_Undefined;
    }
  }

  if (kind == WRAP_FLATMAP && vtype(js_get_slot(iter, SLOT_ENTRIES)) != kTypeUndefined)
    return async_wrap_advance_inner(js, iter, promise);

  ant_value_t source = js_get_slot(iter, SLOT_DATA);
  ant_value_t next_fn = js_get_slot(iter, SLOT_AUX);
  
  if (!is_callable(next_fn)) async_wrap_fail(js, iter, promise, js_mkerr_typed(js, JS_ERR_TYPE, "object is not async iterable"));
  else async_wrap_chain_step(js, iter, promise, sv_vm_call(js->vm, js, next_fn, source, NULL, 0, NULL, Ant_Value_Undefined));
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_next(ant_params_t) {
  (void)args; (void)nargs;
  if (async_wrap_kind(call_this) == WRAP_CLOSED)
    return fulfilled_promise(js, Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true));

  ant_value_t promise = js_mkpromise(js);
  async_wrap_advance(js, call_this, promise);
  return promise;
}

static ant_value_t async_wrap_on_inner_close(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  async_wrap_close(js, js_get_slot(state, SLOT_DATA), js_get_slot(state, SLOT_CTOR), Ant_Value_Undefined, false);
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_on_inner_close_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t reason = nargs > 0 ? args[0] : Ant_Value_Undefined;
  async_wrap_close(js, js_get_slot(state, SLOT_DATA), js_get_slot(state, SLOT_CTOR), reason, true);
  return Ant_Value_Undefined;
}

static ant_value_t async_wrap_helper_return(ant_t *js, ant_value_t iter) {
  ant_value_t source = js_get_slot(iter, SLOT_DATA);
  ant_value_t inner = js_get_slot(iter, SLOT_ENTRIES);
  ant_value_t promise = js_mkpromise(js);
  async_wrap_mark_closed(iter);

  bool missing = true;
  ant_value_t result = Ant_Value_Undefined;
  if (is_object_type(inner)) result = async_iter_call_method(js, inner, "return", NULL, 0, &missing);

  if (!missing && is_err(result)) {
    async_wrap_close(js, source, promise, result, true);
    return promise;
  }

  result = js_promise_adopt_thenable(js, result);
  if (!missing && vtype(result) == kTypePromise) {
    ant_value_t state = Ant_Object_CreateBare(js);
    js_set_slot_wb(js, state, SLOT_CTOR, promise);
    js_set_slot_wb(js, state, SLOT_DATA, source);
    
    ant_value_t on_resolve = js_heavy_mkfun(js, async_wrap_on_inner_close, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_wrap_on_inner_close_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return promise;
  }

  async_wrap_close(js, source, promise, Ant_Value_Undefined, false);
  return promise;
}

static ant_value_t async_wrap_return(ant_params_t) {
  uint32_t kind = async_wrap_kind(call_this);
  if (kind == WRAP_CLOSED) return fulfilled_promise(js, Ant_Iterator_CreateResult(js, Ant_Value_Undefined, true));
  if (kind <= WRAP_FLATMAP) return async_wrap_helper_return(js, call_this);

  ant_value_t source = js_get_slot(call_this, SLOT_DATA);
  bool missing = false;
  ant_value_t result = async_iter_call_method(js, source, "return", args, nargs, &missing);
  if (missing) return fulfilled_promise(js, Ant_Iterator_CreateResult(js, nargs > 0 ? args[0] : Ant_Value_Undefined, true));
  ant_value_t state_v = js_get_slot(call_this, SLOT_ITER_STATE);
  uint32_t state = (vtype(state_v) == kTypeNumber) ? (uint32_t)Ant_Value_AsNumberUnchecked(state_v) : 0;
  if (iter_state_kind(state) == WRAP_FROM_SYNC) {
    ant_value_t promise = js_mkpromise(js);
    async_wrap_chain_step(js, call_this, promise, result);
    return promise;
  }
  return promise_from_call_result(js, result);
}

static ant_value_t async_wrap_throw(ant_params_t) {
  ant_value_t source = js_get_slot(call_this, SLOT_DATA);
  bool missing = false;
  ant_value_t result = async_iter_call_method(js, source, "throw", args, nargs, &missing);
  if (missing) return rejected_promise(js, nargs > 0 ? args[0] : Ant_Value_Undefined);
  ant_value_t state_v = js_get_slot(call_this, SLOT_ITER_STATE);
  uint32_t state = (vtype(state_v) == kTypeNumber) ? (uint32_t)Ant_Value_AsNumberUnchecked(state_v) : 0;
  if (iter_state_kind(state) == WRAP_FROM_SYNC) {
    ant_value_t promise = js_mkpromise(js);
    async_wrap_chain_step(js, call_this, promise, result);
    return promise;
  }
  return promise_from_call_result(js, result);
}

static ant_value_t async_iter_from(ant_params_t) {
  if (nargs < 1 || vtype(args[0]) == kTypeUndefined || vtype(args[0]) == kTypeNull)
    return js_mkerr_typed(js, JS_ERR_TYPE, "AsyncIterator.from requires an object");

  ant_value_t obj = args[0];
  ant_value_t iter_fn = js_get_sym(js, obj, js->sym.asyncIterator_sym);
  if (is_err(iter_fn)) return iter_fn;
  if (is_callable(iter_fn)) {
    ant_value_t iterator = sv_vm_call(js->vm, js, iter_fn, obj, NULL, 0, NULL, Ant_Value_Undefined);
    if (is_err(iterator)) return iterator;
    ant_value_t inherits = js_object_is_prototype_of(js, js->sym.async_iterator_proto, iterator, NULL);
    if (inherits != Ant_Value_False) return is_err(inherits) ? inherits : iterator;
    return make_async_wrap_iter(js, iterator, WRAP_PASS, Ant_Value_Undefined);
  }

  iter_fn = js_get_sym(js, obj, js->sym.iterator_sym);
  if (is_err(iter_fn)) return iter_fn;
  if (is_callable(iter_fn)) {
    ant_value_t iterator = sv_vm_call(js->vm, js, iter_fn, obj, NULL, 0, NULL, Ant_Value_Undefined);
    if (is_err(iterator)) return iterator;
    return make_async_wrap_iter(js, iterator, WRAP_FROM_SYNC, Ant_Value_Undefined);
  }

  ant_value_t next = iterator_get_interned(js, obj, js->intern.next, "next", 4);
  if (is_err(next)) return next;
  if (is_callable(next)) return make_async_wrap_iter(js, obj, WRAP_FROM_SYNC, Ant_Value_Undefined);

  return js_mkerr_typed(js, JS_ERR_TYPE, "object is not async iterable");
}

ant_value_t js_get_async_iterator(ant_t *js, ant_value_t iterable) {
  ant_value_t iter_fn = js_get_sym(js, iterable, js->sym.asyncIterator_sym);
  if (is_err(iter_fn)) return iter_fn;

  bool sync = vtype(iter_fn) == kTypeUndefined || vtype(iter_fn) == kTypeNull;
  if (sync) {
    iter_fn = js_get_sym(js, iterable, js->sym.iterator_sym);
    if (is_err(iter_fn)) return iter_fn;
  }

  if (!is_callable(iter_fn)) return js_mkerr_typed(js, JS_ERR_TYPE, "object is not async iterable");

  ant_value_t iterator = sv_vm_call(js->vm, js, iter_fn, iterable, NULL, 0, NULL, Ant_Value_Undefined);
  if (is_err(iterator)) return iterator;
  
  if (!is_object_type(iterator) && vtype(iterator) != kTypeBuiltin)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Result of the iterator method is not an object");

  return sync ? make_async_wrap_iter(js, iterator, WRAP_FROM_SYNC, Ant_Value_Undefined) : iterator;
}

static ant_value_t get_async_source_iter(ant_t *js, ant_value_t call_this) {
  ant_value_t next = iterator_get_interned(js, call_this, js->intern.next, "next", 4);
  if (is_err(next)) return next;
  if (is_callable(next)) return call_this;

  ant_value_t iter_fn = js_get_sym(js, call_this, js->sym.asyncIterator_sym);
  if (is_err(iter_fn)) return iter_fn;
  if (!is_callable(iter_fn)) return js_mkerr_typed(js, JS_ERR_TYPE, "object is not async iterable");

  return sv_vm_call(js->vm, js, iter_fn, call_this, NULL, 0, NULL, Ant_Value_Undefined);
}

static ant_value_t async_iter_make_helper(ant_t *js, ant_value_t call_this, int kind, ant_value_t cb) {
  ant_value_t source = get_async_source_iter(js, call_this);
  if (is_err(source)) return source;
  return make_async_wrap_iter(js, source, kind, cb);
}

static ant_value_t async_iter_make_callable_helper(
  ant_native_params_t, ant_value_t call_this,
  int kind,
  const char *method
) {
  if (nargs < 1 || !is_callable(args[0]))
    return js_mkerr_typed(js, JS_ERR_TYPE, "%s requires a callable", method);
  return async_iter_make_helper(js, call_this, kind, args[0]);
}

static ant_value_t async_iter_make_count_helper(
  ant_native_params_t, ant_value_t call_this,
  int kind,
  const char *method
) {
  double limit = (nargs >= 1 && vtype(args[0]) == kTypeNumber) ? Ant_Value_AsNumberUnchecked(args[0]) : 0;
  if (limit < 0) return js_mkerr_typed(js, JS_ERR_TYPE, "%s requires a non-negative number", method);
  return async_iter_make_helper(js, call_this, kind, Ant_Value_FromNumber(limit));
}

static ant_value_t async_iter_map(ant_params_t) {
  return async_iter_make_callable_helper(js, args, nargs, call_this, WRAP_MAP, "AsyncIterator.prototype.map");
}

static ant_value_t async_iter_filter(ant_params_t) {
  return async_iter_make_callable_helper(js, args, nargs, call_this, WRAP_FILTER, "AsyncIterator.prototype.filter");
}

static ant_value_t async_iter_take(ant_params_t) {
  return async_iter_make_count_helper(js, args, nargs, call_this, WRAP_TAKE, "AsyncIterator.prototype.take");
}

static ant_value_t async_iter_drop(ant_params_t) {
  return async_iter_make_count_helper(js, args, nargs, call_this, WRAP_DROP, "AsyncIterator.prototype.drop");
}

static ant_value_t async_iter_flatMap(ant_params_t) {
  return async_iter_make_callable_helper(js, args, nargs, call_this, WRAP_FLATMAP, "AsyncIterator.prototype.flatMap");
}

static ant_value_t async_terminal_advance(ant_t *js, ant_value_t state);
static ant_value_t async_terminal_finish_callback(ant_t *js, ant_value_t state, ant_value_t result);
static void async_terminal_close_and_reject(ant_t *js, ant_value_t state, ant_value_t reason);

static void async_terminal_state_finalize(ant_t *js, ant_object_t *obj) {
  ant_value_t value = js_obj_from_ptr(obj);
  free(js_get_native(value, ASYNC_TERMINAL_STATE_TAG));
  js_clear_native(value, ASYNC_TERMINAL_STATE_TAG);
}

static inline async_terminal_state_t *async_terminal_state(ant_value_t state) {
  return (async_terminal_state_t *)js_get_native(state, ASYNC_TERMINAL_STATE_TAG);
}

static inline int async_terminal_mode(ant_value_t state) {
  async_terminal_state_t *st = async_terminal_state(state);
  return st ? st->mode : ASYNC_TERM_TOARRAY;
}

static inline double async_terminal_index(ant_value_t state) {
  async_terminal_state_t *st = async_terminal_state(state);
  return st ? st->index : 0;
}

static inline bool async_terminal_has_acc(ant_value_t state) {
  async_terminal_state_t *st = async_terminal_state(state);
  return st && st->has_acc;
}

static ant_value_t async_terminal_on_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  async_iter_reject(js, promise, nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static ant_value_t async_terminal_on_callback_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  async_terminal_close_and_reject(js, state, nargs > 0 ? args[0] : Ant_Value_Undefined);
  return Ant_Value_Undefined;
}

static ant_value_t async_terminal_on_callback(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t result = nargs > 0 ? args[0] : Ant_Value_Undefined;
  return async_terminal_finish_callback(js, state, result);
}

static ant_value_t async_terminal_on_close(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  js_resolve_promise(js, promise, js_get_slot(state, SLOT_AUX));
  return Ant_Value_Undefined;
}

static ant_value_t async_terminal_on_close_reject(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  async_iter_reject(js, promise, js_get_slot(state, SLOT_AUX));
  return Ant_Value_Undefined;
}

static void async_terminal_close_and_resolve(ant_t *js, ant_value_t state, ant_value_t value) {
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  js_set_slot_wb(js, state, SLOT_AUX, value);

  bool missing = false;
  ant_value_t result = async_iter_call_method(js, iter, "return", NULL, 0, &missing);
  if (missing) {
    js_resolve_promise(js, promise, value);
    return;
  }
  
  if (is_err(result)) {
    async_iter_reject(js, promise, result);
    return;
  }
  
  result = js_promise_adopt_thenable(js, result);
  if (vtype(result) == kTypePromise) {
    ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_close, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return;
  }

  js_resolve_promise(js, promise, value);
}

static void async_terminal_close_and_reject(ant_t *js, ant_value_t state, ant_value_t reason) {
  if (is_err(reason)) reason = js_take_thrown(js, reason);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  js_set_slot_wb(js, state, SLOT_AUX, reason);

  bool missing = false;
  ant_value_t result = async_iter_call_method(js, iter, "return", NULL, 0, &missing);
  if (missing) {
    async_iter_reject(js, promise, reason);
    return;
  }
  
  if (is_err(result)) {
    async_iter_reject(js, promise, result);
    return;
  }
  
  result = js_promise_adopt_thenable(js, result);
  if (vtype(result) == kTypePromise) {
    ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_close_reject, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return;
  }

  async_iter_reject(js, promise, reason);
}

static bool async_terminal_apply_callback_result(ant_t *js, ant_value_t state, ant_value_t result) {
  int mode = async_terminal_mode(state);

  if (mode == ASYNC_TERM_REDUCE) {
    js_set_slot_wb(js, state, SLOT_SET, result);
    async_terminal_state_t *st = async_terminal_state(state);
    if (st) st->has_acc = true;
    return true;
  }

  switch (mode) {
  case ASYNC_TERM_EVERY:
    if (!js_truthy(js, result)) {
      async_terminal_close_and_resolve(js, state, Ant_Value_False);
      return false;
    }
    return true;
  case ASYNC_TERM_SOME:
    if (js_truthy(js, result)) {
      async_terminal_close_and_resolve(js, state, Ant_Value_True);
      return false;
    }
    return true;
  case ASYNC_TERM_FIND:
    if (js_truthy(js, result)) {
      async_terminal_close_and_resolve(js, state, js_get_slot(state, SLOT_AUX));
      return false;
    }
    return true;
  default:
    return true;
  }
}

static bool async_terminal_handle_step(ant_t *js, ant_value_t state, ant_value_t step) {
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);

  if (!is_object_type(step)) {
    async_iter_reject(js, promise, js_mkerr_typed(js, JS_ERR_TYPE, "iterator result is not an object"));
    return false;
  }

  int mode = async_terminal_mode(state);
  ant_value_t done = js_getprop_fallback(js, step, "done");
  if (is_err(done)) {
    async_iter_reject(js, promise, done);
    return false;
  }

  if (js_truthy(js, done)) {
    switch (mode) {
    case ASYNC_TERM_EVERY: js_resolve_promise(js, promise, Ant_Value_True); break;
    case ASYNC_TERM_SOME: js_resolve_promise(js, promise, Ant_Value_False); break;
    
    case ASYNC_TERM_FIND: js_resolve_promise(js, promise, Ant_Value_Undefined);    break;
    case ASYNC_TERM_FOREACH: js_resolve_promise(js, promise, Ant_Value_Undefined); break;
    
    case ASYNC_TERM_REDUCE:
      if (!async_terminal_has_acc(state)) {
        async_iter_reject(js, promise, js_mkerr_typed(js, JS_ERR_TYPE, "reduce of empty iterator with no initial value"));
      } else js_resolve_promise(js, promise, js_get_slot(state, SLOT_SET));
      break;
    
    default:
      js_resolve_promise(js, promise, js_get_slot(state, SLOT_ENTRIES));
      break;
    }
    
    return false;
  }

  ant_value_t value = js_getprop_fallback(js, step, "value");
  if (is_err(value)) {
    async_iter_reject(js, promise, value);
    return false;
  }

  double index = async_terminal_index(state);
  async_terminal_state_t *st = async_terminal_state(state);
  if (st) st->index = index + 1;

  if (mode == ASYNC_TERM_TOARRAY) {
    js_arr_push(js, js_get_slot(state, SLOT_ENTRIES), value);
    return true;
  }

  ant_value_t fn = js_get_slot(state, SLOT_MAP);
  if (!is_callable(fn)) {
    async_iter_reject(js, promise, js_mkerr_typed(js, JS_ERR_TYPE, "callback is not callable"));
    return false;
  }

  if (mode == ASYNC_TERM_REDUCE) {
    if (!async_terminal_has_acc(state)) {
      js_set_slot_wb(js, state, SLOT_SET, value);
      if (st) st->has_acc = true;
      return true;
    }
    
    ant_value_t call_args[3] = { js_get_slot(state, SLOT_SET), value, Ant_Value_FromNumber(index) };
    ant_value_t next_acc = sv_vm_call(js->vm, js, fn, Ant_Value_Undefined, call_args, 3, NULL, Ant_Value_Undefined);
    if (is_err(next_acc)) {
      async_terminal_close_and_reject(js, state, next_acc);
      return false;
    }
    
    next_acc = js_promise_adopt_thenable(js, next_acc);
    if (vtype(next_acc) == kTypePromise) {
      ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_callback, state);
      ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_callback_reject, state);
      ant_value_t then_result = js_promise_then(js, next_acc, on_resolve, on_reject);
      
      if (is_err(then_result)) async_terminal_close_and_reject(js, state, then_result);
      else promise_mark_handled(then_result);
      
      return false;
    }
    
    return async_terminal_apply_callback_result(js, state, next_acc);
  }

  ant_value_t result = call_indexed_callback(js, fn, value, (double)index);
  if (is_err(result)) {
    async_terminal_close_and_reject(js, state, result);
    return false;
  }
  
  js_set_slot_wb(js, state, SLOT_AUX, value);
  result = js_promise_adopt_thenable(js, result);
  if (vtype(result) == kTypePromise) {
    ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_callback, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_callback_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    if (is_err(then_result)) async_terminal_close_and_reject(js, state, then_result);
    else promise_mark_handled(then_result);
    return false;
  }
  
  return async_terminal_apply_callback_result(js, state, result);
}

static ant_value_t async_terminal_on_step(ant_params_t) {
  ant_value_t state = js_func_data(call_func);
  ant_value_t step = nargs > 0 ? args[0] : Ant_Value_Undefined;
  if (async_terminal_handle_step(js, state, step)) return async_terminal_advance(js, state);
  return Ant_Value_Undefined;
}

static ant_value_t async_terminal_finish_callback(ant_t *js, ant_value_t state, ant_value_t result) {
  result = js_promise_adopt_thenable(js, result);
  if (vtype(result) == kTypePromise) {
    ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_callback, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_callback_reject, state);
    ant_value_t then_result = js_promise_then(js, result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_terminal_close_and_reject(js, state, then_result);
    else promise_mark_handled(then_result);
    
    return Ant_Value_Undefined;
  }

  if (async_terminal_apply_callback_result(js, state, result)) return async_terminal_advance(js, state);
  return Ant_Value_Undefined;
}

static ant_value_t async_terminal_advance(ant_t *js, ant_value_t state) {
for (;;) {
  ant_value_t iter = js_get_slot(state, SLOT_DATA);
  ant_value_t promise = js_get_slot(state, SLOT_CTOR);
  bool missing = false;
  ant_value_t next_result = async_iter_call_method(js, iter, "next", NULL, 0, &missing);
  
  if (missing) {
    async_iter_reject(js, promise, js_mkerr_typed(js, JS_ERR_TYPE, "object is not async iterable"));
    return Ant_Value_Undefined;
  }
  
  if (is_err(next_result)) {
    async_iter_reject(js, promise, next_result);
    return Ant_Value_Undefined;
  }
  
  next_result = js_promise_adopt_thenable(js, next_result);
  if (vtype(next_result) == kTypePromise) {
    ant_value_t on_resolve = js_heavy_mkfun(js, async_terminal_on_step, state);
    ant_value_t on_reject = js_heavy_mkfun(js, async_terminal_on_reject, state);
    ant_value_t then_result = js_promise_then(js, next_result, on_resolve, on_reject);
    
    if (is_err(then_result)) async_iter_reject(js, promise, then_result);
    else promise_mark_handled(then_result);
    
    return Ant_Value_Undefined;
  }
  
  if (!async_terminal_handle_step(js, state, next_result)) return Ant_Value_Undefined;
}}

static ant_value_t async_iter_terminal(ant_native_params_t, ant_value_t call_this, int mode) {
  if (mode != ASYNC_TERM_TOARRAY && (nargs < 1 || !is_callable(args[0])))
    return js_mkerr_typed(js, JS_ERR_TYPE, "AsyncIterator helper requires a callable");

  ant_value_t iter = get_async_source_iter(js, call_this);
  if (is_err(iter)) return rejected_promise(js, iter);

  ant_value_t promise = js_mkpromise(js);
  ant_value_t state = Ant_Object_CreateBare(js);
  async_terminal_state_t *st = calloc(1, sizeof(*st));
  
  if (!st) {
    async_iter_reject(js, promise, Ant_Error_CreateOutOfMemory(js));
    return promise;
  }
  
  st->mode = mode;
  st->index = 0;
  st->has_acc = (mode == ASYNC_TERM_REDUCE && nargs > 1);
  
  js_set_native(state, st, ASYNC_TERMINAL_STATE_TAG);
  js_set_finalizer(state, async_terminal_state_finalize);

  js_set_slot_wb(js, state, SLOT_DATA, iter);
  js_set_slot_wb(js, state, SLOT_CTOR, promise);
  js_set_slot_wb(js, state, SLOT_MAP, mode == ASYNC_TERM_TOARRAY ? Ant_Value_Undefined : args[0]);
  js_set_slot_wb(js, state, SLOT_ENTRIES, Ant_Array_Create(js));
  js_set_slot_wb(js, state, SLOT_SET, (mode == ASYNC_TERM_REDUCE && nargs > 1) ? args[1] : Ant_Value_Undefined);
  js_set_slot(state, SLOT_AUX, Ant_Value_Undefined);

  async_terminal_advance(js, state);
  return promise;
}

static ant_value_t async_iter_every(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_EVERY);
}

static ant_value_t async_iter_some(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_SOME);
}

static ant_value_t async_iter_find(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_FIND);
}

static ant_value_t async_iter_forEach(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_FOREACH);
}

static ant_value_t async_iter_reduce(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_REDUCE);
}

static ant_value_t async_iter_toArray(ant_params_t) {
  return async_iter_terminal(js, args, nargs, call_this, ASYNC_TERM_TOARRAY);
}

static ant_value_t iterator_tag_get(ant_params_t) {
  return Ant_String_FromLiteral(js, "Iterator");
}

static ant_value_t iter_dispose(ant_params_t) {
  ant_value_t return_fn = iterator_get_method(js, call_this, "return", 6);
  
  if (is_err(return_fn)) return return_fn;
  if (is_undefined(return_fn) || is_null(return_fn)) return Ant_Value_Undefined;
  if (!is_callable(return_fn)) return js_mkerr_typed(js, JS_ERR_TYPE, "iterator return is not callable");
  
  ant_value_t result = sv_vm_call(js->vm, js, return_fn, call_this, NULL, 0, NULL, Ant_Value_Undefined);
  return is_err(result) ? result : Ant_Value_Undefined;
}

static ant_value_t async_iter_dispose_done(ant_params_t) {
  return Ant_Value_Undefined;
}

static ant_value_t async_iter_async_dispose(ant_params_t) {
  GC_ROOT_SCOPE(root_mark, js);
  GC_ROOT_PIN(js, call_this);
  
  ant_value_t out;
  ant_value_t return_fn = iterator_get_method(js, call_this, "return", 6);
  GC_ROOT_PIN(js, return_fn);
  
  if (is_err(return_fn)) out = rejected_promise(js, return_fn);
  else if (is_undefined(return_fn) || is_null(return_fn)) out = fulfilled_promise(js, Ant_Value_Undefined);
  else if (!is_callable(return_fn)) out = rejected_promise(js, js_mkerr_typed(js, JS_ERR_TYPE, "iterator return is not callable"));
  else {
    ant_value_t result = sv_vm_call(js->vm, js, return_fn, call_this, NULL, 0, NULL, Ant_Value_Undefined);
    if (!is_err(result)) result = js_promise_assimilate_awaitable(js, result);
    out = is_err(result) ? rejected_promise(js, result) : js_promise_then(js, result, Ant_Function_Create(async_iter_dispose_done), Ant_Value_Undefined);
  }
  
  return out;
}

static ant_value_t async_iterator_tag_get(ant_params_t) {
  return Ant_String_FromLiteral(js, "AsyncIterator");
}

static ant_value_t iterator_tag_set(ant_params_t) {
  if (call_this == js->sym.async_iterator_proto) return js_mkerr_typed(js, JS_ERR_TYPE, "cannot set iterator prototype tag");
  return js_set_ignoring_prototype(js, call_this, js->sym.iterator_proto, js->sym.toStringTag_sym, nargs > 0 ? args[0] : Ant_Value_Undefined);
}

static ant_value_t iterator_constructor_get(ant_params_t) {
  return js->builtins.iterator_ctor;
}

static ant_value_t iterator_constructor_set(ant_params_t) {
  ant_value_t key = js_mkstr(js, "constructor", 11);
  return js_set_ignoring_prototype(js, call_this, js->sym.iterator_proto, key, nargs > 0 ? args[0] : Ant_Value_Undefined);
}

void init_iterator_module(ant_t *js) {
  ant_value_t iter_proto = get_iterator_prototype(js);
  
  js_iter_register_advance(js, get_array_iterator_prototype(js), advance_array);
  js_iter_register_advance(js, get_string_iterator_prototype(js), advance_string);
  
  bool string_iteration_intact = ant_protector_intact(js, ANT_PROTECTOR_STRING_ITERATION);
  defmethod_sym(js, js->sym.string_proto, js->sym.iterator_sym, Ant_Function_Create(string_iterator));
  if (string_iteration_intact) ant_protector_rearm(js, ANT_PROTECTOR_STRING_ITERATION);
  
  js->builtins.wrap_iter_proto = Ant_Object_CreateBare(js);
  js_set_proto_init(js->builtins.wrap_iter_proto, iter_proto);
  defmethod(js, js->builtins.wrap_iter_proto, "next", 4, Ant_Function_Create(wrap_iter_next));
  defmethod(js, js->builtins.wrap_iter_proto, "return", 6, Ant_Function_Create(wrap_iter_return));
  js_set_tostringtag(js, js->builtins.wrap_iter_proto, js_mkstr(js, "Iterator Helper", 15));

  js->builtins.wrap_valid_iter_proto = Ant_Object_CreateBare(js);
  js_set_proto_init(js->builtins.wrap_valid_iter_proto, iter_proto);
  defmethod(js, js->builtins.wrap_valid_iter_proto, "next", 4, Ant_Function_Create(wrap_valid_next));
  defmethod(js, js->builtins.wrap_valid_iter_proto, "return", 6, Ant_Function_Create(wrap_valid_return));

  defmethod(js, iter_proto, "map", 3,     Ant_Function_CreateWithArity(iter_map, 1));
  defmethod(js, iter_proto, "filter", 6,  Ant_Function_CreateWithArity(iter_filter, 1));
  defmethod(js, iter_proto, "take", 4,    Ant_Function_CreateWithArity(iter_take, 1));
  defmethod(js, iter_proto, "drop", 4,    Ant_Function_CreateWithArity(iter_drop, 1));
  defmethod(js, iter_proto, "flatMap", 7, Ant_Function_CreateWithArity(iter_flatMap, 1));
  defmethod(js, iter_proto, "every", 5,   Ant_Function_CreateWithArity(iter_every, 1));
  defmethod(js, iter_proto, "some", 4,    Ant_Function_CreateWithArity(iter_some, 1));
  defmethod(js, iter_proto, "find", 4,    Ant_Function_CreateWithArity(iter_find, 1));
  defmethod(js, iter_proto, "forEach", 7, Ant_Function_CreateWithArity(iter_forEach, 1));
  defmethod(js, iter_proto, "reduce", 6,  Ant_Function_CreateWithArity(iter_reduce, 1));
  defmethod(js, iter_proto, "toArray", 7, Ant_Function_Create(iter_toArray));
  defmethod(js, iter_proto, "chunks", 6,  Ant_Function_CreateWithArity(iter_chunks, 1));
  defmethod(js, iter_proto, "windows", 7, Ant_Function_CreateWithArity(iter_windows, 1));
  defmethod(js, iter_proto, "includes", 8, Ant_Function_CreateWithArity(iter_includes, 1));
  defmethod(js, iter_proto, "join", 4,    Ant_Function_CreateWithArity(iter_join, 1));
  
  js_set_sym_getter_desc(js, iter_proto, js->sym.toStringTag_sym, Ant_Function_Create(iterator_tag_get), JS_DESC_C);
  static const ant_cfunc_meta_t dispose_meta = { iter_dispose, "[Symbol.dispose]", 0, 0 };
  
  defmethod_sym(js, iter_proto, js->sym.dispose_sym, js_mkfun_meta(&dispose_meta));
  js_set_sym_setter_desc(js, iter_proto, js->sym.toStringTag_sym, Ant_Function_Create(iterator_tag_set), JS_DESC_C);

  ant_value_t ctor_obj = Ant_Object_CreateBare(js);
  js_set_slot(ctor_obj, SLOT_CFUNC, Ant_Function_Create(iter_ctor));
  js_setprop_readonly_nonconfigurable(js, ctor_obj, "prototype", 9, iter_proto);
  js_set_function_name(js, ctor_obj, "Iterator", sizeof("Iterator") - 1);
  
  ant_value_t ctor = js_obj_to_func(js, ctor_obj);
  defmethod(js, ctor, "from", 4, Ant_Function_CreateWithArity(iter_from, 1));
  defmethod(js, ctor, "concat", 6, Ant_Function_Create(iter_concat));
  defmethod(js, ctor, "zip", 3, Ant_Function_CreateWithArity(iter_zip, 1));
  defmethod(js, ctor, "zipKeyed", 8, Ant_Function_CreateWithArity(iter_zipKeyed, 1));
  
  js->builtins.iterator_ctor = ctor;
  js_set_accessor_desc(
    js, iter_proto, "constructor", 11,
    Ant_Function_Create(iterator_constructor_get), Ant_Function_Create(iterator_constructor_set), JS_DESC_C
  );
  js_set_global_builtin(js, "Iterator", ctor);

  ant_value_t async_iter_proto = Ant_Object_CreateBare(js);
  js->sym.async_iterator_proto = async_iter_proto;
  js_set_proto_init(async_iter_proto, js->sym.object_proto);
  
  static const ant_cfunc_meta_t async_iterator_meta = { js_return_this, "[Symbol.asyncIterator]", 0, 0 };
  mkprop(
    js, async_iter_proto, js->sym.asyncIterator_sym, 
    js_mkfun_meta(&async_iterator_meta), ANT_PROP_ATTR_WRITABLE | ANT_PROP_ATTR_CONFIGURABLE);
  
  js_set_sym_getter_desc(js, async_iter_proto, js->sym.toStringTag_sym, Ant_Function_Create(async_iterator_tag_get), JS_DESC_C);
  static const ant_cfunc_meta_t async_dispose_meta = { async_iter_async_dispose, "[Symbol.asyncDispose]", 0, 0 };
  
  defmethod_sym(js, async_iter_proto, js->sym.asyncDispose_sym, js_mkfun_meta(&async_dispose_meta));
  js_set_sym_setter_desc(js, async_iter_proto, js->sym.toStringTag_sym, Ant_Function_Create(iterator_tag_set), JS_DESC_C);

  ant_value_t async_ctor_obj = Ant_Object_CreateBare(js);
  js_set_slot(async_ctor_obj, SLOT_CFUNC, Ant_Function_Create(async_iter_ctor));
  js_setprop_readonly_nonconfigurable(js, async_ctor_obj, "prototype", 9, async_iter_proto);
  js_set_function_name(js, async_ctor_obj, "AsyncIterator", sizeof("AsyncIterator") - 1);
  
  ant_value_t async_ctor = js_obj_to_func(js, async_ctor_obj);
  defhidden(js, async_iter_proto, "constructor", 11, async_ctor);
  js_set_global_builtin(js, "AsyncIterator", async_ctor);

  js->builtins.async_wrap_iter_proto = Ant_Object_CreateBare(js);
  js_set_proto_init(js->builtins.async_wrap_iter_proto, async_iter_proto);
  defmethod(js, js->builtins.async_wrap_iter_proto, "next", 4, Ant_Function_Create(async_wrap_next));
  defmethod(js, js->builtins.async_wrap_iter_proto, "return", 6, Ant_Function_Create(async_wrap_return));
  defmethod(js, js->builtins.async_wrap_iter_proto, "throw", 5, Ant_Function_Create(async_wrap_throw));
  js_set_tostringtag(js, js->builtins.async_wrap_iter_proto, js_mkstr(js, "Async Iterator Helper", 21));

  js->builtins.async_wrap_valid_iter_proto = Ant_Object_CreateBare(js);
  js_set_proto_init(js->builtins.async_wrap_valid_iter_proto, async_iter_proto);
  defmethod(js, js->builtins.async_wrap_valid_iter_proto, "next", 4, Ant_Function_Create(async_wrap_next));
  defmethod(js, js->builtins.async_wrap_valid_iter_proto, "return", 6, Ant_Function_Create(async_wrap_return));
  defmethod(js, js->builtins.async_wrap_valid_iter_proto, "throw", 5, Ant_Function_Create(async_wrap_throw));

  defmethod(js, async_ctor, "from", 4, Ant_Function_Create(async_iter_from));
  defmethod(js, async_iter_proto, "map", 3, Ant_Function_Create(async_iter_map));
  defmethod(js, async_iter_proto, "filter", 6, Ant_Function_Create(async_iter_filter));
  defmethod(js, async_iter_proto, "take", 4, Ant_Function_Create(async_iter_take));
  defmethod(js, async_iter_proto, "drop", 4, Ant_Function_Create(async_iter_drop));
  defmethod(js, async_iter_proto, "flatMap", 7, Ant_Function_Create(async_iter_flatMap));
  defmethod(js, async_iter_proto, "every", 5, Ant_Function_Create(async_iter_every));
  defmethod(js, async_iter_proto, "some", 4, Ant_Function_Create(async_iter_some));
  defmethod(js, async_iter_proto, "find", 4, Ant_Function_Create(async_iter_find));
  defmethod(js, async_iter_proto, "forEach", 7, Ant_Function_Create(async_iter_forEach));
  defmethod(js, async_iter_proto, "reduce", 6, Ant_Function_Create(async_iter_reduce));
  defmethod(js, async_iter_proto, "toArray", 7, Ant_Function_Create(async_iter_toArray));
}

ant_value_t iter_foreach_method(ant_t *js, ant_value_t iterable, ant_value_t iter_method, iter_callback_t cb, void *ctx) {
  if (!is_callable(iter_method)) return js_mkerr_typed(js, JS_ERR_TYPE, "not iterable");
  
  GC_ROOT_SCOPE(root_mark, js);
  iterator_t it;
  
  if (!js_iter_open_method(js, iterable, iter_method, &it)) return Ant_Exception_Current(js);
  
  GC_ROOT_PIN(js, it.iterator);
  GC_ROOT_PIN(js, it.next_fn);
  
  ant_value_t out = Ant_Value_Undefined;
  GC_ROOT_PIN(js, out);
  
  for (;;) {
    ant_value_t value = Ant_Value_Undefined;
    if (!js_iter_next(js, &it, &value)) {
      if (Ant_Exception_Pending(js)) out = Ant_Exception_Current(js);
      break;
    }
    
    iter_action_t action = cb(js, value, ctx, &out);
    if (action == ITER_CONTINUE) continue;
    if (action == ITER_ERROR && is_err(out) && !Ant_Exception_Pending(js)) Ant_Exception_Set(js, out);
    
    js_iter_close(js, &it);
    if (Ant_Exception_Pending(js)) out = Ant_Exception_Current(js);
    break;
  }
  
  return out;
}

ant_value_t iter_foreach(ant_t *js, ant_value_t iterable, iter_callback_t cb, void *ctx) {
  if (vtype(js->sym.iterator_sym) != kTypeSymbol) return js_mkerr_typed(js, JS_ERR_TYPE, "not iterable");
  ant_value_t iter_method = vtype(iterable) == kTypeArray && js_array_iteration_default(js, iterable)
    ? js->sym.array_values_fn
    : js_get_sym(js, iterable, js->sym.iterator_sym);
  if (is_err(iter_method)) return iter_method;
  return iter_foreach_method(js, iterable, iter_method, cb, ctx);
}

ant_value_t js_iter_foreach(ant_t *js, ant_value_t iterable, iter_callback_t cb, void *ctx) {
  return iter_foreach(js, iterable, cb, ctx);
}

typedef struct {
  js_iter_fn callback;
  void *udata;
} js_iter_ctx_t;

static iter_action_t js_iter_cb(ant_t *js, ant_value_t value, void *ctx, ant_value_t *out) {
  js_iter_ctx_t *ictx = (js_iter_ctx_t *)ctx;
  return ictx->callback(js, value, ictx->udata) ? ITER_CONTINUE : ITER_BREAK;
}

bool js_iter(ant_t *js, ant_value_t iterable, js_iter_fn callback, void *udata) {
  js_iter_ctx_t ctx = { .callback = callback, .udata = udata };
  ant_value_t result = iter_foreach(js, iterable, js_iter_cb, &ctx);
  return !is_err(result);
}
