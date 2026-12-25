#include "json_internal.h"

static inline bool json_read_hex4(const char *p, uint32_t *out) {
  uint32_t value = 0;
  
  for (int k = 0; k < 4; k++) {
    unsigned char c = (unsigned char)p[k];
    uint32_t digit;
    if (c >= '0' && c <= '9') digit = c - '0';
    else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') digit = (c | 0x20) - 'a' + 10;
    else return false;
    value = (value << 4) | digit;
  }
  
  *out = value;
  return true;
}

/*
 * yyjson built standard-only rejects lone surrogate escapes
 * (\uD800..\uDFFF without a partner) and raw WTF-8 surrogate bytes, both of
 * which JSON.parse must accept. When a parse fails on an invalid string, the
 * text is rewritten so each lone surrogate becomes a U+FFFF marker plus four
 * hex digits (a genuine U+FFFF is doubled), parsed again in standard mode, and
 * the markers are decoded back into WTF-8 inside the document's own strings.
 * Valid input never takes this path.
 */
#define JSON_MARK "\xEF\xBF\xBF"

static constexpr uint8_t JSON_MARK_LEN = 3;

static inline bool json_is_mark(const char *p) {
  return (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBF && (unsigned char)p[2] == 0xBF;
}

static inline size_t json_write_marked(char *dst, uint32_t cu) {
  static const char hex[] = "0123456789abcdef";
  memcpy(dst, JSON_MARK, JSON_MARK_LEN);
  dst[3] = hex[(cu >> 12) & 15];
  dst[4] = hex[(cu >> 8) & 15];
  dst[5] = hex[(cu >> 4) & 15];
  dst[6] = hex[cu & 15];
  return 7;
}

static inline size_t json_write_wtf8(char *dst, uint32_t cu) {
  dst[0] = (char)(0xE0 | (cu >> 12));
  dst[1] = (char)(0x80 | ((cu >> 6) & 0x3F));
  dst[2] = (char)(0x80 | (cu & 0x3F));
  return 3;
}

static char *json_surrogate_rewrite(const char *src, size_t len, size_t *out_len) {
  if (len > SIZE_MAX / 3 - 1) return NULL;
  char *dst = malloc(len * 3 + 1);
  if (!dst) return NULL;

  size_t i = 0, n = 0;
  bool in_str = false;

  while (i < len) {
    unsigned char c = (unsigned char)src[i];

    if (!in_str || c == '"') {
      if (c == '"') in_str = !in_str;
      dst[n++] = (char)c;
      i++;
      continue;
    }

    if (c == 0xED && i + 3 <= len) {
      unsigned char c1 = (unsigned char)src[i + 1], c2 = (unsigned char)src[i + 2];
      if (c1 >= 0xA0 && c1 <= 0xBF && (c2 & 0xC0) == 0x80) {
        n += json_write_marked(dst + n, ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F));
        i += 3;
        continue;
      }
    }

    if (c == 0xEF && i + 3 <= len && json_is_mark(src + i)) {
      memcpy(dst + n, JSON_MARK JSON_MARK, 2 * JSON_MARK_LEN);
      n += 2 * JSON_MARK_LEN;
      i += 3;
      continue;
    }

    if (c != '\\') {
      dst[n++] = (char)c;
      i++;
      continue;
    }

    uint32_t hi, lo;
    if (i + 6 > len || src[i + 1] != 'u' || !json_read_hex4(src + i + 2, &hi)) {
      size_t take = i + 2 <= len ? 2 : 1;
      memcpy(dst + n, src + i, take);
      n += take;
      i += take;
      continue;
    }

    if (hi == 0xFFFF) {
      memcpy(dst + n, JSON_MARK JSON_MARK, 2 * JSON_MARK_LEN);
      n += 2 * JSON_MARK_LEN;
      i += 6;
      continue;
    }

    if ((hi & 0xF800) != 0xD800) {
      memcpy(dst + n, src + i, 6);
      n += 6;
      i += 6;
      continue;
    }

    if (
      hi <= 0xDBFF && i + 12 <= len && src[i + 6] == '\\' && src[i + 7] == 'u' &&
      json_read_hex4(src + i + 8, &lo) && (lo & 0xFC00) == 0xDC00
    ) {
      memcpy(dst + n, src + i, 12);
      n += 12;
      i += 12;
      continue;
    }

    n += json_write_marked(dst + n, hi);
    i += 6;
  }

  *out_len = n;
  return dst;
}

