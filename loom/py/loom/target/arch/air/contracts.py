# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""AIR source-to-low contract fragment."""

from __future__ import annotations

from collections.abc import Iterable, Iterator, Mapping
from dataclasses import dataclass

from loom.dialect.buffer import ALL_BUFFER_OPS
from loom.dialect.buffer import defs as buffer
from loom.dialect.index import ALL_INDEX_OPS
from loom.dialect.index import defs as index
from loom.dialect.kernel import ALL_KERNEL_OPS
from loom.dialect.kernel import defs as kernel
from loom.dialect.scalar import ALL_SCALAR_OPS
from loom.dialect.scalar import arithmetic as scalar_arithmetic
from loom.dialect.scalar import bitwise as scalar_bitwise
from loom.dialect.scalar import comparison as scalar_comparison
from loom.dialect.scalar import conversion as scalar_conversion
from loom.dialect.scalar import math as scalar_math
from loom.dialect.scf import ALL_SCF_OPS
from loom.dialect.scf import defs as scf
from loom.dialect.view import ALL_VIEW_OPS
from loom.dialect.view import defs as view
from loom.dsl import Op
from loom.error.target import ERR_TARGET_050
from loom.target.arch.air.descriptors import (
    AIR_CORE_DESCRIPTOR_SET,
    AIR_FLOATS,
    AIR_INTEGERS,
    AIR_MEMORY_SCALARS,
    AIR_POINTERS,
    ATOMIC_DEVICE,
    ATOMIC_INTEGER_OPERATIONS,
    ATOMIC_SCOPES,
    ATOMIC_STORAGES,
    BARRIERS,
    BIT_CASTS,
    BUILTIN_DIMENSIONS,
    BUILTINS,
    F32,
    FAST_FLOAT_CALLS,
    FLOAT_CASTS,
    FLOAT_PREDICATES,
    I1,
    I16,
    I32,
    INTEGER_FLOAT_CONVERSIONS,
    INTEGER_PREDICATES,
    OVERFLOW_OPERATIONS,
    SIMD_PAYLOADS,
    SIMD_REDUCTIONS,
    SIMD_SCAN_MODES,
    SIMD_SCANS,
    AirAtomicStorage,
    AirBarrier,
    AirBuiltin,
    AirPointer,
    AirScalar,
    builtin_key,
)
from loom.target.contracts import (
    AttrProject,
    Buffer,
    ContractCase,
    ContractFragment,
    DescriptorEmitForm,
    DescriptorRule,
    EmitDescriptorOp,
    Guard,
    GuardDiagnostic,
    Scalar,
    SourceMemoryAddressMaterializer,
    SourceMemoryConstraint,
    SourceMemoryDynamicIndexSource,
    SourceMemoryIntegerConversion,
    SourceMemoryOperation,
    SourceMemoryRootKind,
    SourceOpProject,
    TypePattern,
    ValueAliasRule,
    ValueProject,
    ValueRef,
    View,
    descriptor_by_key,
    source_memory_minimum_alignment_param,
    target_diagnostic,
    u32_param,
    value_type_param,
)
from loom.target.low_descriptors import Descriptor

_I1 = Scalar("i1")
_F32 = Scalar("f32")
_I64 = Scalar("i64")
_INDEX = Scalar("index")
_OFFSET = Scalar("offset")
_MEMORY_ELEMENTS = tuple(scalar.name for scalar in AIR_MEMORY_SCALARS)
_F32_SIGN_BIT = 0x80000000

# AIR uses LLVM's fast-math vocabulary, in a different bit order. Emission
# translates every permission; approximations select "fast" library calls.
_FASTMATH = SourceOpProject.instance_flags(mask=0x7F)
_OVERFLOW = SourceOpProject.instance_flags(mask=0x3)

_Operands = Mapping[str, ValueRef]
_Immediates = Mapping[str, AttrProject | ValueProject | SourceOpProject | int]


def _descriptor(key: str) -> Descriptor:
    return descriptor_by_key(AIR_CORE_DESCRIPTOR_SET, key)


def _typed(fields: Iterable[str], type_pattern: TypePattern) -> tuple[Guard, ...]:
    return tuple(Guard.value_type(field, type_pattern) for field in fields)


def _emit(
    key: str,
    operands: _Operands,
    *,
    immediates: _Immediates | None = None,
    temporary: tuple[str, TypePattern] | None = None,
) -> EmitDescriptorOp:
    """Emits one packet into the rule's result or a typed temporary."""
    descriptor = _descriptor(key)
    return EmitDescriptorOp(
        descriptor=descriptor,
        operands=operands,
        results={
            "dst": (
                ValueRef.temporary(temporary[0])
                if temporary
                else ValueRef.result("result")
            )
        },
        result_types={"dst": temporary[1]} if temporary else None,
        immediates=immediates or {},
        form=DescriptorEmitForm.OP,
    )


def _constant(
    scalar: AirScalar,
    value: AttrProject | ValueProject | int,
    *,
    temporary: tuple[str, TypePattern] | None = None,
) -> EmitDescriptorOp:
    return EmitDescriptorOp(
        descriptor=_descriptor(f"air.const.{scalar.name}"),
        results={
            "dst": (
                ValueRef.temporary(temporary[0])
                if temporary
                else ValueRef.result("result")
            )
        },
        result_types={"dst": temporary[1]} if temporary else None,
        immediates={"value": value},
        form=DescriptorEmitForm.CONST,
    )


def _rule(
    source_op: Op, guards: Iterable[Guard], *emits: EmitDescriptorOp
) -> DescriptorRule:
    return DescriptorRule(
        source_op=source_op,
        descriptor=emits[-1].descriptor,
        guards=tuple(guards),
        emit=emits,
    )


def _binary_rule(
    source_op: Op,
    type_pattern: TypePattern,
    key: str,
    *,
    immediates: _Immediates | None = None,
    guards: tuple[Guard, ...] = (),
) -> DescriptorRule:
    return _rule(
        source_op,
        (*_typed(("lhs", "rhs", "result"), type_pattern), *guards),
        _emit(
            key,
            {"lhs": ValueRef.operand("lhs"), "rhs": ValueRef.operand("rhs")},
            immediates=immediates,
        ),
    )


