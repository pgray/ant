#include <compat.h> // IWYU pragma: keep

#include "graph.h"

#include "cfunc.h"
#include "descriptors.h"
#include "errors.h"
#include "gc/roots.h"
#include "internal.h"
#include "keys.h"
#include "shapes.h"
#include "silver/engine.h"
#include "silver/eval_env.h"
#include "utils.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  const esm_module_t *module;
  const char *name;
} resolve_step_t;

typedef struct {
  resolve_step_t *steps;
  int count;
  int cap;
} resolve_set_t;

static bool resolve_set_enter(resolve_set_t *set, const esm_module_t *mod, const char *name) {
  for (int i = 0; i < set->count; i++)
    if (set->steps[i].module == mod && set->steps[i].name == name) return false;

  if (set->count == set->cap) {
    int cap = set->cap ? set->cap * 2 : 16;
    resolve_step_t *steps = realloc(set->steps, (size_t)cap * sizeof(*steps));
    if (!steps) return false;
    set->steps = steps;
    set->cap = cap;
  }
  set->steps[set->count++] = (resolve_step_t){ mod, name };
  return true;
}

static bool is_default_name(esm_name_t name) {
  return name.len == 7 && memcmp(name.str, "default", 7) == 0;
}

static bool export_same_binding(const esm_export_t *a, const esm_export_t *b) {
  return a->kind == b->kind && a->owner == b->owner && a->phase == b->phase && a->target.str == b->target.str;
}

static bool module_is_static(const esm_module_t *mod) {
  return mod && mod->record;
}

static esm_export_t export_dynamic(int request, esm_name_t name) {
  return (esm_export_t){ .kind = ESM_EXPORT_DYNAMIC, .target = name, .request = request };
}

static esm_export_t resolve_export(const esm_module_t *mod, esm_name_t name, resolve_set_t *set);

static esm_export_t resolve_request(const esm_record_t *record, int index, esm_name_t name, resolve_set_t *set) {
  const esm_request_t *request = &record->requests[index];
  if (!module_is_static(request->module)) return export_dynamic(index, name);

  esm_export_t found = resolve_export(request->module, name, set);
  if (found.kind == ESM_EXPORT_DYNAMIC || (found.kind == ESM_EXPORT_MISSING && request->module->builtin)) return export_dynamic(index, name);
  return found;
}

static esm_export_t resolve_entry(const esm_module_t *mod, const esm_export_t *item, resolve_set_t *set) {
  esm_export_t found = *item;

  switch (item->kind) {
    case ESM_EXPORT_LOCAL:
      found.kind = ESM_EXPORT_BOUND;
      found.owner = (esm_module_t *)mod;
      return found;
    case ESM_EXPORT_INDIRECT:
      return resolve_request(mod->record, item->request, item->target, set);
    case ESM_EXPORT_NAMESPACE:
      if (!found.owner) found.owner = mod->record->requests[item->request].module;
      return found;
    default:
      return found;
  }
}

static esm_export_t resolve_star(const esm_module_t *mod, esm_name_t name, resolve_set_t *set) {
  const esm_record_t *record = mod->record;
  esm_export_t result = { .kind = ESM_EXPORT_MISSING };
  bool dynamic = false;

  for (int i = 0; i < record->star_count; i++) {
    esm_export_t found = resolve_request(record, record->stars[i], name, set);
    if (found.kind == ESM_EXPORT_AMBIGUOUS) return found;
    if (found.kind == ESM_EXPORT_DYNAMIC && !dynamic) {
      dynamic = true;
      if (result.kind == ESM_EXPORT_MISSING) result = found;
      continue;
    }
    if (found.kind == ESM_EXPORT_MISSING || found.kind == ESM_EXPORT_DYNAMIC) continue;
    if (result.kind == ESM_EXPORT_MISSING || result.kind == ESM_EXPORT_DYNAMIC) result = found;
    else if (!export_same_binding(&result, &found)) return (esm_export_t){ .kind = ESM_EXPORT_AMBIGUOUS };
  }

  return result;
}

