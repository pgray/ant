#pragma once

#include "types.h"

#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

typedef enum {
  ESM_PACKAGE_UNMATCHED,
  ESM_PACKAGE_BLOCKED,
  ESM_PACKAGE_FILE,
  ESM_PACKAGE_BARE,
  ESM_PACKAGE_INVALID_TARGET,
  ESM_PACKAGE_INVALID_SPECIFIER,
  ESM_PACKAGE_INVALID_CONFIG,
} esm_package_match_kind_t;

typedef struct {
  esm_package_match_kind_t kind;
  const char *key;
  yyjson_val *target;
  char *value;
} esm_package_match_t;

typedef bool (*esm_package_condition_fn)(ant_t *js, const char *condition, bool prefer_require);

typedef struct {
  ant_t *js;
  esm_package_condition_fn condition;
  bool prefer_require;
  bool imports;
} esm_package_query_t;

esm_package_match_t esm_package_exports_match(const esm_package_query_t *query, yyjson_val *exports, const char *subpath);
esm_package_match_t esm_package_imports_match(const esm_package_query_t *query, yyjson_val *imports, const char *specifier);