def _conversion_rule(
    source_op: Op, source: TypePattern, result: TypePattern, key: str
) -> DescriptorRule:
    return _rule(
        source_op,
        (Guard.value_type("input", source), Guard.value_type("result", result)),
        _emit(key, {"input": ValueRef.operand("input")}),
    )


def _compare_rule(
    source_op: Op, predicate: str, type_pattern: TypePattern, key: str
) -> DescriptorRule:
    return _rule(
        source_op,
        (
            Guard.enum_attr_equals("predicate", predicate),
            *_typed(("lhs", "rhs"), type_pattern),
        ),
        _emit(key, {"lhs": ValueRef.operand("lhs"), "rhs": ValueRef.operand("rhs")}),
    )


# ============================================================================
# Scalars
# ============================================================================

_INTEGER_BINARY_OPS = {
    scalar_arithmetic.scalar_addi: "add",
    scalar_arithmetic.scalar_subi: "sub",
    scalar_arithmetic.scalar_muli: "mul",
    scalar_arithmetic.scalar_divui: "udiv",
    scalar_arithmetic.scalar_divsi: "sdiv",
    scalar_arithmetic.scalar_remui: "urem",
    scalar_bitwise.scalar_andi: "and",
    scalar_bitwise.scalar_ori: "or",
    scalar_bitwise.scalar_xori: "xor",
    scalar_bitwise.scalar_shli: "shl",
    scalar_bitwise.scalar_shrsi: "ashr",
    scalar_bitwise.scalar_shrui: "lshr",
}


def _constant_rules() -> Iterator[DescriptorRule]:
    for scalar, types in (*((scalar, Scalar(scalar.name)) for scalar in AIR_INTEGERS),):
        yield _rule(
            scalar_conversion.scalar_constant,
            (Guard.attr_kind("value", "i64"), Guard.value_type("result", types)),
            _constant(scalar, AttrProject.direct("value")),
        )
    yield _rule(
        scalar_conversion.scalar_constant,
        (Guard.value_type("result", _I1), Guard.value_exact_i64("result")),
        _constant(I1, ValueProject.exact_i64("result")),
    )
    for scalar in AIR_FLOATS:
        yield _rule(
            scalar_conversion.scalar_constant,
            (
                Guard.value_type("result", Scalar(scalar.name)),
                Guard.value_exact_float("result"),
            ),
            _constant(scalar, ValueProject.float_bits("result")),
        )
    for type_pattern in (_INDEX, _OFFSET):
        yield _rule(
            index.index_constant,
            (
                Guard.attr_kind("value", "i64"),
                Guard.value_type("result", type_pattern),
            ),
            _constant(AIR_INTEGERS[-1], AttrProject.direct("value")),
        )


def _signed_remainder_rule(scalar: AirScalar) -> DescriptorRule:
    # LLVM leaves INT_MIN % -1 undefined while the source defines it as zero.
    # Division by one has the same remainder for every dividend.
    type_pattern = Scalar(scalar.name)
    suffix = scalar.name
    return _rule(
        scalar_arithmetic.scalar_remsi,
        _typed(("lhs", "rhs", "result"), type_pattern),
        _constant(scalar, -1, temporary=("negative_one", type_pattern)),
        _constant(scalar, 1, temporary=("one", type_pattern)),
        _emit(
            f"air.icmp.eq.{suffix}",
            {
                "lhs": ValueRef.operand("rhs"),
                "rhs": ValueRef.temporary("negative_one"),
            },
            temporary=("is_negative_one", _I1),
        ),
        _emit(
            f"air.select.{suffix}",
            {
                "condition": ValueRef.temporary("is_negative_one"),
                "true_value": ValueRef.temporary("one"),
                "false_value": ValueRef.operand("rhs"),
            },
            temporary=("divisor", type_pattern),
        ),
        _emit(
            f"air.srem.{suffix}",
            {"lhs": ValueRef.operand("lhs"), "rhs": ValueRef.temporary("divisor")},
        ),
    )


def _rotate_rule(source_op: Op, scalar: AirScalar) -> DescriptorRule:
    # The native instruction reduces its amount modulo the width, so a right
    # rotation is a left one by the negated amount.
    type_pattern = Scalar(scalar.name)
    suffix = scalar.name
    operands = _typed(("lhs", "rhs", "result"), type_pattern)
    prefix: list[EmitDescriptorOp] = []
    amount = ValueRef.operand("rhs")
    if source_op is scalar_bitwise.scalar_rotri:
        prefix += [
            _constant(scalar, 0, temporary=("zero", type_pattern)),
            _emit(
                f"air.sub.{suffix}",
                {"lhs": ValueRef.temporary("zero"), "rhs": amount},
                temporary=("negated", type_pattern),
            ),
        ]
        amount = ValueRef.temporary("negated")
    if scalar is not I16:
        return _rule(
            source_op,
            operands,
            *prefix,
            _emit(
                f"air.rotate.{suffix}",
                {"lhs": ValueRef.operand("lhs"), "rhs": amount},
            ),
        )
    # Apple's backend miscompiles adjacent i16 rotations, native ones included.
    # Rotating two copies of the value as one i32 leaves the result in either.
    return _rule(
        source_op,
        operands,
        *prefix,
        _emit(
            "air.zext.i16.i32",
            {"input": ValueRef.operand("lhs")},
            temporary=("low", _I32),
        ),
        _constant(I32, 16, temporary=("sixteen", _I32)),
        _emit(
            "air.shl.i32",
            {"lhs": ValueRef.temporary("low"), "rhs": ValueRef.temporary("sixteen")},
            temporary=("high", _I32),
        ),
        _emit(
            "air.or.i32",
            {"lhs": ValueRef.temporary("low"), "rhs": ValueRef.temporary("high")},
            temporary=("doubled", _I32),
        ),
        _emit("air.zext.i16.i32", {"input": amount}, temporary=("wide_amount", _I32)),
        _emit(
            "air.rotate.i32",
            {
                "lhs": ValueRef.temporary("doubled"),
                "rhs": ValueRef.temporary("wide_amount"),
            },
            temporary=("rotated", _I32),
        ),
        _emit("air.trunc.i32.i16", {"input": ValueRef.temporary("rotated")}),
    )


