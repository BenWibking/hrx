// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/arch/air/math_policy.h"

#include <stddef.h>

#include "loom/target/arch/air/descriptors/descriptors.h"

#define LOOM_AIR_MATH_CONSTRAINTS(_)                                         \
  _(OP_NATIVE_ARITHMETIC, op_native_arithmetic, "math.op.native_arithmetic") \
  _(ELEMENT_F32, element_f32, "math.element.f32")                            \
  _(RECIPE_EXTENDED_POWER, recipe_extended_power,                            \
    "math.recipe.extended_power")                                            \
  _(RECIPE_RANGE_REDUCED_HYPERBOLIC, recipe_range_reduced_hyperbolic,        \
    "math.recipe.range_reduced_hyperbolic")                                  \
  _(RECIPE_RANGE_REDUCED_EXPONENTIAL, recipe_range_reduced_exponential,      \
    "math.recipe.range_reduced_exponential")                                 \
  _(RECIPE_RANGE_REDUCED_LOGARITHM, recipe_range_reduced_logarithm,          \
    "math.recipe.range_reduced_logarithm")                                   \
  _(RECIPE_INVERSE_HYPERBOLIC_F32, recipe_inverse_hyperbolic_f32,            \
    "math.recipe.inverse_hyperbolic_f32")                                    \
  _(RECIPE_INVERSE_TRIGONOMETRY, recipe_inverse_trigonometry,                \
    "math.recipe.inverse_trigonometry")                                      \
  _(RECIPE_CUBE_ROOT, recipe_cube_root, "math.recipe.cube_root")             \
  _(RECIPE_ERF, recipe_erf, "math.recipe.erf")                               \
  _(RECIPE_SCALED_ERFC, recipe_scaled_erfc, "math.recipe.scaled_erfc")       \
  _(RECIPE_LOGISTIC_EXP2_F32, recipe_logistic_exp2_f32,                      \
    "math.recipe.logistic_exp2_f32")                                         \
  _(RECIPE_SOFTPLUS_EXP2_F32, recipe_softplus_exp2_f32,                      \
    "math.recipe.softplus_exp2_f32")                                         \
  _(RECIPE_SILU_LOGISTIC_F32, recipe_silu_logistic_f32,                      \
    "math.recipe.silu_logistic_f32")                                         \
  _(RECIPE_GELU_TANH_F32, recipe_gelu_tanh_f32, "math.recipe.gelu_tanh_f32") \
  _(RECIPE_GELU_LOGISTIC_F32, recipe_gelu_logistic_f32,                      \
    "math.recipe.gelu_logistic_f32")                                         \
  _(RECIPE_TANH_LOGISTIC_F32, recipe_tanh_logistic_f32,                      \
    "math.recipe.tanh_logistic_f32")                                         \
  _(RECIPE_REMAINDER_U32, recipe_remainder_u32, "math.recipe.remainder_u32") \
  _(RECIPE_RSQRT_SQRT_DIV, recipe_rsqrt_sqrt_div,                            \
    "math.recipe.rsqrt_sqrt_div")                                            \
  _(RECIPE_FIXED_RADIANS_F32, recipe_fixed_radians_f32,                      \
    "math.recipe.fixed_radians_f32")                                         \
  _(RECIPE_FIXED_TURNS_F32, recipe_fixed_turns_f32,                          \
    "math.recipe.fixed_turns_f32")

enum loom_air_math_constraint_e {
  LOOM_AIR_MATH_CONSTRAINT_NONE = 0,
#define LOOM_AIR_MATH_CONSTRAINT_ENUM(name, field, value) \
  LOOM_AIR_MATH_CONSTRAINT_##name,
  LOOM_AIR_MATH_CONSTRAINTS(LOOM_AIR_MATH_CONSTRAINT_ENUM)
#undef LOOM_AIR_MATH_CONSTRAINT_ENUM
      LOOM_AIR_MATH_CONSTRAINT_COUNT_,
};

typedef struct loom_air_math_constraint_strings_t {
#define LOOM_AIR_MATH_CONSTRAINT_FIELD(name, field, value) \
  char field[sizeof(value)];
  LOOM_AIR_MATH_CONSTRAINTS(LOOM_AIR_MATH_CONSTRAINT_FIELD)
#undef LOOM_AIR_MATH_CONSTRAINT_FIELD
} loom_air_math_constraint_strings_t;

static const loom_air_math_constraint_strings_t kAirMathConstraintStrings = {
#define LOOM_AIR_MATH_CONSTRAINT_VALUE(name, field, value) .field = value,
    LOOM_AIR_MATH_CONSTRAINTS(LOOM_AIR_MATH_CONSTRAINT_VALUE)
#undef LOOM_AIR_MATH_CONSTRAINT_VALUE
};

