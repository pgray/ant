#include <float.h>
#include <math.h>
#include <string.h>

#include "ant.h"
#include "cfunc.h"
#include "errors.h"
#include "internal.h"

#include "modules/crypto.h"
#include "modules/iterator.h"
#include "modules/math.h"

#if DBL_MANT_DIG >= 64
#error "Unsupported double mantissa width for Math.random"
#endif

enum {
  MATH_RANDOM_MANTISSA_BITS = DBL_MANT_DIG,
  MATH_RANDOM_DISCARD_BITS = 64 - DBL_MANT_DIG,
};

static double math_to_number(ant_t *js, ant_value_t value) {
  if (vtype(value) == kTypeNumber) return Ant_Value_AsNumberUnchecked(value);
  ant_value_t numeric = js_to_numeric(js, value);
  
  if (is_err(numeric)) return ANT_NAN;
  if (vtype(numeric) == kTypeBigInt) {
    js_mkerr_typed(js, JS_ERR_TYPE, "Cannot convert a BigInt value to a number");
    return ANT_NAN;
  }
  
  return Ant_Value_AsNumberUnchecked(numeric);
}

static const double math_random_scale =
  1.0 / (double)(UINT64_C(1) << MATH_RANDOM_MANTISSA_BITS);

const char *const ant_math_intrinsic_names[ANT_MATH_INTRINSIC_COUNT] = {
  [ANT_MATH_ABS] = "abs",
  [ANT_MATH_CEIL] = "ceil",
  [ANT_MATH_FLOOR] = "floor",
  [ANT_MATH_ROUND] = "round",
  [ANT_MATH_SIGN] = "sign",
  [ANT_MATH_SQRT] = "sqrt",
  [ANT_MATH_TRUNC] = "trunc",
  [ANT_MATH_IMUL] = "imul",
  [ANT_MATH_MAX] = "max",
  [ANT_MATH_MIN] = "min",
};

double ant_math_ceil(double x) { return ceil(x); }
double ant_math_floor(double x) { return floor(x); }
double ant_math_sqrt(double x) { return sqrt(x); }
double ant_math_trunc(double x) { return trunc(x); }

double ant_math_round(double x) {
  if (isnan(x) || isinf(x) || x == 0.0) return x;
  if (x < 0.0 && x >= -0.5) return -0.0;
  double r = floor(x);
  return x - r >= 0.5 ? r + 1.0 : r;
}

double ant_math_sign(double x) {
  if (x > 0) return 1.0;
  if (x < 0) return -1.0;
  return x;
}

double ant_math_imul(double a, double b) {
  return (double)(int32_t)((uint32_t)js_to_int32(a) * (uint32_t)js_to_int32(b));
}

double ant_math_max(double a, double b) {
  if (isnan(a) || isnan(b)) return ANT_NAN;
  if (b > a) return b;
  if (b == 0.0 && a == 0.0 && !signbit(b) && signbit(a)) return b;
  return a;
}

double ant_math_min(double a, double b) {
  if (isnan(a) || isnan(b)) return ANT_NAN;
  if (b < a) return b;
  if (b == 0.0 && a == 0.0 && signbit(b) && !signbit(a)) return b;
  return a;
}

double ant_math_js_pow(double base, double exponent) {
  if (isnan(exponent)) return ANT_NAN;
  if (isinf(exponent) && fabs(base) == 1.0) return ANT_NAN;
  if (exponent == 2.0) return base * base;
  return pow(base, exponent);
}

#define ANT_MATH_DOUBLE(id, name, argc, expr) \
  static double ant_math_double_##name(double a, double b) { (void)b; return expr; }
#include "modules/math_doubles.h"

static ant_value_t math_double_call(ant_native_params_t, ant_math_double_t id) {
  const ant_math_double_info_t *info = &ant_math_doubles[id];
  double a = nargs < 1 ? ANT_NAN : math_to_number(js, args[0]);
  double b = info->argc < 2 ? 0.0 : nargs < 2 ? ANT_NAN : math_to_number(js, args[1]);
  return Ant_Value_FromNumber(info->fn(a, b));
}

#define ANT_MATH_DOUBLE(id, name, argc, expr) \
  static ant_value_t builtin_Math_##name(ant_params_t) { return math_double_call(js, args, nargs, ANT_MATH_DOUBLE_##id); }
#include "modules/math_doubles.h"

const ant_math_double_info_t ant_math_doubles[ANT_MATH_DOUBLE_COUNT] = {
#define ANT_MATH_DOUBLE(id, name, argc, expr) [ANT_MATH_DOUBLE_##id] = {#name, ant_math_double_##name, argc},
#include "modules/math_doubles.h"
};

