# A native AIR backend for Loom

**Status:** milestones 1 to 6 are implemented; milestone 7 is not started.
**Date:** 2026-12-22, against `ca2bea57ff`.

## Summary

Add an `air` target that compiles Loom kernels to AIR, Apple's LLVM-based GPU
IR, and packages it as a `.metallib` in memory. Metal then compiles the AIR to
GPU code. The backend needs no LLVM, Xcode or Metal Shading Language (MSL).

The main decisions:

1. Emit AIR bitcode directly from structured Low, with a small C writer.
2. Keep control flow structured, and never place a subgroup operation in a
   region that leaves a loop. Apple's compiler gets that shape wrong.
3. Pass raw 64-bit buffer addresses through one root block, as the SPIR-V
   backend does.
4. Prove code generation with a small raw-Metal host before writing a new HAL
   driver.

**Decided on 2026-12-22:** the workload that decides success is AMReX in single
precision, and the minimum platform is Metal 4 on macOS 26. Whether to propose
this upstream is deferred.

A spike has already run handwritten AIR, in a container we built ourselves, on
an M1 Pro. The largest remaining costs are operation coverage and the runtime
driver, not the file format.

## Why

Loom reaches Apple GPUs today only through SPIR-V and a Vulkan translation
driver. A November 2026 attempt to run AMReX that way was abandoned:

| Problem found | Layer at fault | With this backend |
| --- | --- | --- |
| Load forwarded past a store to the same address | MoltenVK | Gone |
| Signed overflow became undefined behavior | KosmicKrisp's generated MSL | Gone: LLVM `add` and `mul` wrap |
| No sparse binding; host-allocation import rejected | Vulkan drivers | Gone: we own the runtime path |
| Subgroup operations see the wrong lanes | Apple's AIR-to-GPU compiler | **Remains**; avoided by construction |
| Loop-carried `i1` rotation miscompiled | Apple's compiler | **Remains** on macOS 27.3, and affects every type; [worked around](#values-that-leave-a-loop) |
| No FP64 | Hardware | Remains |

