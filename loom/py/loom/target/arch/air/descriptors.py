# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Descriptor input data for the Apple AIR target.

AIR is LLVM IR with typed pointers. Descriptors name one LLVM instruction or
one `air.*` library call each; the encoding format selects the builder and the
encoding id carries its LLVM opcode or predicate.
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import IntEnum
from pathlib import Path

from loom.target.low_descriptors import (
    AsmForm,
    AsmImmediate,
    Descriptor,
    DescriptorFlag,
    DescriptorOpKind,
    DescriptorSet,
    Effect,
    EffectFlag,
    EffectKind,
    Immediate,
    ImmediateFlag,
    ImmediateKind,
    InstructionClass,
    IssueUse,
    LatencyKind,
    MemorySpace,
    ModelQuality,
    Operand,
    OperandRole,
    RegClass,
    RegClassAlt,
    RegClassFlag,
    Resource,
    ResourceKind,
    ScheduleClass,
    ScheduleClassFlag,
    SpillSlotSpace,
)


class AirEncodingFormat(IntEnum):
    """LLVM instruction built for a descriptor."""

    # Integer binary operation. The encoding id is the LLVM opcode.
    BINARY = 0
    # Floating-point binary operation with fast-math flags.
    FLOAT_BINARY = 1
    # Floating-point negation.
    FLOAT_NEGATE = 2
    # Cast. The encoding id is the LLVM opcode.
    CAST = 3
    # Integer or floating-point comparison. The encoding id is the predicate.
    COMPARE = 4
    # Selection between two values of any one type.
    SELECT = 5
    # Integer constant.
    INTEGER_CONSTANT = 6
    # Floating-point constant given by its bit pattern.
    FLOAT_CONSTANT = 7
    # Pure library call of the mnemonic, one argument per operand.
    CALL = 8
    # As CALL, followed by an i1 false argument that defines a zero input.
    CALL_ZERO_DEFINED = 9
    # Convergent library call of the mnemonic.
    CONVERGENT_CALL = 10
    # Barrier call. The encoding id is memory flags | scope << 8.
    BARRIER = 11
    # Kernel parameter. The encoding id is builtin | component << 8.
    BUILTIN = 12
    # Byte-addressed pointer displacement.
    ADDRESS = 13
    LOAD = 14
    STORE = 15
    # Alias of the operand under the same LLVM type.
    COPY = 16
    # Integer binary operation carrying no-wrap facts.
    OVERFLOW_BINARY = 17
    # Relaxed atomic library call of the mnemonic.
    ATOMIC = 18
    # As ATOMIC, retried while the call fails without observing another value.
    ATOMIC_COMPARE_EXCHANGE = 19
    # Fence between the memory accesses of one invocation.
    FENCE = 20


@dataclass(frozen=True, slots=True)
class AirScalar:
    """One scalar register type and the storage elements it can represent."""

    name: str
    byte_width: int
    is_float: bool = False

    @property
    def reg_class(self) -> str:
        return f"air.{self.name}"

    @property
    def bit_width(self) -> int:
        return 1 if self.name == "i1" else self.byte_width * 8


I1 = AirScalar("i1", 1)
I8 = AirScalar("i8", 1)
I16 = AirScalar("i16", 2)
I32 = AirScalar("i32", 4)
I64 = AirScalar("i64", 8)
F16 = AirScalar("f16", 2, is_float=True)
F32 = AirScalar("f32", 4, is_float=True)
AIR_SCALARS = (I1, I8, I16, I32, I64, F16, F32)
AIR_INTEGERS = (I8, I16, I32, I64)
AIR_FLOATS = (F16, F32)
AIR_MEMORY_SCALARS = (I8, I16, I32, I64, *AIR_FLOATS)


@dataclass(frozen=True, slots=True)
class AirPointer:
    """One pointer register class with the source spaces it addresses."""

    name: str
    memory_space: MemorySpace
    source_spaces: tuple[str, ...]

    @property
    def reg_class(self) -> str:
        return f"air.{self.name}_ptr"


DEVICE = AirPointer(
    "device",
    MemorySpace.GLOBAL,
    ("unknown", "generic", "global", "descriptor", "constant"),
)
THREADGROUP = AirPointer("threadgroup", MemorySpace.WORKGROUP, ("workgroup",))
PRIVATE = AirPointer("private", MemorySpace.STACK, ("private",))
AIR_POINTERS = (DEVICE, THREADGROUP, PRIVATE)