static esm_export_t resolve_export(const esm_module_t *mod, esm_name_t name, resolve_set_t *set) {
  const esm_record_t *record = mod->record;
  const esm_export_t *own = esm_exports_find(&record->exports, name.str);

  if (record->linked) {
    if (own) return resolve_entry(mod, own, set);
    bool dynamic = record->dynamic && !is_default_name(name);
    return (esm_export_t){ .kind = dynamic ? ESM_EXPORT_DYNAMIC : ESM_EXPORT_MISSING };
  }

  if (!resolve_set_enter(set, mod, name.str)) return (esm_export_t){ .kind = ESM_EXPORT_MISSING };
  if (own) return resolve_entry(mod, own, set);
  if (is_default_name(name)) return (esm_export_t){ .kind = ESM_EXPORT_MISSING };

  return resolve_star(mod, name, set);
}

static esm_export_t resolve_from(const esm_record_t *record, int request, esm_name_t name) {
  resolve_set_t set = {0};
  esm_export_t found = resolve_request(record, request, name, &set);
  free(set.steps);
  return found;
}

static ant_value_t link_error(ant_t *js, const esm_module_t *mod, const esm_request_t *request, esm_name_t name, esm_export_kind_t kind) {
  const char *previous = js->filename;
  js_set_filename(js, mod->resolved_path);
  ant_value_t err = js_mkerr_typed(
    js, JS_ERR_SYNTAX,
    kind == ESM_EXPORT_AMBIGUOUS
      ? "The requested module '%s' contains conflicting star exports for name '%.*s'"
      : "The requested module '%s' does not provide an export named '%.*s'",
    request->module ? request->module->resolved_path : request->specifier.str, (int)name.len, name.str
  );
  js_set_filename(js, previous);
  return err;
}

static bool export_resolved(const esm_export_t *item) {
  return item->kind != ESM_EXPORT_MISSING && item->kind != ESM_EXPORT_AMBIGUOUS;
}

static ant_value_t link_indirect_exports(ant_t *js, esm_module_t *mod) {
  esm_record_t *record = mod->record;

  for (uint32_t i = 0; i < record->exports.count; i++) {
    esm_export_t *item = &record->exports.items[i];
    if (item->kind == ESM_EXPORT_NAMESPACE) item->owner = record->requests[item->request].module;
    if (item->kind == ESM_EXPORT_LOCAL) {
      item->kind = ESM_EXPORT_BOUND;
      item->owner = mod;
    }
    if (item->kind != ESM_EXPORT_INDIRECT) continue;

    esm_name_t name = item->name;
    esm_export_t found = resolve_from(record, item->request, item->target);
    if (!export_resolved(&found) && !record->typescript)
      return link_error(js, mod, &record->requests[item->request], item->target, found.kind);

    if (found.kind == ESM_EXPORT_DYNAMIC) found = export_dynamic(item->request, item->target);
    if (found.kind == ESM_EXPORT_NAMESPACE && found.request >= 0 && !found.owner) found = export_dynamic(item->request, item->target);
    found.name = name;
    *item = found;
  }

  return Ant_Value_Undefined;
}

static bool link_star_name(esm_module_t *mod, int request, const esm_export_t *source, uint32_t own_count) {
  esm_exports_t *exports = &mod->record->exports;
  if (is_default_name(source->name)) return true;

  esm_export_t found = *source;
  if (found.kind == ESM_EXPORT_NAMESPACE && !found.owner) found.kind = ESM_EXPORT_DYNAMIC;
  if (found.kind == ESM_EXPORT_DYNAMIC) found = export_dynamic(request, source->name);
  found.name = source->name;

  bool added = false;
  esm_export_t *item = esm_exports_add(exports, source->name, &added);
  if (!item) return false;
  if (!added) {
    if (item - exports->items < own_count || item->kind == ESM_EXPORT_AMBIGUOUS) return true;
    if (found.kind == ESM_EXPORT_DYNAMIC || export_same_binding(item, &found)) return true;
    if (item->kind != ESM_EXPORT_DYNAMIC) {
      item->kind = ESM_EXPORT_AMBIGUOUS;
      return true;
    }
  }
  *item = found;
  return true;
}