static const ant_cfunc_t math_double_builtins[ANT_MATH_DOUBLE_COUNT] = {
#define ANT_MATH_DOUBLE(id, name, argc, expr) [ANT_MATH_DOUBLE_##id] = builtin_Math_##name,
#include "modules/math_doubles.h"
};

int ant_math_double_of(ant_value_t func) {
  if (vtype(func) != kTypeBuiltin) return -1;
  ant_cfunc_t fn = js_as_cfunc(func);
  for (int i = 0; i < ANT_MATH_DOUBLE_COUNT; i++)
    if (math_double_builtins[i] == fn) return i;
  return -1;
}

static ant_value_t builtin_Math_abs(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(fabs(x));
}

static ant_value_t builtin_Math_ceil(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_ceil(x));
}

static ant_value_t builtin_Math_clz32(ant_params_t) {
  if (nargs < 1) return Ant_Value_FromNumber(32);
  uint32_t n = js_to_uint32(math_to_number(js, args[0]));
  
  if (n == 0) return Ant_Value_FromNumber(32);
  int lz = __builtin_clz(n);
  
  if (sizeof(unsigned int) > sizeof(uint32_t))
    lz -= (int)((sizeof(unsigned int) - sizeof(uint32_t)) * 8);
  
  return Ant_Value_FromNumber((double)lz);
}

static ant_value_t builtin_Math_floor(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_floor(x));
}

static ant_value_t builtin_Math_fround(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber((double)(float)x);
}

static double math_f16round(double x) {
  if (isnan(x) || isinf(x) || x == 0) return x;

  double magnitude = fabs(x);
  if (magnitude >= 65520.0) return x < 0 ? -(double)INFINITY : (double)INFINITY;

  double quantum = magnitude < 0x1p-14 ? 0x1p-24 : ldexp(1.0, ilogb(magnitude) - 10);
  double scaled = magnitude / quantum;

  double rounded = floor(scaled);
  double rest = scaled - rounded;

  if (rest > 0.5 || (rest == 0.5 && fmod(rounded, 2.0) != 0)) rounded += 1.0;
  double result = rounded * quantum;
  
  return x < 0 ? -result : result;
}

static ant_value_t builtin_Math_f16round(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(math_f16round(x));
}

static ant_value_t builtin_Math_hypot(ant_params_t) {
  if (nargs == 0) return Ant_Value_FromNumber(0.0);
  
  double acc = 0.0;
  bool saw_nan = false, saw_inf = false;
  
  for (int i = 0; i < nargs; i++) {
    double v = math_to_number(js, args[i]);
    if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
    if (isinf(v)) saw_inf = true;
    else if (isnan(v)) saw_nan = true;
    else acc = hypot(acc, v);
  }
  
  if (saw_inf) return Ant_Value_FromNumber(ANT_INFINITY);
  if (saw_nan) return Ant_Value_FromNumber(ANT_NAN);
  
  return Ant_Value_FromNumber(acc);
}

static ant_value_t builtin_Math_imul(ant_params_t) {
  double a = math_to_number(js, nargs > 0 ? args[0] : Ant_Value_Undefined);
  if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
  
  double b = math_to_number(js, nargs > 1 ? args[1] : Ant_Value_Undefined);
  if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
  
  return Ant_Value_FromNumber(ant_math_imul(a, b));
}

static ant_value_t math_min_max(ant_native_params_t, bool max) {
  double result = max ? ANT_NEG_INFINITY : ANT_INFINITY;
  
  for (int i = 0; i < nargs; i++) {
    double v;
    if (vtype(args[i]) == kTypeNumber) v = Ant_Value_AsNumberUnchecked(args[i]);
    else {
      v = math_to_number(js, args[i]);
      if (Ant_Exception_Pending(js)) return Ant_Exception_Current(js);
    }
    
    result = max ? ant_math_max(result, v) : ant_math_min(result, v);
  }
  
  return Ant_Value_FromNumber(result);
}

static ant_value_t builtin_Math_max(ant_params_t) {
  return math_min_max(js, args, nargs, true);
}

static ant_value_t builtin_Math_min(ant_params_t) {
  return math_min_max(js, args, nargs, false);
}

// Exact fixed-point accumulator in units of 2^-1074. The 32-bit limbs are kept
// in int64_t so carries only need propagating once every 2^30 additions.
static constexpr int SUM_LIMBS = 70;
static constexpr uint32_t SUM_NORMALIZE_INTERVAL = 1u << 30;

typedef struct {
  int64_t limbs[SUM_LIMBS];
  uint32_t pending;
  bool finite;
  bool nan;
  bool positive_infinity;
  bool negative_infinity;
} math_sum_t;