# LLVM bitcode opcodes, shared by integer and floating-point operands.
BINARY_OPCODES = {
    "add": 0,
    "sub": 1,
    "mul": 2,
    "udiv": 3,
    "sdiv": 4,
    "urem": 5,
    "srem": 6,
    "shl": 7,
    "lshr": 8,
    "ashr": 9,
    "and": 10,
    "or": 11,
    "xor": 12,
}
BOOLEAN_OPERATIONS = ("and", "or", "xor")
OVERFLOW_OPERATIONS = ("add", "sub", "mul", "shl")
FLOAT_BINARY_OPCODES = {"fadd": 0, "fsub": 1, "fmul": 2, "fdiv": 4}
_CAST_OPCODES = {
    "trunc": 0,
    "zext": 1,
    "sext": 2,
    "fptrunc": 7,
    "fpext": 8,
    "bitcast": 11,
}

INTEGER_PREDICATES = {
    "eq": 32,
    "ne": 33,
    "ugt": 34,
    "uge": 35,
    "ult": 36,
    "ule": 37,
    "sgt": 38,
    "sge": 39,
    "slt": 40,
    "sle": 41,
}
FLOAT_PREDICATES = {
    "oeq": 1,
    "ogt": 2,
    "oge": 3,
    "olt": 4,
    "ole": 5,
    "one": 6,
    "ord": 7,
    "uno": 8,
    "ueq": 9,
    "ugt": 10,
    "uge": 11,
    "ult": 12,
    "ule": 13,
    "une": 14,
}

# Every cast between two distinct integer widths.
INTEGER_CASTS = tuple(
    (operation, source, result)
    for source in (I1, *AIR_INTEGERS)
    for result in (I1, *AIR_INTEGERS)
    for operation in (
        ("zext", "sext")
        if source.bit_width < result.bit_width
        else ("trunc",)
        if source.bit_width > result.bit_width
        else ()
    )
)
# Casts between a float and the integer holding its bit pattern.
BIT_CASTS = ((F32, I32), (I32, F32), (F16, I16), (I16, F16))
FLOAT_CASTS = (("fpext", F16, F32), ("fptrunc", F32, F16))

INTEGER_FLOAT_CONVERSIONS = tuple(
    (sign, integer) for integer in AIR_INTEGERS for sign in ("s", "u")
)

# Library functions of f32 with their operand counts. "fast" spellings may
# assume finite operands and use an approximate evaluation.
STRICT_FLOAT_CALLS = {
    "sqrt": 1,
    "floor": 1,
    "ceil": 1,
    "trunc": 1,
    "rint": 1,
    "round": 1,
    "fmin": 2,
    "fmax": 2,
    "fma": 3,
}
FAST_FLOAT_CALLS = {
    "sqrt": 1,
    "rsqrt": 1,
    "exp": 1,
    "exp2": 1,
    "log": 1,
    "log2": 1,
    "sin": 1,
    "cos": 1,
    "pow": 2,
}
INTEGER_CALLS = ("min", "max")

# SIMD-group collective spellings by combining kind.
SIMD_REDUCTIONS = {
    "addi": "sum.s.i32",
    "muli": "product.s.i32",
    "minsi": "min.s.i32",
    "maxsi": "max.s.i32",
    "minui": "min.u.i32",
    "maxui": "max.u.i32",
    "andi": "and.s.i32",
    "ori": "or.s.i32",
    "xori": "xor.s.i32",
    "addf": "sum.f32",
    "mulf": "product.f32",
    "minnumf": "min.f32",
    "maxnumf": "max.f32",
}
SIMD_SCANS = {kind: SIMD_REDUCTIONS[kind] for kind in ("addi", "muli", "addf", "mulf")}
SIMD_SCAN_MODES = ("inclusive", "exclusive")
# Payload spelling of operations that move a value between lanes.
SIMD_PAYLOADS = {"i32": "s.i32", "f32": "f32"}
# Lane predicates with the scalar each returns.
SIMD_PREDICATES = {
    "air.simd_any": I1,
    "air.simd_all": I1,
    "air.simd_ballot.i64": I64,
}