typedef struct {
  const esm_module_t **modules;
  int count;
  int cap;
  esm_exports_t names;
  bool dynamic;
  bool failed;
} star_walk_t;

static void collect_star_names(star_walk_t *walk, const esm_module_t *mod) {
  for (int i = 0; i < walk->count; i++) if (walk->modules[i] == mod) return;
  if (walk->count == walk->cap) {
    int cap = walk->cap ? walk->cap * 2 : 8;
    const esm_module_t **modules = realloc(walk->modules, (size_t)cap * sizeof(*modules));
    if (!modules) {
      walk->failed = true;
      return;
    }
    walk->modules = modules;
    walk->cap = cap;
  }
  bool root = walk->count == 0;
  walk->modules[walk->count++] = mod;

  const esm_record_t *record = mod->record;
  for (uint32_t i = 0; !root && i < record->exports.count; i++) {
    bool added = false;
    esm_name_t name = record->exports.items[i].name;
    if (is_default_name(name)) continue;
    if (!esm_exports_add(&walk->names, name, &added)) walk->failed = true;
  }

  walk->dynamic |= record->linked && record->dynamic;
  if (record->linked) return;
  for (int i = 0; i < record->star_count; i++) {
    const esm_module_t *target = record->requests[record->stars[i]].module;
    if (module_is_static(target)) collect_star_names(walk, target);
    else walk->dynamic = true;
  }
}

// Modules on a cycle may star-export peers whose own names are not final yet.
static bool link_cyclic_stars(esm_module_t *mod) {
  esm_record_t *record = mod->record;
  star_walk_t walk = {0};
  collect_star_names(&walk, mod);

  for (uint32_t i = 0; !walk.failed && i < walk.names.count; i++) {
    esm_name_t name = walk.names.items[i].name;
    if (esm_exports_find(&record->exports, name.str)) continue;

    resolve_set_t set = {0};
    esm_export_t found = resolve_star(mod, name, &set);
    free(set.steps);
    if (found.kind == ESM_EXPORT_MISSING) continue;

    bool added = false;
    esm_export_t *item = esm_exports_add(&record->exports, name, &added);
    if (!item) {
      walk.failed = true;
      break;
    }
    found.name = name;
    *item = found;
  }

  record->dynamic |= walk.dynamic;
  free(walk.modules);
  free(walk.names.items);
  free(walk.names.index);
  return !walk.failed;
}

static bool link_star_exports(esm_module_t *mod) {
  esm_record_t *record = mod->record;
  uint32_t own_count = record->exports.count;

  for (int i = 0; i < record->star_count; i++) {
    const esm_module_t *target = record->requests[record->stars[i]].module;
    if (module_is_static(target) && !target->record->linked) return link_cyclic_stars(mod);
  }

  for (int i = 0; i < record->star_count; i++) {
    const esm_module_t *target = record->requests[record->stars[i]].module;
    if (!module_is_static(target)) {
      record->dynamic = true;
      continue;
    }
    record->dynamic |= target->record->dynamic;
    for (uint32_t j = 0; j < target->record->exports.count; j++)
      if (!link_star_name(mod, record->stars[i], &target->record->exports.items[j], own_count)) return false;
  }

  return true;
}

static ant_value_t link_imports(ant_t *js, const esm_module_t *mod) {
  const esm_record_t *record = mod->record;
  if (record->typescript) return Ant_Value_Undefined;

  for (int i = 0; i < record->import_count; i++) {
    const esm_import_t *import = &record->imports[i];
    const esm_request_t *request = &record->requests[import->request];
    if (!import->name.str || !module_is_static(request->module)) continue;

    esm_export_t found = resolve_from(record, import->request, import->name);
    if (!export_resolved(&found)) return link_error(js, mod, request, import->name, found.kind);
  }

  return Ant_Value_Undefined;
}

static ant_value_t uninitialized_export(ant_params_t) {
  size_t len = 0;
  const char *name = js_getstr(js, js_func_data(call_func), &len);
  return js_mkerr_typed(js, JS_ERR_REFERENCE, "Cannot access '%.*s' before initialization", (int)len, name);
}