static void json_surrogate_decode(yyjson_doc *doc) {
  yyjson_val *vals = yyjson_doc_get_root(doc);
  size_t count = yyjson_doc_get_val_count(doc);

  for (size_t k = 0; k < count; k++) {
    yyjson_val *val = vals + k;
    if (!yyjson_is_str(val)) continue;

    size_t len = yyjson_get_len(val);
    char *str = (char *)yyjson_get_str(val);
    size_t r = 0;
    
    while (r + JSON_MARK_LEN <= len && !json_is_mark(str + r)) r++;
    if (r + JSON_MARK_LEN > len) continue;

    size_t w = r;
    while (r < len) {
      if (len - r >= 2 * JSON_MARK_LEN && json_is_mark(str + r) && json_is_mark(str + r + JSON_MARK_LEN)) {
        memcpy(str + w, JSON_MARK, JSON_MARK_LEN);
        w += JSON_MARK_LEN;
        r += 2 * JSON_MARK_LEN;
        continue;
      }
      
      uint32_t cu;
      if (len - r >= 7 && json_is_mark(str + r) && json_read_hex4(str + r + JSON_MARK_LEN, &cu)) {
        w += json_write_wtf8(str + w, cu);
        r += 7;
        continue;
      }
      
      str[w++] = str[r++];
    }

    str[w] = '\0';
    yyjson_set_strn(val, str, w);
  }
}

static yyjson_doc *json_read_doc(const char *str, size_t len, const yyjson_alc *alc) {
  yyjson_read_err err;
  yyjson_doc *doc = yyjson_read_opts((char *)str, len, 0, alc, &err);
  if (doc || err.code != YYJSON_READ_ERROR_INVALID_STRING) return doc;

  size_t rewritten_len = 0;
  char *rewritten = json_surrogate_rewrite(str, len, &rewritten_len);
  if (!rewritten) return NULL;

  doc = yyjson_read_opts(rewritten, rewritten_len, 0, NULL, NULL);
  free(rewritten);
  if (doc) json_surrogate_decode(doc);
  
  return doc;
}

static bool json_shape_matches(ant_shape_t *shape, yyjson_val *val) {
  if (!shape || ant_shape_count(shape) != yyjson_obj_size(val)) return false;
  size_t idx, max;
  yyjson_val *key, *item;
  
  yyjson_obj_foreach(val, idx, max, key, item) {
    const ant_shape_prop_t *prop = ant_shape_prop_at(shape, (uint32_t)idx);
    if (!prop || prop->type != ANT_SHAPE_KEY_STRING ||
        prop->attrs != ANT_PROP_ATTR_DEFAULT || prop->has_getter || prop->has_setter ||
        intern_length(prop->key.interned) != yyjson_get_len(key) ||
        memcmp(prop->key.interned, yyjson_get_str(key), yyjson_get_len(key)) != 0)
      return false;
  }
  
  return true;
}

void json_layout_cache_clear(ant_t *js) {
  json_layout_cache_t *cache = js->json_layout_cache;
  if (!cache) return;
  for (unsigned i = 0; i < cache->count; i++) 
    ant_shape_release(cache->entries[i].shape);
  free(cache);
  js->json_layout_cache = NULL;
}

static uint64_t json_layout_hash(yyjson_val *val, size_t *key_bytes) {
  uint64_t hash = yyjson_obj_size(val);
  *key_bytes = 0;
  size_t idx, max;
  yyjson_val *key, *item;
  yyjson_obj_foreach(val, idx, max, key, item) {
    size_t len = yyjson_get_len(key);
    hash = ant_hash_mix(hash ^ Ant_Hash_Keyed(yyjson_get_str(key), len), len + 1);
    if (len >= JSON_LAYOUT_CACHE_BYTES - *key_bytes) *key_bytes = JSON_LAYOUT_CACHE_BYTES;
    else *key_bytes += len + 1;
  }
  return hash;
}