BUILTIN_DIMENSIONS = ("x", "y", "z")


@dataclass(frozen=True, slots=True)
class AirBuiltin:
    """One kernel parameter query and its LOOM_AIR_KERNEL_BUILTIN ordinal."""

    source_op_key: str
    ordinal: int
    component_count: int


BUILTINS = (
    AirBuiltin("workgroup_id", 0, 3),
    AirBuiltin("workitem_id", 1, 3),
    AirBuiltin("workitem_dispatch_id", 2, 3),
    AirBuiltin("workgroup_count", 3, 3),
    AirBuiltin("subgroup_lane_id", 4, 1),
    AirBuiltin("subgroup_size", 5, 1),
    AirBuiltin("subgroup_id", 6, 1),
    AirBuiltin("subgroup_count", 7, 1),
)


def builtin_key(builtin: AirBuiltin, dimension: str | None = None) -> str:
    key = f"air.builtin.{builtin.source_op_key}"
    return key if dimension is None else f"{key}.{dimension}"


@dataclass(frozen=True, slots=True)
class AirBarrier:
    """Execution barrier with the memory it makes visible."""

    scope: str
    source_space: str
    memory_flags: int
    memory_scope: int
    memory_space: MemorySpace

    @property
    def key(self) -> str:
        return f"air.barrier.{self.scope}.{self.source_space}"


BARRIERS = tuple(
    AirBarrier(scope, space, flags, memory_scope, memory_space)
    for scope, memory_scope in (
        ("workgroup", 1),
        ("subgroup", 4),
    )
    for space, flags, memory_space in (
        ("global", 1, MemorySpace.GLOBAL),
        ("workgroup", 2, MemorySpace.WORKGROUP),
    )
)

# Metal's thread scopes by source scope. Metal defines no ordering against the
# host while a kernel runs, so the system scope has no equivalent.
ATOMIC_SCOPES = {"thread": 0, "subgroup": 4, "workgroup": 1, "device": 2}

# Atomic library calls by source kind. Floating-point exchanges move bits.
ATOMIC_INTEGER_OPERATIONS = {
    "xchgi": "xchg.i32",
    "addi": "add.s.i32",
    "subi": "sub.s.i32",
    "andi": "and.s.i32",
    "ori": "or.s.i32",
    "xori": "xor.s.i32",
    "minsi": "min.s.i32",
    "maxsi": "max.s.i32",
    "minui": "min.u.i32",
    "maxui": "max.u.i32",
}


@dataclass(frozen=True, slots=True)
class AirAtomicStorage:
    """Address space that atomic library calls accept."""

    pointer: AirPointer
    name: str

    def key(self, operation: str) -> str:
        return f"air.atomic.{self.name}.{operation}"


ATOMIC_DEVICE = AirAtomicStorage(DEVICE, "global")
ATOMIC_THREADGROUP = AirAtomicStorage(THREADGROUP, "local")
ATOMIC_STORAGES = (ATOMIC_DEVICE, ATOMIC_THREADGROUP)

_RESOURCE_ALU = "air.alu"
_RESOURCE_MEMORY = "air.memory"
_RESOURCE_CONTROL = "air.control"
_SCHEDULE_CONST = "air.const"
_SCHEDULE_ALU = "air.alu"
_SCHEDULE_LONG = "air.long"
_SCHEDULE_LOAD = "air.load"
_SCHEDULE_STORE = "air.store"
_SCHEDULE_BARRIER = "air.barrier"
_SCHEDULE_ATOMIC = "air.atomic"

_LONG_LATENCY_OPERATIONS = frozenset(("udiv", "sdiv", "urem", "srem", "fdiv"))

FASTMATH_IMMEDIATE = Immediate(
    "fastmath",
    ImmediateKind.UNSIGNED,
    flags=(ImmediateFlag.DEFAULT_VALUE,),
    bit_width=7,
    unsigned_max=0x7F,
    default_value=0,
)

# Loom's no-wrap bits: nsw is 1 and nuw is 2.
OVERFLOW_IMMEDIATE = Immediate(
    "overflow",
    ImmediateKind.UNSIGNED,
    flags=(ImmediateFlag.DEFAULT_VALUE,),
    bit_width=2,
    unsigned_max=3,
    default_value=0,
)