static bool namespace_slot_uninitialized(const ant_object_t *ptr, int32_t slot) {
  const ant_shape_prop_t *prop = slot < 0 ? NULL : ant_shape_prop_at(ptr->shape, (uint32_t)slot);
  return prop && prop->has_getter && js_cfunc_same_entrypoint(js_get_slot(prop->getter, SLOT_CFUNC), uninitialized_export);
}

ant_value_t esm_check_initialized(ant_t *js, ant_value_t ns, const char *interned) {
  const ant_object_t *ptr = js_obj_ptr(js_as_obj(ns));
  for (uint32_t i = 0; i < ant_shape_count(ptr->shape); i++) {
    const ant_shape_prop_t *prop = ant_shape_prop_at(ptr->shape, i);
    if (interned && (prop->type != ANT_SHAPE_KEY_STRING || prop->key.interned != interned)) continue;
    if (namespace_slot_uninitialized(ptr, (int32_t)i)) return js_call_getter(js, ns, prop->getter);
  }
  return Ant_Value_Undefined;
}

bool esm_namespace_uninitialized(ant_value_t ns, const char *interned) {
  const ant_object_t *ptr = js_obj_ptr(js_as_obj(ns));
  if (!interned || !ptr || !ptr->shape || !js_is_namespace_object(ns)) return false;
  return namespace_slot_uninitialized(ptr, ant_shape_lookup_interned(ptr->shape, interned));
}

static void namespace_declare_uninitialized(ant_t *js, ant_value_t ns, esm_name_t name) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t key = js_mkstr(js, name.str, name.len);
  GC_ROOT_PIN(js, key);
  ant_value_t getter = js_heavy_mkfun(js, uninitialized_export, key);
  GC_ROOT_PIN(js, getter);
  js_set_getter_desc(js, js_as_obj(ns), name.str, name.len, getter, JS_DESC_E);
}

static ant_value_t namespace_store(ant_t *js, ant_value_t ns, const char *name, size_t len, ant_value_t value) {
  ant_object_t *ptr = js_obj_ptr(js_as_obj(ns));
  const char *interned = intern_string(js, name, len);
  int32_t slot = ptr && ptr->shape && interned ? ant_shape_lookup_interned(ptr->shape, interned) : -1;

  if (__builtin_expect(namespace_slot_uninitialized(ptr, slot), 0)) {
    if (!js_obj_ensure_unique_shape(ptr) || !ant_shape_set_data_slot(js, ptr->shape, (uint32_t)slot, ANT_PROP_ATTR_ENUMERABLE))
      return js_mkerr(js, "oom");
  }

  ant_value_t stored = setprop_cstr_attrs(js, ns, name, len, value, ANT_PROP_ATTR_ENUMERABLE);
  if (is_err(stored)) return stored;
  if (len == 7 && memcmp(name, "default", 7) == 0) js_set_slot_wb(js, ns, SLOT_DEFAULT, value);
  return Ant_Value_Undefined;
}

// Re-exporting namespaces hold copies of a binding, so every write reaches them too.
static ant_value_t namespace_store_aliases(ant_t *js, ant_value_t aliases, const char *name, size_t len, ant_value_t value) {
  ant_value_t targets;
  if (!js_try_get_own_data_prop(js, aliases, name, len, &targets)) return Ant_Value_Undefined;

  for (ant_offset_t i = 0; i + 1 < js_arr_len(js, targets); i += 2) {
    size_t alias_len = 0;
    const char *alias = js_getstr(js, js_arr_get(js, targets, i + 1), &alias_len);
    ant_value_t stored = namespace_store(js, js_arr_get(js, targets, i), alias, alias_len, value);
    if (is_err(stored)) return stored;
  }
  return Ant_Value_Undefined;
}