def _integer_rules() -> Iterator[DescriptorRule]:
    for scalar in AIR_INTEGERS:
        type_pattern = Scalar(scalar.name)
        for source_op, operation in _INTEGER_BINARY_OPS.items():
            yield _binary_rule(
                source_op,
                type_pattern,
                f"air.{operation}.{scalar.name}",
                immediates=(
                    {"overflow": _OVERFLOW}
                    if operation in OVERFLOW_OPERATIONS
                    else None
                ),
            )
        # A remainder with a divisor known not to be minus one needs no guard.
        yield _binary_rule(
            scalar_arithmetic.scalar_remsi,
            type_pattern,
            f"air.srem.{scalar.name}",
            guards=(Guard.value_i64_range("rhs", 1, 2**63 - 1),),
        )
        yield _signed_remainder_rule(scalar)
        for predicate in INTEGER_PREDICATES:
            yield _compare_rule(
                scalar_comparison.scalar_cmpi,
                predicate,
                type_pattern,
                f"air.icmp.{predicate}.{scalar.name}",
            )
    for predicate in INTEGER_PREDICATES:
        yield _compare_rule(
            scalar_comparison.scalar_cmpi,
            predicate,
            _I1,
            f"air.icmp.{predicate}.i1",
        )
    for source_op, operation in (
        (scalar_bitwise.scalar_andi, "and"),
        (scalar_bitwise.scalar_ori, "or"),
        (scalar_bitwise.scalar_xori, "xor"),
    ):
        yield _binary_rule(source_op, _I1, f"air.{operation}.i1")
    for name in ("i32", "i64"):
        for source_op, key in (
            (scalar_arithmetic.scalar_minsi, "min.s"),
            (scalar_arithmetic.scalar_maxsi, "max.s"),
            (scalar_arithmetic.scalar_minui, "min.u"),
            (scalar_arithmetic.scalar_maxui, "max.u"),
        ):
            yield _binary_rule(source_op, Scalar(name), f"air.{key}.{name}")
        for source_op, key in (
            (scalar_bitwise.scalar_ctlzi, "clz"),
            (scalar_bitwise.scalar_cttzi, "ctz"),
            (scalar_bitwise.scalar_ctpopi, "popcount"),
        ):
            yield _conversion_rule(
                source_op, Scalar(name), Scalar(name), f"air.{key}.{name}"
            )
    for source_op in (scalar_bitwise.scalar_rotli, scalar_bitwise.scalar_rotri):
        for scalar in AIR_INTEGERS:
            yield _rotate_rule(source_op, scalar)


def _float_sign_rule(
    source_op: Op, operands: _Operands, *prefix: EmitDescriptorOp
) -> DescriptorRule:
    """Edits the sign bit without canonicalizing NaN payloads or subnormals.

    The operands may name temporaries that |prefix| defines.
    """
    i32 = Scalar("i32")
    integer = AIR_INTEGERS[2]
    magnitude = (
        *prefix,
        _emit(
            "air.bitcast.f32.i32",
            {"input": operands["magnitude"]},
            temporary=("bits", i32),
        ),
        _constant(integer, _F32_SIGN_BIT - 1, temporary=("magnitude_mask", i32)),
        _emit(
            "air.and.i32",
            {
                "lhs": ValueRef.temporary("bits"),
                "rhs": ValueRef.temporary("magnitude_mask"),
            },
            temporary=("magnitude", i32),
        ),
    )
    sign = operands.get("sign")
    if sign is None:
        return _rule(
            source_op,
            _typed(("input", "result"), _F32),
            *magnitude,
            _emit("air.bitcast.i32.f32", {"input": ValueRef.temporary("magnitude")}),
        )
    return _rule(
        source_op,
        _typed(("result",), _F32),
        *magnitude,
        _emit("air.bitcast.f32.i32", {"input": sign}, temporary=("sign_bits", i32)),
        _constant(integer, _F32_SIGN_BIT, temporary=("sign_mask", i32)),
        _emit(
            "air.and.i32",
            {
                "lhs": ValueRef.temporary("sign_bits"),
                "rhs": ValueRef.temporary("sign_mask"),
            },
            temporary=("sign", i32),
        ),
        _emit(
            "air.or.i32",
            {
                "lhs": ValueRef.temporary("magnitude"),
                "rhs": ValueRef.temporary("sign"),
            },
            temporary=("combined", i32),
        ),
        _emit("air.bitcast.i32.f32", {"input": ValueRef.temporary("combined")}),
    )


def _float_call_rule(source_op: Op, name: str, *, fast: bool = False) -> DescriptorRule:
    descriptor = _descriptor(f"air.{'fast_' if fast else ''}{name}.f32")
    fields = tuple(
        operand.field_name
        for operand in descriptor.operands
        if operand.field_name != "dst"
    )
    sources = tuple(operand.name for operand in source_op.operands)
    # Trigonometry extends the fast-math permissions under another name.
    flags_field = "math" if name in ("sin", "cos") else "fastmath"
    return _rule(
        source_op,
        (
            *_typed((*sources, "result"), _F32),
            *((Guard.instance_flags_has_all(flags_field, "afn"),) if fast else ()),
        ),
        _emit(
            descriptor.key,
            {
                field: ValueRef.operand(source)
                for field, source in zip(fields, sources, strict=True)
            },
        ),
    )


