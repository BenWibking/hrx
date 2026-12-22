# A Metal HAL driver for HRX

**Status:** all six steps are implemented. The driver loads executables,
manages memory, and runs dispatches, transfers, host calls, command buffers and
file transfers. `loom-run`, `loom-test`, `loom-benchmark` and
`loom-serve` accept `--device=metal`. `loom-serve` also needs
`--pool_backing=fixed`.
**Date:** 2026-12-22, against `ca2bea57ff` plus the uncommitted AIR backend.
**Parent:** [A native AIR backend for Loom](loom-air-backend.md), milestone 5.

## Summary

Add a `metal` HAL driver that loads the metallibs Loom's `air` target emits and
runs them through Metal 4. When it works, `loom-run --device=metal` runs Loom
kernels, and `libhrx` (milestone 6) has a device to sit on.

The main decisions:

1. **Batch submissions.** Collect queue operations into one Metal command buffer
   while earlier work is still running. Committing each dispatch separately made
   CNS 2.5 times slower.
2. **Never let one wait block unrelated work.** HAL queues are not FIFO, and
   Metal queues are. Operations whose waits cannot yet be satisfied stay on the
   host.
3. **Insert barriers from semaphore dependencies only.** Metal 4 tracks no
   hazards, and an unneeded barrier costs parallelism.
4. **Keep every allocation resident.** Kernels reach memory through raw
   addresses that Metal cannot see.
5. **Append the reflection record to the metallib**, and strip it before Metal
   sees the file.
6. **Pass kernel arguments as one flat block**, replacing the binding table of
   the parent design.

## Evidence

All numbers are from one M1 Pro on macOS 27.3 (26C62), using a small Metal 4
probe and the raw CNS host from milestone 4. Probe values are the range of
medians over three runs. They need repeating on other GPU families.

### Submission cost

| Operation | Cost |
| --- | ---: |
| Encode one dispatch | 0.16 µs |
| Run one trivial dispatch in a long command buffer | 0.15–0.17 µs |
| The same with a barrier before each dispatch | 1.8–2.2 µs |
| Commit and signal an event per dispatch, end to end | 39–40 µs |
| of which host time | 18–20 µs |
| Submit one dispatch and wait for it | 94–169 µs |
| Shared-event callback on the host | 5–6 µs |

The same effects on CNS (64³, 32³ boxes, 165 dispatches per step, two runs):

| Submission policy | ms/step |
| --- | ---: |
| One command buffer per step, 24 barriers | 3.04–3.09 |
| One command buffer per step, barrier after every dispatch | 4.08–4.09 |
| Commit every 64 dispatches | 3.07–3.09 |
| Commit every 16 dispatches | 3.27–3.28 |
| Commit every 4 dispatches | 3.96–3.98 |
| Commit every dispatch | 7.46–7.48 |

The commit rows also start each command buffer with a queue barrier, so they
include some lost parallelism.

### Ordering

A chain of 64 dependent dispatches, run 10 times:

| Separation between dispatches | Runs with wrong results |
| --- | ---: |
| None, same encoder | 10 |
| New encoder, no barrier | 10 |
| New command buffer, no barrier | 10 |
| Encoder barrier | 0 |
| New command buffer with a queue barrier | 0 |
| Event signal after each command buffer, no barrier | 0 |

Command-buffer boundaries therefore order nothing. The last row passed, but we
found no documented promise that covers it, so the driver will not rely on it.

### Other behavior

| Question | Result |
| --- | --- |
| After `waitForEvent` on a queue, does later work on that queue run? | **No**, not until the event is signaled |
| Does work on another queue run meanwhile? | Yes |
| Is an out-of-bounds GPU write reported? | **No**: no error, the event still signals, and the next submission works |
| Does a metallib with trailing bytes still load? | Yes |
| Unaligned copies and byte fills | Correct |
| Fill patterns wider than one byte | Not offered by Metal |
| Wrap host memory without copying | Works |
| Add one allocation to a residency set of 2,000 | 11–15 µs |
| Placement sparse buffers | Reported as supported |
| Largest buffer; recommended working set | 9.5 GB; 12.7 GB of 16 GB |