ant_value_t esm_export_value(ant_t *js, ant_value_t ns, const char *name, size_t len, ant_value_t value) {
  if (vtype(ns) != kTypeObject) return js_mkerr_typed(js, JS_ERR_SYNTAX, "export used outside module");

  ant_object_t *ptr = js_obj_ptr(ns);
  int32_t slot = ptr->shape ? ant_shape_lookup_interned(ptr->shape, name) : -1;
  bool declared = slot >= 0 && !ant_shape_prop_at(ptr->shape, (uint32_t)slot)->has_getter && !is_default_name((esm_name_t){ name, (uint32_t)len });

  ant_value_t stored = Ant_Value_Undefined;
  if (__builtin_expect(declared, 1)) store_own_data_slot(js, ptr, (uint32_t)slot, name, value);
  else stored = namespace_store(js, ns, name, len, value);
  if (is_err(stored)) return stored;

  ant_value_t aliases = js_get_slot(ns, SLOT_MODULE_ALIASES);
  return is_object_type(aliases) ? namespace_store_aliases(js, aliases, name, len, value) : Ant_Value_Undefined;
}

static ant_value_t namespace_add_alias(ant_t *js, ant_value_t owner, esm_name_t key, ant_value_t ns, esm_name_t name) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t aliases = js_get_slot(owner, SLOT_MODULE_ALIASES);
  GC_ROOT_PIN(js, aliases);

  if (!is_object_type(aliases)) {
    aliases = Ant_Object_CreateBare(js);
    if (is_err(aliases)) return aliases;
    js_set_slot_wb(js, owner, SLOT_MODULE_ALIASES, aliases);
  }

  ant_value_t targets;
  if (!js_try_get_own_data_prop(js, aliases, key.str, key.len, &targets)) {
    targets = Ant_Array_Create(js);
    ant_value_t stored = setprop_cstr(js, aliases, key.str, key.len, targets);
    if (is_err(stored)) return stored;
  }
  GC_ROOT_PIN(js, targets);

  js_arr_push(js, targets, ns);
  js_arr_push(js, targets, js_mkstr(js, name.str, name.len));
  return Ant_Value_Undefined;
}

ant_value_t esm_request_namespace(ant_t *js, const esm_request_t *request) {
  return request->module ? esm_phase_object(js, request->module, request->phase) : request->ns;
}

static int export_order(const void *left, const void *right) {
  const esm_export_t *a = *(const esm_export_t *const *)left;
  const esm_export_t *b = *(const esm_export_t *const *)right;
  uint32_t shared = a->name.len < b->name.len ? a->name.len : b->name.len;
  int order = memcmp(a->name.str, b->name.str, shared);
  return order ? order : (a->name.len > b->name.len) - (a->name.len < b->name.len);
}

static ant_value_t namespace_bind(ant_t *js, esm_module_t *mod, const esm_export_t *item) {
  ant_value_t ns = mod->namespace_obj;

  if (item->kind == ESM_EXPORT_NAMESPACE) {
    ant_value_t value = item->owner ? esm_phase_object(js, item->owner, item->phase) : esm_request_namespace(js, &mod->record->requests[item->request]);
    return namespace_store(js, ns, item->name.str, item->name.len, value);
  }

  const esm_module_t *owner = item->owner;
  if (owner != mod || item->key.str != item->name.str) {
    if (!is_object_type(owner->namespace_obj)) return namespace_store(js, ns, item->name.str, item->name.len, Ant_Value_Undefined);
    ant_value_t aliased = namespace_add_alias(js, owner->namespace_obj, item->key, ns, item->name);
    if (is_err(aliased)) return aliased;
  }

  bool started = owner->status >= ESM_MODULE_EVALUATING;
  bool uninitialized = started
    ? esm_namespace_uninitialized(owner->namespace_obj, item->key.str)
    : owner->cyclic && item->binding == ESM_BINDING_LEXICAL;

  if (uninitialized) {
    namespace_declare_uninitialized(js, ns, item->name);
    return Ant_Value_Undefined;
  }

  ant_value_t value = Ant_Value_Undefined;
  if (started && !js_try_get_own_data_prop(js, owner->namespace_obj, item->key.str, item->key.len, &value)) value = Ant_Value_Undefined;
  return namespace_store(js, ns, item->name.str, item->name.len, value);
}

