# `libhrx` over Metal

**Status:** done.
**Date:** 2026-12-22, against `ca2bea57ff` plus the uncommitted Metal driver.
**Parent:** [A native AIR backend for Loom](loom-air-backend.md), milestone 6.
The driver is described in [A Metal HAL driver for HRX](metal-hal-driver.md).

## Summary

`libhrx` runs over the Metal driver. Its suites pass, except for features the
driver lacks, and the `libhrx` CNS host runs in all seven modes tried. Several
streams overlap: with 32³ boxes, four are 25% faster than one. Kernels can use
32-bit atomics with every ordering.

The main decisions:

1. **Overlap independent streams inside one Metal encoder.** The driver
   schedules commands from independent submissions side by side and separates
   them with shared barriers. More Metal queues do not work as well.
2. **Treat a flush as a hint** while the GPU already has enough work.
3. **Report four queues** that share this one scheduler, so programs that use
   one stream per queue get the overlap.
4. **Add 32-bit atomics to the AIR target**, but not 64-bit ones, which apple7
   does not have.

## What the spike showed

This describes the first trial, before steps 6.1 and 6.2.

The CNS host from the HRX fork (`loom/docs/examples/cns/cns_loom.cpp`) was built
against `libhrx` on macOS and run on an M1 Pro.

- `libhrx` builds on macOS and needs only a few lines to register the driver.
- Device creation failed at first: `libhrx` requires an *exact* executable
  target, and the driver advertises `apple7` as *generic*.
- After that, these modes ran: one, two and four streams, graphs, immediate
  queue dispatch, host synchronization, and AMReX-style FillPatch. After 20
  steps, mass and energy are within 1.2e-6 of the CPU reference and momentum
  within 8.1e-6.

**The host cannot run literally unchanged**, as the milestone asks. It computes
in `double`, which Apple GPUs do not have, and it names the `amdgpu` driver and
target. The spike replaced `double` with `float` and two strings. The host's own
check still prints `FAIL`, because its tolerances are for double precision.

## The problem: streams did not overlap

This describes the driver before steps 6.1 and 6.2.

A stream runs its work strictly in order. `libhrx` records a stream's launches
into a command buffer with a full barrier before each one. A Metal encoder
barrier waits for *all* earlier dispatches in the encoder, including those of
other streams, so on one queue everything runs in sequence.

Adding streams therefore does not help today, and past two it hurts, because
every flush commits a small Metal command buffer. CNS at 64³ through `libhrx`,
median of three runs, ms/step:

| Streams | 32³ boxes | 16³ boxes |
| ---: | ---: | ---: |
| 1 | 4.5 | 12.7 |
| 2 | 4.7 | 11.7 |
| 4 | 6.8 | 11.5 |
| 8 | 14.3 | 15.5 |

## Options measured

A raw Metal host ran the CNS kernels as one, two, four or eight in-order chains.
All variants gave bit-identical results. Median ms/step at 64³:

| | 32³: 1 | 2 | 4 | 8 | 16³: 1 | 2 | 4 | 8 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Chains one after another (before 6.1) | 4.05 | 4.08 | 4.16 | 4.23 | 10.6 | 10.5 | 10.7 | 10.9 |
| **Chains side by side, shared barriers** | 4.06 | 3.49 | **3.19** | **3.07** | 10.4 | 7.3 | **6.1** | **4.7** |
| One encoder per chain, ordered by fences | 4.26 | 3.78 | 4.68 | 5.46 | 10.8 | 7.4 | 9.6 | 9.5 |
| One Metal queue per chain, ordered by events | 4.13 | 3.60 | 3.92 | 4.48 | 9.9 | 6.6 | 7.1 | 7.6 |

With no chains at all, where all boxes overlap freely, CNS takes 3.04 and 3.73.

Separate encoders and queues stop helping after two chains, which matches the
earlier finding that an M1 Pro runs two compute queues at once. Side by side is
the only option that keeps improving, and it needs no events or fences. This
replaces the plan in the driver document to report two Metal queues.

## Design

### Scheduling a batch

The driver used to encode each operation when it was submitted. Now it only
prepares the operation then, so errors are still reported to the caller, and
encodes the whole batch when it commits.

Each command gets a **level**, and the batch is encoded level by level with one
barrier between levels:

- An operation starts at level 0 if nothing in the batch precedes it.
- An operation that waits for a semaphore starts one level after the operation
  in the batch that signals it, or the latest of them.
- Within a command buffer, each barrier moves to the next level.

So two streams with four launches each become four levels of two launches,
instead of eight steps:

```text
stream A:  a1 | a2 | a3 | a4        level 0: a1 b1
stream B:  b1 | b2 | b3 | b4        level 1: a2 b2   ...
```

This is allowed because the HAL gives no order between submissions that share no
semaphore. It never needs more barriers than before.