static ant_shape_t *json_layout_cache_find(ant_t *js, yyjson_val *val, uint64_t hash) {
  json_layout_cache_t *cache = js->json_layout_cache;
  if (!cache) return NULL;
  for (unsigned i = 0; i < cache->count; i++) {
    json_layout_cache_entry_t entry = cache->entries[i];
    if (entry.hash != hash || !json_shape_matches(entry.shape, val)) continue;
    memmove(cache->entries + 1, cache->entries, i * sizeof(entry));
    cache->entries[0] = entry;
    return entry.shape;
  }
  return NULL;
}

static void json_layout_cache_insert(ant_t *js, ant_shape_t *shape, uint64_t hash, size_t key_bytes) {
  size_t bytes = ant_shape_storage_bytes(shape);
  if (key_bytes >= JSON_LAYOUT_CACHE_BYTES || bytes > JSON_LAYOUT_CACHE_BYTES - key_bytes) return;
  bytes += key_bytes;
  if (!js->json_layout_cache) js->json_layout_cache = calloc(1, sizeof(json_layout_cache_t));
  json_layout_cache_t *cache = js->json_layout_cache;
  if (!cache) return;
  while (cache->count && (cache->count == JSON_LAYOUT_CACHE_ENTRIES || cache->bytes + bytes > JSON_LAYOUT_CACHE_BYTES)) {
    json_layout_cache_entry_t *entry = &cache->entries[--cache->count];
    cache->bytes -= entry->bytes;
    ant_shape_release(entry->shape);
  }
  memmove(cache->entries + 1, cache->entries, cache->count * sizeof(*cache->entries));
  ant_shape_retain(shape);
  cache->entries[0] = (json_layout_cache_entry_t){ .shape = shape, .hash = hash, .bytes = bytes };
  cache->count++;
  cache->bytes += bytes;
}

static bool json_prepare_object(
  ant_t *js, ant_object_t *obj, yyjson_val *val,
  ant_shape_t *expected, bool *duplicates
) {
  *duplicates = false;
  if (ant_shape_proto(expected) == ant_object_proto(obj) && json_shape_matches(expected, val)) {
    ant_shape_transition_existing(&obj->shape, expected);
    return js_obj_ensure_prop_capacity(js, obj, ant_shape_count(expected));
  }

  size_t count = yyjson_obj_size(val);
  bool bulk = count >= JSON_BULK_LAYOUT_MIN_PROPS;
  uint64_t hash = 0;
  size_t key_bytes = 0;
  
  if (bulk) {
    hash = json_layout_hash(val, &key_bytes);
    ant_shape_t *cached = json_layout_cache_find(js, val, hash);
    if (cached && ant_shape_proto(cached) == ant_object_proto(obj)) {
      ant_shape_transition_existing(&obj->shape, cached);
      return js_obj_ensure_prop_capacity(js, obj, ant_shape_count(cached));
    }
    ant_shape_t *shape = ant_shape_clone_bulk(obj->shape, (uint32_t)count);
    if (!shape) return false;
    ant_shape_release(obj->shape);
    obj->shape = shape;
  }

  size_t idx, max;
  yyjson_val *key, *item;
  yyjson_obj_foreach(val, idx, max, key, item) {
    const char *interned = intern_string(js, yyjson_get_str(key), yyjson_get_len(key));
    if (!interned) return false;
    uint32_t slot;
    int32_t found = ant_shape_lookup_interned(obj->shape, interned);
    if (found >= 0) slot = (uint32_t)found;
    else {
      bool added = bulk
        ? ant_shape_add_interned(js, obj->shape, interned, ANT_PROP_ATTR_DEFAULT, &slot)
        : ant_shape_add_interned_tr(js, &obj->shape, interned, ANT_PROP_ATTR_DEFAULT, &slot);
      if (!added) return false;
    }
    if (slot != idx) *duplicates = true;
  }
  
  if (!js_obj_ensure_prop_capacity(js, obj, ant_shape_count(obj->shape))) return false;
  if (bulk && !*duplicates) json_layout_cache_insert(js, obj->shape, hash, key_bytes);
  
  return true;
}