def _float_rules() -> Iterator[DescriptorRule]:
    for source_op, operation in (
        (scalar_arithmetic.scalar_addf, "fadd"),
        (scalar_arithmetic.scalar_subf, "fsub"),
        (scalar_arithmetic.scalar_mulf, "fmul"),
        (scalar_arithmetic.scalar_divf, "fdiv"),
    ):
        yield _binary_rule(
            source_op, _F32, f"air.{operation}.f32", immediates={"fastmath": _FASTMATH}
        )
    yield _conversion_rule(scalar_arithmetic.scalar_negf, _F32, _F32, "air.fneg.f32")
    yield _float_sign_rule(
        scalar_arithmetic.scalar_absf, {"magnitude": ValueRef.operand("input")}
    )
    yield _float_sign_rule(
        scalar_arithmetic.scalar_copysignf,
        {"magnitude": ValueRef.operand("lhs"), "sign": ValueRef.operand("rhs")},
    )
    # The library function returns positive zero for small negative inputs.
    yield _float_sign_rule(
        scalar_math.scalar_roundf,
        {
            "magnitude": ValueRef.temporary("rounded"),
            "sign": ValueRef.operand("input"),
        },
        _emit(
            "air.round.f32",
            {"a": ValueRef.operand("input")},
            temporary=("rounded", _F32),
        ),
    )
    for predicate in FLOAT_PREDICATES:
        for scalar in AIR_FLOATS:
            yield _compare_rule(
                scalar_comparison.scalar_cmpf,
                predicate,
                Scalar(scalar.name),
                f"air.fcmp.{predicate}.{scalar.name}",
            )
    # The approximate sine of -0 is +0, which an approximation may not introduce
    # unless signed zeros are also waived.
    yield _rule(
        scalar_math.scalar_sinf,
        (
            Guard.instance_flags_has_all("math", "afn"),
            Guard.instance_flags_has_none("math", "nsz"),
            *_typed(("input", "result"), _F32),
        ),
        _constant(F32, 0, temporary=("zero", _F32)),
        _emit(
            "air.fcmp.oeq.f32",
            {"lhs": ValueRef.operand("input"), "rhs": ValueRef.temporary("zero")},
            temporary=("is_zero", _I1),
        ),
        _emit(
            "air.fast_sin.f32",
            {"a": ValueRef.operand("input")},
            temporary=("sine", _F32),
        ),
        _emit(
            "air.select.f32",
            {
                "condition": ValueRef.temporary("is_zero"),
                "true_value": ValueRef.operand("input"),
                "false_value": ValueRef.temporary("sine"),
            },
        ),
    )
    # Approximate forms precede precise forms of the same operation.
    for name in FAST_FLOAT_CALLS:
        yield _float_call_rule(getattr(scalar_math, f"scalar_{name}f"), name, fast=True)
    for source_op, name in (
        (scalar_math.scalar_sqrtf, "sqrt"),
        (scalar_math.scalar_floorf, "floor"),
        (scalar_math.scalar_ceilf, "ceil"),
        (scalar_math.scalar_truncf, "trunc"),
        (scalar_math.scalar_roundevenf, "rint"),
        (scalar_math.scalar_fmaf, "fma"),
        (scalar_arithmetic.scalar_minnumf, "fmin"),
        (scalar_arithmetic.scalar_maxnumf, "fmax"),
    ):
        yield _float_call_rule(source_op, name)


def _conversion_rules() -> Iterator[DescriptorRule]:
    integers = (I1, *AIR_INTEGERS)
    for source in integers:
        for result in integers:
            types = (Scalar(source.name), Scalar(result.name))
            suffix = f"{source.name}.{result.name}"
            if source.bit_width < result.bit_width:
                yield _conversion_rule(
                    scalar_conversion.scalar_extui, *types, f"air.zext.{suffix}"
                )
                yield _conversion_rule(
                    scalar_conversion.scalar_extsi, *types, f"air.sext.{suffix}"
                )
            elif source.bit_width > result.bit_width:
                yield _conversion_rule(
                    scalar_conversion.scalar_trunci, *types, f"air.trunc.{suffix}"
                )
    for source, result in BIT_CASTS:
        yield _conversion_rule(
            scalar_conversion.scalar_bitcast,
            Scalar(source.name),
            Scalar(result.name),
            f"air.bitcast.{source.name}.{result.name}",
        )
    for operation, source, result in FLOAT_CASTS:
        yield _conversion_rule(
            scalar_conversion.scalar_extf
            if operation == "fpext"
            else scalar_conversion.scalar_fptrunc,
            Scalar(source.name),
            Scalar(result.name),
            f"air.{operation}.{source.name}.{result.name}",
        )
    for sign, integer in INTEGER_FLOAT_CONVERSIONS:
        prefix = "si" if sign == "s" else "ui"
        yield _conversion_rule(
            getattr(scalar_conversion, f"scalar_{prefix}tofp"),
            Scalar(integer.name),
            _F32,
            f"air.convert.f.f32.{sign}.{integer.name}",
        )
        yield _conversion_rule(
            getattr(scalar_conversion, f"scalar_fpto{prefix}"),
            _F32,
            Scalar(integer.name),
            f"air.convert.{sign}.{integer.name}.f.f32",
        )


# ============================================================================
# Index arithmetic
# ============================================================================

_INDEX_BINARY_OPS = {
    index.index_mul: "mul",
    # Quotients and remainders have non-negative operands.
    index.index_div: "udiv",
    index.index_rem: "urem",
    index.index_min: "min.s",
    index.index_max: "max.s",
    index.index_andi: "and",
    index.index_ori: "or",
    index.index_xori: "xor",
    index.index_shli: "shl",
    index.index_shrsi: "ashr",
    index.index_shrui: "lshr",
}


def _index_cast_rules() -> Iterator[ContractCase]:
    domains = (_INDEX, _OFFSET)
    for source in (*domains, _I64):
        for result in (*domains, _I64):
            if source is not result:
                yield ValueAliasRule(
                    source_op=index.index_cast,
                    source=ValueRef.operand("input"),
                    result=ValueRef.result("result"),
                    guards=(
                        Guard.value_type("input", source),
                        Guard.value_type("result", result),
                    ),
                )
    # Index is signed and offset is unsigned.
    for domain, extension in ((_INDEX, "sext"), (_OFFSET, "zext")):
        yield _conversion_rule(index.index_cast, _I1, domain, "air.zext.i1.i64")
        yield _conversion_rule(index.index_cast, domain, _I1, "air.trunc.i64.i1")
        for name in ("i8", "i16", "i32"):
            yield _conversion_rule(
                index.index_cast, Scalar(name), domain, f"air.{extension}.{name}.i64"
            )
            yield _conversion_rule(
                index.index_cast, domain, Scalar(name), f"air.trunc.i64.{name}"
            )