def _value(name: str, role: OperandRole, reg_class: str) -> Operand:
    return Operand(name, role, (RegClassAlt(reg_class),))


def _descriptor(
    key: str,
    format_id: AirEncodingFormat,
    *,
    encoding_id: int = 0,
    result: str | None = None,
    operands: tuple[tuple[str, str], ...] = (),
    predicate: str | None = None,
    immediates: tuple[Immediate, ...] = (),
    mnemonic: str | None = None,
    schedule_class: str = _SCHEDULE_ALU,
    effects: tuple[Effect, ...] = (),
    flags: tuple[DescriptorFlag, ...] = (DescriptorFlag.DEAD_REMOVABLE,),
    instruction_classes: tuple[InstructionClass, ...] = (),
    op_kind: DescriptorOpKind = DescriptorOpKind.OP,
) -> Descriptor:
    """Builds a descriptor whose assembly lists its fields in packet order."""
    fields = tuple(
        _value(
            name,
            OperandRole.PREDICATE if name == predicate else OperandRole.OPERAND,
            reg_class,
        )
        for name, reg_class in operands
    )
    results = (_value("dst", OperandRole.RESULT, result),) if result else ()
    return Descriptor(
        key=key,
        mnemonic=mnemonic or key.removeprefix("air."),
        semantic_tag=key,
        encoding_format_id=format_id,
        encoding_id=encoding_id,
        op_kind=op_kind,
        operands=(*results, *fields),
        immediates=immediates,
        asm_forms=(
            AsmForm(
                results=("dst",) if result else (),
                operands=tuple(name for name, _ in operands),
                immediates=tuple(
                    AsmImmediate(immediate.field_name) for immediate in immediates
                ),
            ),
        ),
        effects=effects,
        schedule_class=schedule_class,
        flags=flags,
        **({"instruction_classes": instruction_classes} if instruction_classes else {}),
    )


def _constant_descriptors() -> tuple[Descriptor, ...]:
    return tuple(
        _descriptor(
            f"air.const.{scalar.name}",
            (
                AirEncodingFormat.FLOAT_CONSTANT
                if scalar.is_float
                else AirEncodingFormat.INTEGER_CONSTANT
            ),
            result=scalar.reg_class,
            immediates=(
                Immediate(
                    "value",
                    ImmediateKind.UNSIGNED,
                    bit_width=32,
                    unsigned_max=2**32 - 1,
                )
                if scalar.is_float
                # Either interpretation of the bit pattern is accepted.
                else Immediate(
                    "value",
                    ImmediateKind.SIGNED,
                    bit_width=scalar.bit_width if scalar is not I1 else 2,
                    signed_min=-(2 ** (scalar.bit_width - 1)),
                    unsigned_max=min(2**scalar.bit_width, 2**63) - 1,
                ),
            ),
            schedule_class=_SCHEDULE_CONST,
            op_kind=DescriptorOpKind.CONST,
        )
        for scalar in AIR_SCALARS
    )


def _arithmetic_descriptors() -> tuple[Descriptor, ...]:
    return (
        *(
            _descriptor(
                f"air.{operation}.{scalar.name}",
                (
                    AirEncodingFormat.OVERFLOW_BINARY
                    if operation in OVERFLOW_OPERATIONS
                    else AirEncodingFormat.BINARY
                ),
                encoding_id=opcode,
                result=scalar.reg_class,
                operands=(("lhs", scalar.reg_class), ("rhs", scalar.reg_class)),
                immediates=(
                    (OVERFLOW_IMMEDIATE,) if operation in OVERFLOW_OPERATIONS else ()
                ),
                schedule_class=(
                    _SCHEDULE_LONG
                    if operation in _LONG_LATENCY_OPERATIONS
                    else _SCHEDULE_ALU
                ),
            )
            for scalar in (I1, *AIR_INTEGERS)
            for operation, opcode in BINARY_OPCODES.items()
            if scalar is not I1 or operation in BOOLEAN_OPERATIONS
        ),
        *(
            _descriptor(
                f"air.{operation}.f32",
                AirEncodingFormat.FLOAT_BINARY,
                encoding_id=opcode,
                result=F32.reg_class,
                operands=(("lhs", F32.reg_class), ("rhs", F32.reg_class)),
                immediates=(FASTMATH_IMMEDIATE,),
                schedule_class=(
                    _SCHEDULE_LONG
                    if operation in _LONG_LATENCY_OPERATIONS
                    else _SCHEDULE_ALU
                ),
            )
            for operation, opcode in FLOAT_BINARY_OPCODES.items()
        ),
        # Negating a half would canonicalize NaN payloads.
        _descriptor(
            "air.fneg.f32",
            AirEncodingFormat.FLOAT_NEGATE,
            result=F32.reg_class,
            operands=(("input", F32.reg_class),),
        ),
    )


