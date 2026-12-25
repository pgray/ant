#include <compat.h> // IWYU pragma: keep
#include <limits.h>
#include <stddefer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ant.h"
#include "errors.h"
#include "internal.h"
#include "ptr.h"

#include "modules/buffer.h"
#include "crypto_internal.h"

static constexpr uint32_t CIPHER_NATIVE_TAG = Ant_NativeTag("CIPH");
static constexpr size_t GCM_TAG_LENGTH = 16;

typedef struct {
  EVP_CIPHER_CTX *ctx;
  size_t auth_tag_len;
  uint8_t auth_tag[GCM_TAG_LENGTH];
  bool encrypt;
  bool finalized;
  bool has_auth_tag;
  bool is_gcm;
} cipher_state_t;

static bool gcm_tag_length_valid(size_t len) {
  return len == 4 || len == 8 || (len >= 12 && len <= GCM_TAG_LENGTH);
}

static ant_value_t cipher_state_error(ant_t *js, const char *operation) {
  char message[64];
  snprintf(message, sizeof(message), "Invalid state for operation %s", operation);
  return js_mkerr_code(js, JS_ERR_GENERIC, "ERR_CRYPTO_INVALID_STATE", message);
}

static ant_value_t cipher_tag_length_error(ant_t *js, size_t len) {
  char message[64];
  snprintf(message, sizeof(message), "Invalid authentication tag length: %zu", len);
  return js_mkerr_code(js, JS_ERR_TYPE, "ERR_CRYPTO_INVALID_AUTH_TAG", message);
}

static ant_value_t cipher_input_read(ant_t *js, ant_value_t value, ant_value_t encoding, const char *name, crypto_input_t *out) {
  if (vtype(value) == kTypeString || (is_object_type(value) && buffer_is_binary_source(value)))
    return crypto_input_read(js, value, encoding, out);
  return Ant_Error_CreateInvalidArgType(
    js, name, "of type string or an instance of ArrayBuffer, Buffer, TypedArray, or DataView", value
  );
}

static ant_value_t cipher_uint_option(ant_t *js, ant_value_t options, const char *key, const char *label, bool *present, uint32_t *out) {
  if (!is_object_type(options)) return Ant_Value_Undefined;

  ant_value_t value = js_get(js, options, key);
  if (is_err(value)) return value;
  if (is_nullish(value)) return Ant_Value_Undefined;

  double number = vtype(value) == kTypeNumber ? Ant_Value_AsNumberUnchecked(value) : -1;
  if (!(number >= 0 && number <= UINT32_MAX) || number != (double)(uint32_t)number)
    return Ant_Error_CreateInvalidArgValue(js, label, NULL, value);

  *present = true;
  *out = (uint32_t)number;
  return Ant_Value_Undefined;
}

static void cipher_free(cipher_state_t *state) {
  if (!state) return;
  EVP_CIPHER_CTX_free(state->ctx);
  free(state);
}

static void cipher_finalize(ant_t *js, ant_object_t *obj) {
  ant_value_t value = js_obj_from_ptr(obj);
  cipher_state_t *state = js_get_native(value, CIPHER_NATIVE_TAG);

  js_clear_native(value, CIPHER_NATIVE_TAG);
  cipher_free(state);
}

static ant_value_t cipher_update(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");
  if (state->finalized) return js_mkerr(js, "Cipher already finalized");
  if (nargs < 1) return js_mkerr(js, "Cipher.update requires data");

  crypto_input_t input = {0};
  defer free(input.owned);
  
  ant_value_t err = crypto_input_read(js, args[0], nargs > 1 ? args[1] : Ant_Value_Undefined, &input);
  if (is_err(err)) return err;
  if (input.len > INT_MAX) return js_mkerr_typed(js, JS_ERR_RANGE, "data is too long");

  int block_size = EVP_CIPHER_CTX_block_size(state->ctx);
  size_t out_cap = input.len + (block_size > 0 ? (size_t)block_size : GCM_TAG_LENGTH);

  uint8_t *out = malloc(out_cap);
  defer free(out);
  if (!out) return Ant_Error_CreateOutOfMemory(js);

  int out_len = 0;
  if (!EVP_CipherUpdate(state->ctx, out, &out_len, input.bytes, (int)input.len)) return js_mkerr(js, "Cipher update failed");

  return crypto_encode_bytes(js, out, (size_t)out_len, nargs > 2 ? args[2] : Ant_Value_Undefined);
}

