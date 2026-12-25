#pragma once

#include "loader_internal.h"
#include "silver/ast.h"

typedef struct {
  const char *str;
  uint32_t len;
} esm_name_t;

typedef struct {
  esm_name_t specifier;
  esm_name_t type;
  esm_module_t *module;
  ant_value_t ns;
  esm_phase_t phase;
} esm_request_t;

typedef struct {
  esm_name_t local;
  esm_name_t name;
  int request;
} esm_import_t;

typedef enum: uint8_t {
  ESM_EXPORT_MISSING,
  ESM_EXPORT_LOCAL,
  ESM_EXPORT_INDIRECT,
  ESM_EXPORT_BOUND,
  ESM_EXPORT_NAMESPACE,
  ESM_EXPORT_DYNAMIC,
  ESM_EXPORT_AMBIGUOUS,
} esm_export_kind_t;

typedef enum: uint8_t {
  ESM_BINDING_VAR,
  ESM_BINDING_FUNCTION,
  ESM_BINDING_LEXICAL,
} esm_binding_kind_t;

// `target` is the local binding of a LOCAL or BOUND export, whose value lives on
// `owner` under `key`, and the name requested from `request` for the other kinds.
typedef struct {
  esm_name_t name;
  esm_name_t target;
  esm_name_t key;
  esm_module_t *owner;
  int request;
  esm_export_kind_t kind;
  esm_binding_kind_t binding;
  esm_phase_t phase;
} esm_export_t;

typedef struct {
  esm_export_t *items;
  uint32_t *index;
  uint32_t count;
  uint32_t cap;
  uint32_t index_cap;
} esm_exports_t;

struct esm_record {
  esm_request_t *requests;
  esm_import_t *imports;
  esm_exports_t exports;

  int *stars;
  int *import_requests;
  int request_count;
  int import_count;
  int star_count;
  int import_request_count;
  int import_cursor;

  sv_func_t *func;
  struct coroutine *parked;
  ant_value_t gate;
  ant_value_t started;

  bool has_tla;
  bool typescript;
  bool exports_function;
  bool defers;
  bool linked;
  bool dynamic;
};

typedef struct {
  esm_module_t **items;
  int count;
  int cap;
} esm_module_list_t;

bool esm_module_list_push(esm_module_list_t *list, esm_module_t *mod);

esm_record_t *esm_record_create(ant_t *js, sv_ast_t *program);
void esm_record_free(esm_record_t *record);

const esm_export_t *esm_exports_find(const esm_exports_t *exports, const char *name);
esm_export_t *esm_exports_add(esm_exports_t *exports, esm_name_t name, bool *added);

ant_value_t esm_request_namespace(ant_t *js, const esm_request_t *request);
ant_value_t esm_link_modules(ant_t *js, const esm_module_list_t *modules);
ant_value_t esm_link_dynamic_exports(ant_t *js, esm_module_t *mod);
ant_value_t esm_mirror_namespace(ant_t *js, esm_module_t *mod, ant_value_t ns);

ant_value_t esm_instantiate_module(ant_t *js, esm_module_t *mod);
ant_value_t esm_evaluate(ant_t *js, esm_module_t *mod, ant_value_t require_module);
void esm_fail_module(esm_module_t *mod, ant_value_t error);
ant_value_t esm_evaluate_sync(ant_t *js, esm_module_t *mod);
bool esm_gather_async_dependencies(ant_t *js, esm_module_t *mod, esm_module_list_t *list);
ant_value_t esm_evaluate_synthetic(ant_t *js, esm_module_t *mod, ant_value_t require_module);
ant_value_t esm_module_promise(const esm_module_t *mod);
bool esm_graph_is_async(ant_t *js, esm_module_t *mod);
