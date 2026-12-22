# Compressible Navier–Stokes on Metal

A small benchmark that runs a fluid dynamics solver on an Apple GPU through
`libhrx`. It is kept here for reference: the CNS timings in
[`docs/design/metal-libhrx.md`](../../../docs/design/metal-libhrx.md) come from
this program.

It is a port of AMReX's GPU CNS test (`Tests/GPU/CNS`: Sod shock tube, one
level, no viscosity) and needs no AMReX code. Like AMReX, it launches a chain of
short, dependent kernels for each box of the mesh, so it mostly tests launch
cost and how well independent streams overlap.

- `cns.cxx`: the kernels, in Loom C++.
- `cns.cpp`: the host program, which uses only the public `libhrx` API.

Both are single precision, because Apple GPUs have no `f64`. The double-precision
original, for AMD GPUs, is in `loom/docs/examples/cns` on this fork's
`loom-single-source` branch.

## Build and run

This needs an M1 or later and macOS 26 or later. It was tested only on an M1 Pro
with macOS 27.3.

```shell
bazel build -c opt --config=macos-arm64 \
  --copt=-D_LIBCPP_DISABLE_AVAILABILITY \
  --host_copt=-D_LIBCPP_DISABLE_AVAILABILITY \
  --//loom/config/arch:enable=air,vm \
  --//loom/config/emit:enable=metallib,vm \
  --//loom/config/import:enable=cxx \
  --//runtime/config/hal:drivers=task,metal \
  //libhrx/examples/cns

bazel-bin/libhrx/examples/cns/cns bazel-bin/libhrx/examples/cns/cns.metallib
```

With the default problem, the program compares the final totals with a
double-precision CPU run and prints `PASS` if they agree to 5e-5.

| Option | Meaning |
| --- | --- |
| `--n=64`, `--bs=32` | Cells per side of the domain and of each box |
| `--steps=20` | Time steps |
| `--streams=1` | Streams, up to the four queues that the Metal driver reports |
| `--graph` | Record each step once and replay it |
| `--immediate` | Submit each launch separately to the stream's queue |
| `--host-sync`, `--host-sync=flush` | Wait on the host after each phase |
| `--fillpatch=amrex` | Fill ghost cells the way AMReX does |
| `--fresh-temps` | Give each box its own temporaries |
| `--extra-args` | Pass argument lists as large as AMReX's |
| `--const-shape` | Use kernels compiled for one box size |
| `--phase-times` | Print the time spent in each phase |

## Results

Milliseconds per step on an M1 Pro, 64³ cells in 32³ boxes. The first two rows
are the range of three 60-step runs; the others are single 20-step runs.

| Options | ms per step |
| --- | --- |
| default | 4.4 |
| `--streams=4` | 3.4–3.9 |
| `--graph` | 3.5 |
| `--immediate --streams=4` | 3.5 |
| `--host-sync` | 6.3 |
| `--fillpatch=amrex` | 9.0 |