The Metal HAL was deleted in `d0b38a0b84` (#468) because Loom could not produce
what it consumed. That commit leaves a future Apple backend "free to choose its
executable artifact and queue model around Loom's eventual Apple code
generation." This is that proposal.

### Non-goals

- Graphics, textures, ray tracing, and iOS.
- FP64 emulation. AMReX uses its single-precision build here.
- Cooperative matrices, `f16` arithmetic, `bf16` and FP8. AMReX does not need
  them. `f16` can be stored, converted, compared and selected.
- Metal 3 and macOS 15.
- Emitting native Apple GPU instructions. The ISA is undocumented, and Metal
  has no supported way to load it from a third-party compiler.
- Escaping Apple's compiler. Its AIR-to-GPU stage is always in the path.

## What the spike established

All results are from one machine: M1 Pro, macOS 27.3 (26C62), Metal toolchain
32023.921. "Crash" means `MTLCompilerService` died and pipeline creation
returned `XPC_ERROR_CONNECTION_INTERRUPTED`, with no diagnostic.

**Bitcode**

| Question | Result |
| --- | --- |
| Does handwritten AIR run? | Yes, with correct output |
| Do raw `u64` addresses work through `inttoptr`? | Yes |
| Are opaque pointers accepted? | **No**: "Failed to upgrade function bitcode", from `air-as` and from LLVM 21 and 22 |
| `air.arg_type_name` omitted on built-in arguments, such as threadgroup position | **Crash**; buffers work without it |
| `air.arg_type_size` and `air.arg_type_align_size` omitted on a buffer | **Crash** |
| `air.version` omitted | **Crash** |
| `air.arg_name`, `air.language_version`, `air.compile_options`, module flags, datalayout, TBAA or alias metadata omitted | Accepted |
| Live `double` arithmetic | **Crash** |
| Live `i128` arithmetic | One case ran, another crashed; treat as unsupported |
| Workgroup memory as an internal `addrspace(3)` global | Works, and Metal reports its static size |

The `air.arg_type_name` crash is a null `strlen` in Apple's reflection pass.
Small metadata mistakes therefore look like compiler crashes, so the emitter
must make them impossible.

The required fields and the opaque-pointer rejection were checked with both AIR
2.7 / Metal 3.2 and AIR 2.8 / Metal 4.0, with the same results. The arithmetic,
container, timing and `addrspace(3)` rows used AIR 2.7 only.

**Metal 4 path.** The AIR 2.8 module also ran correctly through `MTL4Compiler`,
an argument table holding only the root block's address, and a residency set.
It gave correct results even with the data buffers left out of the residency
set. That is not guaranteed, and it means **a missing-residency bug can pass
small tests**.

**Container**

| Question | Result |
| --- | --- |
| Overhead for one kernel | 257 bytes |
| Header-extension tag list omitted | Rejected: "unexpected end of file" |
| Function `HASH` omitted or wrong | Accepted |
| AIR or OS version fields that disagree with the bitcode | Accepted |

Metal does not check those fields for us. The backend must check them.

**JIT cost.** Median of 30 distinct small kernels:

| Input | Library creation | Pipeline creation |
| --- | ---: | ---: |
| `.metallib` | 0.01 ms | 2.15 ms (max 35) |
| MSL source | 4.60 ms | 2.49 ms (max 11) |

Skipping MSL removes about two thirds of the time. Pipeline creation is
Apple's, and is far above Loom's microsecond-scale compile times, so pipelines
must be cached and created off the submission path.

## Design

### What AMReX needs

The first real program should be the pure-Loom CNS port, currently on the fork
at `loom/docs/examples/cns/`. It has 44 kernels, is ported from AMReX's own
test, and needs no AMReX code or C++ driver.

| CNS uses | Consequence |
| --- | --- |
| `double` throughout | Needs an `f32` variant; one was made for an earlier SPIR-V probe |
| Pointer and scalar parameters, no stored pointers | Fits the root-block ABI directly |
| 256 work-items per workgroup | Fixed threadgroup size |
| `sqrt`, `fabs`, `copysign`, division | Small math surface; `sqrt` accuracy needs a decision |
| Workgroup `min` and `add` reductions | Needs workgroup memory, barriers or subgroup operations early |
| One short dispatch per box per kernel | Launch and barrier cost matter as much as kernel speed |

Full AMReX adds the C++ driver, atomics, scans, and **`libhrx`, its host
runtime, which supports only AMD devices today**. Running real AMReX therefore
needs `libhrx` to work over the new Metal driver, not just a working compiler.
It must also keep AMReX's HIP-like stream semantics: ordered asynchronous
copies, and host callbacks that hold back later work.

Accuracy checks need `f32` tolerances. Conserved totals will not match the
FP64 reference to round-off, so compare with a single-precision CPU build.

### Pipeline

```text
Loom source
  -> shared legalization, facts and transforms     existing
  -> source-to-Low with air.core contracts         new target package
  -> structured Low (low.scf.*, low.func.exit)     existing form
  -> AIR module builder -> bitcode -> metallib     new emitter
  -> newLibraryWithData -> pipeline state          runtime
```

The emitter sets `LOOM_TARGET_CONTROL_FLOW_LOWERING_STRUCTURED_LOW`, as SPIR-V
does.

### Packages

| Path | Contents |
| --- | --- |
| `loom/py/loom/target/arch/air/` | Dialect, descriptors, contract rows |
| `loom/src/loom/target/arch/air/` | Provider, profiles, facts, legality, math policy, lowering |
| `loom/src/loom/target/emit/air/` | Module builder, bitcode writer, metallib writer |
| `loom/binding/c/target/air/` | `loomc` target registration |
| `loom/target/air/test/` | Execution tests |

This adds `LOOM_TARGET_CODEGEN_FORMAT_AIR`,
`LOOM_TARGET_ARTIFACT_FORMAT_METALLIB`, and `air` and `metallib` entries in the
capability presets. Kernels use the existing `LOOM_TARGET_ABI_HAL_KERNEL`.

`air` gets its own descriptor set instead of reusing `spirv.logical.core`. The
two agree on much of the arithmetic, but differ in types, atomics, subgroup
operations and capabilities. Portable rewrites stay in the shared legalizers,
as `loom/src/loom/target/README.md` requires.

For scale, SPIR-V has about 8,100 lines of C in its emitter, 11,200 in its
target package, and 18,300 of Python. Wasm has about 7,600 lines of C in all.
The first milestone should be nearer Wasm in scope.

### Profiles

Every profile uses AIR 2.8, Metal 4.0 and the triple
`air64-apple-macosx26.0.0`. Profiles differ only by GPU family.

| Selector (proposed) | GPU | Notes |
| --- | --- | --- |
| `air:apple7` | M1 | First target; supports Metal 4 |
| `air:apple8`, `air:apple9`, ... | M2 and later | Added when hardware is available to test |

Limits to encode as facts: no `f64` or `i128`, and atomics only on 32-bit
values (see [the atomics table](metal-libhrx.md#32-bit-atomics)). Live selection
should read the limits Metal exposes, including SIMD-group width, from the
device.

### Bitcode writer

AIR is LLVM bitcode with typed pointers, from an older LLVM than any current
release. A general LLVM writer would be large, but we need one module shape:

- A fixed set of blocks: identification, types, attributes, constants,
  metadata, functions, symbol table and string table.
- No debug info, use-list orders, summaries, or exception handling.
- Fixed-width records first; abbreviations only if size matters.

Typed pointers cost little here. Loom already computes byte addresses as
integers, so each access becomes an integer add, an `inttoptr` to a pointer of
exactly the accessed type, and a load or store. No pointer-type inference pass
is needed. The risk is that hiding the address arithmetic weakens Apple's
optimizer; [milestone 2](#milestones) measures this against `getelementptr`.

Two rules for the emitter:

- **Emit `nsw`, `nuw`, `inbounds` and fast-math flags only from Loom facts.**
  Loom integer arithmetic wraps by default.
- **Do not depend on Apple's offline optimizer.** `coherent` loads compiled with
  `metal -O0` failed at pipeline creation with "unlowered function call to
  `air.load.device_coherent`", but worked at `-O2`. Some lowering happens only
  offline, so every `air.*` call we emit needs an execution test.

### Metallib writer

One function wraps the bitcode with a header, an entry per kernel, the required
extension list, and two empty metadata sections. All kernels share one bitcode
module. It derives the UUID from the bitcode so that output is deterministic,
and writes a correct hash even though Metal ignores it today.

Modular's Mojo compiler ships an in-tree writer with this layout, which is good
evidence that the approach works. The format itself is undocumented.

### Kernel ABI

```text
buffer(0)       constant  root block: binding-table address, constants, flags
threadgroup     internal addrspace(3) globals, one per workgroup allocation
builtins        threadgroup position, local position, SIMD-group values
```

The root block follows the Vulkan `bda_dispatch_root_v1` idea: buffers are
64-bit addresses in a table, not Metal argument slots. This matches how Loom
already lowers memory and avoids Metal's 31-buffer limit.

The runtime takes on one obligation: Metal cannot see buffers reached through
raw addresses, so the driver must make them resident and handle hazards itself.

Exports, binding counts and constant sizes also need reflection. Loom should
write its own versioned record next to the metallib, not rely on Metal's
argument reflection, which will only show the root block.

### Control flow and subgroup operations

This is the main correctness hazard. In a loop, a subgroup operation in a
region that then leaves the loop runs with the wrong set of active lanes:

```c
for (...) {
  if (simd_is_first()) {      // one lane enters
    n = simd_sum(1);          // expected 1; is not 1
    break;                    // `return` fails the same way
  }
}
```

| Shape | Runtime MSL | AIR `-O0` | AIR `-O2` |
| --- | --- | --- | --- |
| Operation in a `break` or `return` arm inside a loop | Wrong | Wrong | Wrong |
| Operation first, then leave on a saved flag | OK | OK | OK |
| Operation in the condition region of a `while` | OK | OK | OK |
| Operation in a `return` arm with no loop | OK | OK | OK |
| Divergent `if`, `else`, `continue`, or nested loop, then an operation | OK | OK | OK |

The `-O0` AIR still guards the operation correctly, so the front end is not at
fault. LLVM considers such a block to be outside the loop, and the GPU compiler
appears to run it after all lanes have left.

Loom is well placed here. `low.scf.for` and `low.scf.while` have no `break`, so
they cannot express the bad shape. **`low.func.exit` can**: its region may hold
a subgroup operation and may sit inside a loop.

The rule: a convergent operation must not appear in an exiting region nested in
a loop. A transform moves it into a non-exiting `if`, saves its results, and
exits on the saved condition. The final legality check rejects any that remain
instead of miscompiling them. Both should use the existing convergent trait.

Transforms that thread branches must not recreate the shape. The transform is
useful beyond Apple if other targets share the hazard, so check SPIR-V first
to decide whether it belongs in shared code or in the target package.

### Values that leave a loop

On macOS 27.3 (apple7), Apple's compiler can take a value that is read after a
loop from the wrong iteration. Metal's own language is affected at the default
optimization level:

```c
float x = 1, y = 10, z = 3;
for (long i = 0; i < n; i++) {
  float next = x - y;
  x = y; y = z; z = next;
}
out[0] = int(z);  // n = 2: gives 19, should be 7
```

Three related faults were found by running the shared corpus and random loops:

| Fault | Workaround in the emitter |
| --- | --- |
| A result of any type comes from the wrong iteration | Pass used results through a volatile stack slot. A `while` stores them before its exit branch, since a copy made after the loop can already be wrong |
| The stride of accesses doubles when the final address is accessed after the loop | The same slots |
| Booleans moved between loop variables are lost, even inside the loop | Pack a loop's booleans into one `i32` |

With these, 1,200 random loops, some nested, over `i1`, `i8`, `i16`, `i32`, `i64` and `f32`
give the right values at six trip counts each. Without the slots, about 2% of
the numeric ones do not. CNS is less than 1% slower (3.07 against 3.04 ms/step).

Adjacent `i16` rotations are also wrong, whether written as shifts, as
`llvm.fshl` or as `air.rotate.i16`. Loom rotates two copies of the value as one
`i32`. **Not worked around:** a kernel that spells out such a rotation with
`i16` shifts.

`loom/target/air/test/apple_compiler.loom` holds a case for each workaround.
Rerun it on new macOS releases to see whether they are still needed.

### Math

Math policy follows the existing per-target model: accepted relaxed operations
use AIR's fast functions, and stricter requests use a verified precise form or
are rejected. Fast-math is set per instruction, not for the whole module.

Known differences from the reference, all listed in
`loom/target/air/test/corpus/xfails.bzl`: subnormal `f32` values flush to zero,
and `exp2` and `pow` are off by one unit in the last place at some integer
powers. Apple's precise functions return the same values there and take up to
4 times as long for `pow`.

`llvm.roundeven` on `f32` worked in the spike, although Mojo avoids it because
of earlier compiler crashes. Prefer `llvm.rint` until older macOS versions are
tested.

### Runtime

**First, a raw-Metal host.** A small Objective-C program, comparable to
`loom/binding/c/example/emit_spirv_vulkan.c`, loads a metallib, binds a root
block, dispatches, and checks the output. It is enough to develop the compiler.

**Then a new HAL driver.** The old one was about 6,400 lines including its
build files and tests, but its deferred command-buffer replay is what #468
wanted removed. The new driver should use:

- The Metal 4 API: `MTL4CommandQueue`, reusable command allocators, and an
  argument table holding the root block's address.
- Residency sets, with every allocation added when it is created.
- Explicit barriers. Metal 4 does not track hazards, which matches the HAL's
  own model.
- Shared events for timeline semaphores and host callbacks.
- `MTL4Compiler`, with one instance per device. KosmicKrisp documents heap
  corruption when several exist for the same device.
- A pipeline cache keyed by bitcode hash, export and OS build.

The Vulkan driver is about 36,000 lines, so this is likely the largest part of
the project and needs its own design.

## Testing

| Layer | Check |
| --- | --- |
| Bitcode writer | Unit tests; Apple's `air-objdump` or `air-validate` when installed |
| Lowering | `.loom-test` fixtures with exact expected output |
| Compiler acceptance | Create a pipeline for every kernel in the shared corpus |
| Semantics | Run the shared corpus on the GPU |
| Convergence | The shapes in the table above, as permanent tests |
| Performance | CNS against the same kernels in MSL, and AMReX on the same Mac's CPU |
| Residency | Every buffer reached by address is in a residency set, checked by the driver in debug builds |

`air-as` assembles textual AIR, so expected modules can be built independently
of our writer. Apple's tools stay optional: they may check output, never
produce it.

Behavior changes between macOS releases, so execution tests must record the OS
build and GPU family and be rerun on each OS update. A cheap CPU check, that
Apple's tools can parse our bitcode, should run everywhere else.

Compiling large kernels has previously exhausted memory on a developer Mac.
Local runs should use small kernels, one at a time.

## Milestones

Each step needs evidence before the next one starts. Per `loom/AGENTS.md`, keep
the stack unpublished until it works end to end.

| # | Deliverable | Exit test |
| --- | --- | --- |
| 1 | Bitcode and metallib writers, raw Metal 4 host | A C-built copy of the [appendix](#appendix-minimal-working-air) kernel runs correctly |
| 2 | Scalar kernels: `i32`, `f32`, buffers, `if`, `for`, `while`, math | CNS kernels without reductions match an `f32` CPU build; `inttoptr` against `getelementptr` measured |
| 3 | Workgroup memory, barriers, subgroups, exit legality | All CNS kernels pass; convergence tests pass |
| 4 | CNS from the raw host, all steps | Totals match the `f32` CPU reference; time per step against MSL recorded |
| 5 | Metal HAL driver | HAL conformance tests pass; `loom-run --device=metal` works |
| 6 | `libhrx` over the Metal driver, 32-bit atomics | The `libhrx` CNS host runs unchanged |
| 7 | AMReX in single precision | AMReX's single-GPU tests pass, including CNS |

Milestone 4 is the decision point. It shows whether the generated code is good
enough before the two runtime milestones, which are probably the most work.
Vector types and the wider shared corpus can follow as other users need them.

**Stop and reconsider if** CNS is much slower than the same kernels in MSL for
reasons we cannot fix, if it does not clearly beat the same Mac's CPU, or if
milestone 3 finds convergence failures in
shapes that structured Low cannot avoid.

## Alternatives

| Option | Why not |
| --- | --- |
| Keep SPIR-V through KosmicKrisp or MoltenVK | Adds translators we do not control; already tried. Still useful as a comparison. |
| Emit MSL text | Documented and stable, and the best fallback. But it adds about 4.6 ms per small kernel, gives up exact control of wrapping and flags, and still hits the convergence bug. |
| Link LLVM to write bitcode | Conflicts with Loom's "no LLVM" promise. Current LLVM also cannot write typed pointers. |
| Run Apple's `metal` tools | Needs an 839 MB download, and does not suit a JIT. |

## Risks

| Risk | Response |
| --- | --- |
| Apple changes AIR or the container without notice | Pin AIR 2.8; rerun tests on each beta; keep MSL as a fallback |
| Compiler crashes hide the cause | Generate metadata from one table; provide a way to save the failing metallib |
| Undiscovered miscompiles | Run the corpus on real GPUs and compare with another target |
| Only one GPU tested so far | Do not claim support for a family before its tests run |
| Reusing code from other projects | Mojo's writer files carry Apache-2.0 with LLVM exception headers, and its bitcode writer derives from JuliaLLVM's downgrader. Prefer a fresh writer, and review licensing before copying anything. |

## Open questions

1. What does Loom promise about active lanes in a `func.exit` region? The rule
   above assumes only the exiting lanes are active.
2. Do Vulkan drivers mishandle the same shape?
3. Should the target be called `air` or `metal`? This document uses `air` for
   the compiler target and `metal` for the device.
4. How accurate must `f32` `sqrt` and division be for AMReX? This decides which
   AIR functions the math policy may use.
5. Does AMReX need 64-bit atomics or 64-bit integer reductions on any path we
   must support?

**Deferred:** whether upstream would accept a target that depends on
undocumented formats. Until that is settled, keep the work on the fork and
avoid changes outside the new packages where possible.

## Appendix: minimal working AIR

This AIR 2.8 module ran correctly on the machine above, computing
`out[i] = in[i] * 3 + i + 32` with 64 threads per threadgroup and a SIMD-group
width of 32. Pointers are typed, and buffer addresses arrive as integers.
Assemble it with `xcrun air-as`.

```llvm
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx26.0.0"
define void @saxpy(i64 addrspace(2)* %root, <3 x i32> %wg, <3 x i32> %lid, i32 addrspace(3)* %tg) #0 {
entry:
  %wx = extractelement <3 x i32> %wg, i64 0
  %l = extractelement <3 x i32> %lid, i64 0
  %b = shl i32 %wx, 6
  %i = add i32 %b, %l
  %lx = zext i32 %l to i64
  %ix = zext i32 %i to i64
  %t = getelementptr i32, i32 addrspace(3)* %tg, i64 %lx
  store i32 %i, i32 addrspace(3)* %t, align 4
  call void @air.wg.barrier(i32 2, i32 1) #1
  %ina = load i64, i64 addrspace(2)* %root, align 8
  %p1 = getelementptr i64, i64 addrspace(2)* %root, i64 1
  %outa = load i64, i64 addrspace(2)* %p1, align 8
  %in = inttoptr i64 %ina to i32 addrspace(1)*
  %out = inttoptr i64 %outa to i32 addrspace(1)*
  %ip = getelementptr i32, i32 addrspace(1)* %in, i64 %ix
  %x = load i32, i32 addrspace(1)* %ip, align 4
  %m = mul i32 %x, 3
  %tv = load i32, i32 addrspace(3)* %t, align 4
  %s = add i32 %m, %tv
  %c = call i32 @air.simd_sum.u.i32(i32 1) #1
  %r = add i32 %s, %c
  %op = getelementptr i32, i32 addrspace(1)* %out, i64 %ix
  store i32 %r, i32 addrspace(1)* %op, align 4
  ret void
}
declare void @air.wg.barrier(i32, i32) #1
declare i32 @air.simd_sum.u.i32(i32) #1
attributes #0 = { convergent nounwind }
attributes #1 = { convergent nounwind }
!air.kernel = !{!9}
!9 = !{void (i64 addrspace(2)*, <3 x i32>, <3 x i32>, i32 addrspace(3)*)* @saxpy, !10, !11}
!10 = !{}
!11 = !{!12, !17, !18, !20}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8}
!17 = !{i32 1, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"wg"}
!18 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"lid"}
!20 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4}
!air.version = !{!2}
!2 = !{i32 2, i32 8, i32 0}
!air.language_version = !{!3}
!3 = !{!"Metal", i32 4, i32 0, i32 0}
!air.compile_options = !{!4}
!4 = !{!"air.compile.denorms_disable"}
```