def _cast_descriptors() -> tuple[Descriptor, ...]:
    return (
        *(
            _descriptor(
                f"air.{operation}.{source.name}.{result.name}",
                AirEncodingFormat.CAST,
                encoding_id=_CAST_OPCODES[operation],
                result=result.reg_class,
                operands=(("input", source.reg_class),),
            )
            for operation, source, result in (
                *INTEGER_CASTS,
                *FLOAT_CASTS,
                *(("bitcast", source, result) for source, result in BIT_CASTS),
            )
        ),
        *(
            _descriptor(
                f"air.convert.f.f32.{sign}.{integer.name}",
                AirEncodingFormat.CALL,
                mnemonic=f"air.convert.f.f32.{sign}.{integer.name}",
                result=F32.reg_class,
                operands=(("input", integer.reg_class),),
            )
            for sign, integer in INTEGER_FLOAT_CONVERSIONS
        ),
        *(
            _descriptor(
                f"air.convert.{sign}.{integer.name}.f.f32",
                AirEncodingFormat.CALL,
                mnemonic=f"air.convert.{sign}.{integer.name}.f.f32",
                result=integer.reg_class,
                operands=(("input", F32.reg_class),),
            )
            for sign, integer in INTEGER_FLOAT_CONVERSIONS
        ),
        # Changes between index domains keep the 64-bit payload.
        _descriptor(
            "air.copy.i64",
            AirEncodingFormat.COPY,
            result=I64.reg_class,
            operands=(("input", I64.reg_class),),
            schedule_class=_SCHEDULE_CONST,
        ),
    )


def _comparison_descriptors() -> tuple[Descriptor, ...]:
    return (
        *(
            _descriptor(
                f"air.icmp.{predicate}.{scalar.name}",
                AirEncodingFormat.COMPARE,
                encoding_id=encoding,
                result=I1.reg_class,
                operands=(("lhs", scalar.reg_class), ("rhs", scalar.reg_class)),
            )
            for scalar in (I1, *AIR_INTEGERS)
            for predicate, encoding in INTEGER_PREDICATES.items()
        ),
        *(
            _descriptor(
                f"air.fcmp.{predicate}.{scalar.name}",
                AirEncodingFormat.COMPARE,
                encoding_id=encoding,
                result=I1.reg_class,
                operands=(("lhs", scalar.reg_class), ("rhs", scalar.reg_class)),
            )
            for scalar in AIR_FLOATS
            for predicate, encoding in FLOAT_PREDICATES.items()
        ),
        *(
            _descriptor(
                f"air.select.{reg_class.removeprefix('air.')}",
                AirEncodingFormat.SELECT,
                result=reg_class,
                operands=(
                    ("condition", I1.reg_class),
                    ("true_value", reg_class),
                    ("false_value", reg_class),
                ),
                predicate="condition",
            )
            for reg_class in (
                *(scalar.reg_class for scalar in AIR_SCALARS),
                *(pointer.reg_class for pointer in AIR_POINTERS),
            )
        ),
    )