def _index_rules() -> Iterator[ContractCase]:
    yield from _index_cast_rules()
    for type_pattern in (_INDEX, _OFFSET):
        yield _binary_rule(index.index_add, type_pattern, "air.add.i64")
        yield _binary_rule(index.index_sub, type_pattern, "air.sub.i64")
        for predicate in INTEGER_PREDICATES:
            yield _compare_rule(
                index.index_cmp, predicate, type_pattern, f"air.icmp.{predicate}.i64"
            )
    for source_op, operation in _INDEX_BINARY_OPS.items():
        yield _binary_rule(source_op, _INDEX, f"air.{operation}.i64")
    yield _rule(
        index.index_scale,
        (
            Guard.value_type("index", _INDEX),
            *_typed(("stride", "result"), _OFFSET),
        ),
        _emit(
            "air.mul.i64",
            {"lhs": ValueRef.operand("index"), "rhs": ValueRef.operand("stride")},
        ),
    )
    yield _rule(
        index.index_madd,
        _typed(("a", "b", "c", "result"), _INDEX),
        _emit(
            "air.mul.i64",
            {"lhs": ValueRef.operand("a"), "rhs": ValueRef.operand("b")},
            temporary=("product", _INDEX),
        ),
        _emit(
            "air.add.i64",
            {"lhs": ValueRef.temporary("product"), "rhs": ValueRef.operand("c")},
        ),
    )


# ============================================================================
# Selection
# ============================================================================


def _select_rule(
    type_pattern: TypePattern, suffix: str, guards: tuple[Guard, ...] = ()
) -> DescriptorRule:
    return _rule(
        scf.scf_select,
        (
            Guard.value_type("condition", _I1),
            *_typed(("true_value", "false_value", "result"), type_pattern),
            *guards,
        ),
        _emit(
            f"air.select.{suffix}",
            {
                field: ValueRef.operand(field)
                for field in ("condition", "true_value", "false_value")
            },
        ),
    )


def _select_rules() -> Iterator[DescriptorRule]:
    for scalar in (I1, *AIR_INTEGERS, *AIR_FLOATS):
        yield _select_rule(Scalar(scalar.name), scalar.name)
    for type_pattern in (_INDEX, _OFFSET):
        yield _select_rule(type_pattern, "i64")
    for pointer in AIR_POINTERS:
        for type_pattern in (Buffer(), View(_MEMORY_ELEMENTS)):
            yield _select_rule(
                type_pattern,
                f"{pointer.name}_ptr",
                (Guard.value_memory_space("result", pointer.source_spaces),),
            )


# ============================================================================
# Memory
# ============================================================================


def _address_materializer(pointer: AirPointer) -> SourceMemoryAddressMaterializer:
    return SourceMemoryAddressMaterializer(
        const_coordinate=_descriptor("air.const.i64"),
        add_coordinate=_descriptor("air.add.i64"),
        mul_coordinate=_descriptor("air.mul.i64"),
        shl_coordinate=_descriptor("air.shl.i64"),
        index_to_coordinate=_descriptor("air.copy.i64"),
        integer_conversions=tuple(
            SourceMemoryIntegerConversion(name, _descriptor(key))
            for name, key in (
                ("i1", "air.zext.i1.i64"),
                ("i8", "air.sext.i8.i64"),
                ("i16", "air.sext.i16.i64"),
                ("i32", "air.sext.i32.i64"),
                ("i64", "air.copy.i64"),
            )
        ),
        address=_descriptor(f"air.address.{pointer.name}"),
    )


def _source_memory(
    operation: SourceMemoryOperation, pointer: AirPointer, byte_width: int
) -> SourceMemoryConstraint:
    spaces = pointer.source_spaces
    if operation not in (
        SourceMemoryOperation.LOAD,
        SourceMemoryOperation.VIEW_CARRIER,
    ):
        spaces = tuple(space for space in spaces if space != "constant")
    is_carrier = operation is SourceMemoryOperation.VIEW_CARRIER
    return SourceMemoryConstraint(
        operation=operation,
        root_kind=SourceMemoryRootKind.ANY,
        memory_spaces=spaces,
        element_byte_count=byte_width,
        vector_lane_count=1,
        vector_lane_byte_stride=byte_width,
        static_byte_offset_minimum=-(2**63),
        static_byte_offset_maximum=2**63 - 1,
        # Metal requires naturally aligned scalar accesses.
        minimum_alignment=0 if is_carrier else byte_width,
        dynamic_term_count=None,
        dynamic_index_source=SourceMemoryDynamicIndexSource.NONE,
        allow_dynamic_stride_values=is_carrier,
        alignment_diagnostic=(
            None
            if is_carrier or byte_width == 1
            else GuardDiagnostic(
                ref=target_diagnostic(
                    ERR_TARGET_050,
                    value_type_param("value_type", "view"),
                    u32_param("required_alignment", byte_width),
                    source_memory_minimum_alignment_param("known_alignment"),
                )
            )
        ),
    )


def _access_rule(
    source_op: Op,
    operation: SourceMemoryOperation,
    pointer: AirPointer,
    scalar: AirScalar,
) -> DescriptorRule:
    type_pattern = Scalar(scalar.name)
    is_load = operation is SourceMemoryOperation.LOAD
    field = "result" if is_load else "value"
    descriptor = _descriptor(
        f"air.{'load' if is_load else 'store'}.{pointer.name}.{scalar.name}"
    )
    return DescriptorRule(
        source_op=source_op,
        descriptor=descriptor,
        guards=(
            Guard.value_type("view", View(scalar.name)),
            Guard.value_type(field, type_pattern),
        ),
        emit=(
            EmitDescriptorOp(
                descriptor=descriptor,
                operands={
                    "ptr": ValueRef.source_memory_address(),
                    **({} if is_load else {"value": ValueRef.operand("value")}),
                },
                results={"dst": ValueRef.result("result")} if is_load else None,
                source_memory=_source_memory(operation, pointer, scalar.byte_width),
                source_memory_address_materializer=_address_materializer(pointer),
                form=DescriptorEmitForm.OP,
            ),
        ),
    )


