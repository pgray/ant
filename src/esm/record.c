#include <compat.h> // IWYU pragma: keep

#include "graph.h"

#include "errors.h"
#include "internal.h"
#include "utf8.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  esm_name_t name;
  esm_binding_kind_t binding;
} record_declaration_t;

typedef struct {
  ant_t *js;
  esm_record_t *record;
  record_declaration_t *declarations;
  int request_cap;
  int import_cap;
  int import_request_cap;
  int star_cap;
  int declaration_count;
  int declaration_cap;
  bool failed;
  bool rejected;
} record_builder_t;

static void *record_grow(record_builder_t *b, void *items, int count, int *cap, size_t size) {
  if (count < *cap) return items;
  int next = *cap ? *cap * 2 : 8;
  void *grown = realloc(items, (size_t)next * size);
  if (!grown) {
    b->failed = true;
    return NULL;
  }
  *cap = next;
  return grown;
}

#define RECORD_PUSH(b, field, count, cap, ...) ({                                              \
  void *grown_ = record_grow((b), (field), (count), &(cap), sizeof(*(field)));                 \
  if (grown_) {                                                                                \
    (field) = grown_;                                                                          \
    (field)[(count)++] = __VA_ARGS__;                                                          \
  }                                                                                            \
})

bool esm_module_list_push(esm_module_list_t *list, esm_module_t *mod) {
  if (list->count == list->cap) {
    int cap = list->cap ? list->cap * 2 : 8;
    esm_module_t **items = realloc(list->items, (size_t)cap * sizeof(*items));
    if (!items) return false;
    list->items = items;
    list->cap = cap;
  }
  list->items[list->count++] = mod;
  return true;
}

static inline uint32_t export_hash(const char *name) {
  uintptr_t key = (uintptr_t)name >> 3;
  return (uint32_t)(key ^ (key >> 15)) * 2654435761u;
}

const esm_export_t *esm_exports_find(const esm_exports_t *exports, const char *name) {
  if (!exports->index_cap) return NULL;
  uint32_t mask = exports->index_cap - 1;
  for (uint32_t slot = export_hash(name) & mask; exports->index[slot]; slot = (slot + 1) & mask) {
    const esm_export_t *item = &exports->items[exports->index[slot] - 1];
    if (item->name.str == name) return item;
  }
  return NULL;
}

static bool exports_reindex(esm_exports_t *exports, uint32_t cap) {
  uint32_t *index = calloc(cap, sizeof(*index));
  if (!index) return false;
  for (uint32_t i = 0; i < exports->count; i++) {
    uint32_t slot = export_hash(exports->items[i].name.str) & (cap - 1);
    while (index[slot]) slot = (slot + 1) & (cap - 1);
    index[slot] = i + 1;
  }
  free(exports->index);
  exports->index = index;
  exports->index_cap = cap;
  return true;
}

esm_export_t *esm_exports_add(esm_exports_t *exports, esm_name_t name, bool *added) {
  esm_export_t *found = (esm_export_t *)esm_exports_find(exports, name.str);
  *added = !found;
  if (found) return found;

  if (exports->count == exports->cap) {
    uint32_t cap = exports->cap ? exports->cap * 2 : 8;
    esm_export_t *items = realloc(exports->items, (size_t)cap * sizeof(*items));
    if (!items) return NULL;
    exports->items = items;
    exports->cap = cap;
  }
  if ((exports->count + 1) * 2 > exports->index_cap && !exports_reindex(exports, exports->index_cap ? exports->index_cap * 2 : 16)) return NULL;

  esm_export_t *item = &exports->items[exports->count++];
  *item = (esm_export_t){ .name = name, .request = -1 };

  uint32_t mask = exports->index_cap - 1;
  uint32_t slot = export_hash(name.str) & mask;
  while (exports->index[slot]) slot = (slot + 1) & mask;
  exports->index[slot] = exports->count;
  return item;
}

static esm_name_t record_name(record_builder_t *b, const char *str, uint32_t len) {
  const char *interned = intern_string(b->js, str ? str : "", str ? len : 0);
  if (!interned) b->failed = true;
  return (esm_name_t){ interned, len };
}

static esm_name_t record_node_name(record_builder_t *b, const sv_ast_t *node) {
  return record_name(b, ast_str(node), ast_len(node));
}

static int record_request(record_builder_t *b, sv_ast_t *stmt, esm_phase_t phase) {
  esm_record_t *record = b->record;
  const sv_ast_t *spec = ast_right(stmt);
  esm_name_t type = {0};
  if (ast_aux(stmt)->str) type = record_name(b, ast_aux(stmt)->str, ast_aux(stmt)->len);

  RECORD_PUSH(b, record->requests, record->request_count, b->request_cap, (esm_request_t){
    .specifier = record_node_name(b, spec), .type = type, .ns = Ant_Value_Undefined, .phase = phase,
  });
  return record->request_count - 1;
}

