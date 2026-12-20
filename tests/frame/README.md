# Frame-driven libretro tests

The optional `LIBRETRO_FRAME_CLOCK` build targets Linux with GLES 3,
GBM and DMA-BUF. The default libretro build keeps its original render loop.
The experimental build needs a frontend accepting XRGB8888 and duplicate
frames. It renders to its own context.

## Scheduling contract

* One `retro_run` owns input polling, SH4 execution and PCM delivery. No SH4
  thread runs between calls. A late host cannot accumulate unbounded work.
  An early host cannot force the next input sample before the guest cycle
  deadline. Explicit fast-forward bypasses that upper bound.
* SPG asks for a yield on the field boundary. The scheduler rearms callbacks
  before returning. A cycle budget also bounds work if SPG is reprogrammed
  before reaching line zero. An ARM64 dispatcher checks for a yield after
  updating interrupts, retaining the timeslice balance.
* The rate comes from the active scanline period, including on state load.
  Negotiation happens on the frontend independently of new images. A refusal
  leaves the host rate unchanged; retry only on a mode transition or reload.
* Save waits for rendering that can affect guest memory, then serializes
  without stopping or starting the CPU. Load stops the worker, invalidates
  stale output, restores state and waits for the next `retro_run`. If a
  deserializer fails after mutating memory, output stays disabled. Restore a
  valid state, reset or unload the core.

## Local checks

From the source root, with a matching configured CMake build directory:

```sh
cmake --build "$build" --target frame_clock_test frame_frontend
"$build/frame_clock_test"
python3 -B tests/frame/audio/run.py
python3 -B tests/frame/aica/run.py --compare 036ba808
python3 -B tests/frame/pvr/run.py
python3 -B tests/frame/custom_texture/run.py
python3 -B tests/frame/visibility/run.py
sh shell/libretro/video/egl_tests/run.sh
```

`clock.cpp` is standalone C++17 and can also be compiled directly with
assertions enabled. It advances a virtual monotonic clock, including constant
early requests, overload, pause, reset, mixed field durations and clock
quantization. The audio tests compile the actual libretro buffer code.
The AICA comparison requires the pre-optimization Git revision shown above.
Omit `--compare` to run the mixer assertions without history. PVR checks store
queue and DMA writes against the TA state machine, including split lists and
capacity errors. It covers the parser, region traversal, worker and viewport
calculations with test doubles for GL and DMA. The EGL test uses the local
CoreELEC builder image with Mesa; it deliberately injects driver failures.
Run local tests separately from source staging so temporary test files stay
out of manifests.

On a host with sanitizer support, repeat the PVR and custom texture tests
with `CXXFLAGS='-O1 -g -fsanitize=thread'` and separately with
`CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'`.

## Renderer ownership

* One GL worker owns all live GL state. Ordinary commands borrow guest memory
  until the last guest read or write. A completed input snapshot can transfer
  ownership of the TA context to the worker before vertex decoding finishes.
* While a screen is in flight, a complete replacement can wait as one raw TA
  context. Only an immutable cache lookup may run on the producer. GL pins
  surviving bindings before a texture pass or upload can change them. A full
  replacement discards the old base. A dependent patch resolves it once.
* A GPU-only RTT reserves its destination while the guest is idle. During the
  draw, a dependent screen can capture the destination's address. GL publishes
  the binding before sampling it. A new complete screen can supersede an
  already pinned base during the pass. GL releases the old bindings before
  pinning the replacement, which can reference the same cache entries.
  A fully captured screen holding the single output reservation may finish
  that pass. A failure cancels the reservation.
  VRAM writeback always completes before SH4 resumes.
* A save waits for work using guest state and leaves pending screen history
  intact. Rendering option changes resolve the pending scene with the old
  options. Reset and load discard it and drain the output reader.

## Target integration

`frame_frontend` is a test host linked against the newly built
`flycast_libretro.so`. Use compatible hardware, a writable **empty** temporary
directory containing `dc/`, a local Dreamcast title and a disposable state.
The fixture must restore a stable field rate different from the hard-reset
rate, emit sound and produce changing images. No content is included here.

```sh
./frame_frontend "$scratch" "$game" "$state"
./frame_frontend "$other_scratch" "$game" "$state" reject
```

The two cases accept or decline the AV timing change. Both check one input
poll per call, callback thread ownership, pause, byte-identical consecutive
saves, PCM packet lengths before and after restoring, controller changes,
reset, and suppression of stale output after a failed load. A separate
hardware measurement is necessary for physical input-to-display latency.

With the same fixed-rate state, `rally` sends a single button press early
in a run of 1,800 calls. Check `rtt` and `gpuOnly` in the logs for actual
coverage. `pixels` spaces 90 calls apart and prints a fingerprint covering
all RGB pixels of every new image. Compare equal field numbers from two
builds. This deliberately slow test cannot measure throughput. PCM hashes
include both signed channels, independent of packet boundaries.

`rallypixels` uses the same input as `rally` and spaces out the draws around
the second window. Compare the RGB hashes at calls 601–1202 and the final PCM
hash. Verify RTT coverage separately in the log. Allow at least 120 seconds.