def _memory_rules() -> Iterator[ContractCase]:
    for pointer in AIR_POINTERS:
        in_space = Guard.value_memory_space("result", pointer.source_spaces)
        copy = _descriptor(f"air.copy.{pointer.name}_ptr")
        # Views demanded as values carry complete addresses. Accesses plan
        # their address from the storage root and leave the view unused.
        for source_op in (buffer.buffer_view, view.view_subview):
            for byte_width in (1, 2, 4, 8):
                yield DescriptorRule(
                    source_op=source_op,
                    descriptor=copy,
                    guards=(in_space,),
                    emit=(
                        EmitDescriptorOp(
                            descriptor=copy,
                            operands={"input": ValueRef.source_memory_address()},
                            results={"dst": ValueRef.result("result")},
                            source_memory=_source_memory(
                                SourceMemoryOperation.VIEW_CARRIER,
                                pointer,
                                byte_width,
                            ),
                            source_memory_address_materializer=(
                                _address_materializer(pointer)
                            ),
                            form=DescriptorEmitForm.OP,
                        ),
                    ),
                )
        for scalar in AIR_MEMORY_SCALARS:
            yield _access_rule(
                view.view_load, SourceMemoryOperation.LOAD, pointer, scalar
            )
            yield _access_rule(
                view.view_store, SourceMemoryOperation.STORE, pointer, scalar
            )
    yield ValueAliasRule(
        source_op=view.view_refine,
        source=ValueRef.operand("source"),
        result=ValueRef.result("result"),
    )


# ============================================================================
# Atomics
# ============================================================================


_IN_ATOMIC_SCOPE = Guard.enum_attr_in("scope", tuple(ATOMIC_SCOPES))
# Remaps are total. The guard rejects the system scope before it is mapped.
_SCOPE_IMMEDIATE = AttrProject.enum_remap(
    "scope", {**ATOMIC_SCOPES, "system": ATOMIC_SCOPES["device"]}
)
# Only its own workgroup observes workgroup memory, which bounds every scope.
_THREADGROUP_SCOPE_IMMEDIATE = AttrProject.enum_remap(
    "scope",
    {
        **ATOMIC_SCOPES,
        "device": ATOMIC_SCOPES["workgroup"],
        "system": ATOMIC_SCOPES["workgroup"],
    },
)


def _fence(scope: AttrProject = _SCOPE_IMMEDIATE) -> EmitDescriptorOp:
    return EmitDescriptorOp(
        descriptor=_descriptor("air.fence"),
        immediates={"scope": scope},
        form=DescriptorEmitForm.OP,
    )


@dataclass(frozen=True, slots=True)
class _AtomicOrder:
    """Fences that give relaxed atomics one group of source orderings.

    Metal's atomics are relaxed. Its fences are sequentially consistent, which
    is as strong as any ordering asks for.
    """

    orderings: tuple[str, ...]
    fence_before: bool = False
    fence_after: bool = False

    def wrap(
        self, access: EmitDescriptorOp, storage: AirAtomicStorage
    ) -> tuple[EmitDescriptorOp, ...]:
        fence = _fence(
            _SCOPE_IMMEDIATE
            if storage is ATOMIC_DEVICE
            else _THREADGROUP_SCOPE_IMMEDIATE
        )
        return (
            *((fence,) if self.fence_before else ()),
            access,
            *((fence,) if self.fence_after else ()),
        )


_ATOMIC_ORDERS = (
    _AtomicOrder(("relaxed",)),
    _AtomicOrder(("acquire",), fence_after=True),
    _AtomicOrder(("release",), fence_before=True),
    _AtomicOrder(("acq_rel", "seq_cst"), fence_before=True, fence_after=True),
)


def _atomic_rule(
    source_op: Op,
    operation: SourceMemoryOperation,
    storage: AirAtomicStorage,
    air_operation: str,
    scalar: AirScalar,
    order: _AtomicOrder,
    *,
    values: tuple[str, ...] = (),
    result: str | None = None,
    guards: tuple[Guard, ...] = (),
) -> DescriptorRule:
    """Selects a library call for an atomic access to |scalar| elements.

    The source |values| become the operands of the same names. Calls on another
    type than |scalar| operate on its bits.
    """
    descriptor = _descriptor(storage.key(air_operation))
    call_scalar = F32 if air_operation.endswith("f32") else I32
    is_bitwise = scalar is not call_scalar
    call_type = Scalar(call_scalar.name)
    operands = {"ptr": ValueRef.source_memory_address()}
    before = []
    for value in values:
        operands[value] = ValueRef.operand(value)
        if is_bitwise:
            bits = f"{value}_bits"
            before.append(
                _emit(
                    f"air.bitcast.{scalar.name}.{call_scalar.name}",
                    {"input": operands[value]},
                    temporary=(bits, call_type),
                )
            )
            operands[value] = ValueRef.temporary(bits)
    # Every call but a store returns the value it observed.
    observes = air_operation != "store.i32"
    is_direct = result is not None and not is_bitwise
    after = ()
    if result is not None and is_bitwise:
        after = (
            EmitDescriptorOp(
                descriptor=_descriptor(f"air.bitcast.{call_scalar.name}.{scalar.name}"),
                operands={"input": ValueRef.temporary("observed")},
                results={"dst": ValueRef.result(result)},
                form=DescriptorEmitForm.OP,
            ),
        )
    call = EmitDescriptorOp(
        descriptor=descriptor,
        operands=operands,
        results=(
            {"dst": ValueRef.result(result)}
            if is_direct
            else {"dst": ValueRef.temporary("observed")}
            if observes
            else None
        ),
        result_types={"dst": call_type} if observes and not is_direct else None,
        source_memory=_source_memory(operation, storage.pointer, 4),
        source_memory_address_materializer=_address_materializer(storage.pointer),
        form=DescriptorEmitForm.OP,
    )
    return DescriptorRule(
        source_op=source_op,
        descriptor=descriptor,
        guards=(
            # A rejection reports the first guard that fails.
            Guard.value_type("view", View(scalar.name)),
            *_typed((*values, *((result,) if result else ())), Scalar(scalar.name)),
            *((_IN_ATOMIC_SCOPE,) if storage is ATOMIC_DEVICE else ()),
            *guards,
        ),
        emit=(*before, *order.wrap(call, storage), *after),
    )