static ant_value_t populate_namespace(ant_t *js, esm_module_t *mod) {
  esm_exports_t *exports = &mod->record->exports;
  const esm_export_t **order = exports->count ? malloc(exports->count * sizeof(*order)) : NULL;
  if (exports->count && !order) return js_mkerr(js, "oom");

  uint32_t count = 0;
  for (uint32_t i = 0; i < exports->count; i++) {
    const esm_export_t *item = &exports->items[i];
    if (item->kind == ESM_EXPORT_BOUND || item->kind == ESM_EXPORT_NAMESPACE) order[count++] = item;
    else if (item->kind == ESM_EXPORT_DYNAMIC) mod->record->dynamic = true;
  }
  if (count > 1) qsort(order, count, sizeof(*order), export_order);

  ant_value_t result = Ant_Value_Undefined;
  for (uint32_t i = 0; i < count && !is_err(result); i++) result = namespace_bind(js, mod, order[i]);
  free(order);
  if (is_err(result)) return result;

  ant_object_t *ptr = js_obj_ptr(js_as_obj(mod->namespace_obj));
  bool open = mod->record->dynamic || mod->builtin || !js_is_namespace_object(mod->namespace_obj);
  if (ptr && !open) ptr->flags.extensible = 0;
  return Ant_Value_Undefined;
}

// A module on a cycle can run before the modules it re-exports, so its importers see those uninitialized too.
static void mark_exposed_owners(const esm_module_t *mod) {
  if (!mod->cyclic) return;
  const esm_exports_t *exports = &mod->record->exports;
  for (uint32_t i = 0; i < exports->count; i++) {
    const esm_export_t *item = &exports->items[i];
    if (item->kind != ESM_EXPORT_BOUND && item->kind != ESM_EXPORT_NAMESPACE) continue;
    if (item->owner && item->owner->record && item->owner->status == ESM_MODULE_LOADING) item->owner->cyclic = true;
  }
}

ant_value_t esm_link_modules(ant_t *js, const esm_module_list_t *modules) {
  for (int i = 0; i < modules->count; i++) {
    esm_module_t *mod = modules->items[i];
    ant_value_t linked = link_indirect_exports(js, mod);
    if (is_err(linked)) return linked;
    if (!link_star_exports(mod)) return js_mkerr(js, "oom");
    mod->record->linked = true;
  }

  for (int i = 0; i < modules->count; i++) {
    ant_value_t linked = link_imports(js, modules->items[i]);
    if (is_err(linked)) return linked;
  }

  // importers come after what they import, so owners are visited once all their importers were
  for (int i = modules->count - 1; i >= 0; i--) mark_exposed_owners(modules->items[i]);

  for (int i = 0; i < modules->count; i++) {
    ant_value_t populated = populate_namespace(js, modules->items[i]);
    if (is_err(populated)) return populated;
  }

  for (int i = 0; i < modules->count; i++) modules->items[i]->status = ESM_MODULE_LINKED;
  return Ant_Value_Undefined;
}

// Fills the namespace of a deferred import once the module it stands for has evaluated.
ant_value_t esm_mirror_namespace(ant_t *js, esm_module_t *mod, ant_value_t ns) {
  GC_ROOT_SCOPE(mark, js);
  ant_value_t source = mod->namespace_obj;
  ant_value_t keys = js_own_property_keys(js, source, false, false);
  if (is_err(keys)) return keys;
  GC_ROOT_PIN(js, keys);

  for (ant_offset_t i = 0; i < js_arr_len(js, keys); i++) {
    esm_name_t name = {0};
    size_t len = 0;
    const char *str = js_getstr(js, js_arr_get(js, keys, i), &len);
    if (len == 4 && memcmp(str, "then", 4) == 0) continue;
    name = (esm_name_t){ intern_string(js, str, len), (uint32_t)len };
    if (!name.str) return js_mkerr(js, "oom");

    const esm_export_t *item = mod->record ? esm_exports_find(&mod->record->exports, name.str) : NULL;
    if (item && item->kind == ESM_EXPORT_BOUND && is_object_type(item->owner->namespace_obj)) {
      ant_value_t aliased = namespace_add_alias(js, item->owner->namespace_obj, item->key, ns, name);
      if (is_err(aliased)) return aliased;
    }

    if (esm_namespace_uninitialized(source, name.str)) namespace_declare_uninitialized(js, ns, name);
    else {
      ant_value_t value = js_get(js, source, name.str);
      if (is_err(value)) return value;
      value = namespace_store(js, ns, name.str, name.len, value);
      if (is_err(value)) return value;
    }
  }
  return Ant_Value_Undefined;
}