static inline ant_value_t json_number_value(yyjson_val *val) {
  if (yyjson_is_sint(val)) {
    int64_t number = yyjson_get_sint(val);
    return Ant_Value_FromNumber(number == 0 ? -0.0 : (double)number);
  }
  if (yyjson_is_uint(val)) return Ant_Value_FromNumber((double)yyjson_get_uint(val));
  return Ant_Value_FromNumber(yyjson_get_real(val));
}

static inline bool json_array_is_numeric(yyjson_val *val, size_t count) {
  if (count < JSON_NUMERIC_ARRAY_MIN || count > UINT32_MAX) return false;
  if (!unsafe_yyjson_arr_is_flat(val)) return false;

  yyjson_val *item = unsafe_yyjson_get_first(val);
  for (size_t i = 0; i < count; i++)
    if (unsafe_yyjson_get_type(item + i) != YYJSON_TYPE_NUM) return false;
  return true;
}

static ant_value_t yyjson_to_jsval(
  ant_t *js, yyjson_val *val, gc_temp_root_scope_t *roots, ant_shape_t *expected
) {
  if (!val) return Ant_Value_Undefined;
  if (__builtin_expect(sv_check_c_stack_overflow(js), 0)) return Ant_Error_CreateStackOverflow(js);
  
  switch (yyjson_get_type(val)) {
  case YYJSON_TYPE_NULL: return Ant_Value_Null;
  case YYJSON_TYPE_BOOL: return Ant_Value_FromBool(yyjson_get_bool(val));
  
  case YYJSON_TYPE_STR: {
    ant_value_t str = js_mkstr(js, yyjson_get_str(val), yyjson_get_len(val));
    if (is_err(str)) return str;
    if (!json_temp_pin(roots, str)) return json_parse_oom(js);
    return str;
  }
  
  case YYJSON_TYPE_NUM: return json_number_value(val);
  
  case YYJSON_TYPE_ARR: {
    size_t count = yyjson_arr_size(val);
    if (json_array_is_numeric(val, count)) {
      ant_value_t *data;
      ant_value_t numbers = Ant_Array_CreateUninit(js, (uint32_t)count, (uint32_t)count, &data);
      if (is_err(numbers)) return numbers;

      yyjson_val *item = unsafe_yyjson_get_first(val);
      for (size_t i = 0; i < count; i++) data[i] = json_number_value(item + i);
      if (!json_temp_pin(roots, numbers)) return json_parse_oom(js);
      return numbers;
    }

    ant_value_t arr = Ant_Array_Create(js);
    if (is_err(arr)) return arr;
    if (!json_temp_pin(roots, arr)) return json_parse_oom(js);

    if (count > MAX_DENSE_INITIAL_CAP) js_arr_reserve(js, arr, (uint32_t)count);

    size_t idx, max;
    yyjson_val *item;
    size_t mark = roots->len;
    ant_shape_t *previous = NULL;

    yyjson_arr_foreach(val, idx, max, item) {
      ant_value_t elem = yyjson_to_jsval(js, item, roots, previous);
      if (is_err(elem)) {
        ant_shape_release(previous);
        return elem;
      }
      js_arr_push(js, arr, elem);
      if (vtype(elem) == kTypeObject) {
        ant_shape_t *next = js_obj_ptr(elem)->shape;
        ant_shape_retain(next);
        ant_shape_release(previous);
        previous = next;
      }
      gc_temp_root_truncate(roots, mark);
    }

    ant_shape_release(previous);
    return arr;
  }
  
  case YYJSON_TYPE_OBJ: {
    ant_value_t obj = Ant_Object_Create(js);
    if (is_err(obj)) return obj;
    if (!json_temp_pin(roots, obj)) return json_parse_oom(js);

    ant_object_t *ptr = js_obj_ptr(js_as_obj(obj));
    size_t count = yyjson_obj_size(val);
    if (count > UINT32_MAX) return json_parse_oom(js);
    
    bool prepared = expected || count >= JSON_BULK_LAYOUT_MIN_PROPS;
    bool duplicates = false;
    
    if (prepared) {
      if (!json_prepare_object(js, ptr, val, expected, &duplicates)) return json_parse_oom(js);
    } else if (count > 1 && !js_obj_ensure_prop_capacity(js, ptr, (uint32_t)count)) return json_parse_oom(js);

    size_t idx, max; yyjson_val *key, *item;
    size_t mark = roots->len;

    yyjson_obj_foreach(val, idx, max, key, item) {
      ant_value_t v = yyjson_to_jsval(js, item, roots, NULL);
      if (is_err(v)) return v;
      if (!prepared) {
        if (is_err(mkprop_append_fast(js, obj, yyjson_get_str(key), yyjson_get_len(key), v)))
          return json_parse_oom(js);
        gc_temp_root_truncate(roots, mark);
        continue;
      }
      uint32_t slot = (uint32_t)idx;
      if (duplicates) {
        const char *interned = intern_find(js, yyjson_get_str(key), yyjson_get_len(key));
        int32_t found = ant_shape_lookup_interned(ptr->shape, interned);
        assert(found >= 0);
        slot = (uint32_t)found;
      }
      ant_object_prop_set_unchecked(ptr, slot, v);
      gc_write_barrier(js, ptr, v);
      gc_temp_root_truncate(roots, mark);
    }

    return obj;
  }
  
  default: return Ant_Value_Undefined; }
}