The cost is that a level lasts as long as its slowest command. A stream of short
kernels beside a stream of long ones advances at the pace of the long ones. That
is no worse than running them in sequence, but separate queues would do better.

Unchanged: waits on earlier batches use the barrier at the start of the command
buffer, waits on the host hold the operation, and signals are published when the
batch completes.

### Flushing

`libhrx` flushes after every submission, which used to commit a batch each time.
The HAL defines a flush as something that *may* publish work early, so the
driver may decline. It now commits on a flush only if the GPU is idle, the rule
it also applies to submissions. An open batch always has a
running one ahead of it, whose completion commits it, so nothing can hang.

This change alone, without the scheduler, was tried through `libhrx`:

| Streams, 32³ boxes | Flush commits | Flush is a hint |
| ---: | ---: | ---: |
| 1 | 4.5 | 4.4 |
| 4 | 6.8 | 4.4 |
| 8 | 14.3 | 4.3 |

It removes the penalty, but the streams still do not overlap. It is also what
lets work from several streams gather in one batch for the scheduler.

### Result of step 6.1

CNS at 64³ with in-order chains submitted through the HAL, flushing after every
submission as `libhrx` does. Median ms/step:

| Chains | 32³: before | after | 16³: before | after |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 4.0 | 4.1 | 10.2 | 10.6 |
| 2 | 4.2 | 3.4 | 9.8 | 6.9 |
| 4 | 4.8 | **3.2** | 10.2 | **5.8** |
| 8 | 6.6 | 3.0 | 10.9 | 4.4 |
| One submission per kernel, no chains | 3.1 | 3.1 | 3.7 | 3.6 |

This matches or beats the probe above, and results are bit-identical for every
number of chains. Two things were needed beyond the plan:

- **A level per signaled value.** Keeping only the latest level per semaphore
  left four chains at 3.6 or more with 32³ boxes.