static esm_export_t *record_export(record_builder_t *b, esm_name_t name, esm_export_kind_t kind) {
  bool added = false;
  esm_export_t *item = name.str ? esm_exports_add(&b->record->exports, name, &added) : NULL;
  if (!item) {
    b->failed = true;
    return NULL;
  }
  if (!added) {
    if (!b->rejected) js_mkerr_typed(b->js, JS_ERR_SYNTAX, "Duplicate export of '%.*s'", (int)name.len, name.str);
    b->rejected = true;
    return NULL;
  }
  item->kind = kind;
  return item;
}

static void record_local_export(record_builder_t *b, esm_name_t name, esm_name_t local, esm_binding_kind_t binding) {
  esm_export_t *item = record_export(b, name, ESM_EXPORT_LOCAL);
  if (!item) return;
  item->target = local;
  item->key = name;
  item->binding = binding;
  if (binding == ESM_BINDING_FUNCTION) b->record->exports_function = true;
}

static bool record_export_binding(const sv_ast_t *binding, void *data) {
  record_builder_t *b = data;
  esm_name_t name = record_node_name(b, binding);
  record_local_export(b, name, name, ESM_BINDING_VAR);
  return true;
}

static bool record_export_lexical(const sv_ast_t *binding, void *data) {
  record_builder_t *b = data;
  esm_name_t name = record_node_name(b, binding);
  record_local_export(b, name, name, ESM_BINDING_LEXICAL);
  return true;
}

static void record_declaration(record_builder_t *b, const sv_ast_t *name, esm_binding_kind_t binding) {
  RECORD_PUSH(b, b->declarations, b->declaration_count, b->declaration_cap, (record_declaration_t){
    .name = record_node_name(b, name), .binding = binding,
  });
}

static bool record_lexical_declaration(const sv_ast_t *binding, void *data) {
  record_declaration(data, binding, ESM_BINDING_LEXICAL);
  return true;
}

static void record_import(record_builder_t *b, sv_ast_t *stmt) {
  esm_record_t *record = b->record;
  esm_phase_t phase = stmt->flags & IMPORT_DEFER ? ESM_PHASE_DEFER : stmt->flags & IMPORT_SOURCE ? ESM_PHASE_SOURCE : ESM_PHASE_EVALUATION;
  int request = record_request(b, stmt, phase);
  record->defers |= phase == ESM_PHASE_DEFER;
  if (ast_argc(stmt)) RECORD_PUSH(b, record->import_requests, record->import_request_count, b->import_request_cap, request);

  for (int i = 0; i < ast_argc(stmt); i++) {
    const sv_ast_t *spec = ast_arg(stmt, i);
    esm_name_t name = {0};
    if (ast_left(spec)) name = record_node_name(b, ast_left(spec));
    RECORD_PUSH(b, record->imports, record->import_count, b->import_cap, (esm_import_t){
      .local = record_node_name(b, ast_right(spec)), .name = name, .request = request,
    });
  }
}

static void record_export_declaration(record_builder_t *b, const sv_ast_t *decl) {
  if (decl->type != N_VAR) {
    esm_name_t name = record_node_name(b, decl);
    record_local_export(b, name, name, decl->type == N_FUNC ? ESM_BINDING_FUNCTION : ESM_BINDING_LEXICAL);
    return;
  }
  bool lexical = decl->var_kind != SV_VAR_VAR;
  for (int i = 0; i < ast_argc(decl); i++)
    sv_ast_each_binding(ast_left(ast_arg(decl, i)), lexical ? record_export_lexical : record_export_binding, b);
}

static void record_export_statement(record_builder_t *b, sv_ast_t *stmt) {
  esm_record_t *record = b->record;
  uint32_t flags = stmt->flags;

  if (flags & EX_DEFAULT) {
    const sv_ast_t *value = ast_left(stmt);
    bool function = value->type == N_FUNC && !(value->flags & (FN_ARROW | FN_PAREN));
    bool declared = (function || (value->type == N_CLASS && (value->flags & FN_CLASS_DECL))) && ast_str(value);
    esm_name_t name = record_name(b, "default", 7);
    esm_name_t local = declared ? record_node_name(b, value) : record_name(b, "*default*", 9);
    record_local_export(b, name, local, function ? ESM_BINDING_FUNCTION : ESM_BINDING_LEXICAL);
    return;
  }

  if (flags & EX_DECL) {
    record_export_declaration(b, ast_left(stmt));
    return;
  }

  if (!(flags & EX_FROM)) return;
  int request = record_request(b, stmt, ESM_PHASE_EVALUATION);

  if ((flags & EX_STAR) && !(flags & EX_NAMESPACE)) {
    RECORD_PUSH(b, record->stars, record->star_count, b->star_cap, request);
    return;
  }

  for (int i = 0; i < ast_argc(stmt); i++) {
    const sv_ast_t *spec = ast_arg(stmt, i);
    bool namespace = flags & EX_NAMESPACE;
    esm_export_t *item = record_export(b, record_node_name(b, ast_right(spec)), namespace ? ESM_EXPORT_NAMESPACE : ESM_EXPORT_INDIRECT);
    if (!item) continue;
    if (!namespace) item->target = record_node_name(b, ast_left(spec));
    item->request = request;
  }
}

