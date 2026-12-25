#pragma once

#include "coercion.h"
#include "globals.h"

// The base of an identifier reference that was resolved before it is used: a
// `with` object, an eval environment, null for the global one, or undefined
// when the compiler resolves the name by itself.
static inline ant_value_t sv_op_with_try_ref(sv_vm_t *vm, ant_t *js, sv_func_t *func, uint8_t *ip, bool *taken) {
  const sv_atom_t *a = &func->atoms[sv_get_u32(ip + 1)];
  ant_value_t current = Ant_Value_Undefined;
  return sv_with_lookup(js, vm->stack[vm->sp - 1], a, false, &current, taken);
}

static inline void sv_op_env_ref(sv_vm_t *vm, ant_t *js, sv_frame_t *frame, sv_func_t *func, uint8_t *ip) {
  const sv_atom_t *a = &func->atoms[sv_get_u32(ip + 1)];
  ant_value_t env = sv_frame_eval_env(js, frame);

  while (is_object_type(env) && env != js->global) {
    if (sv_eval_env_has_binding(env, a->str, a->len) || lkp_interned(env, a->str).obj) break;
    env = js_get_proto(js, env);
  }

  vm->stack[vm->sp++] = is_object_type(env) && env != js->global ? env : Ant_Value_Null;
}

static inline bool sv_ref_env(ant_t *js, ant_value_t base, ant_value_t *env) {
  *env = vtype(base) == kTypeNull ? js->global : base;
  return vtype(base) == kTypeNull || sv_eval_env_state(base);
}

static inline ant_value_t sv_op_ref_try_get(sv_vm_t *vm, ant_t *js, sv_func_t *func, uint8_t *ip, bool *taken) {
  const sv_atom_t *a = &func->atoms[sv_get_u32(ip + 1)];
  ant_value_t base = vm->stack[vm->sp - 1];
  ant_value_t value = Ant_Value_Undefined;
  *taken = vtype(base) != kTypeUndefined;

  if (*taken) {
    ant_value_t env;
    ant_value_t read = Ant_Value_Undefined;
    if (!sv_ref_env(js, base, &env)) read = sv_with_binding_get(js, base, a, &value);
    else read = sv_env_try_get_interned(js, env, a->str, a->len, &value) ? value : sv_ref_unresolvable(js, a);
    if (is_err(read)) return read;
  }

  vm->stack[vm->sp++] = value;
  return Ant_Value_Undefined;
}

static inline ant_value_t sv_op_ref_try_put(sv_vm_t *vm, ant_t *js, sv_func_t *func, uint8_t *ip, bool *taken) {
  const sv_atom_t *a = &func->atoms[sv_get_u32(ip + 1)];
  ant_value_t base = vm->stack[vm->sp - 2];
  ant_value_t value = vm->stack[vm->sp - 1];
  *taken = vtype(base) != kTypeUndefined;

  if (*taken) {
    ant_value_t env;
    ant_value_t stored = sv_ref_env(js, base, &env)
      ? sv_env_put(js, env, a->str, a->len, value, sv_vm_is_strict(vm))
      : sv_with_binding_put(js, base, a, value);
    if (is_err(stored)) return stored;
  }

  vm->stack[vm->sp - 2] = value;
  vm->sp--;
  return Ant_Value_Undefined;
}
