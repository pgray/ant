#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <math.h>
#include <uv.h>

#include "ant.h"
#include "cfunc.h"
#include "errors.h"
#include "internal.h"
#include "interrupt.h"

#include "gc/modules.h"
#include "gc/roots.h"
#include "index.h"
#include "modules/bigint.h"
#include "modules/buffer.h"
#include "modules/atomics.h"
#include "buffer/buffer_internal.h"

typedef enum {
  WAITER_WAITING = 0,
  WAITER_NOTIFIED,
  WAITER_TIMED_OUT,
} waiter_state_t;

// One FIFO list holds the waiters of every agent, blocked threads and
// waitAsync promises alike, so that notify wakes them in the order they came.
// waiters_lock is the critical section of all waiter lists.
typedef struct Waiter {
  ant_t *js;
  const void *address;
  // Set once, under waiters_lock. A settled waiter stays linked until its owner
  // has seen the state, but notify no longer counts it.
  waiter_state_t state;
  bool is_async;
  struct Waiter *next;
  struct Waiter *prev;
} Waiter;

typedef struct {
  Waiter waiter;
  pthread_cond_t cond;
} SyncWaiter;

typedef struct {
  Waiter waiter;
  ant_value_t promise;
  ArrayBufferData *buffer;
  uv_timer_t timer;
  uv_async_t async;
  bool timer_initialized;
  bool async_initialized;
  uint8_t pending_handles;
} AsyncWaitEntry;

static Waiter *waiters_head = NULL;
static Waiter *waiters_tail = NULL;
static pthread_mutex_t waiters_lock = PTHREAD_MUTEX_INITIALIZER;

static void waiter_add_locked(Waiter *waiter) {
  waiter->next = NULL;
  waiter->prev = waiters_tail;
  if (waiters_tail) waiters_tail->next = waiter;
  else waiters_head = waiter;
  waiters_tail = waiter;
}

static void waiter_remove_locked(Waiter *waiter) {
  if (waiter->prev) waiter->prev->next = waiter->next;
  else waiters_head = waiter->next;
  if (waiter->next) waiter->next->prev = waiter->prev;
  else waiters_tail = waiter->prev;
  waiter->next = NULL;
  waiter->prev = NULL;
}

static bool waiter_settle_locked(Waiter *waiter, waiter_state_t state) {
  if (waiter->state != WAITER_WAITING) return false;
  waiter->state = state;
  if (waiter->is_async) uv_async_send(&((AsyncWaitEntry *)waiter)->async);
  else pthread_cond_signal(&((SyncWaiter *)waiter)->cond);
  return true;
}

static void async_waiter_release_buffer(AsyncWaitEntry *entry) {
  if (!entry || !entry->buffer) return;
  free_array_buffer_data(entry->waiter.js, entry->buffer);
  entry->buffer = NULL;
}

static void async_waiter_release_handle(AsyncWaitEntry *entry) {
  if (!entry) return;
  if (entry->pending_handles > 0) entry->pending_handles--;
  if (entry->pending_handles == 0) {
    async_waiter_release_buffer(entry);
    free(entry);
  }
}

static void async_waiter_close_cb(uv_handle_t *handle) {
  AsyncWaitEntry *entry = handle ? handle->data : NULL;
  async_waiter_release_handle(entry);
}

static void async_waiter_close_handles(AsyncWaitEntry *entry) {
  bool closed = false;

  if (entry->timer_initialized && !uv_is_closing((uv_handle_t *)&entry->timer)) {
    uv_timer_stop(&entry->timer);
    uv_close((uv_handle_t *)&entry->timer, async_waiter_close_cb);
    entry->timer_initialized = false;
    closed = true;
  }

  if (entry->async_initialized && !uv_is_closing((uv_handle_t *)&entry->async)) {
    uv_close((uv_handle_t *)&entry->async, async_waiter_close_cb);
    entry->async_initialized = false;
    closed = true;
  }

  if (!closed) {
    async_waiter_release_buffer(entry);
    free(entry);
  }
}

