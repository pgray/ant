#include <string.h>
#include "silver/ast.h"

bool sv_ast_is_directive(
  ant_t *js, const sv_ast_t *node,
  const char *directive, size_t directive_len
) {
  if (!node || node->type != N_STRING) return false;

  if (ast_str(node) && ast_len(node) == directive_len + 2
    && ((ast_str(node)[0] == '\'' && ast_str(node)[ast_len(node) - 1] == '\'')
    || (ast_str(node)[0] == '"' && ast_str(node)[ast_len(node) - 1] == '"'))
    && memcmp(ast_str(node) + 1, directive, directive_len) == 0
  ) return true;

  return (
    ast_str(node) && ast_len(node) == directive_len
    && memcmp(ast_str(node), directive, directive_len) == 0
  );
}

bool sv_ast_is_use_strict(ant_t *js, const sv_ast_t *node) {
  bool verbatim = node && !(node->flags & FN_PAREN) && node->src_end - node->src_off == sizeof("'use strict'") - 1;
  return verbatim && sv_ast_is_directive(js, node, "use strict", 10);
}