static void math_sum_normalize(math_sum_t *sum) {
  int64_t carry = 0;
  for (int i = 0; i < SUM_LIMBS - 1; i++) {
    int64_t limb = sum->limbs[i] + carry;
    carry = limb >> 32;
    sum->limbs[i] = limb & UINT32_MAX;
  }
  sum->limbs[SUM_LIMBS - 1] += carry;
  sum->pending = 0;
}

static void math_sum_add(math_sum_t *sum, double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  uint32_t exponent = (uint32_t)(bits >> 52) & 0x7FF;
  uint64_t mantissa = bits & ((UINT64_C(1) << 52) - 1);
  if (exponent) mantissa |= UINT64_C(1) << 52;

  uint32_t shift = exponent ? exponent - 1 : 0, offset = shift & 31;
  uint64_t low = mantissa << offset;
  uint64_t parts[3] = { low & UINT32_MAX, low >> 32, offset ? mantissa >> (64 - offset) : 0 };
  for (uint32_t i = 0; i < 3; i++) {
    int64_t part = (int64_t)parts[i];
    sum->limbs[(shift >> 5) + i] += signbit(value) ? -part : part;
  }
  if (++sum->pending == SUM_NORMALIZE_INTERVAL) math_sum_normalize(sum);
}

static inline uint64_t math_sum_bit(const math_sum_t *sum, int bit) {
  return ((uint64_t)sum->limbs[bit >> 5] >> (bit & 31)) & 1;
}

static double math_sum_finite(math_sum_t *sum) {
  math_sum_normalize(sum);
  bool negative = sum->limbs[SUM_LIMBS - 1] < 0;
  if (negative) {
    for (int i = 0; i < SUM_LIMBS; i++) sum->limbs[i] = -sum->limbs[i];
    math_sum_normalize(sum);
  }

  int top = SUM_LIMBS * 32 - 1;
  while (top >= 0 && !math_sum_bit(sum, top)) top--;
  int shift = top > 52 ? top - 52 : 0;

  uint64_t mantissa = 0;
  for (int bit = top; bit >= shift; bit--) mantissa = mantissa << 1 | math_sum_bit(sum, bit);

  if (shift > 0 && math_sum_bit(sum, shift - 1)) {
    bool sticky = mantissa & 1;
    for (int bit = shift - 2; bit >= 0 && !sticky; bit--) sticky = math_sum_bit(sum, bit);
    mantissa += sticky;
  }

  double result = ldexp((double)mantissa, shift - 1074);
  return negative ? -result : result;
}

static iter_action_t math_sum_iter(ant_t *js, ant_value_t value, void *ctx, ant_value_t *out) {
  math_sum_t *sum = ctx;
  if (vtype(value) != kTypeNumber) {
    *out = js_mkerr_typed(js, JS_ERR_TYPE, "Math.sumPrecise requires every value to be a number");
    return ITER_ERROR;
  }

  double number = Ant_Value_AsNumberUnchecked(value);
  if (isnan(number)) sum->nan = true;
  else if (isinf(number)) *(number > 0 ? &sum->positive_infinity : &sum->negative_infinity) = true;
  else if (number != 0) { math_sum_add(sum, number); sum->finite = true; }
  else if (!signbit(number)) sum->finite = true;
  return ITER_CONTINUE;
}

static ant_value_t builtin_Math_sumPrecise(ant_params_t) {
  math_sum_t sum = {0};
  ant_value_t status = iter_foreach(js, nargs > 0 ? args[0] : Ant_Value_Undefined, math_sum_iter, &sum);
  if (is_err(status)) return status;

  if (sum.nan || (sum.positive_infinity && sum.negative_infinity)) return Ant_Value_FromNumber((double)NAN);
  if (sum.positive_infinity) return Ant_Value_FromNumber((double)INFINITY);
  if (sum.negative_infinity) return Ant_Value_FromNumber(-(double)INFINITY);
  return Ant_Value_FromNumber(sum.finite ? math_sum_finite(&sum) : -0.0);
}

static ant_value_t builtin_Math_random(ant_params_t) {
  uint64_t r = 0;
  if (Ant_Crypto_FillRandom(&r, sizeof(r)) < 0) {
    return js_mkerr(js, "secure random generation failed");
  }
  
  uint64_t fraction = r >> MATH_RANDOM_DISCARD_BITS;
  return Ant_Value_FromNumber((double)fraction * math_random_scale);
}

static ant_value_t builtin_Math_round(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_round(x));
}

static ant_value_t builtin_Math_sign(ant_params_t) {
  double v = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(v)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_sign(v));
}

static ant_value_t builtin_Math_sqrt(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_sqrt(x));
}