static void async_waiter_async_cb(uv_async_t *handle) {
  AsyncWaitEntry *entry = handle ? handle->data : NULL;
  if (!entry || !entry->waiter.js) return;
  ant_t *js = entry->waiter.js;

  pthread_mutex_lock(&waiters_lock);
  waiter_state_t state = entry->waiter.state;
  pthread_mutex_unlock(&waiters_lock);
  if (state == WAITER_WAITING) return;

  // the entry is still linked here, which is what keeps its promise marked
  const char *result = state == WAITER_NOTIFIED ? "ok" : "timed-out";
  js_resolve_promise(js, entry->promise, js_mkstr(js, result, strlen(result)));
  if (state == WAITER_TIMED_OUT) js_maybe_drain_microtasks_after_async_settle(js);

  pthread_mutex_lock(&waiters_lock);
  waiter_remove_locked(&entry->waiter);
  pthread_mutex_unlock(&waiters_lock);

  async_waiter_close_handles(entry);
}

static void async_waiter_timeout_cb(uv_timer_t *timer) {
  AsyncWaitEntry *entry = timer ? timer->data : NULL;
  if (!entry || !entry->waiter.js) return;

  pthread_mutex_lock(&waiters_lock);
  waiter_settle_locked(&entry->waiter, WAITER_TIMED_OUT);
  pthread_mutex_unlock(&waiters_lock);
}

static double waiters_notify(const void *address, double count) {
  double notified = 0;

  pthread_mutex_lock(&waiters_lock);
  for (Waiter *waiter = waiters_head; waiter && notified < count; waiter = waiter->next)
    if (waiter->address == address && waiter_settle_locked(waiter, WAITER_NOTIFIED)) notified++;
  pthread_mutex_unlock(&waiters_lock);

  return notified;
}

void atomics_wake_isolate(ant_t *js) {
  pthread_mutex_lock(&waiters_lock);
  for (Waiter *waiter = waiters_head; waiter; waiter = waiter->next)
    if (waiter->js == js && !waiter->is_async) pthread_cond_signal(&((SyncWaiter *)waiter)->cond);
  pthread_mutex_unlock(&waiters_lock);
}

void cleanup_atomics_module(ant_t *js) {
  if (!js) return;
  Waiter *removed = NULL;

  pthread_mutex_lock(&waiters_lock);
  for (Waiter *current = waiters_head, *next; current; current = next) {
    next = current->next;
    if (current->js != js || !current->is_async) continue;
    waiter_remove_locked(current);
    current->next = removed;
    removed = current;
  }
  pthread_mutex_unlock(&waiters_lock);

  while (removed) {
    AsyncWaitEntry *entry = (AsyncWaitEntry *)removed;
    removed = removed->next;
    entry->waiter.next = NULL;
    entry->promise = Ant_Value_Undefined;
    async_waiter_release_buffer(entry);
    entry->waiter.js = NULL;
    async_waiter_close_handles(entry);
  }
}

static bool get_atomic_array_data(ant_t *js, ant_value_t this_val, TypedArrayData **out_data, uint8_t **out_ptr) {
  TypedArrayData *ta_data = buffer_get_typedarray_data(this_val);
  size_t len;
  
  *out_data = ta_data;
  return Ant_Buffer_GetViewBytes(ta_data, out_ptr, &len);
}

typedef enum {
#define ATOMICS_OP(name, op, arity) ATOMICS_##op,
#include "atomics/ops.h"
} atomics_op_t;

typedef enum {
  ATOMICS_KIND_NONE = 0,
  ATOMICS_KIND_INT,
  ATOMICS_KIND_BIGINT,
} atomics_kind_t;