static const loom_string_ref_t
    kAirMathConstraints[LOOM_AIR_MATH_CONSTRAINT_COUNT_ - 1] = {
#define LOOM_AIR_MATH_CONSTRAINT_REF(name, field, value)                      \
  [LOOM_AIR_MATH_CONSTRAINT_##name - 1] =                                     \
      LOOM_STRING_REF(0, offsetof(loom_air_math_constraint_strings_t, field), \
                      sizeof(value) - 1),
        LOOM_AIR_MATH_CONSTRAINTS(LOOM_AIR_MATH_CONSTRAINT_REF)
#undef LOOM_AIR_MATH_CONSTRAINT_REF
};

#undef LOOM_AIR_MATH_CONSTRAINTS

// One-based ordinal of the only evaluation, F32 accumulators.
#define LOOM_AIR_MATH_EVALUATION_F32 1

static const loom_target_math_evaluation_t kAirMathEvaluations[] = {
    {
        .kind = LOOM_TARGET_MATH_EVALUATION_SOURCE,
        .accumulator_element_type = LOOM_SCALAR_TYPE_F32,
    },
};

#define LOOM_AIR_MATH_ARCP_AFN \
  (LOOM_TARGET_MATH_FASTMATH_FLAG_AFN | LOOM_TARGET_MATH_FASTMATH_FLAG_ARCP)

// Selects an instruction when the source carries |required_|.
#define LOOM_AIR_MATH_NATIVE(op_, required_)                          \
  [LOOM_TARGET_MATH_OP_##op_] = LOOM_TARGET_MATH_POLICY_DIRECT_RULE(  \
      LOOM_SCALAR_TYPE_SET_F32, LOOM_TARGET_MATH_LANE_DOMAIN_SET_ALL, \
      LOOM_TARGET_MATH_FASTMATH_FLAG_##required_,                     \
      LOOM_TARGET_MATH_RECIPE_UNKNOWN, 0, 0, 0,                       \
      LOOM_AIR_MATH_CONSTRAINT_OP_NATIVE_ARITHMETIC,                  \
      LOOM_AIR_MATH_CONSTRAINT_NONE)

// Selects a recipe carrying |flags_| when the source carries |required_|.
#define LOOM_AIR_MATH_RECIPE(op_, required_, recipe_, flags_, evaluation_) \
  [LOOM_TARGET_MATH_OP_##op_] = LOOM_TARGET_MATH_POLICY_DIRECT_RULE(       \
      LOOM_SCALAR_TYPE_SET_F32, LOOM_TARGET_MATH_LANE_DOMAIN_SET_ALL,      \
      LOOM_TARGET_MATH_FASTMATH_FLAG_##required_,                          \
      LOOM_TARGET_MATH_RECIPE_##recipe_, flags_, 0, evaluation_,           \
      LOOM_AIR_MATH_CONSTRAINT_RECIPE_##recipe_,                           \
      LOOM_AIR_MATH_CONSTRAINT_NONE)

#define LOOM_AIR_MATH_F32_RECIPE(op_, recipe_)                     \
  LOOM_AIR_MATH_RECIPE(op_, NONE, recipe_, LOOM_AIR_MATH_ARCP_AFN, \
                       LOOM_AIR_MATH_EVALUATION_F32)

static const loom_target_math_policy_direct_rule_t
    kAirMathDirectRules[LOOM_TARGET_MATH_OP_COUNT] = {
        LOOM_AIR_MATH_NATIVE(ADDF, NONE),
        LOOM_AIR_MATH_NATIVE(SUBF, NONE),
        LOOM_AIR_MATH_NATIVE(MULF, NONE),
        LOOM_AIR_MATH_NATIVE(DIVF, NONE),
        LOOM_AIR_MATH_NATIVE(CEILF, NONE),
        LOOM_AIR_MATH_NATIVE(FLOORF, NONE),
        LOOM_AIR_MATH_NATIVE(ROUNDF, NONE),
        LOOM_AIR_MATH_NATIVE(ROUNDEVENF, NONE),
        LOOM_AIR_MATH_NATIVE(TRUNCF, NONE),
        LOOM_AIR_MATH_NATIVE(SQRTF, NONE),
        LOOM_AIR_MATH_NATIVE(RSQRTF, AFN),
        LOOM_AIR_MATH_NATIVE(EXPF, AFN),
        LOOM_AIR_MATH_NATIVE(EXP2F, AFN),
        LOOM_AIR_MATH_NATIVE(LOGF, AFN),
        LOOM_AIR_MATH_NATIVE(LOG2F, AFN),
        LOOM_AIR_MATH_NATIVE(SINF, AFN),
        LOOM_AIR_MATH_NATIVE(COSF, AFN),
        LOOM_AIR_MATH_NATIVE(POWF, AFN),
        LOOM_AIR_MATH_RECIPE(REMF, NONE, REMAINDER_U32, 0, 0),
        LOOM_AIR_MATH_RECIPE(CBRTF, NONE, CUBE_ROOT, 0,
                             LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_RECIPE(ASINHF, AFN, INVERSE_HYPERBOLIC_F32, 0,
                             LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_RECIPE(ACOSHF, AFN, INVERSE_HYPERBOLIC_F32, 0,
                             LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_RECIPE(ATANHF, AFN, INVERSE_HYPERBOLIC_F32, 0,
                             LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_RECIPE(TANHF, AFN, TANH_LOGISTIC_F32,
                             LOOM_AIR_MATH_ARCP_AFN,
                             LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_F32_RECIPE(ASINF, INVERSE_TRIGONOMETRY),
        LOOM_AIR_MATH_F32_RECIPE(ACOSF, INVERSE_TRIGONOMETRY),
        LOOM_AIR_MATH_F32_RECIPE(ATANF, INVERSE_TRIGONOMETRY),
        LOOM_AIR_MATH_F32_RECIPE(ATAN2F, INVERSE_TRIGONOMETRY),
        LOOM_AIR_MATH_F32_RECIPE(ERFF, ERF),
        LOOM_AIR_MATH_F32_RECIPE(ERFCF, SCALED_ERFC),
        LOOM_AIR_MATH_F32_RECIPE(GELUF_ERF, SCALED_ERFC),
        LOOM_AIR_MATH_F32_RECIPE(LOGISTICF, LOGISTIC_EXP2_F32),
        LOOM_AIR_MATH_F32_RECIPE(SOFTPLUSF, SOFTPLUS_EXP2_F32),
        LOOM_AIR_MATH_F32_RECIPE(SILUF, SILU_LOGISTIC_F32),
        LOOM_AIR_MATH_F32_RECIPE(GELUF_TANH, GELU_TANH_F32),
        LOOM_AIR_MATH_F32_RECIPE(GELUF_LOGISTIC, GELU_LOGISTIC_F32),
};

#undef LOOM_AIR_MATH_F32_RECIPE
#undef LOOM_AIR_MATH_RECIPE
#undef LOOM_AIR_MATH_NATIVE

enum loom_air_math_rule_e {
  LOOM_AIR_MATH_RULE_RANGE_REDUCED_LOGARITHM = 0,
  LOOM_AIR_MATH_RULE_RANGE_REDUCED_EXPONENTIAL,
  LOOM_AIR_MATH_RULE_RANGE_REDUCED_HYPERBOLIC,
  LOOM_AIR_MATH_RULE_EXTENDED_POWER,
  LOOM_AIR_MATH_RULE_FIXED_RADIANS_F32,
  LOOM_AIR_MATH_RULE_FIXED_TURNS_F32,
  LOOM_AIR_MATH_RULE_RSQRT_SQRT_DIV,
  LOOM_AIR_MATH_RULE_COUNT_,
};

// Recipes that meet the source accuracy without any fast-math permission.
static const loom_target_math_policy_rule_t
    kAirMathRules[LOOM_AIR_MATH_RULE_COUNT_] = {
#define LOOM_AIR_MATH_STRICT_RULE(recipe_, evaluation_)                 \
  [LOOM_AIR_MATH_RULE_##recipe_] = {                                    \
      .match = {.element_types = LOOM_SCALAR_TYPE_SET_F32,              \
                .lane_domains = LOOM_TARGET_MATH_LANE_DOMAIN_SET_ALL,   \
                .shape = LOOM_TARGET_MATH_POLICY_SHAPE_ANY},            \
      .recipe = LOOM_TARGET_MATH_RECIPE_##recipe_,                      \
      .evaluation = (evaluation_),                                      \
      .decision_constraint = LOOM_AIR_MATH_CONSTRAINT_RECIPE_##recipe_, \
  }
        LOOM_AIR_MATH_STRICT_RULE(RANGE_REDUCED_LOGARITHM, 0),
        LOOM_AIR_MATH_STRICT_RULE(RANGE_REDUCED_EXPONENTIAL, 0),
        LOOM_AIR_MATH_STRICT_RULE(RANGE_REDUCED_HYPERBOLIC,
                                  LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_STRICT_RULE(EXTENDED_POWER, 0),
        LOOM_AIR_MATH_STRICT_RULE(FIXED_RADIANS_F32,
                                  LOOM_AIR_MATH_EVALUATION_F32),
        LOOM_AIR_MATH_STRICT_RULE(FIXED_TURNS_F32, 0),
        LOOM_AIR_MATH_STRICT_RULE(RSQRT_SQRT_DIV, 0),
#undef LOOM_AIR_MATH_STRICT_RULE
};

static const loom_target_math_policy_rule_span_t
    kAirMathOperationSpans[LOOM_TARGET_MATH_OP_COUNT] = {
#define LOOM_AIR_MATH_SPAN(op_, recipe_)                           \
  [LOOM_TARGET_MATH_OP_##op_] = {                                  \
      .rule_start = LOOM_AIR_MATH_RULE_##recipe_,                  \
      .rule_count = 1,                                             \
      .fallback_constraint = LOOM_AIR_MATH_CONSTRAINT_ELEMENT_F32, \
  }
        LOOM_AIR_MATH_SPAN(LOGF, RANGE_REDUCED_LOGARITHM),
        LOOM_AIR_MATH_SPAN(LOG2F, RANGE_REDUCED_LOGARITHM),
        LOOM_AIR_MATH_SPAN(LOG10F, RANGE_REDUCED_LOGARITHM),
        LOOM_AIR_MATH_SPAN(LOG1PF, RANGE_REDUCED_LOGARITHM),
        LOOM_AIR_MATH_SPAN(EXPF, RANGE_REDUCED_EXPONENTIAL),
        LOOM_AIR_MATH_SPAN(EXP2F, RANGE_REDUCED_EXPONENTIAL),
        LOOM_AIR_MATH_SPAN(EXPM1F, RANGE_REDUCED_EXPONENTIAL),
        LOOM_AIR_MATH_SPAN(SINHF, RANGE_REDUCED_EXPONENTIAL),
        LOOM_AIR_MATH_SPAN(COSHF, RANGE_REDUCED_EXPONENTIAL),
        LOOM_AIR_MATH_SPAN(TANHF, RANGE_REDUCED_HYPERBOLIC),
        LOOM_AIR_MATH_SPAN(ASINHF, RANGE_REDUCED_HYPERBOLIC),
        LOOM_AIR_MATH_SPAN(ACOSHF, RANGE_REDUCED_HYPERBOLIC),
        LOOM_AIR_MATH_SPAN(ATANHF, RANGE_REDUCED_HYPERBOLIC),
        LOOM_AIR_MATH_SPAN(POWF, EXTENDED_POWER),
        LOOM_AIR_MATH_SPAN(SINF, FIXED_RADIANS_F32),
        LOOM_AIR_MATH_SPAN(COSF, FIXED_RADIANS_F32),
        LOOM_AIR_MATH_SPAN(TANF, FIXED_RADIANS_F32),
        LOOM_AIR_MATH_SPAN(SINTURNSF, FIXED_TURNS_F32),
        LOOM_AIR_MATH_SPAN(COSTURNSF, FIXED_TURNS_F32),
        LOOM_AIR_MATH_SPAN(SINPIF, FIXED_TURNS_F32),
        LOOM_AIR_MATH_SPAN(COSPIF, FIXED_TURNS_F32),
        LOOM_AIR_MATH_SPAN(RSQRTF, RSQRT_SQRT_DIV),
#undef LOOM_AIR_MATH_SPAN
};

static const loom_target_math_policy_table_t kAirMathPolicyTable = {
    .operation_spans = kAirMathOperationSpans,
    .rules = kAirMathRules,
    .default_constraint = LOOM_AIR_MATH_CONSTRAINT_ELEMENT_F32,
    .constraints = kAirMathConstraints,
    .constraint_strings =
        {
            .data = {(const char*)&kAirMathConstraintStrings},
            .data_length = {sizeof(kAirMathConstraintStrings)},
        },
    .evaluations = kAirMathEvaluations,
};

static const loom_target_math_policy_t kAirMathPolicy = {
    .name = IREE_SVL("air-math"),
    .direct_rules = kAirMathDirectRules,
    .table = &kAirMathPolicyTable,
    .recipe_shape = LOOM_TARGET_MATH_RECIPE_SHAPE_FLAT,
    .f32_recipe_lanes = 1,
    .scale_product = LOOM_TARGET_MATH_SCALE_PRODUCT_FIXED_POINT,
    .may_flush_subnormals = true,
};

static const loom_target_math_policy_registry_entry_t kAirMathPolicyEntries[] =
    {
        {.contract_set_stable_id = AIR_CORE_DESCRIPTOR_SET_ID,
         .policy = &kAirMathPolicy},
};

void loom_air_math_policy_registry_initialize(
    loom_target_math_policy_registry_t* out_registry) {
  loom_target_math_policy_registry_initialize_from_entries(
      kAirMathPolicyEntries, IREE_ARRAYSIZE(kAirMathPolicyEntries),
      out_registry);
}