- **Waiting a little before committing.** Committing whenever fewer than two
  batches ran left the second batch with only a few commands. See
  [Closing a batch](metal-hal-driver.md#closing-a-batch).

### Queues

The device reports four queues, up from one. They are entry points to the
same scheduler and the same Metal queue, and semaphores order work between them
inside a batch.

Programs such as AMReX use one stream per queue and should not have to know that
Metal is different. Four is where most of the gain is for 32³ boxes, and is
AMReX's default number of streams. The number is a device description, not a
limit: more streams still work.

The alternative is to keep reporting one queue and tell applications to open
several streams on it. That is more literal, but it breaks the rule of never
using more streams than queues.

### `libhrx`

- The driver is registered under the `metal` scheme when it is enabled in the
  build, the way the AMD driver is.
- The executable target is advertised as exact, because `libhrx` identifies a GPU
  by its exact target. On GPUs newer than apple7, it remains the only target the
  driver accepts.
- Streams, events, graphs and memory pools are as they were.

Queue-level atomics, timestamps, virtual memory and profiling remain
unavailable and return errors. The HIP binding stays Linux-only.

**Events need `HRX_EVENT_FLAG_DISABLE_TIMING`.** Without it, recording an event
fails, because timing needs GPU timestamps.

### Result of step 6.2

CNS at 64³ through `libhrx`, median of three runs, ms/step:

| Streams | 32³: spike | now | 16³: spike | now |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 4.5 | 4.3 | 12.7 | 12.4 |
| 2 | 4.7 | 3.7 | 11.7 | 7.3 |
| 4 | 6.8 | **3.5** | 11.5 | **6.1** |
| 8 | 14.3 | 3.4 | 15.5 | 4.8 |
| One stream, as a graph | 4.3 | 3.5 | not measured | not measured |

A graph now overlaps independent kernels too, although nothing in `libhrx`
changed. Totals are the same as in the spike in every mode. Through `libhrx`, CNS
is still 0.2 to 0.4 ms slower than the same chains submitted at the HAL with 32³
boxes, and up to 1.8 ms slower with 16³. Where that goes was not investigated.

### 32-bit atomics

CNS uses none; AMReX needs them. The library calls were read from the output of
Apple's compiler for macOS 26. Its output for macOS 27 has one more argument, and
a library that passes it but declares AIR 2.8 crashes the compiler service.

| Loom operation | AIR |
| --- | --- |
| Integer add, sub, min, max, and, or, xor, exchange, load, store | One library call each, for buffer and workgroup memory |
| `f32` exchange, compare-exchange, load, store | The same calls on the value's bits, so NaN payloads survive |
| `f32` add | `air.atomic.global.add.f32` for buffer memory |
| `f32` add in workgroup memory; `minnumf` and `maxnumf` | Loom's shared compiler already turns these into compare-exchange loops |
| Compare and exchange | Only a weak call exists, which can fail for no reason. Loom's is strong, so it is retried while the observed value equals the expected one |

**Ordering.** Metal's atomics are relaxed; only its fences order memory, and they
are sequentially consistent. A release puts a fence before the atomic, an acquire
puts one after it, and the stronger orderings do both. `buffer.fence` is the same
fence alone.

**Coherence.** By default, Metal makes writes to buffer memory visible only within
a threadgroup, and fences do not change that. A kernel with a device-scope fence
therefore makes all its buffer accesses with the calls that Apple's compiler uses
for `coherent(device)` pointers. On the M1 Pro, leaving this out broke no test, so
it rests on Metal's rules rather than on a measurement.

**Scopes.** The system scope is rejected for buffer memory, because Metal defines
no ordering against the host while a kernel runs. Only its own workgroup can see
workgroup memory, so every wider scope means the workgroup there.

Not included, and rejected with a diagnostic: 64-bit atomics, 8- and 16-bit
atomics, additions that must preserve subnormals, and `minimumf` and `maximumf`,
which the backend lacks outside atomics too.

#### Ordering tests

`//loom/target/air/test:kernel_execution_test` checks two patterns between pairs
of threads in different workgroups. Longer trials of the same patterns, with 60
dispatches each on an M1 Pro, showed that they notice missing fences:

| Pattern | As emitted | Without fences |
| --- | --- | --- |
| Data published through a release and an acquire | 0 of 500 million flags arrived early | 9.5 million |
| Two sequentially consistent stores, each followed by a load of the other | 0 of 63 million pairs both read zero | 7,000 |

The first pattern between SIMD-groups of one workgroup never failed, with or
without fences. Ordering at workgroup scope is therefore not covered by a test
that could fail.

**This matters for milestone 7:** AMReX's atomics interface includes 64-bit
integers (`AMReX_GpuAtomic.H`). Which of its kernels use them has not been
checked. Any that do will need another approach, so list them before starting.

## Tests

| What | How |
| --- | --- |
| Scheduling order | GPU-free unit tests of level assignment: chains, joins, forks, barriers in command buffers |
| Ordering on the GPU | The driver's existing chain tests, plus random graphs of dependent submissions checked against a host model. Check that removing a level's barrier makes them fail |
| Flush | A host that flushes, then only polls, still finishes |
| `libhrx` | Its suites with a `metal` device; see [below](#libhrx-suites) |
| Atomics | 20 more corpus scenarios pass. The other 40 that use atomics are listed by reason in `loom/target/air/test/corpus/xfails.bzl`. Contended `f32` updates and [ordering](#ordering-tests) have their own GPU tests |
| CNS | Final state bit-identical for 1, 2, 4 and 8 streams |

### `libhrx` suites

`//libhrx/cts/tests/metal:all` runs the existing suites on the Metal driver:
device, memory, transfer, queue operations, streams and stream operations,
semaphores, reference counts, lifecycle, graphs and stream visibility. The last
two run Loom kernels. A few cases that needed a second queue to be acquired
dynamically now also accept a second provisioned one, so they run here.

Excluded:

| What | Why |
| --- | --- |
| `virtual_memory` | The driver has no virtual memory |
| `group`, `heterogeneous` | They share one allocation with the CPU or NPU device, and no memory route spans the drivers |
| "Events time completed queue work" | No GPU timestamps |
| `executable_load_lookup_dispatch` | It tests AMD's native argument layout, partial workgroups and cooperative launches |
| HIP suites | The HIP binding is Linux-only |

Three cases of `queue_ops` and one of `stream` skip themselves: the first need
queues that can be acquired dynamically, the last a second queue family.

## Steps

| # | Deliverable | Exit test |
| --- | --- | --- |
| 6.1 (done) | Batch scheduler and flush as a hint | Driver tests pass; with four in-order chains at the HAL, CNS takes at most 3.5 ms/step at 32³ boxes and 7 at 16³ |
| 6.2 (done) | `libhrx` registration, exact target, four queues | `libhrx` suites pass on Metal; CNS runs in all seven modes, and four streams are at least 15% faster than one |
| 6.3 (done) | 32-bit atomics | Atomic corpus scenarios in scope pass |

Step 6.1 was the point to stop if four chains gained less than 10%. They gained
over 20% against one chain.

## Risks

| Risk | Response |
| --- | --- |
| A scheduling error reorders dependent work without any message | Unit tests of the levels, random dependency graphs, and bit-identical CNS |
| Too little work has gathered when a batch commits | Did not happen, at the HAL or through `libhrx` |
| Holding prepared work uses more memory | A batch takes no more operations after 1,024 commands, counting those in command buffers |
| One slow stream delays others | Documented; revisit with a real workload |
| Four reported queues mislead programs that expect separate hardware | Stated here and in the driver; the device description has no field for it |

## Decisions

- Report four queues backed by one Metal queue: done in step 6.2, easy to change.
- "Runs unchanged" is taken to mean "runs with `float` and the Metal device
  names", as described [above](#what-the-spike-showed).
- **Open:** should the CNS host and its kernels be kept in the repository as a
  manual benchmark? They exist only in a temporary directory and on the fork.