static ant_value_t builtin_Math_trunc(ant_params_t) {
  double x = (nargs < 1) ? ANT_NAN : math_to_number(js, args[0]);
  if (isnan(x)) return Ant_Value_FromNumber(ANT_NAN);
  return Ant_Value_FromNumber(ant_math_trunc(x));
}

void init_math_module(ant_t *js) {
  ant_value_t math_obj = mkobj(js, 0);
  ant_value_t object_proto = js->sym.object_proto;

  js_set_proto_init(math_obj, object_proto);
  defmethod(js, math_obj, "abs", 3, Ant_Function_CreateEx(builtin_Math_abs, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "acos", 4, Ant_Function_CreateEx(builtin_Math_acos, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "acosh", 5, Ant_Function_CreateEx(builtin_Math_acosh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "asin", 4, Ant_Function_CreateEx(builtin_Math_asin, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "asinh", 5, Ant_Function_CreateEx(builtin_Math_asinh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "atan", 4, Ant_Function_CreateEx(builtin_Math_atan, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "atanh", 5, Ant_Function_CreateEx(builtin_Math_atanh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "atan2", 5, Ant_Function_CreateEx(builtin_Math_atan2, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "ceil", 4, Ant_Function_CreateEx(builtin_Math_ceil, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "cbrt", 4, Ant_Function_CreateEx(builtin_Math_cbrt, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "expm1", 5, Ant_Function_CreateEx(builtin_Math_expm1, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "clz32", 5, Ant_Function_CreateEx(builtin_Math_clz32, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "cos", 3, Ant_Function_CreateEx(builtin_Math_cos, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "cosh", 4, Ant_Function_CreateEx(builtin_Math_cosh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "exp", 3, Ant_Function_CreateEx(builtin_Math_exp, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "floor", 5, Ant_Function_CreateEx(builtin_Math_floor, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "fround", 6, Ant_Function_CreateEx(builtin_Math_fround, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "f16round", 8, Ant_Function_CreateEx(builtin_Math_f16round, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "hypot", 5, Ant_Function_CreateEx(builtin_Math_hypot, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "imul", 4, Ant_Function_CreateEx(builtin_Math_imul, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "log", 3, Ant_Function_CreateEx(builtin_Math_log, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "log1p", 5, Ant_Function_CreateEx(builtin_Math_log1p, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "log2", 4, Ant_Function_CreateEx(builtin_Math_log2, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "log10", 5, Ant_Function_CreateEx(builtin_Math_log10, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "max", 3, Ant_Function_CreateEx(builtin_Math_max, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "min", 3, Ant_Function_CreateEx(builtin_Math_min, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "pow", 3, Ant_Function_CreateEx(builtin_Math_pow, 2, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "random", 6, Ant_Function_CreateEx(builtin_Math_random, 0, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "round", 5, Ant_Function_CreateEx(builtin_Math_round, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "sign", 4, Ant_Function_CreateEx(builtin_Math_sign, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "sin", 3, Ant_Function_CreateEx(builtin_Math_sin, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "sinh", 4, Ant_Function_CreateEx(builtin_Math_sinh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "sqrt", 4, Ant_Function_CreateEx(builtin_Math_sqrt, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "sumPrecise", 10, Ant_Function_CreateWithArity(builtin_Math_sumPrecise, 1));
  defmethod(js, math_obj, "tan", 3, Ant_Function_CreateEx(builtin_Math_tan, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "tanh", 4, Ant_Function_CreateEx(builtin_Math_tanh, 1, CFUNC_REALM_FREE));
  defmethod(js, math_obj, "trunc", 5, Ant_Function_CreateEx(builtin_Math_trunc, 1, CFUNC_REALM_FREE));
  
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "E", 1), Ant_Value_FromNumber(M_E), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "LN10", 4), Ant_Value_FromNumber(M_LN10), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "LN2", 3), Ant_Value_FromNumber(M_LN2), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "LOG10E", 6), Ant_Value_FromNumber(M_LOG10E), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "LOG2E", 5), Ant_Value_FromNumber(M_LOG2E), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "PI", 2), Ant_Value_FromNumber(M_PI), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "SQRT1_2", 7), Ant_Value_FromNumber(M_SQRT1_2), 0);
  mkprop_exact_attrs(js, math_obj, js_mkstr(js, "SQRT2", 5), Ant_Value_FromNumber(M_SQRT2), 0);
  
  for (int i = 0; i < ANT_MATH_INTRINSIC_COUNT; i++)
    js->sym.math_fns[i] = js_get(js, math_obj, ant_math_intrinsic_names[i]);

  js_set_tostringtag(js, math_obj, js_mkstr(js, "Math", 4));
  js_set_global_builtin(js, "Math", math_obj);
}