#define ATOMICS_APPLY(name, ctype, result_t)                                                \
  static inline result_t atomics_apply_##name(                                              \
    uint8_t *ptr, size_t index, atomics_op_t op, uint64_t value, uint64_t replacement       \
  ) {                                                                                       \
    _Atomic ctype *slot = (_Atomic ctype *)ptr + index;                                     \
    ctype expected = (ctype)value;                                                          \
    switch (op) {                                                                           \
      case ATOMICS_ADD:      return (result_t)atomic_fetch_add(slot, (ctype)value);         \
      case ATOMICS_AND:      return (result_t)atomic_fetch_and(slot, (ctype)value);         \
      case ATOMICS_EXCHANGE: return (result_t)atomic_exchange(slot, (ctype)value);          \
      case ATOMICS_LOAD:     return (result_t)atomic_load(slot);                            \
      case ATOMICS_OR:       return (result_t)atomic_fetch_or(slot, (ctype)value);          \
      case ATOMICS_STORE:    atomic_store(slot, (ctype)value); return 0;                    \
      case ATOMICS_SUB:      return (result_t)atomic_fetch_sub(slot, (ctype)value);         \
      case ATOMICS_XOR:      return (result_t)atomic_fetch_xor(slot, (ctype)value);         \
      case ATOMICS_COMPARE_EXCHANGE:                                                        \
        atomic_compare_exchange_strong(slot, &expected, (ctype)replacement);                \
        return (result_t)expected;                                                          \
    }                                                                                       \
    return 0;                                                                               \
  }

#define ATOMICS_APPLY_INT(name, ctype)    ATOMICS_APPLY(name, ctype, double)
#define ATOMICS_APPLY_FLOAT(name, ctype)
#define ATOMICS_APPLY_BIGINT(name, ctype) ATOMICS_APPLY(name, ctype, ctype)
#define BUFFER_TYPED_ARRAY(name, ctor, ctype, kind, load, store) ATOMICS_APPLY_##kind(name, ctype)

#include "buffer/typed_arrays.h"

#undef ATOMICS_APPLY
#undef ATOMICS_APPLY_INT
#undef ATOMICS_APPLY_FLOAT
#undef ATOMICS_APPLY_BIGINT

static inline int32_t atomics_int32(double value) {
#ifdef __ARM_FEATURE_JCVT
  return __builtin_arm_jcvt(value);
#else
  return value >= INT32_MIN && value <= INT32_MAX ? (int32_t)value : js_to_int32(value);
#endif
}

static inline double atomics_integer(double value) {
  return isnan(value) ? 0 : trunc(value) + 0.0;
}

static inline atomics_kind_t atomics_kind(TypedArrayType type) {
  static const uint8_t kinds[] = {
    #define ATOMICS_KIND_OF_INT    ATOMICS_KIND_INT
    #define ATOMICS_KIND_OF_FLOAT  ATOMICS_KIND_NONE
    #define ATOMICS_KIND_OF_BIGINT ATOMICS_KIND_BIGINT
    #define BUFFER_TYPED_ARRAY(name, ctor, ctype, kind, ...) ATOMICS_KIND_OF_##kind,
    #include "buffer/typed_arrays.h"
    #undef ATOMICS_KIND_OF_INT
    #undef ATOMICS_KIND_OF_FLOAT
    #undef ATOMICS_KIND_OF_BIGINT
  };

  if (type >= TYPED_ARRAY_COUNT || type == TYPED_ARRAY_UINT8_CLAMPED) return ATOMICS_KIND_NONE;
  return (atomics_kind_t)kinds[type];
}

static inline __attribute__((always_inline)) ant_value_t atomics_dispatch(
  ant_t *js, TypedArrayType type, uint8_t *ptr, size_t index, atomics_op_t op, uint64_t operand, uint64_t swap
) {
  switch (type) {
    #define ATOMICS_CASE_INT(name, ctype, load) case TYPED_ARRAY_##name: \
      return Ant_Value_FromNumber(atomics_apply_##name(ptr, index, op, operand, swap));
    #define ATOMICS_CASE_FLOAT(name, ctype, load)
    #define ATOMICS_CASE_BIGINT(name, ctype, load) case TYPED_ARRAY_##name: { \
      ctype result = atomics_apply_##name(ptr, index, op, operand, swap);    \
      return op == ATOMICS_STORE ? Ant_Value_Undefined : load(js, result);          \
    }
    #define BUFFER_TYPED_ARRAY(name, ctor, ctype, kind, load, store) ATOMICS_CASE_##kind(name, ctype, load)
    #include "buffer/typed_arrays.h"
    #undef ATOMICS_CASE_INT
    #undef ATOMICS_CASE_FLOAT
    #undef ATOMICS_CASE_BIGINT
    default: return Ant_Value_Undefined;
  }
}