static bool namespace_has(ant_t *js, ant_value_t ns, const char *name, size_t len) {
  if (!is_object_type(ns)) return false;
  prop_meta_t meta;
  return lkp(js, js_as_obj(ns), name, len).obj || lookup_string_prop_meta(js, js_as_obj(ns), name, len, &meta);
}

static ant_value_t copy_star_namespace(ant_t *js, esm_module_t *mod, const esm_request_t *request) {
  ant_value_t source = esm_request_namespace(js, request);
  if (!is_object_type(source)) return Ant_Value_Undefined;

  GC_ROOT_SCOPE(mark, js);
  ant_value_t keys = js_own_property_keys(js, source, false, true);
  if (is_err(keys)) return keys;
  GC_ROOT_PIN(js, keys);

  for (ant_offset_t i = 0; i < js_arr_len(js, keys); i++) {
    size_t len = 0;
    ant_value_t key = js_arr_get(js, keys, i);
    if (vtype(key) != kTypeString) continue;
    const char *name = js_getstr(js, key, &len);
    if (len == 7 && memcmp(name, "default", 7) == 0) continue;
    if (namespace_has(js, mod->namespace_obj, name, len)) continue;

    const char *interned = intern_string(js, name, len);
    const esm_export_t *declared = interned ? esm_exports_find(&mod->record->exports, interned) : NULL;
    if (declared && declared->kind != ESM_EXPORT_DYNAMIC) continue;

    ant_value_t value = js_get(js, source, name);
    if (is_err(value)) return value;
    GC_ROOT_SCOPE(value_mark, js);
    GC_ROOT_PIN(js, value);
    ant_value_t stored = esm_export_value(js, mod->namespace_obj, name, len, value);
    if (is_err(stored)) return stored;
  }
  return Ant_Value_Undefined;
}

// Names supplied by CommonJS, JSON, native and built-in modules exist only once those ran.
ant_value_t esm_link_dynamic_exports(ant_t *js, esm_module_t *mod) {
  const esm_record_t *record = mod->record;
  if (!record->dynamic) return Ant_Value_Undefined;

  for (uint32_t i = 0; i < record->exports.count; i++) {
    const esm_export_t *item = &record->exports.items[i];
    if (item->kind != ESM_EXPORT_DYNAMIC) continue;

    const esm_request_t *request = &record->requests[item->request];
    ant_value_t source = esm_request_namespace(js, request);
    bool is_default = is_default_name(item->target);
    if (!is_default && !namespace_has(js, source, item->target.str, item->target.len)) {
      if (record->typescript) continue;
      return link_error(js, mod, request, item->target, ESM_EXPORT_MISSING);
    }
    ant_value_t value = sv_eval_read_import(js, source, item->target.str, item->target.len, is_default);
    if (is_err(value)) return value;

    GC_ROOT_SCOPE(mark, js);
    GC_ROOT_PIN(js, value);
    ant_value_t stored = esm_export_value(js, mod->namespace_obj, item->name.str, item->name.len, value);
    if (is_err(stored)) return stored;
  }

  for (int i = 0; i < record->star_count; i++) {
    const esm_request_t *request = &record->requests[record->stars[i]];
    if (module_is_static(request->module) && !request->module->record->dynamic) continue;
    ant_value_t copied = copy_star_namespace(js, mod, request);
    if (is_err(copied)) return copied;
  }

  return Ant_Value_Undefined;
}
