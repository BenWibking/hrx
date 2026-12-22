// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "loom/target/arch/air/legalization.h"

#include "loom/ops/vector/ops.h"
#include "loom/target/arch/air/descriptors/descriptors.h"
#include "loom/transforms/vector/to_scalar.h"

// Splits a vector rotation into the scalar rotations AIR selects. The shared
// legalizer would spell it out as shifts, which Apple's backend turns back into
// rotations that it miscompiles for adjacent i16 lanes.
static iree_status_t loom_air_legalize_vector_rotation(
    const loom_target_legalizer_entry_t* entry,
    loom_target_legalization_context_t* context, loom_op_t* op,
    loom_target_legalizer_result_t* out_result) {
  bool rewritten = false;
  IREE_RETURN_IF_ERROR(loom_vector_descriptor_to_scalar_rewrite_op(
      context->pass, context->rewriter, op, &rewritten));
  *out_result = (loom_target_legalizer_result_t){
      .action = rewritten ? LOOM_TARGET_LEGALIZER_ACTION_REWRITTEN
                          : LOOM_TARGET_LEGALIZER_ACTION_NO_COMMENT,
  };
  return iree_ok_status();
}

static const loom_target_legalizer_rule_t kAirLegalizerRules[] = {
    {
        .root_kind = LOOM_OP_VECTOR_ROTLI,
        .legalize = loom_air_legalize_vector_rotation,
    },
    {
        .root_kind = LOOM_OP_VECTOR_ROTRI,
        .legalize = loom_air_legalize_vector_rotation,
    },
};

const loom_target_legalizer_provider_t loom_air_target_legalizer_provider = {
    .name = IREE_SVL("air"),
    .scope = {.target_stable_id = AIR_CORE_TARGET_ID},
    .strategy = LOOM_TARGET_LEGALIZER_STRATEGY_TARGET,
    .rules = kAirLegalizerRules,
    .rule_count = IREE_ARRAYSIZE(kAirLegalizerRules),
};