The out-of-bounds result comes from one test, which read and wrote unmapped
addresses, but it matters most. **A bad address can silently lose a
write**, so the driver cannot use Metal's error reports to find residency or
addressing bugs.

## Queue design

### Why not one Metal commit per HAL operation

It would be the simplest driver, and it is what a stream of `libhrx` launches
naturally produces. The CNS table shows why it is not acceptable.

### Admitting an operation

The device has one `MTL4CommandQueue`, shared by its [four HAL
queues](metal-libhrx.md#queues), and at most one *open batch*: a
list of commands not yet encoded. A new operation is handled according to its
least-ready wait:

| State of the wait | Action |
| --- | --- |
| Already satisfied | Add to the open batch |
| Signaled by the open batch | Add to it, at a later [level](#barriers) |
| Signaled by a batch already committed on this queue | Add to the open batch, which then starts with a queue barrier |
| Signaled by work already committed on another Metal queue of this device | Not needed while there is one. Close the batch, `waitForEvent`, start a new one |
| Anything else: host signals, other devices, work not yet submitted | Hold on the host until it resolves |

The cross-queue case can delay later work on the queue, but cannot deadlock, because
the work it waits for is already committed. The last case must never reach
Metal: a `waitForEvent` on something not yet submitted would block operations
that the HAL allows to run first.

An operation held on the host stays there until its waits are complete, not
merely submitted. A chain submitted before the signal that starts it therefore
runs one step per host round trip instead of in batches.

Host calls, allocations and downloads always run on the host after their waits.
So do uploads over 1 MiB, which would need a second copy for the GPU. Transfers
of up to 64 KiB with nothing to wait for are copied by the calling thread.

### Closing a batch

Commit the open batch when any of these holds:

- An operation is submitted or the caller flushes, and no batch is running.
- A batch completes, which leaves fewer than two running.
- The next operation would add a level to the batch, and either fewer than two
  batches are running or the batch has 128 commands.
- The batch has 1,024 commands.

An idle GPU therefore gets work at once, and batches grow only while it is busy.
The second running batch covers the time the host takes to learn that the first
has finished; waiting for the first alone cost about 0.2 ms per CNS step.

An open batch always has a running batch ahead of it, whose completion commits
it. A host that flushes and then only polls a semaphore cannot hang, although
the flush itself did nothing.

The third rule is about overlap. An operation that adds a level cannot overlap
the end of the batch, so splitting there loses little. An operation that fits
within the existing levels is worth keeping. The numbers were tuned on the
finished driver with [CNS](#cns).

### Barriers

Preparing an operation at submission reports its errors to the caller and copies
its arguments. Encoding waits until the batch is committed. Each command then has
a **level**, and the batch is encoded level by level with one barrier between
levels:

- An operation with nothing to wait for in the batch starts at level 0.
- Otherwise it starts one level after the last operation it waits for. The
  driver remembers the level of every signaled value, not only of the latest
  one. An operation waiting for an early point of a stream would otherwise land
  behind everything the stream has submitted since.
- Within a command buffer, each barrier moves to the next level.

Commands of one level may overlap. Independent in-order streams therefore run
side by side instead of one after another. The assignment is plain C in
`schedule.c`.

If any operation needs an earlier batch, the whole batch waits for it, and fails
if it fails. That includes operations that do not depend on it.

Caller-supplied barrier lists need no work: they only refine visibility, and
these barriers and batch completion already make all writes visible.

### Semaphores and completion

The driver uses the existing host semaphore unchanged. With one Metal queue per device,
every wait is resolved by barriers or on the host, so there is no
`MTLSharedEvent`. Batches retire in order, each signaling from its commit
feedback; a GPU error fails that batch and any later one that depends on it.

Events matter only once there are several queues. Then:

- The GPU side signals the event once per batch, with the last value for each
  semaphore. Intermediate values become visible together.
- The host side publishes success from the commit feedback, not from the event.
  The event carries no error, so it cannot distinguish success from failure.
  Whether Metal still signals it after a reported error is untested.
- A feedback error permanently fails every semaphore the batch signals, as the
  HAL requires. Operations waiting on them fail too.

### Command buffers

Metal 4 command buffers must be encoded again for each submission. The driver
records HAL commands into its own compact list and encodes that list at submit,
filling in binding-table entries then. At 0.16 µs per dispatch, re-encoding is
cheap.

The deleted Metal driver worked similarly, and its removal note criticizes it
for relying on the generic deferred command buffer. The difference is that this
list is the driver's own format: validated once, with arguments already laid out,
so that submission only patches addresses.

## Memory

All memory is `MTLStorageModeShared`: one heap that is device-local,
host-visible and coherent. Private storage can come later if it measures faster.

- **Pools.** One slab provider per device hands out `MTLBuffer`s, and the
  existing pool code does suballocation. Hazard tracking is off. Slabs are
  whole 16 KiB pages, which is also the largest supported alignment.
- **Residency.** One residency set per device holds every live slab and import.
  AMReX stores pointers inside device memory, so a per-dispatch list cannot be
  complete. The set changes only when a slab is created or destroyed.
- **Lifetime.** A slab leaves the set only after the last batch that could use
  it has completed.
- **Import.** Wrap page-aligned host memory without copying, and reject the
  rest. A 4 KiB offset also worked, but the host page size is 16 KiB.
- **Limits.** Report the 9.5 GB buffer limit and the working-set size. Fail
  allocation beyond the working set rather than letting Metal page.
- **Virtual memory.** Not advertised at first. Placement sparse buffers look
  usable later.

Uploads up to 1 MiB are staged in memory of the batch. Larger ones are copied by
the host once their waits resolve. File transfers need no staging: a worker
thread reads or writes buffer memory directly with blocking I/O.

## Executables

### Kernel arguments: a change to the parent design

In the parent design, the root block holds the address of a table of buffer
addresses, followed by scalars from offset 16. The AIR backend now uses a flat
block instead: every parameter in signature order, with buffers as 8-byte
addresses, booleans as 4-byte words, and each value aligned to its own size (at
least 4 bytes).

| | Table (parent design) | Flat (in use) |
| --- | --- | --- |
| Memory reads to reach a buffer | Two | One |
| Allocations per dispatch | Block and table | Block |
| `libhrx` raw arguments, which are already packed this way | Must be unpacked | Copied through |

Step 5.1 measured both layouts with one host binary, alternating 16 runs of
each. They are equally fast: the median paired GPU time ratio, flat to table,
is 0.996 on CNS with 32³ boxes and 0.985 with 16³ boxes, within run-to-run
noise. Flat is therefore in use.

### Reflection record

Loom appends the record to the metallib:

```text
[ metallib, unchanged ] [ record ] [ footer: record size, version, magic ]
```

The file still works as an ordinary metallib. The driver reads the footer,
validates the record, and passes only the original bytes to Metal, so nothing
depends on Metal ignoring the extra data.

For each kernel the record holds its name, threadgroup size, argument block
size, and each parameter's kind, offset and size. It also holds the minimum GPU
family and the AIR version, which Metal does not check. The target key follows
from the family, so it is not stored. The reader rejects unknown versions and
overlapping parameters. The driver must reject names missing from the metallib,
because only Metal can list them.

The format lives in `runtime/src/iree/hal/driver/metal/image`, with one writer
and one reader that share their checks. Loom calls the writer and the driver
calls the reader, so the runtime does not depend on Loom.

### Loading

Create all pipelines at load, so that failures surface there. New kernels take
about 17 ms each, so compile them concurrently. macOS already caches repeated
loads: the 44 CNS pipelines took 0.74 s when new and almost nothing afterwards.

Pipeline creation can fail because Apple's compiler service crashed, with no
useful message. The driver should name the kernel, and optionally save the
metallib to a directory given by a device option.

### Built-in kernels

Metal has no multi-byte or strided fill, so the driver needs a small kernel for
those. Write it in MSL and compile it with `newLibraryWithSource` on first use.
This is a documented path, needs no Xcode, and avoids checked-in binaries and a
dependency on Loom.

## What is advertised

| Capability | First version |
| --- | --- |
| Dispatch, transfer, host calls | Yes |
| Indirect workgroup counts | Yes, natively |
| Indirect command buffers with binding tables | Yes, by re-encoding |
| File reads and writes | Yes, by the host, directly in buffer memory |
| Queue atomics | No. Store and read-modify-write need built-in kernels, and Metal has no GPU-side memory wait |
| Timestamps and profiling | No; later, with Metal 4 counter heaps |
| Cooperative dispatch, channels, virtual memory | No |

Anything not advertised must be absent from the device spec, so callers see a
clear rejection.

## Debugging

Since Metal does not report bad addresses, the driver provides a checking mode:

- Validate that every bound range lies in a live resident allocation.
- Fill freed slabs with a pattern and delay reuse, to expose stale pointers.
- Run one dispatch per command buffer, to locate a failure.

Pointers stored inside buffers cannot be checked this way. Metal's own shader
validation might catch them, but it has not been tried with Loom's AIR.

## Tests

| Kind | What |
| --- | --- |
| Conformance | The HAL suites the Vulkan driver links, except capabilities not advertised |
| Queue policy | GPU-free unit tests of level assignment. Those of batching and admission against a fake backend are not written; the ordering tests cover this on the GPU |
| Ordering | Dependent chains longer than a batch, submitted in order, in reverse and from several threads; failure propagation; random transfers and random dependency graphs against a host model |
| Reflection | Round trip with Loom's writer; a fuzzer for the reader |
| Kernels | The shared corpus, compared with its reference values on the GPU |
| Performance | CNS through the HAL against the raw host |

The Vulkan driver registers no compiled kernels with the conformance suite, so
those suites alone barely test dispatch. The corpus run is what covers it, and
milestone 5 should require both.

Every exclusion needs a written reason. The driver's tests are built and run only
when the driver is enabled. **A passing suite can consist of skipped tests**, so
check the skip counts. At step 5.2 the only skips are two tests of executable
globals, which the image format does not have. Step 5.3 adds skips for queue
atomics, dynamically acquired queues, and profiling, none of which
the driver advertises, and step 5.4 the same for atomics, timestamps and
profiling in command buffers. No test is listed as an expected failure.

The conformance suites do not cover indirect arguments or device-written file
records, so the driver's own tests do.

The ordering tests were checked by removing each kind of barrier, including
those recorded in command buffers, which makes them fail. GPU errors were checked by injecting them; no real one was provoked.

The pinned macOS toolchain has no ThreadSanitizer runtime, so `--config=tsan`
does not link. The queue suites were run clean against Homebrew LLVM's runtime.

### Shared corpus

`//loom/target/air/test/corpus:all` runs all 1,162 scenarios:

| Result | Scenarios |
| --- | --- |
| Pass | 649 |
| Differ from the reference | 18 |
| Rejected by the compiler with a diagnostic | 495 |

The 513 that do not pass are expected failures in `xfails.bzl`, each with its
diagnostic and a reason, so one that starts to pass fails the test. Of the 18:

- 15 depend on subnormal `f32` values, which Apple GPUs flush.
- 2 need `exp2` or `pow` to be exact at integer powers.
- 1 accesses `f32` at a 2-byte aligned address, which Loom does not allow and
  Apple GPUs round down.

The rejections are mostly `f64`, `bf16` and 8-bit float types, `f16` arithmetic, atomics
other than 32-bit ones, and explicit control flow graphs.

The run found errors that CNS had not: narrow shuffles ignored their cluster,
casts to `offset` extended the sign, and Apple's compiler
[mistranslates loops](loom-air-backend.md#values-that-leave-a-loop).

### CNS

The raw host's simulation, ported to the HAL, ends in a bit-identical state
after 30 steps in every mode below, for 64³ with 16³ and 32³ boxes and for a
single 32³ box. Median ms/step on an M1 Pro, 64³:

| How work is submitted | 32³ boxes | 16³ boxes |
| --- | ---: | ---: |
| Raw Metal host, one command buffer per step | 3.06 | 3.74 |
| HAL command buffer, recorded once and reused | 3.01 | not measured |
| HAL command buffer, recorded every step | 3.03 | 3.69 |
| One queue dispatch per kernel, a timeline per box | 3.09 | 3.69 |
| One queue dispatch per kernel, a single timeline | 4.00 | 9.94 |

These were measured before the driver scheduled by level. Step 6.1 of
[`libhrx` over Metal](metal-libhrx.md#result-of-step-61) has newer ones.

A step has 164 dispatches with 32³ boxes. Submitting them one by one takes the
host about 0.1 ms, and the GPU works meanwhile.

The last row is what an in-order `libhrx` stream would do. It is slow because
nothing overlaps, not because of the driver: with 32³ boxes, the raw host with a
barrier after every dispatch takes 4.08. The 16³ case has no raw counterpart.

## Code layout

The driver goes in `runtime/src/iree/hal/driver/metal/`. Objective-C is confined
to thin files that touch Metal. Batching, admission, reflection parsing and
command recording are plain C, so they can be tested without a GPU.

Changes outside the new package:

- `runtime/config/hal`, `runtime/requirements` and `driver/init.c`: register the
  driver, macOS only and off by default. Enable it with
  `--//runtime/config/hal:drivers=task,metal`.
- `runtime/src/iree/hal/memory_scope.h`: a memory backend type for Metal.
- `loom/config/execute`, `loom-run`, `loom/binding/c/target/air`: connect the
  target to the device.
- `loom/src/loom/target/emit/air`: the flat argument block and the record.

For scale, the WebGPU driver is about 8,700 lines and the Vulkan driver about
38,000. This one should be nearer the first: it has one memory type, one queue
family, and no extensions to negotiate.

The driver deleted in #468 is a useful reference for shared events. Its
encoders and executable format predate Metal 4 and do not carry over.

## Steps

| # | Deliverable | Exit test |
| --- | --- | --- |
| 5.1 (done) | Flat arguments and the reflection record | CNS on the raw host uses the record, matches the CPU, and is no slower |
| 5.2 (done) | Device, memory, semaphores, executable loading | Core and buffer conformance suites pass |
| 5.3 (done) | Queue with batching; transfers; direct dispatch, with direct or indirect counts | Queue suites and ordering tests pass |
| 5.4 (done) | Command buffers, indirect arguments, files | Command-buffer and file suites pass |
| 5.5 (done) | `loom-run --device=metal` | Corpus kernels run correctly |
| 5.6 (done) | CNS through the HAL | Totals match milestone 4; time within 10% of the raw host |

**Stop and reconsider if** step 5.6 misses its target because of Metal's own
submission cost rather than the driver's.

## Looking ahead to `libhrx`

An in-order stream makes every launch depend on the one before it.
[`libhrx` over Metal](metal-libhrx.md) measures ways to overlap several streams.
The first step, scheduling by level, is done and described above. Reporting two
Metal queues, the earlier idea here, was measured to be slower.

## Risks

| Risk | Response |
| --- | --- |
| Missing barriers or residency pass small tests | The dependent-chain tests, the checking mode, and corpus runs |
| Batching delays a signal someone needs | The rule on running batches guarantees progress; unit-test it with a fake backend |
| Results differ on newer GPUs | Claim only families whose tests have run |
| Submission costs change with macOS | Keep the probe as a manual benchmark |
| macOS stops long-running kernels | A single-thread kernel ran for 16 s on an M1 Pro without being stopped. Kernels that fill the GPU, or run longer, are untested |

## Open questions

1. Is the flat argument block acceptable? It changes an approved decision.
2. ~~How many Metal queues can run compute at once on this hardware?~~ Two.
3. Does Metal's shader validation work with Loom's AIR?
4. Do Loom's AIR kernels gain anything from private storage?
