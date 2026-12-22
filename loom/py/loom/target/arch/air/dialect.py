# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

from loom.assembly import AttrDict, SymbolRef, TemplateParam
from loom.dialect.target import target_record_attrs
from loom.dsl import (
    SYMBOL_DEFINE,
    Dialect,
    EnumCase,
    EnumDef,
    Op,
    OpPhase,
    SymbolDefinition,
    TargetFactSpecialization,
    TargetLikeInterface,
)

air_ops = Dialect(
    "air",
    dialect_id=0x29,
    doc="Apple AIR target-family records.",
    default_phase=OpPhase.MODULE_METADATA,
    c_path="target/arch/air/ops",
    register_by_default=False,
)

AirTargetKind = EnumDef(
    "AirTargetKind",
    [
        EnumCase("apple7", 1, doc="Apple GPU family 7 with Metal 4 on macOS."),
    ],
    doc="AIR target row selected by air.target.",
)

air_target = Op(
    "air.target",
    group=air_ops,
    doc=(
        "AIR target-family record. The selector chooses an authored Apple GPU "
        "family; optional attrs structurally override common target fields."
    ),
    traits=[SYMBOL_DEFINE],
    interfaces=[
        TargetLikeInterface(
            symbol="symbol",
            selector="kind",
            bundle_table="loom_air_target_bundles",
            fact_specialization=TargetFactSpecialization.STRUCTURAL,
        )
    ],
    symbol_def=SymbolDefinition(
        field="symbol",
        name="target",
        interfaces=["target", "record"],
        bytecode_kind="LOOM_SYMBOL_RECORD",
        fact_domain="loom_target_symbol_fact_domain",
    ),
    attrs=target_record_attrs(AirTargetKind),
    verify="loom_target_record_verify",
    format=[
        TemplateParam("kind"),
        SymbolRef("symbol"),
        AttrDict(),
    ],
    examples=[
        "air.target<apple7> @gpu",
    ],
)

ALL_AIR_OPS: tuple[Op, ...] = (air_target,)
