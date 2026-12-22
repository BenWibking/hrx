# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Descriptor invariants consumed by the native AIR emitter."""

from loom.target.arch.air.descriptors import (
    AIR_CORE_DESCRIPTOR_SET,
    BARRIERS,
    BUILTINS,
    AirEncodingFormat,
)
from loom.target.low_descriptors import EffectKind, MemorySpace, OperandRole

_CALLS = (
    AirEncodingFormat.CALL,
    AirEncodingFormat.CALL_ZERO_DEFINED,
    AirEncodingFormat.CONVERGENT_CALL,
)


def _operands(descriptor, role):
    return [operand for operand in descriptor.operands if operand.role is role]


def test_calls_name_their_library_function() -> None:
    for descriptor in AIR_CORE_DESCRIPTOR_SET.descriptors:
        if descriptor.encoding_format_id in _CALLS:
            assert descriptor.mnemonic.startswith("air.")
            assert descriptor.mnemonic == descriptor.key


def test_results_and_operands_fit_the_emitter() -> None:
    for descriptor in AIR_CORE_DESCRIPTOR_SET.descriptors:
        results = len(_operands(descriptor, OperandRole.RESULT))
        operands = len(descriptor.operands) - results
        is_void = descriptor.encoding_format_id in (
            AirEncodingFormat.STORE,
            AirEncodingFormat.BARRIER,
            AirEncodingFormat.FENCE,
        ) or descriptor.key.endswith(".store.i32")
        assert results == (0 if is_void else 1), descriptor.key
        # The emitter adds at most one implicit argument to pure calls, and
        # five to atomics.
        assert operands <= 3, descriptor.key
        assert len(descriptor.immediates) <= 1, descriptor.key


def test_atomics_observe_and_modify_their_own_memory_space() -> None:
    for descriptor in AIR_CORE_DESCRIPTOR_SET.descriptors:
        if descriptor.encoding_format_id not in (
            AirEncodingFormat.ATOMIC,
            AirEncodingFormat.ATOMIC_COMPARE_EXCHANGE,
        ):
            continue
        assert descriptor.mnemonic == descriptor.key
        space = (
            MemorySpace.GLOBAL
            if descriptor.key.startswith("air.atomic.global.")
            else MemorySpace.WORKGROUP
        )
        kinds = {effect.kind for effect in descriptor.effects}
        assert {effect.memory_space for effect in descriptor.effects} == {space}
        assert (EffectKind.READ in kinds) == (not descriptor.key.endswith(".store.i32"))
        assert (EffectKind.WRITE in kinds) == (not descriptor.key.endswith(".load.i32"))


def test_convergence_is_an_effect_of_exactly_the_convergent_formats() -> None:
    for descriptor in AIR_CORE_DESCRIPTOR_SET.descriptors:
        is_convergent = any(
            effect.kind is EffectKind.CONVERGENT for effect in descriptor.effects
        )
        assert is_convergent == (
            descriptor.encoding_format_id
            in (AirEncodingFormat.CONVERGENT_CALL, AirEncodingFormat.BARRIER)
        ), descriptor.key


def test_builtin_and_barrier_fields_do_not_overlap() -> None:
    assert [builtin.ordinal for builtin in BUILTINS] == list(range(len(BUILTINS)))
    assert all(barrier.memory_flags < 1 << 8 for barrier in BARRIERS)