typedef enum {
  ATOMICS_ANY_INTEGER,
  ATOMICS_WAITABLE,
  ATOMICS_WAITABLE_SHARED,
} atomics_target_t;

static ant_value_t atomics_validate(ant_native_params_t, atomics_target_t target, TypedArrayData **out, size_t *index) {
  TypedArrayData *ta = buffer_get_typedarray_data(nargs > 0 ? args[0] : Ant_Value_Undefined);

  if (!ta) return js_mkerr_typed(js, JS_ERR_TYPE, "Argument is not a typed array");
  if (!atomics_kind(ta->type)) return js_mkerr_typed(js, JS_ERR_TYPE, "Atomics operations require an integer typed array");
  if (target != ATOMICS_ANY_INTEGER && ta->type != TYPED_ARRAY_INT32 && ta->type != TYPED_ARRAY_BIGINT64)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Atomics operation requires an Int32Array or a BigInt64Array");
  if (!typedarray_view_live(ta)) return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot perform Atomics operation on a detached ArrayBuffer");
  if (target == ATOMICS_WAITABLE_SHARED && !ta->backing->is_shared)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Atomics.wait requires a shared typed array");

  size_t length = ta->length;
  ant_value_t result = js_to_index_fast(js, nargs > 1 ? args[1] : Ant_Value_Undefined, index);
  if (is_err(result)) return result;
  if (*index >= length) return js_mkerr_typed(js, JS_ERR_RANGE, "Invalid atomic access index");

  *out = ta;
  return Ant_Value_Undefined;
}

static ant_value_t atomics_coerce(ant_t *js, const TypedArrayData *ta, ant_value_t value, uint64_t *bits) {
  if (atomics_kind(ta->type) == ATOMICS_KIND_BIGINT) {
    value = bigint_to_bigint(js, value);
    if (is_err(value)) return value;
    if (!bigint_to_uint64_wrapping(js, value, bits)) return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot convert to BigInt");
    return value;
  }

  if (is_object_type(value) || vtype(value) == kTypeBuiltin) {
    value = js_to_primitive(js, value, 2);
    if (is_err(value)) return value;
  }
  
  if (vtype(value) == kTypeBigInt) 
    return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot convert a BigInt value to a number");

  double number = vtype(value) == kTypeNumber ? Ant_Value_AsNumberUnchecked(value) : js_to_number(js, value);
  if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
  
  number = atomics_integer(number);
  *bits = (uint32_t)atomics_int32(number);
  
  return Ant_Value_FromNumber(number);
}

static ant_value_t atomics_bytes(ant_t *js, const TypedArrayData *ta, size_t index, uint8_t **out) {
  size_t byte_length;
  if (!Ant_Buffer_GetViewBytes(ta, out, &byte_length))
    return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot perform Atomics operation on a detached ArrayBuffer");
  if (index >= ta->length) return js_mkerr_typed(js, JS_ERR_RANGE, "Invalid atomic access index");
  return Ant_Value_Undefined;
}

static __attribute__((noinline, cold)) 
ant_value_t atomics_run_slow(ant_native_params_t, atomics_op_t op, int arity) {
  TypedArrayData *ta;
  size_t index;
  
  uint64_t operand = 0, swap = 0;
  uint8_t *ptr;

  ant_value_t value = atomics_validate(js, args, nargs, ATOMICS_ANY_INTEGER, &ta, &index);
  if (is_err(value)) return value;

  if (arity > 2) {
    value = atomics_coerce(js, ta, nargs > 2 ? args[2] : Ant_Value_Undefined, &operand);
    if (is_err(value)) return value;
  }

  if (arity > 3) {
    ant_value_t replacement = atomics_coerce(js, ta, nargs > 3 ? args[3] : Ant_Value_Undefined, &swap);
    if (is_err(replacement)) return replacement;
  }

  ant_value_t result = atomics_bytes(js, ta, index, &ptr);
  if (is_err(result)) return result;

  result = atomics_dispatch(js, ta->type, ptr, index, op, operand, swap);
  return op == ATOMICS_STORE ? value : result;
}