def _call_descriptors() -> tuple[Descriptor, ...]:
    float_operands = ("a", "b", "c")
    return (
        *(
            _descriptor(
                f"air.{prefix}{name}.f32",
                AirEncodingFormat.CALL,
                mnemonic=f"air.{prefix}{name}.f32",
                result=F32.reg_class,
                operands=tuple(
                    (operand, F32.reg_class) for operand in float_operands[:count]
                ),
                schedule_class=_SCHEDULE_LONG if prefix else _SCHEDULE_ALU,
            )
            for prefix, calls in (("", STRICT_FLOAT_CALLS), ("fast_", FAST_FLOAT_CALLS))
            for name, count in calls.items()
        ),
        *(
            _descriptor(
                f"air.{name}.{sign}.{scalar.name}",
                AirEncodingFormat.CALL,
                mnemonic=f"air.{name}.{sign}.{scalar.name}",
                result=scalar.reg_class,
                operands=(("lhs", scalar.reg_class), ("rhs", scalar.reg_class)),
            )
            for name in INTEGER_CALLS
            for scalar in (I32, I64)
            for sign in ("s", "u")
        ),
        *(
            _descriptor(
                f"air.{name}.{scalar.name}",
                format_id,
                mnemonic=f"air.{name}.{scalar.name}",
                result=scalar.reg_class,
                operands=(("input", scalar.reg_class),),
            )
            for scalar in (I32, I64)
            for name, format_id in (
                ("popcount", AirEncodingFormat.CALL),
                ("clz", AirEncodingFormat.CALL_ZERO_DEFINED),
                ("ctz", AirEncodingFormat.CALL_ZERO_DEFINED),
            )
        ),
        *(
            _descriptor(
                f"air.rotate.{scalar.name}",
                AirEncodingFormat.CALL,
                mnemonic=f"air.rotate.{scalar.name}",
                result=scalar.reg_class,
                operands=(("lhs", scalar.reg_class), ("rhs", scalar.reg_class)),
            )
            for scalar in (I8, I32, I64)
        ),
    )


def _simd_descriptor(
    name: str, result: AirScalar, *operands: tuple[str, AirScalar]
) -> Descriptor:
    return _descriptor(
        name,
        AirEncodingFormat.CONVERGENT_CALL,
        mnemonic=name,
        result=result.reg_class,
        operands=tuple((field, scalar.reg_class) for field, scalar in operands),
        effects=(Effect(EffectKind.CONVERGENT, flags=(EffectFlag.ORDERED,)),),
        schedule_class=_SCHEDULE_LONG,
        flags=(DescriptorFlag.SIDE_EFFECTING,),
    )


def _simd_descriptors() -> tuple[Descriptor, ...]:
    def scalar(suffix: str) -> AirScalar:
        return F32 if suffix.endswith("f32") else I32

    collectives = (
        *(f"air.simd_{name}" for name in SIMD_REDUCTIONS.values()),
        *(
            f"air.simd_prefix_{mode}_{name}"
            for mode in SIMD_SCAN_MODES
            for name in SIMD_SCANS.values()
        ),
        *(f"air.simd_broadcast_first.{name}" for name in SIMD_PAYLOADS.values()),
    )
    return (
        *(
            _simd_descriptor(name, scalar(name), ("input", scalar(name)))
            for name in collectives
        ),
        *(
            _simd_descriptor(name, scalar(name), ("input", scalar(name)), ("lane", I16))
            for operation in ("broadcast", "shuffle")
            for suffix in SIMD_PAYLOADS.values()
            for name in (f"air.simd_{operation}.{suffix}",)
        ),
        *(
            _simd_descriptor(name, result, ("input", I1))
            for name, result in SIMD_PREDICATES.items()
        ),
        _simd_descriptor("air.simd_active_threads_mask.i64", I64),
    )


def _kernel_descriptors() -> tuple[Descriptor, ...]:
    return (
        *(
            _descriptor(
                builtin_key(builtin, dimension),
                AirEncodingFormat.BUILTIN,
                encoding_id=builtin.ordinal | component << 8,
                result=I32.reg_class,
                schedule_class=_SCHEDULE_CONST,
            )
            for builtin in BUILTINS
            for component, dimension in enumerate(
                BUILTIN_DIMENSIONS if builtin.component_count == 3 else (None,)
            )
        ),
        *(
            _descriptor(
                barrier.key,
                AirEncodingFormat.BARRIER,
                encoding_id=barrier.memory_flags | barrier.memory_scope << 8,
                effects=(
                    Effect(
                        EffectKind.BARRIER,
                        memory_space=barrier.memory_space,
                        flags=(EffectFlag.ORDERED, EffectFlag.DEPENDENCY),
                    ),
                    Effect(EffectKind.CONVERGENT, flags=(EffectFlag.ORDERED,)),
                ),
                schedule_class=_SCHEDULE_BARRIER,
                flags=(DescriptorFlag.SIDE_EFFECTING, DescriptorFlag.BARRIER),
                instruction_classes=(InstructionClass.EXECUTION_BARRIER,),
            )
            for barrier in BARRIERS
        ),
    )