static int name_compare(const void *left, const void *right) {
  uintptr_t a = (uintptr_t)((const esm_name_t *)left)->str;
  uintptr_t b = (uintptr_t)((const esm_name_t *)right)->str;
  return (a > b) - (a < b);
}

static int import_compare(const void *left, const void *right) {
  return name_compare(&((const esm_import_t *)left)->local, &((const esm_import_t *)right)->local);
}

static void record_declarations(record_builder_t *b, const sv_ast_t *stmt) {
  if (stmt->type == N_CLASS && ast_str(stmt)) record_declaration(b, stmt, ESM_BINDING_LEXICAL);
  if (stmt->type == N_FUNC && ast_str(stmt) && !(stmt->flags & (FN_ARROW | FN_PAREN))) record_declaration(b, stmt, ESM_BINDING_FUNCTION);
  if (stmt->type != N_VAR || stmt->var_kind == SV_VAR_VAR) return;
  for (int i = 0; i < ast_argc(stmt); i++) sv_ast_each_binding(ast_left(ast_arg(stmt, i)), record_lexical_declaration, b);
}

// `export { a as b }` names a local, or re-exports what an import declaration bound.
static void record_export_clause(record_builder_t *b, const sv_ast_t *stmt) {
  esm_record_t *record = b->record;
  for (int i = 0; i < ast_argc(stmt); i++) {
    const sv_ast_t *spec = ast_arg(stmt, i);
    esm_name_t name = record_node_name(b, ast_right(spec));
    esm_name_t local = record_node_name(b, ast_left(spec));
    if (b->failed) return;

    esm_import_t key = { .local = local };
    const esm_import_t *import = record->import_count
      ? bsearch(&key, record->imports, (size_t)record->import_count, sizeof(key), import_compare) : NULL;

    if (import) {
      esm_export_t *item = record_export(b, name, import->name.str ? ESM_EXPORT_INDIRECT : ESM_EXPORT_NAMESPACE);
      if (!item) return;
      item->target = import->name;
      item->request = import->request;
      item->phase = record->requests[import->request].phase;
      continue;
    }

    const record_declaration_t *found = b->declaration_count
      ? bsearch(&local, b->declarations, (size_t)b->declaration_count, sizeof(*found), name_compare) : NULL;
    record_local_export(b, name, local, found ? found->binding : ESM_BINDING_VAR);
  }
}

static bool stmt_is_export_clause(const sv_ast_t *stmt) {
  return stmt && stmt->type == N_EXPORT && (stmt->flags & EX_NAMED) && !(stmt->flags & EX_FROM);
}

esm_record_t *esm_record_create(ant_t *js, sv_ast_t *program) {
  record_builder_t b = { .js = js, .record = calloc(1, sizeof(esm_record_t)) };
  if (!b.record) return NULL;
  b.record->gate = Ant_Value_Undefined;
  b.record->started = Ant_Value_Undefined;

  bool clauses = false;
  for (int i = 0; i < ast_argc(program); i++) {
    sv_ast_t *stmt = ast_arg(program, i);
    if (!stmt) continue;
    if (stmt->type == N_IMPORT_DECL) record_import(&b, stmt);
    else if (stmt->type == N_EXPORT) record_export_statement(&b, stmt);
    clauses |= stmt_is_export_clause(stmt);
  }

  if (clauses) {
    for (int i = 0; i < ast_argc(program); i++) {
      const sv_ast_t *stmt = ast_arg(program, i);
      if (stmt && stmt->type == N_EXPORT) stmt = ast_left(stmt);
      if (stmt) record_declarations(&b, stmt);
    }
    if (b.record->import_count) qsort(b.record->imports, (size_t)b.record->import_count, sizeof(esm_import_t), import_compare);
    if (b.declaration_count) qsort(b.declarations, (size_t)b.declaration_count, sizeof(*b.declarations), name_compare);
    for (int i = 0; i < ast_argc(program); i++)
      if (stmt_is_export_clause(ast_arg(program, i))) record_export_clause(&b, ast_arg(program, i));
  }

  free(b.declarations);
  if (!b.failed && !b.rejected) return b.record;
  if (!b.rejected) js_mkerr(js, "out of memory reading module declarations");
  esm_record_free(b.record);
  return NULL;
}

void esm_record_free(esm_record_t *record) {
  if (!record) return;
  if (record->parked) coroutine_release(record->parked);
  free(record->requests);
  free(record->imports);
  free(record->exports.items);
  free(record->exports.index);
  free(record->stars);
  free(record->import_requests);
  free(record);
}
