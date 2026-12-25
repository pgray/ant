#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct napi_env__ *napi_env;
typedef struct napi_value__ *napi_value;
typedef struct napi_ref__ *napi_ref;
typedef struct napi_callback_info__ *napi_callback_info;
typedef struct napi_threadsafe_function__ *napi_threadsafe_function;
typedef int napi_status;
typedef enum { napi_tsfn_release, napi_tsfn_abort } napi_threadsafe_function_release_mode;
typedef enum { napi_tsfn_nonblocking, napi_tsfn_blocking } napi_threadsafe_function_call_mode;
typedef napi_value (*napi_callback)(napi_env, napi_callback_info);
typedef void (*napi_finalize)(napi_env, void *, void *);
typedef void (*napi_threadsafe_function_call_js)(napi_env, napi_value, void *, void *);

extern napi_status napi_get_cb_info(napi_env, napi_callback_info, size_t *, napi_value *, napi_value *, void **);
extern napi_status napi_get_undefined(napi_env, napi_value *);
extern napi_status napi_create_int32(napi_env, int32_t, napi_value *);
extern napi_status napi_create_int64(napi_env, int64_t, napi_value *);
extern napi_status napi_get_value_int32(napi_env, napi_value, int32_t *);
extern napi_status napi_create_string_utf8(napi_env, const char *, size_t, napi_value *);
extern napi_status napi_call_function(napi_env, napi_value, napi_value, size_t, const napi_value *, napi_value *);
extern napi_status napi_create_reference(napi_env, napi_value, uint32_t, napi_ref *);
extern napi_status napi_get_reference_value(napi_env, napi_ref, napi_value *);
extern napi_status napi_delete_reference(napi_env, napi_ref);
extern napi_status napi_create_function(napi_env, const char *, size_t, napi_callback, void *, napi_value *);
extern napi_status napi_set_named_property(napi_env, napi_value, const char *, napi_value);
extern napi_status napi_create_threadsafe_function(
  napi_env, napi_value, napi_value, napi_value, size_t, size_t, void *, napi_finalize, void *,
  napi_threadsafe_function_call_js, napi_threadsafe_function *
);
extern napi_status napi_call_threadsafe_function(napi_threadsafe_function, void *, napi_threadsafe_function_call_mode);
extern napi_status napi_release_threadsafe_function(napi_threadsafe_function, napi_threadsafe_function_release_mode);

#define napi_ok 0
#define napi_queue_full 15

#define ITEMS 1000
#define QUEUE 4

static napi_threadsafe_function tsfn;
static int refused;
static int full;

static void on_item(napi_env env, napi_value callback, void *context, void *data) {
  napi_value receiver, value;
  if (!env) return;
  napi_get_undefined(env, &receiver);
  napi_create_int64(env, (int64_t)(intptr_t)data, &value);
  napi_call_function(env, receiver, callback, 1, &value, NULL);
}

static void on_finalize(napi_env env, void *data, void *hint) {
  napi_value receiver, callback, values[2];
  napi_ref ref = data;
  napi_get_reference_value(env, ref, &callback);
  napi_delete_reference(env, ref);
  napi_get_undefined(env, &receiver);
  napi_create_int32(env, refused, &values[0]);
  napi_create_int32(env, full, &values[1]);
  napi_call_function(env, receiver, callback, 2, values, NULL);
}

static void *blocking(void *arg) {
  for (intptr_t i = 0; i < ITEMS; i++)
    if (napi_call_threadsafe_function(tsfn, (void *)i, napi_tsfn_blocking) != napi_ok) refused++;
  napi_release_threadsafe_function(tsfn, napi_tsfn_release);
  return NULL;
}

// run(onItem, onDone, mode): mode 0 sends from a thread, 1 fills the queue from the loop thread
static napi_value run(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3], name, result;
  int32_t mode;
  napi_ref done;
  napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
  napi_get_value_int32(env, argv[2], &mode);
  napi_create_reference(env, argv[1], 1, &done);
  napi_create_string_utf8(env, "blocking", (size_t)-1, &name);
  refused = full = 0;
  if (napi_create_threadsafe_function(env, argv[0], NULL, name, QUEUE, 1, done, on_finalize, NULL, on_item, &tsfn) != napi_ok) return NULL;

  if (mode == 0) {
    pthread_t thread;
    pthread_create(&thread, NULL, blocking, NULL);
    pthread_detach(thread);
    return NULL;
  }

  for (intptr_t i = 0; i < QUEUE + 2; i++)
    if (napi_call_threadsafe_function(tsfn, (void *)i, napi_tsfn_nonblocking) == napi_queue_full) full++;
  napi_status status = napi_call_threadsafe_function(tsfn, NULL, napi_tsfn_blocking);
  napi_release_threadsafe_function(tsfn, napi_tsfn_release);
  napi_create_int32(env, status, &result);
  return result;
}

__attribute__((visibility("default")))
napi_value napi_register_module_v1(napi_env env, napi_value exports) {
  napi_value fn;
  napi_create_function(env, "run", (size_t)-1, run, NULL, &fn);
  napi_set_named_property(env, exports, "run", fn);
  return exports;
}