def _atomic_access_rules(
    storage: AirAtomicStorage, order: _AtomicOrder
) -> Iterator[DescriptorRule]:
    ordering = Guard.enum_attr_in("ordering", order.orderings)

    def update(
        kind: str, operation: str, scalar: AirScalar, *guards: Guard
    ) -> Iterator[DescriptorRule]:
        guards = (Guard.enum_attr_equals("kind", kind), ordering, *guards)
        yield _atomic_rule(
            view.view_atomic_rmw,
            SourceMemoryOperation.ATOMIC_RMW,
            storage,
            operation,
            scalar,
            order,
            values=("value",),
            result="result",
            guards=guards,
        )
        if kind not in ("xchgi", "xchgf"):
            yield _atomic_rule(
                view.view_atomic_reduce,
                SourceMemoryOperation.ATOMIC_REDUCE,
                storage,
                operation,
                scalar,
                order,
                values=("value",),
                guards=guards,
            )

    for kind, operation in ATOMIC_INTEGER_OPERATIONS.items():
        yield from update(kind, operation, I32)
    yield from update("xchgf", "xchg.i32", F32)
    if storage is ATOMIC_DEVICE:
        # Apple GPUs flush subnormals, so they cannot be preserved on request.
        yield from update(
            "addf",
            "add.f32",
            F32,
            Guard.instance_flags_has_none("memory_flags", "noftz"),
        )
    # Loads cannot release and stores cannot acquire.
    load_orderings = tuple(
        name for name in order.orderings if name not in ("release", "acq_rel")
    )
    store_orderings = tuple(
        name for name in order.orderings if name not in ("acquire", "acq_rel")
    )
    for scalar in (I32, F32):
        if load_orderings:
            yield _atomic_rule(
                view.view_atomic_load,
                SourceMemoryOperation.ATOMIC_LOAD,
                storage,
                "load.i32",
                scalar,
                order,
                result="result",
                guards=(Guard.enum_attr_in("ordering", load_orderings),),
            )
        if store_orderings:
            yield _atomic_rule(
                view.view_atomic_store,
                SourceMemoryOperation.ATOMIC_STORE,
                storage,
                "store.i32",
                scalar,
                order,
                values=("value",),
                guards=(Guard.enum_attr_in("ordering", store_orderings),),
            )


def _atomic_rules() -> Iterator[DescriptorRule]:
    for storage in ATOMIC_STORAGES:
        for order in _ATOMIC_ORDERS:
            yield from _atomic_access_rules(storage, order)
            for scalar in (I32, F32):
                yield _atomic_rule(
                    view.view_atomic_cmpxchg,
                    SourceMemoryOperation.ATOMIC_CMPXCHG,
                    storage,
                    "cmpxchg.weak.i32",
                    scalar,
                    order,
                    values=("expected", "replacement"),
                    result="old",
                    # Orderings on failure are never stronger.
                    guards=(Guard.enum_attr_in("success_ordering", order.orderings),),
                )
    fence = _fence()
    yield DescriptorRule(
        source_op=buffer.buffer_fence,
        descriptor=fence.descriptor,
        guards=(_IN_ATOMIC_SCOPE,),
        emit=(fence,),
    )


# ============================================================================
# Kernel execution
# ============================================================================


def _builtin_rule(builtin: AirBuiltin, dimension: str | None) -> DescriptorRule:
    i32 = Scalar("i32")
    return _rule(
        getattr(kernel, f"kernel_{builtin.source_op_key}"),
        (
            *((Guard.enum_attr_equals("dimension", dimension),) if dimension else ()),
            Guard.value_type("result", _INDEX),
        ),
        _emit(builtin_key(builtin, dimension), {}, temporary=("position", i32)),
        _emit("air.zext.i32.i64", {"input": ValueRef.temporary("position")}),
    )


def _barrier_rule(barrier: AirBarrier, ordering: str) -> DescriptorRule:
    descriptor = _descriptor(barrier.key)
    return DescriptorRule(
        source_op=kernel.kernel_barrier,
        descriptor=descriptor,
        guards=(
            Guard.enum_attr_equals("memory_space", barrier.source_space),
            Guard.enum_attr_equals("ordering", ordering),
            Guard.enum_attr_equals("scope", barrier.scope),
        ),
        emit=(EmitDescriptorOp(descriptor=descriptor, form=DescriptorEmitForm.OP),),
    )


_WHOLE_SUBGROUP = Guard.target_whole_subgroup("cluster_size", "cluster_stride")
_I32 = Scalar("i32")


def _simd_reduction_rules() -> Iterator[DescriptorRule]:
    """Native collectives, which use the target's own float combining order."""

    def rule(
        source_op: Op, kind: str, key: str, guards: tuple[Guard, ...] = ()
    ) -> DescriptorRule:
        type_pattern = _F32 if key.endswith("f32") else _I32
        return _rule(
            source_op,
            (
                Guard.enum_attr_equals("kind", kind),
                *_typed(("value", "result"), type_pattern),
                *(
                    (Guard.instance_flags_has_none("math", "preserve"),)
                    if type_pattern is _F32
                    else ()
                ),
                _WHOLE_SUBGROUP,
                *guards,
            ),
            _emit(key, {"input": ValueRef.operand("value")}),
        )

    for kind, name in SIMD_REDUCTIONS.items():
        yield rule(kernel.kernel_subgroup_reduce, kind, f"air.simd_{name}")
    for mode in SIMD_SCAN_MODES:
        for kind, name in SIMD_SCANS.items():
            yield rule(
                kernel.kernel_subgroup_scan,
                kind,
                f"air.simd_prefix_{mode}_{name}",
                (
                    Guard.enum_attr_equals("mode", mode),
                    Guard.enum_attr_equals("direction", "forward"),
                ),
            )