def _memory_descriptors(pointer: AirPointer) -> tuple[Descriptor, ...]:
    def effect(kind: EffectKind, scalar: AirScalar) -> tuple[Effect, ...]:
        return (
            Effect(
                kind,
                memory_space=pointer.memory_space,
                flags=(EffectFlag.DEPENDENCY,),
                width_bits=scalar.byte_width * 8,
            ),
        )

    return (
        _descriptor(
            f"air.address.{pointer.name}",
            AirEncodingFormat.ADDRESS,
            result=pointer.reg_class,
            operands=(("base", pointer.reg_class), ("offset", I64.reg_class)),
        ),
        _descriptor(
            f"air.copy.{pointer.name}_ptr",
            AirEncodingFormat.COPY,
            result=pointer.reg_class,
            operands=(("input", pointer.reg_class),),
            schedule_class=_SCHEDULE_CONST,
        ),
        *(
            descriptor
            for scalar in AIR_MEMORY_SCALARS
            for descriptor in (
                _descriptor(
                    f"air.load.{pointer.name}.{scalar.name}",
                    AirEncodingFormat.LOAD,
                    result=scalar.reg_class,
                    operands=(("ptr", pointer.reg_class),),
                    effects=effect(EffectKind.READ, scalar),
                    schedule_class=_SCHEDULE_LOAD,
                    flags=(DescriptorFlag.SIDE_EFFECTING,),
                ),
                _descriptor(
                    f"air.store.{pointer.name}.{scalar.name}",
                    AirEncodingFormat.STORE,
                    operands=(
                        ("ptr", pointer.reg_class),
                        ("value", scalar.reg_class),
                    ),
                    effects=effect(EffectKind.WRITE, scalar),
                    schedule_class=_SCHEDULE_STORE,
                    flags=(DescriptorFlag.SIDE_EFFECTING,),
                ),
            )
        ),
    )


def _atomic_descriptors() -> tuple[Descriptor, ...]:
    def atomic(
        storage: AirAtomicStorage,
        operation: str,
        *operands: str,
        scalar: AirScalar = I32,
        has_result: bool = True,
        kinds: tuple[EffectKind, ...] = (EffectKind.READ, EffectKind.WRITE),
        format_id: AirEncodingFormat = AirEncodingFormat.ATOMIC,
    ) -> Descriptor:
        key = storage.key(operation)
        return _descriptor(
            key,
            format_id,
            mnemonic=key,
            result=scalar.reg_class if has_result else None,
            operands=(
                ("ptr", storage.pointer.reg_class),
                *((name, scalar.reg_class) for name in operands),
            ),
            effects=tuple(
                Effect(
                    kind,
                    memory_space=storage.pointer.memory_space,
                    # An unused observation still takes part in ordering.
                    flags=(EffectFlag.DEPENDENCY, EffectFlag.ORDERED),
                    width_bits=scalar.bit_width,
                )
                for kind in kinds
            ),
            schedule_class=_SCHEDULE_ATOMIC,
            flags=(DescriptorFlag.SIDE_EFFECTING,),
        )

    return (
        *(
            descriptor
            for storage in ATOMIC_STORAGES
            for descriptor in (
                atomic(storage, "load.i32", kinds=(EffectKind.READ,)),
                atomic(
                    storage,
                    "store.i32",
                    "value",
                    has_result=False,
                    kinds=(EffectKind.WRITE,),
                ),
                *(
                    atomic(storage, operation, "value")
                    for operation in ATOMIC_INTEGER_OPERATIONS.values()
                ),
                atomic(
                    storage,
                    "cmpxchg.weak.i32",
                    "expected",
                    "replacement",
                    format_id=AirEncodingFormat.ATOMIC_COMPARE_EXCHANGE,
                ),
            )
        ),
        atomic(ATOMIC_DEVICE, "add.f32", "value", scalar=F32),
        _descriptor(
            "air.fence",
            AirEncodingFormat.FENCE,
            immediates=(
                Immediate("scope", ImmediateKind.UNSIGNED, bit_width=3, unsigned_max=4),
            ),
            effects=(
                Effect(
                    EffectKind.BARRIER,
                    memory_space=MemorySpace.GENERIC,
                    flags=(EffectFlag.ORDERED, EffectFlag.DEPENDENCY),
                ),
            ),
            schedule_class=_SCHEDULE_BARRIER,
            flags=(DescriptorFlag.SIDE_EFFECTING, DescriptorFlag.BARRIER),
        ),
    )


