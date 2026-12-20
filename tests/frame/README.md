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
```

`clock.cpp` is standalone C++17 and can also be compiled directly with
assertions enabled. It advances a virtual monotonic clock, including constant
early requests, overload, pause, reset, mixed field durations and clock
quantization. The audio tests compile the actual libretro buffer code.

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