static inline __attribute__((always_inline)) 
ant_value_t atomics_run(ant_native_params_t, atomics_op_t op, int arity) {
  if (__builtin_expect(nargs < arity, 0)) goto slow;
  for (int i = 1; i < arity; i++) if (__builtin_expect(is_tagged(args[i]), 0)) goto slow;

  TypedArrayData *ta_data;
  uint8_t *ptr;
  if (__builtin_expect(!get_atomic_array_data(js, args[0], &ta_data, &ptr), 0)) goto slow;

  double index = Ant_Value_AsNumberUnchecked(args[1]);
  if (__builtin_expect(!(index > -1 && index < (double)ta_data->length), 0)) goto slow;
  if (__builtin_expect(atomics_kind(ta_data->type) != ATOMICS_KIND_INT, 0)) goto slow;

  double value = arity > 2 ? Ant_Value_AsNumberUnchecked(args[2]) : 0;
  uint32_t operand = arity > 2 ? (uint32_t)atomics_int32(value) : 0;
  uint32_t swap = arity > 3 ? (uint32_t)atomics_int32(Ant_Value_AsNumberUnchecked(args[3])) : 0;

  ant_value_t result = atomics_dispatch(js, ta_data->type, ptr, (size_t)index, op, operand, swap);
  return op == ATOMICS_STORE ? Ant_Value_FromNumber(atomics_integer(value)) : result;

slow:
  return atomics_run_slow(js, args, nargs, op, arity);
}

#define ATOMICS_OP(name, op, arity)                           \
  static ant_value_t js_atomics_##name(ant_params_t) {        \
    return atomics_run(js, args, nargs, ATOMICS_##op, arity); \
  }
#include "atomics/ops.h"

// Atomics.isLockFree(size)
static ant_value_t js_atomics_isLockFree(ant_params_t) {
  double size;
  ant_value_t status = buffer_to_integer(js, nargs > 0 ? args[0] : Ant_Value_Undefined, &size);
  if (is_err(status)) return status;

  return Ant_Value_FromBool(
    (size == 1 && ATOMIC_CHAR_LOCK_FREE == 2) || (size == 2 && ATOMIC_SHORT_LOCK_FREE == 2) ||
    (size == 4 && ATOMIC_INT_LOCK_FREE == 2) || (size == 8 && ATOMIC_LLONG_LOCK_FREE == 2)
  );
}

typedef struct {
  TypedArrayData *ta;
  uint8_t *address;
  uint64_t expected;
  double timeout;
} atomics_wait_t;

// The argument steps wait and waitAsync share. The buffer has to be shared, so
// the conversions can neither detach nor shrink it.
static ant_value_t atomics_wait_args(ant_native_params_t, atomics_wait_t *wait) {
  size_t index;
  ant_value_t status = atomics_validate(js, args, nargs, ATOMICS_WAITABLE_SHARED, &wait->ta, &index);
  if (is_err(status)) return status;

  status = atomics_coerce(js, wait->ta, nargs > 2 ? args[2] : Ant_Value_Undefined, &wait->expected);
  if (is_err(status)) return status;

  wait->timeout = HUGE_VAL;
  if (nargs > 3) {
    ant_value_t timeout = buffer_to_number_value(js, args[3]);
    if (is_err(timeout)) return timeout;
    double number = Ant_Value_AsNumberUnchecked(timeout);
    if (!isnan(number)) wait->timeout = number > 0 ? number : 0;
  }

  wait->address = wait->ta->backing->data + wait->ta->byte_offset + index * get_element_size(wait->ta->type);
  return Ant_Value_Undefined;
}

static bool atomics_wait_matches(const atomics_wait_t *wait) {
  if (wait->ta->type == TYPED_ARRAY_BIGINT64)
    return atomic_load((_Atomic int64_t *)wait->address) == (int64_t)wait->expected;
  return atomic_load((_Atomic int32_t *)wait->address) == (int32_t)wait->expected;
}