static ant_value_t cipher_final(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");
  if (state->finalized) return js_mkerr_code(js, JS_ERR_GENERIC, "ERR_CRYPTO_INVALID_STATE", "Cipher already finalized");

  uint8_t out[EVP_MAX_BLOCK_LENGTH + GCM_TAG_LENGTH];
  int out_len = 0;

  bool ok = EVP_CipherFinal_ex(state->ctx, out, &out_len);
  state->finalized = true;

  if (ok && state->encrypt && state->is_gcm) {
    if (!state->auth_tag_len) state->auth_tag_len = GCM_TAG_LENGTH;
    ok = EVP_CIPHER_CTX_ctrl(state->ctx, EVP_CTRL_GCM_GET_TAG, (int)state->auth_tag_len, state->auth_tag);
    state->has_auth_tag = ok;
  }
  if (!ok && state->is_gcm) return js_mkerr_typed(js, JS_ERR_GENERIC, "Unsupported state or unable to authenticate data");
  if (!ok) return js_mkerr(js, "Cipher final failed");

  return crypto_encode_bytes(js, out, (size_t)out_len, nargs > 0 ? args[0] : Ant_Value_Undefined);
}

static ant_value_t cipher_set_aad(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");

  ant_value_t options = nargs > 1 ? args[1] : Ant_Value_Undefined;
  ant_value_t encoding = is_object_type(options) ? js_get(js, options, "encoding") : Ant_Value_Undefined;
  if (is_err(encoding)) return encoding;

  bool has_plaintext_len = false;
  uint32_t plaintext_len = 0;
  ant_value_t err = cipher_uint_option(js, options, "plaintextLength", "options.plaintextLength", &has_plaintext_len, &plaintext_len);
  if (is_err(err)) return err;

  crypto_input_t aad = {0};
  defer free(aad.owned);

  err = cipher_input_read(js, nargs > 0 ? args[0] : Ant_Value_Undefined, encoding, "aadbuf", &aad);
  if (is_err(err)) return err;
  if (aad.len > INT_MAX) return js_mkerr_code(js, JS_ERR_RANGE, "ERR_OUT_OF_RANGE", "buffer is too big");

  int out_len = 0;
  if (!state->is_gcm || state->finalized || !EVP_CipherUpdate(state->ctx, NULL, &out_len, aad.bytes, (int)aad.len))
    return cipher_state_error(js, "setAAD");

  return call_this;
}

static ant_value_t cipher_get_auth_tag(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");
  if (!state->encrypt || !state->has_auth_tag) return cipher_state_error(js, "getAuthTag");

  return crypto_make_buffer(js, state->auth_tag, state->auth_tag_len);
}

static ant_value_t cipher_set_auth_tag(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");

  crypto_input_t tag = {0};
  defer free(tag.owned);

  ant_value_t err = cipher_input_read(
    js, nargs > 0 ? args[0] : Ant_Value_Undefined,
    nargs > 1 ? args[1] : Ant_Value_Undefined, "buffer", &tag
  );
  if (is_err(err)) return err;

  if (!state->is_gcm || state->encrypt || state->finalized || state->has_auth_tag)
    return cipher_state_error(js, "setAuthTag");
  if (!gcm_tag_length_valid(tag.len) || (state->auth_tag_len && state->auth_tag_len != tag.len))
    return cipher_tag_length_error(js, tag.len);

  memcpy(state->auth_tag, tag.bytes, tag.len);
  if (!EVP_CIPHER_CTX_ctrl(state->ctx, EVP_CTRL_GCM_SET_TAG, (int)tag.len, state->auth_tag))
    return cipher_state_error(js, "setAuthTag");

  state->auth_tag_len = tag.len;
  state->has_auth_tag = true;
  return call_this;
}

static ant_value_t cipher_set_auto_padding(ant_params_t) {
  cipher_state_t *state = js_get_native(call_this, CIPHER_NATIVE_TAG);
  if (!state) return js_mkerr(js, "Invalid Cipher state");

  bool padding = nargs < 1 || js_truthy(js, args[0]);
  if (state->finalized || !EVP_CIPHER_CTX_set_padding(state->ctx, padding))
    return cipher_state_error(js, "setAutoPadding");
  return call_this;
}

static const ant_cfunc_meta_t cipher_methods[] = {
  { cipher_update,           "update",         3, 0 },
  { cipher_final,            "final",          1, 0 },
  { cipher_set_aad,          "setAAD",         2, 0 },
  { cipher_get_auth_tag,     "getAuthTag",     0, 0 },
  { cipher_set_auth_tag,     "setAuthTag",     2, 0 },
  { cipher_set_auto_padding, "setAutoPadding", 1, 0 },
};

