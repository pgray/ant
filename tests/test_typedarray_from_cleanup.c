// meson test -C build typedarray-from-cleanup
#include "modules/iterator.h"
#include "cfunc.h"
#include "internal.h"
#include "gc/roots.h"
#include <assert.h>
#include <stdlib.h>

static unsigned root_calls, fail_root_at;

static bool FailingTempRootPush(gc_temp_root_scope_t *scope, ant_value_t value) {
  if (++root_calls == fail_root_at) return false;
  return gc_temp_root_push(scope, value);
}

// Inject failures only in this module's calls, without runtime test hooks.
#define gc_temp_root_push FailingTempRootPush
#include "../src/modules/buffer/typedarray.c"
#undef gc_temp_root_push

static ant_value_t iterator, original_reason, close_reason;
static unsigned next_calls, close_calls, item_limit;
static bool fail_next, fail_close;

static ant_value_t IteratorSelf(ant_params_t) { return call_this; }

static ant_value_t IteratorNext(ant_params_t) {
  if (fail_next) return js_throw(js, original_reason);
  unsigned index = next_calls++;
  return js_iter_result(js, index < item_limit, Ant_Value_FromNumber(index));
}

static ant_value_t IteratorReturn(ant_params_t) {
  close_calls++;
  assert(call_this == iterator);
  assert(!Ant_Exception_Pending(js));
  gc_run_minor(js);
  gc_run(js);
  return fail_close ? js_throw(js, close_reason) : Ant_Object_CreateBare(js);
}

static ant_value_t ThrowingMapper(ant_params_t) {
  return js_throw(js, original_reason);
}

enum { MAPPER, FIRST_ROOT, LATER_ROOT, NEXT, NORMAL };

static void CheckCleanup(ant_t *js, int failure, int close_kind) {
  next_calls = close_calls = root_calls = 0;
  item_limit = 2;
  fail_next = failure == NEXT;
  fail_close = close_kind != 0;
  if (close_kind == 2) {
    js_set_getter_desc(js, iterator, "return", 6, Ant_Function_Create(IteratorReturn), JS_DESC_C);
  } else {
    js_delete_prop(js, iterator, "return", 6);
    js_set(js, iterator, "return", Ant_Function_Create(IteratorReturn));
  }

  fail_root_at = failure == FIRST_ROOT ? 1 : failure == LATER_ROOT ? 2 : 0;
  gc_temp_root_scope_t *previous_roots = js->temp_roots;
  ant_value_t args[] = { iterator, Ant_Function_Create(ThrowingMapper) };
  ant_value_t ctor = js_get(js, js->global, "Uint8Array");
  ant_value_t result = js_typedarray_from(js, args, failure == MAPPER ? 2 : 1, ctor);
  assert(js->temp_roots == previous_roots);

  // the mapper runs after the iterator is done, so only a failed collection closes it
  bool closes = failure == FIRST_ROOT || failure == LATER_ROOT;
  assert(close_calls == (closes ? 1 : 0));
  assert(next_calls == (failure == NEXT ? 0 : closes ? fail_root_at : item_limit + 1));
  fail_root_at = 0;

  if (failure == NORMAL) {
    assert(!is_err(result) && !Ant_Exception_Pending(js));
    TypedArrayData *data = buffer_get_typedarray_data(result);
    assert(data && data->length == 2 && data->buffer->data[0] == 0 && data->buffer->data[1] == 1);
  } else {
    assert(is_err(result) && Ant_Exception_Peek(js) == result);
    ant_value_t reason = js_take_thrown(js, result);
    if (failure == MAPPER || failure == NEXT) assert(reason == original_reason);
    else {
      ant_value_t message = js_get(js, reason, "message");
      assert(vtype(message) == kTypeString && strcmp(js_getstr(js, message, NULL), "Memory allocation failed") == 0);
    }
    assert(!Ant_Exception_Pending(js));
  }
}

int main(void) {
  ant_t *js = Ant_Create(nullptr);
  assert(js);
  init_symbol_module(js);
  init_intrinsic_symbols(js);
  init_iterator_module(js);
  init_buffer_module(js);
  GC_ROOT_SAVE(mark, js);
  iterator = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, iterator);
  original_reason = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, original_reason);
  close_reason = Ant_Value_Null;
  js_set_sym(js, iterator, js->sym.iterator_sym, Ant_Function_Create(IteratorSelf));
  js_set(js, iterator, "next", Ant_Function_Create(IteratorNext));
  js_setstackbase(js, NULL);

  for (int close_kind = 0; close_kind < 3; close_kind++) {
    for (int failure = MAPPER; failure <= NORMAL; failure++)
      CheckCleanup(js, failure, close_kind);
  }

  GC_ROOT_RESTORE(js, mark);
  Ant_Destroy(js);
  puts("PASS TypedArray.from closes only on abrupt completions and preserves them");
}
