# Qwen3.5-0.8B on Metal

This runs a small language model on an Apple GPU with `loom-serve`. It is kept
here for reference and is an experiment, not a tuned port.

The model is the published Loom package
[`loom-fun/unsloth-Qwen3.5-0.8B-loom`](https://huggingface.co/loom-fun/unsloth-Qwen3.5-0.8B-loom),
which was written for AMD GPUs. `prepare_package.py` makes a copy that runs on
Metal:

- It removes the kernels that only AMD GPUs can run. These are the
  cooperative-matrix and fast attention kernels used for long batches, in the
  text model and the image encoder.
- It always uses the portable kernels that take one token at a time. The
  versions that take 8 or 16 tokens were 4 to 6 times slower per token on an M1
  Pro.
- It serves one conversation at a time, with 4,096 tokens of context.

## Build and run

This needs an M1 or later and macOS 26 or later. It was tested only on an M1 Pro
with 16 GB of memory and macOS 27.3.

Build the server from the repository root:

```shell
bazel build -c opt --config=macos-arm64 \
  --copt=-D_LIBCPP_DISABLE_AVAILABILITY \
  --host_copt=-D_LIBCPP_DISABLE_AVAILABILITY \
  --//loom/config/arch:enable=air,vm \
  --//loom/config/emit:enable=metallib,vm \
  --//runtime/config/hal:drivers=task,metal \
  //loom/src/loom/tools/loom-serve
```

Download the package and its weights (740 MB), and prepare the copy:

```shell
uvx hf download loom-fun/unsloth-Qwen3.5-0.8B-loom \
  --revision 0fef868e6282f6857da2478498a7999412795d5e \
  --local-dir ~/models/qwen-loom
uvx hf download unsloth/Qwen3.5-0.8B-GGUF \
  Qwen3.5-0.8B-Q4_K_M.gguf mmproj-F16.gguf \
  --revision 6ab461498e2023f6e3c1baea90a8f0fe38ab64d0 \
  --local-dir ~/models/qwen-loom/parameter

python3 loom/target/air/examples/qwen/prepare_package.py \
  ~/models/qwen-loom ~/models/qwen-metal
```

The copy links to the weights in the original package, so keep both. Start the
server:

```shell
bazel-bin/loom/src/loom/tools/loom-serve/loom-serve \
  --model=$HOME/models/qwen-metal --device=metal --pool_backing=fixed \
  --listen=127.0.0.1:8080
```

`--pool_backing=fixed` is required because the Metal driver has no virtual
memory. Then, in another terminal:

```shell
curl http://127.0.0.1:8080/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model": "Qwen/Qwen3.5-0.8B", "temperature": 0,
       "messages": [{"role": "user", "content": "What is the capital of France?"}],
       "chat_template_kwargs": {"enable_thinking": false}}'
```

## Results

Measured on 2026-12-22 on an M1 Pro, against llama.cpp's Metal backend with the
same weights.

**Accuracy.** For five prompts, llama.cpp scored each token that Loom chose with
`temperature` 0. Of 481 tokens, 473 were also llama.cpp's first choice. The
other 8 were within 0.1 nats of it.

**Speed**, in tokens per second:

| | Loom | llama.cpp |
| --- | --- | --- |
| Generation | 87 | 135 |
| Reading a 153-token prompt | 200 | 1,700 |

Prompts are slow because the portable kernels multiply the weights by one token
at a time. Batched matrix kernels for Apple GPUs would be the next step.

## Limits

- Image input is untested. The package still advertises it, but some of the
  image encoder's kernels have been removed.
- `prepare_package.py` edits the sources of this package at this revision. It
  stops with an error if it does not find what it expects.