static const crypto_class_t cipher_class = { 
  CRYPTO_PROTO_CIPHER, NULL, 
  cipher_methods, countof(cipher_methods) 
};

static ant_value_t cipher_init(ant_t *js, cipher_state_t *state, const EVP_CIPHER *cipher, const crypto_input_t *key, const crypto_input_t *iv) {
  EVP_CIPHER_CTX *ctx = state->ctx;
  size_t cipher_iv_len = EVP_CIPHER_iv_length(cipher);

  if ((iv->len == 0 && cipher_iv_len != 0) || (!state->is_gcm && iv->len != 0 && iv->len != cipher_iv_len) || iv->len > INT_MAX)
    return js_mkerr_code(js, JS_ERR_TYPE, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector");

  if (!ctx || !EVP_CipherInit_ex(ctx, cipher, NULL, NULL, NULL, state->encrypt)) return js_mkerr(js, "Cipher initialization failed");

  if (state->is_gcm && !EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)iv->len, NULL))
    return js_mkerr_code(js, JS_ERR_TYPE, "ERR_CRYPTO_INVALID_IV", "Invalid initialization vector");
  if (key->len > INT_MAX || !EVP_CIPHER_CTX_set_key_length(ctx, (unsigned)key->len))
    return js_mkerr_code(js, JS_ERR_RANGE, "ERR_CRYPTO_INVALID_KEYLEN", "Invalid key length");
  if (!EVP_CipherInit_ex(ctx, NULL, NULL, key->bytes, iv->bytes, state->encrypt)) return js_mkerr(js, "Cipher initialization failed");

  return Ant_Value_Undefined;
}

static ant_value_t cipher_create(ant_native_params_t, bool encrypt) {
  ant_value_t key_val = nargs > 1 ? args[1] : Ant_Value_Undefined;
  ant_value_t iv_val = nargs > 2 ? args[2] : Ant_Value_Undefined;

  ant_value_t name_val = js_tostring_val(js, nargs > 0 ? args[0] : Ant_Value_Undefined);
  if (is_err(name_val)) return name_val;

  ant_value_t options = nargs > 3 ? args[3] : Ant_Value_Undefined;
  ant_value_t encoding = is_object_type(options) ? js_get(js, options, "encoding") : Ant_Value_Undefined;
  if (is_err(encoding)) return encoding;

  bool has_tag_len = false;
  uint32_t tag_len = 0;
  ant_value_t err = cipher_uint_option(js, options, "authTagLength", "options.authTagLength", &has_tag_len, &tag_len);
  if (is_err(err)) return err;

  crypto_input_t key = {0};
  defer free(key.owned);
  crypto_input_t iv = {0};
  defer free(iv.owned);

  err = cipher_input_read(js, key_val, encoding, "key", &key);
  if (is_err(err)) return err;

  if (!is_null(iv_val)) {
    err = cipher_input_read(js, iv_val, Ant_Value_Undefined, "iv", &iv);
    if (is_err(err)) return err;
  }

  size_t name_len = 0;
  const char *name = js_getstr(js, name_val, &name_len);
  const EVP_CIPHER *cipher = crypto_cipher_by_name(name, name_len);
  if (!cipher) return js_mkerr_code(js, JS_ERR_GENERIC, "ERR_CRYPTO_UNKNOWN_CIPHER", "Unknown cipher");

  bool is_gcm = EVP_CIPHER_mode(cipher) == EVP_CIPH_GCM_MODE;
  if (is_gcm && has_tag_len && !gcm_tag_length_valid(tag_len)) return cipher_tag_length_error(js, tag_len);

  cipher_state_t *state = calloc(1, sizeof(*state));
  if (!state) return Ant_Error_CreateOutOfMemory(js);

  state->ctx = EVP_CIPHER_CTX_new();
  state->encrypt = encrypt;
  state->is_gcm = is_gcm;
  if (is_gcm) state->auth_tag_len = tag_len;

  err = cipher_init(js, state, cipher, &key, &iv);
  ant_value_t obj = is_err(err) ? err : crypto_instance(js, &cipher_class);

  if (is_err(obj)) {
    cipher_free(state);
    return obj;
  }

  js_set_native(obj, state, CIPHER_NATIVE_TAG);
  js_set_finalizer(obj, cipher_finalize);

  return obj;
}

ant_value_t crypto_create_cipheriv(ant_params_t) {
  return cipher_create(js, args, nargs, true);
}

ant_value_t crypto_create_decipheriv(ant_params_t) {
  return cipher_create(js, args, nargs, false);
}
