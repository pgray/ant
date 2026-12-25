#include <compat.h> // IWYU pragma: keep

#include "package_map.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
  const char *key;
  const char *capture;
  size_t capture_len;
} package_pattern_t;

static bool package_segment_is_reserved(const char *segment, size_t len) {
  char decoded[sizeof("node_modules")];
  size_t out = 0;

  for (size_t i = 0; i < len; i++) {
    if (out == sizeof(decoded) - 1) return false;
    char ch = segment[i];
    if (ch == '%' && i + 2 < len) {
      char hex[3] = { segment[i + 1], segment[i + 2], '\0' };
      char *end = NULL;
      long code = strtol(hex, &end, 16);
      if (end == hex + 2 && code > 0) {
        ch = (char)code;
        i += 2;
      }
    }
    decoded[out++] = ch;
  }

  decoded[out] = '\0';
  return strcmp(decoded, ".") == 0 || strcmp(decoded, "..") == 0 || strcasecmp(decoded, "node_modules") == 0;
}

static bool package_path_is_reserved(const char *path, size_t len) {
  size_t start = 0;
  for (size_t i = 0; i <= len; i++) {
    if (i < len && path[i] != '/' && path[i] != '\\') continue;
    if (package_segment_is_reserved(path + start, i - start)) return true;
    start = i + 1;
  }
  return false;
}

