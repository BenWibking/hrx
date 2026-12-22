# Copyright 2026 The IREE Authors
#
# Licensed under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Copies the Qwen3.5-0.8B Loom package with changes that let it run on Metal.

The published package targets AMD GPUs. The copy leaves out the kernels that
only AMD GPUs can run and always takes the portable path instead. The original
package is not modified. See README.md.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import sys
from pathlib import Path

_AMD_TARGET = re.compile(r"amdgpu\.target<")
_AMD_DEFINITION = re.compile(r"(kernel\.def|template\.def<@\w+>) target\(@rdna\d\)")
# Comparisons of the number of tokens in a batch that select its kernels.
_MATRIX_CONDITION = "%gemm = index.cmp uge, %t, %c64 : index"
_SINGLE_CONDITION = "%single = index.cmp eq, %t, %c1 : index"


def remove_amd_definitions(source: str) -> str:
    """Drops AMD targets and every top-level definition restricted to them."""
    kept = []
    in_definition = False
    for line in source.splitlines(keepends=True):
        if in_definition:
            in_definition = line.rstrip() != "}"
        elif _AMD_DEFINITION.match(line):
            in_definition = True
        elif not _AMD_TARGET.match(line):
            kept.append(line)
    return "".join(kept)


def replace_once(source: str, old: str, new: str) -> str:
    if source.count(old) != 1:
        raise ValueError(f"expected exactly one {old!r}; is this another package?")
    return source.replace(old, new)


def select_portable_kernels(source: str) -> str:
    # The matrix kernels have only AMD definitions. The package already defines
    # %c_never, a batch size that is never reached, for this purpose.
    source = replace_once(
        source, _MATRIX_CONDITION, _MATRIX_CONDITION.replace("%c64", "%c_never")
    )
    # The kernels that take 8 or 16 tokens at a time are several times slower
    # per token on Apple GPUs than those that take one.
    return replace_once(
        source, _SINGLE_CONDITION, _SINGLE_CONDITION.replace("eq,", "uge,")
    )


def prepare(package: Path, output: Path, context: int) -> None:
    shutil.copytree(
        package, output, ignore=shutil.ignore_patterns("parameter", ".cache", ".git*")
    )
    for name in ("llm.loom", "vision_encoder.loom"):
        path = output / "program" / name
        source = remove_amd_definitions(path.read_text())
        if name == "llm.loom":
            source = select_portable_kernels(source)
        path.write_text(source)

    card_path = output / "model.json"
    card = json.loads(card_path.read_text())
    chat = card["presets"]["chat"]
    chat["execution"] = {
        "rows": 1,
        "context_capacity": context,
        "prefill_capacity": 32,
        "max_tokens": min(1024, context),
    }
    card["presets"] = {"chat": chat}
    card_path.write_text(json.dumps(card, indent=2) + "\n")
    # The lock records the files of the original package.
    (output / "model.json.lock").unlink(missing_ok=True)
    # The weights are large, so the copy refers to the originals.
    (output / "parameter").symlink_to((package / "parameter").resolve())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("package", type=Path, help="downloaded Loom package")
    parser.add_argument("output", type=Path, help="new directory for the copy")
    parser.add_argument("--context", type=int, default=4096, help="tokens of context")
    args = parser.parse_args()
    if not (args.package / "parameter").is_dir():
        parser.error(f"{args.package}/parameter does not hold the weights")
    if args.output.exists():
        parser.error(f"{args.output} already exists")
    prepare(args.package, args.output, args.context)
    return 0


if __name__ == "__main__":
    sys.exit(main())
