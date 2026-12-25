#include "private/codegen.h"

enum {
  IMPORT_BIND_DEFAULT   = 1 << 0,
  IMPORT_BIND_NAMESPACE = 1 << 1,
};

static uint8_t import_spec_binding(sv_ast_t *spec, const char **name, uint32_t *len) {
  *name = NULL;
  *len = 0;
  if (spec->flags & IMPORT_BIND_NAMESPACE) return SV_IMPORT_BIND_NONE;
  if ((spec->flags & IMPORT_BIND_DEFAULT) || !ast_left(spec) || ast_left(spec)->type != N_IDENT)
    return SV_IMPORT_BIND_DEFAULT;
  *name = ast_str(ast_left(spec));
  *len = ast_len(ast_left(spec));
  return SV_IMPORT_BIND_NAMED;
}

void mark_import_binding(sv_compiler_t *c, int idx, sv_ast_t *spec) {
  if (idx < 0) return;
  if (!(c->locals[idx].eval_flags & SV_EVAL_BIND_LEXICAL)) c->eval_scope_shareable = false;
  c->locals[idx].eval_flags |= SV_EVAL_BIND_LEXICAL;
  sv_binding_meta_t *binding = &c->locals[idx].binding;
  binding->import_kind = import_spec_binding(spec, &binding->import_name, &binding->import_name_len);
}

bool module_stmt_is_static_declaration(sv_ast_t *node) {
  if (!node) return false;
  if (node->type == N_IMPORT_DECL) return true;
  return node->type == N_EXPORT && (node->flags & EX_FROM);
}

void compile_module_static_declaration_prologue(sv_compiler_t *c, const sv_ast_list_t *list) {
  for (int i = 0; i < list->count; i++) {
    sv_ast_t *node = list->items[i];
    if (!module_stmt_is_static_declaration(node)) continue;
    compile_stmt(c, node);
  }
}

// Parks a module on a cycle once its functions exist, so that its peers can call them before it evaluates.
void emit_module_instantiation_split(sv_compiler_t *c) {
  emit_op(c, OP_UNDEF);
  emit_op(c, OP_IMPORT_SYNC);
  emit_op(c, OP_AWAIT);
  emit_op(c, OP_POP);
  c->is_tla = true;
}

bool should_emit_module_static_declarations(sv_compiler_t *c, sv_ast_t *body) {
  return c->mode == SV_COMPILE_MODULE &&
    c->enclosing && !c->enclosing->enclosing &&
    body && body->type == N_BLOCK;
}

static void emit_import_sync(sv_compiler_t *c, sv_ast_t *node) {
  if (ast_aux(node)->str) emit_atom_op(c, OP_IMPORT_SYNC_TYPE, ast_aux(node)->str, ast_aux(node)->len);
  else emit_op(c, OP_IMPORT_SYNC);
}

void compile_import_decl(sv_compiler_t *c, sv_ast_t *node) {
  if (!ast_right(node)) return;
  bool repl_top = is_repl_top_level(c);
  if (!repl_top && ast_argc(node) == 0) return;

  compile_expr(c, ast_right(node));
  if (repl_top && node->flags & IMPORT_DEFER) emit_atom_op(c, OP_IMPORT_SYNC_TYPE, SV_IMPORT_DEFER_PHASE, SV_IMPORT_DEFER_PHASE_LEN);
  else if (repl_top && node->flags & IMPORT_SOURCE) emit_atom_op(c, OP_IMPORT_SYNC_TYPE, SV_IMPORT_SOURCE_PHASE, SV_IMPORT_SOURCE_PHASE_LEN);
  else emit_import_sync(c, node);

  if (ast_argc(node) == 0) {
    emit_op(c, OP_POP);
    return;
  }

  int ns_local = add_local(c, "", 0, false, c->scope_depth);
  emit_put_local(c, ns_local);

  for (int i = 0; i < ast_argc(node); i++) {
    sv_ast_t *spec = ast_arg(node, i);
    if (!spec || spec->type != N_IMPORT_SPEC ||
        !ast_right(spec) || ast_right(spec)->type != N_IDENT)
      continue;

    const char *import_name = NULL;
    uint32_t import_name_len = 0;
    uint8_t import_kind = import_spec_binding(spec, &import_name, &import_name_len);

    emit_get_local(c, ns_local);
    if (repl_top) {
      emit_import_binding_resolve(c, import_kind, import_name, import_name_len);
      emit_atom_op(c, OP_INIT_GLOBAL_LEX, ast_str(ast_right(spec)), ast_len(ast_right(spec)));
    } else {
      int idx = ensure_local_at_depth(c, ast_str(ast_right(spec)), ast_len(ast_right(spec)), true, c->scope_depth);
      emit_put_local(c, idx);
      mark_import_binding(c, idx, spec);
    }
  }
}

static void check_export_clause(sv_compiler_t *c, sv_ast_t *node) {
  for (int i = 0; i < ast_argc(node); i++) {
    sv_ast_t *local = ast_left(ast_arg(node, i));
    if (resolve_local(c, ast_str(local), ast_len(local)) >= 0) continue;
    js_mkerr_typed(c->js, JS_ERR_SYNTAX, "Export '%.*s' is not defined in module", (int)ast_len(local), ast_str(local));
    return;
  }
}

static void compile_export_default(sv_compiler_t *c, sv_ast_t *node) {
  sv_ast_t *value = ast_left(node);
  bool declaration = !(value->flags & (FN_ARROW | FN_PAREN));
  if (value->type == N_FUNC && declaration) return;

  compile_expr_with_inferred_name(c, value, "default", 7);
  if (value->type == N_CLASS && (value->flags & FN_CLASS_DECL) && ast_str(value)) emit_op(c, OP_POP);
  else emit_atom_op(c, OP_EXPORT, "default", 7);
}

// The linker binds re-exports, and declarations export themselves when they initialize.
void compile_export_decl(sv_compiler_t *c, sv_ast_t *node) {
  if (node->flags & EX_FROM) return;
  if (node->flags & EX_DEFAULT) compile_export_default(c, node);
  else if (node->flags & EX_NAMED) check_export_clause(c, node);
  else if (ast_left(node)->type != N_FUNC) compile_stmt(c, ast_left(node));
}