/*
 * Snapshot of the parsed document, taken before the reviver runs, so that each
 * primitive the reviver has not modified can be handed its source text. Nodes
 * mirror the value tree: children are contiguous, indexed by element for arrays
 * and by shape slot for objects. The original values live in a parallel JS array
 * that keeps them alive for the identity check.
 */
typedef struct {
  uint32_t offset;
  uint32_t length;
  uint32_t children;
  uint32_t count;
  ant_shape_t *shape;
} json_source_node_t;

typedef struct {
  ant_t *js;
  gc_temp_root_scope_t *roots;
  ant_value_t reviver;
  ant_value_t values;
  const char *text;
  const char *end;
  json_source_node_t *nodes;
  uint32_t used;
  bool wants_context;
} json_reviver_t;

static constexpr uint32_t JSON_NO_NODE = UINT32_MAX;

static const char *json_skip_space(const json_reviver_t *rv, const char *p) {
  while (p < rv->end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
  return p;
}

static const char *json_skip_string(const char *p) {
  for (p++; *p != '"'; p++) if (*p == '\\') p++;
  return p + 1;
}

static inline uint32_t json_node_slot(json_reviver_t *rv, const json_source_node_t *node, const char *key, size_t len) {
  const char *interned = intern_find(rv->js, key, len);
  int32_t slot = interned ? ant_shape_lookup_interned(node->shape, interned) : -1;
  return slot >= 0 && (uint32_t)slot < node->count ? (uint32_t)slot : JSON_NO_NODE;
}

// The parser already accepted the text, so this scan does not validate it.
// JSON_NO_NODE skips a value that a later duplicate key replaced.
static const char *json_source_scan(
  json_reviver_t *rv, uint32_t index, yyjson_val *val, ant_value_t value, const char *p
) {
  json_source_node_t *node = index == JSON_NO_NODE ? NULL : &rv->nodes[index];
  if (node) {
    ant_object_t *values = js_obj_ptr(rv->values);
    values->u.array.data[index] = value;
    gc_write_barrier_elem(rv->js, values, index, value);
  }

  p = json_skip_space(rv, p);
  yyjson_type type = yyjson_get_type(val);
  size_t idx, max;
  yyjson_val *key, *item;

  if (type == YYJSON_TYPE_ARR) {
    if (node) {
      node->children = rv->used;
      node->count = (uint32_t)yyjson_arr_size(val);
      rv->used += node->count;
    }
    p = json_skip_space(rv, p + 1);
    yyjson_arr_foreach(val, idx, max, item) {
      p = node
        ? json_source_scan(rv, node->children + (uint32_t)idx, item, js_arr_get(rv->js, value, (ant_offset_t)idx), p)
        : json_source_scan(rv, JSON_NO_NODE, item, Ant_Value_Undefined, p);
      if (*p == ',') p++;
    }
    return json_skip_space(rv, p + 1);
  }

  if (type == YYJSON_TYPE_OBJ) {
    ant_object_t *obj = node ? js_obj_ptr(js_as_obj(value)) : NULL;
    if (node) {
      node->children = rv->used;
      node->count = ant_shape_count(obj->shape);
      node->shape = obj->shape;
      ant_shape_retain(obj->shape);
      rv->used += node->count;
      yyjson_obj_foreach(val, idx, max, key, item) {
        uint32_t slot = json_node_slot(rv, node, yyjson_get_str(key), yyjson_get_len(key));
        rv->nodes[node->children + slot].offset = (uint32_t)idx;
      }
    }
    p = json_skip_space(rv, p + 1);
    yyjson_obj_foreach(val, idx, max, key, item) {
      p = json_skip_space(rv, json_skip_string(json_skip_space(rv, p))) + 1;
      uint32_t slot = node ? json_node_slot(rv, node, yyjson_get_str(key), yyjson_get_len(key)) : 0;
      bool last = node && rv->nodes[node->children + slot].offset == (uint32_t)idx;
      p = last
        ? json_source_scan(rv, node->children + slot, item, ant_object_prop_get_unchecked(obj, slot), p)
        : json_source_scan(rv, JSON_NO_NODE, item, Ant_Value_Undefined, p);
      if (*p == ',') p++;
    }
    return json_skip_space(rv, p + 1);
  }

  const char *start = p;
  if (type == YYJSON_TYPE_STR) p = json_skip_string(p);
  else while (p < rv->end && *p > ' ' && *p != ',' && *p != ']' && *p != '}') p++;

  if (node) {
    node->offset = (uint32_t)(start - rv->text);
    node->length = (uint32_t)(p - start);
  }
  return json_skip_space(rv, p);
}

static bool json_source_snapshot(json_reviver_t *rv, yyjson_doc *doc, ant_value_t value) {
  size_t count = yyjson_doc_get_val_count(doc);
  if (count >= JSON_NO_NODE) return false;

  ant_value_t *data;
  rv->values = Ant_Array_CreateUninit(rv->js, (uint32_t)count, (uint32_t)count, &data);
  if (is_err(rv->values)) return false;
  for (size_t i = 0; i < count; i++) data[i] = Ant_Value_Undefined;
  if (!json_temp_pin(rv->roots, rv->values)) return false;

  rv->nodes = calloc(count, sizeof(*rv->nodes));
  if (!rv->nodes) return false;

  rv->used = 1;
  json_source_scan(rv, 0, yyjson_doc_get_root(doc), value, rv->text);
  return true;
}

static void json_source_free(json_reviver_t *rv) {
  for (uint32_t i = 0; i < rv->used; i++) ant_shape_release(rv->nodes[i].shape);
  free(rv->nodes);
}

// Most revivers take (key, value) and cannot see the context argument at all.
static bool json_reviver_wants_context(ant_value_t reviver) {
  const sv_closure_t *closure = vtype(reviver) == kTypeFunction ? js_func_closure(reviver) : NULL;
  const sv_func_t *func = closure ? closure->func : NULL;
  if (!func || !func->code_len || closure->bound_argc || func->param_count > 2 || func->has_dynamic_eval) return true;

  for (const uint8_t *ip = func->code, *end = ip + func->code_len; ip < end; ip += sv_op_size[*ip])
    if (*ip == OP_REST || *ip == OP_SPECIAL_OBJ) return true;
  return false;
}

static ant_value_t json_revive(json_reviver_t *rv, ant_value_t holder, ant_value_t key, uint32_t index);

static ant_value_t json_revive_property(json_reviver_t *rv, ant_value_t holder, ant_value_t key, uint32_t index) {
  ant_value_t value = json_revive(rv, holder, key, index);
  if (is_err(value)) return value;
  if (vtype(value) != kTypeUndefined) return js_create_data_property(rv->js, holder, key, value);

  size_t len;
  const char *str = js_getstr(rv->js, key, &len);
  return js_delete_prop_ordinary(rv->js, holder, str, len);
}

static ant_value_t json_revive_elements(json_reviver_t *rv, ant_value_t value, const json_source_node_t *node) {
  ant_offset_t length = 0;
  ant_value_t status = proxy_aware_length(rv->js, value, &length);

  for (ant_offset_t i = 0; !is_err(status) && i < length; i++) {
    char buf[32];
    ant_value_t key = js_mkstr(rv->js, buf, uint_to_str(buf, sizeof(buf), (uint64_t)i));
    if (is_err(key)) return key;
    uint32_t child = node && i < node->count ? node->children + (uint32_t)i : JSON_NO_NODE;
    status = json_revive_property(rv, value, key, child);
  }

  return status;
}

static ant_value_t json_revive_members(json_reviver_t *rv, ant_value_t value, const json_source_node_t *node) {
  ant_t *js = rv->js;
  ant_value_t keys = json_snapshot_keys(js, value);
  if (is_err(keys)) return keys;

  ant_value_t status = Ant_Value_Undefined;
  ant_offset_t count = js_arr_len(js, keys);

  for (ant_offset_t i = 0; !is_err(status) && i < count; i++) {
    ant_value_t key = js_arr_get(js, keys, i);
    uint32_t child = JSON_NO_NODE;
    if (node) {
      size_t len;
      const char *str = js_getstr(js, key, &len);
      child = json_node_slot(rv, node, str, len);
      if (child != JSON_NO_NODE) child += node->children;
    }
    status = json_revive_property(rv, value, key, child);
  }

  return status;
}

static ant_value_t json_revive(json_reviver_t *rv, ant_value_t holder, ant_value_t key, uint32_t index) {
  ant_t *js = rv->js;
  if (__builtin_expect(sv_check_c_stack_overflow(js), 0)) return Ant_Error_CreateStackOverflow(js);

  size_t key_len;
  const char *key_str = js_getstr(js, key, &key_len);
  ant_value_t value = js_getprop_fallback_len(js, holder, key_str, key_len);
  if (is_err(value)) return value;

  const json_source_node_t *node = NULL;
  if (index != JSON_NO_NODE && same_value_values(js, js_arr_get(js, rv->values, index), value)) node = &rv->nodes[index];

  bool primitive = !is_object_type(value) && vtype(value) != kTypeBuiltin;
  ant_value_t walked = Ant_Value_Undefined;
  if (is_array_value(value)) walked = json_revive_elements(rv, value, node);
  else if (!primitive) walked = json_revive_members(rv, value, node);
  if (is_err(walked)) return walked;

  ant_value_t context = rv->wants_context ? Ant_Object_Create(js) : Ant_Value_Undefined;
  if (is_err(context)) return context;
  if (node && primitive) {
    ant_value_t source = js_mkstr(js, rv->text + node->offset, node->length);
    if (is_err(source)) return source;
    js_set(js, context, "source", source);
  }

  ant_value_t args[3] = { key, value, context };
  return sv_vm_call(js->vm, js, rv->reviver, holder, args, rv->wants_context ? 3 : 2, NULL, Ant_Value_Undefined);
}

static ant_value_t json_revive_document(
  ant_t *js, gc_temp_root_scope_t *roots, ant_value_t reviver,
  yyjson_doc *doc, const char *text, size_t len, ant_value_t value
) {
  json_reviver_t rv = { .js = js, .roots = roots, .reviver = reviver, .text = text, .end = text + len };
  ant_value_t root = Ant_Object_Create(js), root_key = js_mkstr(js, "", 0);
  if (is_err(root)) return root;
  if (is_err(root_key)) return root_key;
  if (!json_temp_pin(roots, reviver) || !json_temp_pin(roots, root)) return json_parse_oom(js);

  js_set(js, root, "", value);
  rv.wants_context = json_reviver_wants_context(reviver);
  ant_value_t result = rv.wants_context && !json_source_snapshot(&rv, doc, value)
    ? json_parse_oom(js)
    : json_revive(&rv, root, root_key, rv.wants_context ? 0 : JSON_NO_NODE);
  json_source_free(&rv);
  return result;
}

ant_value_t js_json_parse(ant_params_t) {
  ant_value_t text = nargs > 0 ? args[0] : Ant_Value_Undefined;
  if (vtype(text) != kTypeString) {
    if (vtype(text) == kTypeSymbol)
      return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot convert a Symbol value to a string");
    text = coerce_to_str(js, text);
    if (is_err(text)) return text;
  }
  
  ant_value_t root_storage[32];
  gc_temp_root_scope_t temp_roots;
  gc_temp_root_scope_begin_with(js, &temp_roots, root_storage, 32);
  
  size_t len;
  char *json_str = js_getstr(js, text, &len);

  _Alignas(16) char pool[4096];
  yyjson_alc pool_alc;
  size_t pool_need = yyjson_read_max_memory_usage(len, 0);
  bool use_pool = pool_need && pool_need <= sizeof(pool) && yyjson_alc_pool_init(&pool_alc, pool, sizeof(pool));
  yyjson_doc *doc = json_read_doc(json_str, len, use_pool ? &pool_alc : NULL);

  if (!doc) {
    gc_temp_root_scope_end(&temp_roots);
    return js_mkerr_typed(js, JS_ERR_SYNTAX, "JSON.parse: unexpected character");
  }
  
  ant_value_t result = yyjson_to_jsval(js, yyjson_doc_get_root(doc), &temp_roots, NULL);
  if (!is_err(result) && nargs >= 2 && is_callable(args[1])) {
    result = json_temp_pin(&temp_roots, text)
      ? json_revive_document(js, &temp_roots, args[1], doc, json_str, len, result)
      : json_parse_oom(js);
  }
  
  yyjson_doc_free(doc);
  gc_temp_root_scope_end(&temp_roots);
  return result;
}

static bool json_raw_text_valid(const char *text, size_t len) {
  if (len == 0) return false;

  static const char edges[] = { 0x09, 0x0A, 0x0D, 0x20 };
  for (size_t i = 0; i < sizeof(edges); i++)
    if (text[0] == edges[i] || text[len - 1] == edges[i]) return false;

  yyjson_doc *doc = json_read_doc(text, len, NULL);
  if (!doc) return false;

  yyjson_val *root = yyjson_doc_get_root(doc);
  bool primitive = root && !yyjson_is_obj(root) && !yyjson_is_arr(root);
  yyjson_doc_free(doc);

  return primitive;
}

ant_value_t js_json_raw_json(ant_params_t) {
  ant_value_t text = nargs > 0 ? args[0] : Ant_Value_Undefined;
  if (vtype(text) == kTypeSymbol)
    return js_mkerr_typed(js, JS_ERR_TYPE, "Cannot convert a Symbol value to a string");

  text = coerce_to_str(js, text);
  if (is_err(text)) return text;

  size_t len = 0;
  const char *bytes = js_getstr(js, text, &len);
  if (!json_raw_text_valid(bytes, len))
    return js_mkerr_typed(js, JS_ERR_SYNTAX, "Invalid value for JSON.rawJSON");

  GC_ROOT_SCOPE(mark, js);
  GC_ROOT_PIN(js, text);
  ant_value_t raw = Ant_Object_CreateBare(js);
  GC_ROOT_PIN(js, raw);

  js_set(js, raw, "rawJSON", text);
  js_set_native(raw, NULL, JSON_RAW_NATIVE_TAG);
  js_set_slot(raw, SLOT_PRIMITIVE, Ant_Value_Null);
  ant_value_t frozen = builtin_object_freeze(js, &raw, 1, Ant_Value_Undefined, Ant_Value_Undefined, Ant_Value_Undefined);

  return is_err(frozen) ? frozen : raw;
}

ant_value_t js_json_is_raw_json(ant_params_t) {
  return Ant_Value_FromBool(nargs > 0 && json_is_raw(args[0]));
}

ant_value_t json_parse_value(ant_t *js, ant_value_t value) {
  ant_value_t args[1] = { value };
  return js_json_parse(js, args, 1, Ant_Value_Undefined, Ant_Value_Undefined, Ant_Value_Undefined);
}
