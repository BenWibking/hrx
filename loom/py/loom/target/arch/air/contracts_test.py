# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Source semantics that AIR contract selection must preserve."""

from loom.dialect.buffer import defs as buffer
from loom.dialect.kernel import defs as kernel
from loom.dialect.scalar import math as scalar_math
from loom.dialect.view import defs as view
from loom.target.arch.air.contracts import AIR_CORE_CONTRACT_FRAGMENT
from loom.target.arch.air.descriptors import AIR_CORE_DESCRIPTOR_SET, FAST_FLOAT_CALLS
from loom.target.contracts import DescriptorRule, GuardKind


def _rules(source_op):
    return [
        case
        for case in AIR_CORE_CONTRACT_FRAGMENT.cases
        if isinstance(case, DescriptorRule) and case.source_op is source_op
    ]


def test_every_case_is_valid() -> None:
    for case in AIR_CORE_CONTRACT_FRAGMENT.cases:
        case.validate(AIR_CORE_DESCRIPTOR_SET)


def test_every_descriptor_is_selectable() -> None:
    selected = {
        emit.descriptor.key
        for case in AIR_CORE_CONTRACT_FRAGMENT.cases
        if isinstance(case, DescriptorRule)
        for emit in case.emit
    }
    unused = {
        descriptor.key for descriptor in AIR_CORE_DESCRIPTOR_SET.descriptors
    } - selected
    # Memory access lowering computes addresses without contract rules.
    unused.discard("air.copy.i64")
    assert {key for key in unused if not key.startswith("air.address.")} == set()


def test_approximate_calls_require_permission() -> None:
    for name in FAST_FLOAT_CALLS:
        for rule in _rules(getattr(scalar_math, f"scalar_{name}f")):
            has_permission = any(
                guard.kind is GuardKind.INSTANCE_FLAGS_HAS_ALL for guard in rule.guards
            )
            is_fast = any(
                emit.descriptor.key.startswith("air.fast_") for emit in rule.emit
            )
            assert has_permission == is_fast


def test_native_float_collectives_reject_preserve() -> None:
    for source_op in (kernel.kernel_subgroup_reduce, kernel.kernel_subgroup_scan):
        for rule in _rules(source_op):
            rejects = any(
                guard.kind is GuardKind.INSTANCE_FLAGS_HAS_NONE for guard in rule.guards
            )
            assert rejects == rule.descriptor.key.endswith("f32")


def test_ordered_atomics_are_fenced() -> None:
    def fences(source_op, **orderings):
        """Returns the fence positions of every rule for the orderings."""
        found = set()
        for rule in _rules(source_op):
            accepted = {
                guard.field: guard.enum_keywords
                for guard in rule.guards
                if guard.kind is GuardKind.ENUM_ATTR_IN
            }
            if all(
                keyword in accepted.get(field, (keyword,))
                for field, keyword in orderings.items()
            ):
                keys = [emit.descriptor.key for emit in rule.emit]
                access = next(
                    i for i, key in enumerate(keys) if key.startswith("air.atomic.")
                )
                found.add(("air.fence" in keys[:access], "air.fence" in keys[access:]))
        return found

    for source_op in (view.view_atomic_rmw, view.view_atomic_reduce):
        assert fences(source_op, ordering="relaxed") == {(False, False)}
        assert fences(source_op, ordering="acquire") == {(False, True)}
        assert fences(source_op, ordering="release") == {(True, False)}
        assert fences(source_op, ordering="acq_rel") == {(True, True)}
        assert fences(source_op, ordering="seq_cst") == {(True, True)}
    assert fences(view.view_atomic_load, ordering="acquire") == {(False, True)}
    assert fences(view.view_atomic_load, ordering="seq_cst") == {(True, True)}
    assert fences(view.view_atomic_store, ordering="release") == {(True, False)}
    assert fences(view.view_atomic_store, ordering="seq_cst") == {(True, True)}
    for ordering, expected in (
        ("relaxed", (False, False)),
        ("acquire", (False, True)),
        ("release", (True, False)),
        ("acq_rel", (True, True)),
        ("seq_cst", (True, True)),
    ):
        assert fences(view.view_atomic_cmpxchg, success_ordering=ordering) == {expected}


def test_device_atomics_reject_the_system_scope() -> None:
    for source_op in (buffer.buffer_fence, view.view_atomic_rmw):
        for rule in _rules(source_op):
            scopes = [guard for guard in rule.guards if guard.field == "scope"]
            if ".local." in rule.descriptor.key:
                assert not scopes
            else:
                (guard,) = scopes
                assert "system" not in guard.enum_keywords