// Past this many milliseconds a deadline no longer fits every platform's clock.
static constexpr double ATOMICS_WAIT_FOREVER_MS = 1e12;

static struct timespec atomics_wait_deadline(double timeout_ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);

  double seconds = floor(timeout_ms / 1000);
  ts.tv_sec += (time_t)seconds;
  ts.tv_nsec += (long)((timeout_ms - seconds * 1000) * 1e6);

  if (ts.tv_nsec >= 1000000000) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000;
  }

  return ts;
}

// Atomics.wait(typedArray, index, value, timeout)
static ant_value_t js_atomics_wait(ant_params_t) {
#ifdef ANT_WASM_EMBED
  return js_mkerr_typed(js, JS_ERR_TYPE, "Atomics.wait cannot be called in this context");
#endif

  atomics_wait_t wait;
  ant_value_t status = atomics_wait_args(js, args, nargs, &wait);
  if (is_err(status)) return status;

  if (!atomics_wait_matches(&wait)) return Ant_String_FromLiteral(js, "not-equal");
  bool forever = wait.timeout > ATOMICS_WAIT_FOREVER_MS;
  struct timespec deadline = atomics_wait_deadline(forever ? 0 : wait.timeout);

  SyncWaiter sync = { .waiter = { .js = js, .address = wait.address } };
  pthread_cond_init(&sync.cond, NULL);
  pthread_mutex_lock(&waiters_lock);

  bool matches = atomics_wait_matches(&wait);
  if (matches) {
    waiter_add_locked(&sync.waiter);
    for (int rc = 0; rc == 0 && sync.waiter.state == WAITER_WAITING && !js_interrupt_pending(js);) rc = forever
      ? pthread_cond_wait(&sync.cond, &waiters_lock)
      : pthread_cond_timedwait(&sync.cond, &waiters_lock, &deadline);
    waiter_remove_locked(&sync.waiter);
  }

  pthread_mutex_unlock(&waiters_lock);
  pthread_cond_destroy(&sync.cond);

  if (!matches) return Ant_String_FromLiteral(js, "not-equal");
  if (sync.waiter.state == WAITER_NOTIFIED) return Ant_String_FromLiteral(js, "ok");
  if (js_interrupt_pending(js)) return js_interrupt_raise(js);
  return Ant_String_FromLiteral(js, "timed-out");
}

// Atomics.notify(typedArray, index, count)
static ant_value_t js_atomics_notify(ant_params_t) {
  TypedArrayData *ta;
  size_t index;
  ant_value_t status = atomics_validate(js, args, nargs, ATOMICS_WAITABLE, &ta, &index);
  if (is_err(status)) return status;

  double count = HUGE_VAL;
  if (nargs > 2 && vtype(args[2]) != kTypeUndefined) {
    status = buffer_to_integer(js, args[2], &count);
    if (is_err(status)) return status;
  }

  if (!ta->backing->is_shared) return Ant_Value_FromNumber(0);
  return Ant_Value_FromNumber(waiters_notify(ta->backing->data + ta->byte_offset + index * get_element_size(ta->type), count));
}

static ant_value_t atomics_wait_result(ant_t *js, bool is_async, ant_value_t value) {
  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, value);

  ant_value_t result = Ant_Object_Create(js);
  if (is_err(result)) return result;
  js_set(js, result, "async", Ant_Value_FromBool(is_async));
  js_set(js, result, "value", value);

  return result;
}