def _simd_shuffle_rule(mode: str, type_name: str) -> DescriptorRule:
    """Reads a lane and reports whether it exists and is active.

    The lane is wrapped to the SIMD-group width so that neither the shuffle nor
    the mask test sees an undefined index for a lane reported invalid.
    """

    def temporary(
        key: str, name: str, type_pattern: TypePattern, **operands: ValueRef
    ) -> EmitDescriptorOp:
        return _emit(key, operands, temporary=(name, type_pattern))

    offset = ValueRef.operand("offset")
    width = ValueRef.operand("width")
    emits = []
    if mode == "index":
        source = offset
        in_range = ValueRef.temporary("source_in_range")
    else:
        source = ValueRef.temporary("source")
        in_range = ValueRef.temporary("in_range")
        operation = {"xor": "xor", "up": "sub", "down": "add"}[mode]
        emits += [
            temporary("air.builtin.subgroup_lane_id", "self", _I32),
            temporary(
                f"air.{operation}.i32",
                "source",
                _I32,
                lhs=ValueRef.temporary("self"),
                rhs=offset,
            ),
        ]
    emits.append(
        temporary("air.icmp.ult.i32", "source_in_range", _I1, lhs=source, rhs=width)
    )
    if mode != "index":
        emits += [
            temporary(
                "air.icmp.ult.i32", "offset_in_range", _I1, lhs=offset, rhs=width
            ),
            temporary(
                "air.and.i1",
                "in_range",
                _I1,
                lhs=ValueRef.temporary("source_in_range"),
                rhs=ValueRef.temporary("offset_in_range"),
            ),
        ]
    emits += [
        _constant(I32, 31, temporary=("lane_mask", _I32)),
        temporary(
            "air.and.i32",
            "lane",
            _I32,
            lhs=source,
            rhs=ValueRef.temporary("lane_mask"),
        ),
        temporary("air.simd_active_threads_mask.i64", "active", _I64),
        temporary("air.zext.i32.i64", "shift", _I64, input=ValueRef.temporary("lane")),
        temporary(
            "air.lshr.i64",
            "shifted",
            _I64,
            lhs=ValueRef.temporary("active"),
            rhs=ValueRef.temporary("shift"),
        ),
        temporary(
            "air.trunc.i64.i1",
            "source_active",
            _I1,
            input=ValueRef.temporary("shifted"),
        ),
        EmitDescriptorOp(
            descriptor=_descriptor("air.and.i1"),
            operands={"lhs": in_range, "rhs": ValueRef.temporary("source_active")},
            results={"dst": ValueRef.result("valid")},
            form=DescriptorEmitForm.OP,
        ),
        temporary(
            "air.trunc.i32.i16",
            "narrow_lane",
            Scalar("i16"),
            input=ValueRef.temporary("lane"),
        ),
        _emit(
            f"air.simd_shuffle.{SIMD_PAYLOADS[type_name]}",
            {
                "input": ValueRef.operand("value"),
                "lane": ValueRef.temporary("narrow_lane"),
            },
        ),
    ]
    return _rule(
        kernel.kernel_subgroup_shuffle,
        (
            Guard.enum_attr_equals("mode", mode),
            *_typed(("value", "result"), Scalar(type_name)),
            *_typed(("offset", "width"), _I32),
            # Other widths partition the subgroup into clusters. Shared
            # legalization rewrites them in terms of the physical width.
            Guard.value_i64_equals_target_subgroup_size("width"),
        ),
        *emits,
    )


def _simd_mask_rules(
    source_op: Op, key: str, operands: _Operands
) -> Iterator[DescriptorRule]:
    guards = _typed(("predicate",) if operands else (), _I1)
    descriptor = _descriptor(key)
    result = {"dst": ValueRef.result("mask")}
    yield _rule(
        source_op,
        (*guards, Guard.value_type("mask", _I64)),
        EmitDescriptorOp(
            descriptor=descriptor,
            operands=operands,
            results=result,
            form=DescriptorEmitForm.OP,
        ),
    )
    yield _rule(
        source_op,
        (
            *guards,
            Guard.value_type("mask", _I32),
            Guard.target_subgroup_size_range(1, 32),
        ),
        _emit(key, operands, temporary=("wide_mask", _I64)),
        EmitDescriptorOp(
            descriptor=_descriptor("air.trunc.i64.i32"),
            operands={"input": ValueRef.temporary("wide_mask")},
            results=result,
            form=DescriptorEmitForm.OP,
        ),
    )


def _simd_rules() -> Iterator[DescriptorRule]:
    yield from _simd_reduction_rules()
    for type_name, suffix in SIMD_PAYLOADS.items():
        payload = _typed(("value", "result"), Scalar(type_name))
        value = ValueRef.operand("value")
        yield _rule(
            kernel.kernel_subgroup_broadcast_first,
            payload,
            _emit(f"air.simd_broadcast_first.{suffix}", {"input": value}),
        )
        yield _rule(
            kernel.kernel_subgroup_broadcast,
            (*payload, Guard.value_type("lane", _I32)),
            _emit(
                "air.trunc.i32.i16",
                {"input": ValueRef.operand("lane")},
                temporary=("lane", Scalar("i16")),
            ),
            _emit(
                f"air.simd_broadcast.{suffix}",
                {"input": value, "lane": ValueRef.temporary("lane")},
            ),
        )
        for mode in ("index", "xor", "up", "down"):
            yield _simd_shuffle_rule(mode, type_name)
    predicate = {"input": ValueRef.operand("predicate")}
    for source_op, key in (
        (kernel.kernel_subgroup_vote_any, "air.simd_any"),
        (kernel.kernel_subgroup_vote_all, "air.simd_all"),
    ):
        yield _rule(
            source_op, _typed(("predicate", "result"), _I1), _emit(key, predicate)
        )
    for source_op, key, operands in (
        (kernel.kernel_subgroup_vote_ballot, "air.simd_ballot.i64", predicate),
        (
            kernel.kernel_subgroup_active_mask,
            "air.simd_active_threads_mask.i64",
            {},
        ),
    ):
        yield from _simd_mask_rules(source_op, key, operands)


def _kernel_rules() -> Iterator[DescriptorRule]:
    for builtin in BUILTINS:
        for dimension in (
            BUILTIN_DIMENSIONS if builtin.component_count == 3 else (None,)
        ):
            yield _builtin_rule(builtin, dimension)
    for barrier in BARRIERS:
        for ordering in ("acquire", "release", "acq_rel"):
            yield _barrier_rule(barrier, ordering)
    yield from _simd_rules()


AIR_CORE_CONTRACT_DIALECT_OPS = {
    "buffer": ALL_BUFFER_OPS,
    "index": ALL_INDEX_OPS,
    "kernel": ALL_KERNEL_OPS,
    "scalar": ALL_SCALAR_OPS,
    "scf": ALL_SCF_OPS,
    "view": ALL_VIEW_OPS,
}

AIR_CORE_CONTRACT_FRAGMENT = ContractFragment(
    name="air.core",
    descriptor_set=AIR_CORE_DESCRIPTOR_SET,
    public_header="loom/target/arch/air/contracts/core.h",
    cases=(
        *_constant_rules(),
        *_integer_rules(),
        *_float_rules(),
        *_conversion_rules(),
        *_index_rules(),
        *_select_rules(),
        *_memory_rules(),
        *_atomic_rules(),
        *_kernel_rules(),
    ),
)