def _schedule_class(name: str, latency: int, resource: str) -> ScheduleClass:
    return ScheduleClass(
        name,
        latency_kind=LatencyKind.ESTIMATE,
        latency_cycles=latency,
        issue_uses=(IssueUse(resource, cycles=1, units=1),),
        model_quality=ModelQuality.ESTIMATED,
        flags=(
            {
                _SCHEDULE_LOAD: (ScheduleClassFlag.MAY_LOAD,),
                _SCHEDULE_STORE: (ScheduleClassFlag.MAY_STORE,),
                _SCHEDULE_ATOMIC: (
                    ScheduleClassFlag.MAY_LOAD,
                    ScheduleClassFlag.MAY_STORE,
                ),
            }.get(name, ())
        ),
    )


AIR_CORE_DESCRIPTOR_SET = DescriptorSet(
    key="air.core",
    encoding_formats=AirEncodingFormat,
    inline_schedule_model_key="air.core",
    requires_structured_control_flow=True,
    target_key="air",
    feature_key="air.v28",
    c_header_path=Path("loom/src/loom/target/arch/air/descriptors.h"),
    c_source_path=Path("loom/src/loom/target/arch/air/descriptors.c"),
    header_guard="LOOM_TARGET_ARCH_AIR_DESCRIPTORS_H_",
    public_header="loom/target/arch/air/descriptors/descriptors.h",
    function_name="loom_air_core_descriptor_set",
    c_table_prefix="AirCore",
    c_enum_prefix="AIR_CORE",
    generator_version=1,
    reg_classes=tuple(
        RegClass(
            name,
            width,
            SpillSlotSpace.PRIVATE,
            class_id=class_id,
            flags=(RegClassFlag.VIRTUAL_ONLY,),
        )
        for class_id, (name, width) in enumerate(
            (
                *((scalar.reg_class, scalar.bit_width) for scalar in AIR_SCALARS),
                *((pointer.reg_class, 64) for pointer in AIR_POINTERS),
            )
        )
    ),
    resources=(
        Resource(_RESOURCE_ALU, capacity_per_cycle=1, kind=ResourceKind.VECTOR_ALU),
        Resource(_RESOURCE_MEMORY, capacity_per_cycle=1, kind=ResourceKind.LOAD),
        Resource(_RESOURCE_CONTROL, capacity_per_cycle=1, kind=ResourceKind.CONTROL),
    ),
    schedule_classes=(
        ScheduleClass(
            _SCHEDULE_CONST,
            latency_kind=LatencyKind.EXACT,
            model_quality=ModelQuality.EXACT,
            instruction_classes=(InstructionClass.OTHER,),
        ),
        _schedule_class(_SCHEDULE_ALU, 1, _RESOURCE_ALU),
        _schedule_class(_SCHEDULE_LONG, 8, _RESOURCE_ALU),
        _schedule_class(_SCHEDULE_LOAD, 16, _RESOURCE_MEMORY),
        _schedule_class(_SCHEDULE_STORE, 1, _RESOURCE_MEMORY),
        _schedule_class(_SCHEDULE_BARRIER, 16, _RESOURCE_CONTROL),
        _schedule_class(_SCHEDULE_ATOMIC, 16, _RESOURCE_MEMORY),
    ),
    descriptors=(
        *_constant_descriptors(),
        *_arithmetic_descriptors(),
        *_cast_descriptors(),
        *_comparison_descriptors(),
        *_call_descriptors(),
        *_simd_descriptors(),
        *_kernel_descriptors(),
        *(
            descriptor
            for pointer in AIR_POINTERS
            for descriptor in _memory_descriptors(pointer)
        ),
        *_atomic_descriptors(),
    ),
)