static bool package_target_is_url(const char *target) {
  const char *p = target;
  if (!((*p | 32) >= 'a' && (*p | 32) <= 'z')) return false;
  while (((*p | 32) >= 'a' && (*p | 32) <= 'z') || (*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == '.') p++;
  return *p == ':';
}

static char *package_expand_target(const char *target, const package_pattern_t *pattern) {
  if (!pattern->capture) return strdup(target);

  size_t len = strlen(target);
  size_t stars = 0;
  for (const char *p = target; *p; p++) if (*p == '*') stars++;

  char *out = malloc(len + stars * pattern->capture_len + 1);
  if (!out) return NULL;

  char *dst = out;
  for (const char *p = target; *p; p++) {
    if (*p != '*') {
      *dst++ = *p;
      continue;
    }
    memcpy(dst, pattern->capture, pattern->capture_len);
    dst += pattern->capture_len;
  }

  *dst = '\0';
  return out;
}

static esm_package_match_t package_match_string(const esm_package_query_t *query, yyjson_val *value, const package_pattern_t *pattern) {
  const char *target = yyjson_get_str(value);
  esm_package_match_t match = { .kind = ESM_PACKAGE_INVALID_TARGET, .key = pattern->key, .target = value };

  if (strncmp(target, "./", 2) == 0) {
    if (package_path_is_reserved(target + 2, strlen(target + 2))) return match;
    match.kind = ESM_PACKAGE_INVALID_SPECIFIER;
    if (pattern->capture && package_path_is_reserved(pattern->capture, pattern->capture_len)) return match;
    match.kind = ESM_PACKAGE_FILE;
    match.value = package_expand_target(target + 2, pattern);
    return match;
  }

  if (!query->imports || !target[0] || target[0] == '/' || strncmp(target, "../", 3) == 0) return match;
  if (package_target_is_url(target)) return match;

  match.kind = ESM_PACKAGE_BARE;
  match.value = package_expand_target(target, pattern);
  return match;
}

static bool package_key_is_index(const char *key) {
  if (key[0] == '0') return key[1] == '\0';
  size_t len = strspn(key, "0123456789");
  return len > 0 && key[len] == '\0' && len <= 10 && strtoull(key, NULL, 10) < UINT32_MAX;
}

static esm_package_match_t package_match_target(const esm_package_query_t *query, yyjson_val *target, const package_pattern_t *pattern) {
  esm_package_match_t unmatched = { .kind = ESM_PACKAGE_UNMATCHED, .key = pattern->key, .target = target };
  esm_package_match_t blocked = { .kind = ESM_PACKAGE_BLOCKED, .key = pattern->key, .target = target };

  size_t idx, max;
  yyjson_val *key, *value;

  if (yyjson_is_str(target)) return package_match_string(query, target, pattern);
  if (yyjson_is_null(target)) return blocked;

  if (yyjson_is_arr(target)) {
    esm_package_match_t last = yyjson_arr_size(target) ? unmatched : blocked;
    yyjson_arr_foreach(target, idx, max, value) {
      esm_package_match_t match = package_match_target(query, value, pattern);
      if (match.kind == ESM_PACKAGE_UNMATCHED) continue;
      if (match.kind != ESM_PACKAGE_BLOCKED && match.kind != ESM_PACKAGE_INVALID_TARGET) return match;
      last = match;
    }
    return last;
  }

  if (yyjson_is_obj(target)) {
    yyjson_obj_foreach(target, idx, max, key, value)
      if (package_key_is_index(yyjson_get_str(key))) return (esm_package_match_t){ .kind = ESM_PACKAGE_INVALID_CONFIG, .key = pattern->key, .target = target };

    yyjson_obj_foreach(target, idx, max, key, value) {
      if (!query->condition(query->js, yyjson_get_str(key), query->prefer_require)) continue;
      esm_package_match_t match = package_match_target(query, value, pattern);
      if (match.kind != ESM_PACKAGE_UNMATCHED) return match;
    }
    return unmatched;
  }

  return (esm_package_match_t){ .kind = ESM_PACKAGE_INVALID_TARGET, .key = pattern->key, .target = target };
}

static bool package_pattern_matches(const char *key, const char *request, package_pattern_t *out) {
  const char *star = strchr(key, '*');
  if (!star || strchr(star + 1, '*')) return false;

  size_t key_len = strlen(key);
  size_t request_len = strlen(request);
  size_t prefix_len = (size_t)(star - key);
  size_t suffix_len = key_len - prefix_len - 1;

  if (request_len < key_len || strncmp(request, key, prefix_len) != 0) return false;
  if (strcmp(request + request_len - suffix_len, star + 1) != 0) return false;

  *out = (package_pattern_t){ .key = key, .capture = request + prefix_len, .capture_len = request_len - prefix_len - suffix_len };
  return true;
}

static bool package_pattern_precedes(const char *key, const char *best) {
  if (!best) return true;
  size_t base = strcspn(key, "*");
  size_t best_base = strcspn(best, "*");
  return base != best_base ? base > best_base : strlen(key) > strlen(best);
}

static esm_package_match_t package_match_map(const esm_package_query_t *query, yyjson_val *map, const char *request) {
  size_t request_len = strlen(request);
  package_pattern_t exact = { .key = request };

  if (!strchr(request, '*') && request_len > 0 && request[request_len - 1] != '/') {
    yyjson_val *target = yyjson_obj_getn(map, request, request_len);
    if (target) return package_match_target(query, target, &exact);
  }

  package_pattern_t best = {0};
  yyjson_val *best_target = NULL;

  size_t idx, max;
  yyjson_val *key, *value;
  yyjson_obj_foreach(map, idx, max, key, value) {
    package_pattern_t pattern;
    if (!package_pattern_matches(yyjson_get_str(key), request, &pattern)) continue;
    if (!package_pattern_precedes(pattern.key, best.key)) continue;
    best = pattern;
    best_target = value;
  }

  if (!best_target) return (esm_package_match_t){ .kind = ESM_PACKAGE_UNMATCHED };
  return package_match_target(query, best_target, &best);
}

esm_package_match_t esm_package_exports_match(const esm_package_query_t *query, yyjson_val *exports, const char *subpath) {
  bool subpaths = false;
  bool conditions = false;

  if (yyjson_is_obj(exports)) {
    size_t idx, max;
    yyjson_val *key, *value;
    yyjson_obj_foreach(exports, idx, max, key, value) {
      if (yyjson_get_str(key)[0] == '.') subpaths = true;
      else conditions = true;
    }
  }

  if (subpaths && conditions) return (esm_package_match_t){ .kind = ESM_PACKAGE_INVALID_CONFIG };
  if (subpaths) return package_match_map(query, exports, subpath);
  if (strcmp(subpath, ".") != 0) return (esm_package_match_t){ .kind = ESM_PACKAGE_UNMATCHED };

  package_pattern_t root = { .key = "." };
  return package_match_target(query, exports, &root);
}

esm_package_match_t esm_package_imports_match(const esm_package_query_t *query, yyjson_val *imports, const char *specifier) {
  if (!yyjson_is_obj(imports)) return (esm_package_match_t){ .kind = ESM_PACKAGE_UNMATCHED };
  return package_match_map(query, imports, specifier);
}