// Atomics.waitAsync(typedArray, index, value, timeout)
static ant_value_t js_atomics_waitAsync(ant_params_t) {
  atomics_wait_t wait;
  ant_value_t status = atomics_wait_args(js, args, nargs, &wait);
  if (is_err(status)) return status;

  if (!atomics_wait_matches(&wait)) return atomics_wait_result(js, false, Ant_String_FromLiteral(js, "not-equal"));
  if (wait.timeout == 0) return atomics_wait_result(js, false, Ant_String_FromLiteral(js, "timed-out"));

  ant_value_t promise = js_mkpromise(js);
  AsyncWaitEntry *entry = calloc(1, sizeof(*entry));
  if (!entry) return Ant_Error_CreateOutOfMemory(js);

  entry->waiter = (Waiter){ .js = js, .address = wait.address, .is_async = true };
  entry->promise = promise;
  entry->buffer = wait.ta->backing;
  entry->buffer->ref_count++;

  if (uv_async_init(js->loop, &entry->async, async_waiter_async_cb) != 0) {
    async_waiter_close_handles(entry);
    return js_mkerr(js, "Failed to initialize Atomics.waitAsync notifier");
  }

  entry->async_initialized = true;
  entry->async.data = entry;
  entry->pending_handles++;

  if (wait.timeout <= ATOMICS_WAIT_FOREVER_MS) {
    if (uv_timer_init(js->loop, &entry->timer) != 0) {
      async_waiter_close_handles(entry);
      return js_mkerr(js, "Failed to initialize Atomics.waitAsync timer");
    }
    entry->timer_initialized = true;
    entry->timer.data = entry;
    entry->pending_handles++;

    // the loop's cached time may be old enough for the timer to fire early
    uv_update_time(js->loop);
    if (uv_timer_start(&entry->timer, async_waiter_timeout_cb, (uint64_t)ceil(wait.timeout), 0) != 0) {
      async_waiter_close_handles(entry);
      return js_mkerr(js, "Failed to start Atomics.waitAsync timer");
    }
  }

  pthread_mutex_lock(&waiters_lock);
  bool matches = atomics_wait_matches(&wait);
  if (matches) waiter_add_locked(&entry->waiter);
  pthread_mutex_unlock(&waiters_lock);

  if (!matches) {
    async_waiter_close_handles(entry);
    return atomics_wait_result(js, false, Ant_String_FromLiteral(js, "not-equal"));
  }

  return atomics_wait_result(js, true, promise);
}

// Atomics.pause(iterations)
static ant_value_t js_atomics_pause(ant_params_t) {
  if (nargs > 0 && vtype(args[0]) != kTypeUndefined) {
    double count = vtype(args[0]) == kTypeNumber ? Ant_Value_AsNumberUnchecked(args[0]) : (double)NAN;
    if (!isfinite(count) || trunc(count) != count)
      return js_mkerr_typed(js, JS_ERR_TYPE, "Atomics.pause argument must be an integral number");
  }

#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __asm__ __volatile__("yield");
#endif
  
  return Ant_Value_Undefined;
}

void init_atomics_module(ant_t *js) {
  ant_value_t atomics = Ant_Object_Create(js);
  
  #define ATOMICS_OP(name, op, arity) defmethod(js, atomics, #name, sizeof(#name) - 1, Ant_Function_CreateWithArity(js_atomics_##name, arity));
  #include "atomics/ops.h"
  
  defmethod(js, atomics, "isLockFree", 10, Ant_Function_CreateWithArity(js_atomics_isLockFree, 1));
  defmethod(js, atomics, "notify", 6, Ant_Function_CreateWithArity(js_atomics_notify, 3));
  defmethod(js, atomics, "pause", 5, Ant_Function_Create(js_atomics_pause));
  defmethod(js, atomics, "wait", 4, Ant_Function_CreateWithArity(js_atomics_wait, 4));
  defmethod(js, atomics, "waitAsync", 9, Ant_Function_CreateWithArity(js_atomics_waitAsync, 4));
  
  js_set_tostringtag(js, atomics, js_mkstr(js, "Atomics", 7));
  js_set_global_builtin(js, "Atomics", atomics);
}

void gc_mark_atomics(ant_t *js, gc_mark_fn mark) {
  pthread_mutex_lock(&waiters_lock);
  for (Waiter *waiter = waiters_head; waiter; waiter = waiter->next)
    if (waiter->js == js && waiter->is_async) mark(js, ((AsyncWaitEntry *)waiter)->promise);
  pthread_mutex_unlock(&waiters_lock);
}
