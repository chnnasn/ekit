# ekit Boids — a flocking (Boids) case study built on ekit

[English](README.md) | [简体中文](README.zh-CN.md)

This ekit implementation of Craig Reynolds' Boids rebuilds a spatial grid each step, applies four steering rules, then updates velocity and position. The interactive viewer shows the flock. The headless benchmarks measure simulation cost.

## Simulation size and threading

The 2026-12-05 run measured ekit `92ba919` on an i7-14650HX. The table holds the flock at 10,000 in an 800 × 600 world. Values are milliseconds per simulation step, using five-round medians, with 20 warmup and 120 timed steps per configuration.

| Execution path | 1 thread | 2 threads | 3 threads | 4 threads | 24 threads |
| --- | ---: | ---: | ---: | ---: | ---: |
| System scheduler | 82.85 | 48.27 | 34.27 | 33.35 | 35.07 |
| Parallel queries + grid | 86.18 | 44.89 | 32.93 | 26.18 | 9.11 |

The scheduler distributes four rule systems across workers. Parallel queries can also split the entities within one rule across workers. At 10,000 boids and 24 threads, these paths reached 2.36× and 9.46× their respective single-thread speeds. At 200 boids, the parallel-query path went from 0.1202 ms/step on one thread to 0.1163 on 24. The loop runs serially below 64 items per configured worker, so a 24-worker pool needs at least 1,536 items to split that loop.

![Step time by flock size](../../benchmarks/chart_boids_current_cost.en.png)

![Speedup for both execution paths](../../benchmarks/chart_boids_current_speedup.en.png)

[All six sizes, verification and reproduction](../../benchmarks/boids_retest.md)

## Archived simulation recordings

These fixed-seed clips show 10,000 boids over 90 frames in an 800 × 600 world, downscaled to 400 × 300 and played at 30 FPS. The frame labels describe the original recording. The current headless benchmark measures milliseconds per simulation step.

| threads = 1 | threads = 2 |
| --- | --- |
| ![10k boids, 1 thread](boids_t1.gif) | ![10k boids, 2 threads](boids_t2.gif) |
| threads = 3 | threads = 4 |
| ![10k boids, 3 threads](boids_t3.gif) | ![10k boids, 4 threads](boids_t4.gif) |

Reproduce them with:

```powershell
cmake --build build --config Release --target ekit_boids
.\build\examples\boids\Release\ekit_boids.exe --boids 10000 --frames 90 --threads 1 --out frames_t1
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Dir frames_t1 -Fps 30 -Out boids_t1.gif -Scale 0.5 -Label -Title "threads=1"
```

## Comparison with EnTT 4.0.0

One executable runs the same seed, grid and four rules across implementations. At 10,000 boids and four threads, EnTT took 26.11 ms/step, the ekit scheduler 36.29 and ekit data-parallel queries 23.97. This executable uses a serial grid and serial final two passes for its ekit data-parallel path. It warms up for 10 steps and times 30, so cross-library ratios use times from this comparison. A separate check in each round compared final coordinate sums at 200 boids on one thread, using the system-class implementation for the ekit data-parallel check. [All 16 comparisons](../../benchmarks/boids_retest.md)

## Algorithm

Each boid evaluates rules against its neighbors every frame and steers accordingly:

1. **Separation** — avoid nearby neighbors
2. **Alignment** — match the average heading of nearby neighbors
3. **Cohesion** — move toward the center of mass of nearby neighbors
4. **Bounds** — steer back toward the world center near the edges

Each rule writes its own **accumulator component**
(`Separation / Alignment / Cohesion / BoundsSteer`); a combine system applies them
to the velocity, and an integrate system advances the position.

## ekit feature map

| ekit feature | How it is used here |
|---|---|
| `EKIT_COMPONENT(T)` + `RegisterComponents<Ts...>()` | `Position / Velocity / BoidTag / Separation / Alignment / Cohesion / BoundsSteer` explicitly registered |
| Fluent queries `Query<Ts...>()` | every system iterates boids with `Query<...>().ForEach(...)` |
| `With<T>()` / marker components | `BoidTag` participates in every query as a marker |
| `TryGet<T>(entity)` | safe access to neighbor `Position / Velocity` during neighbor queries |
| system `Reads / Writes` | each system declares `using Reads/Writes = ekit::TypeList<...>` in-class |
| scheduler dependency analysis + parallelism | the four rule systems write **disjoint** accumulators, so the scheduler runs them in parallel; combine/integrate are ordered by the dependency chain |
| generation-based entity handles | `world.Create()` returns a generation-tagged `Entity`; recycling is stale-handle safe |

## How the scheduler works: two phases

Each frame is split into **two scheduler phases**:

```
Phase 1 (rules, fully parallel)
  SeparationSystem ──(writes Separation)───┐
  AlignmentSystem  ──(writes Alignment)────┼──┐
  CohesionSystem   ──(writes Cohesion)─────┼──┼──> Phase 2
  BoundsSystem     ──(writes BoundsSteer)──┘  │
                                              │
Phase 2 (apply + integrate)                   │
  UpdateVelocitySystem ──(writes Velocity)────┘
        |
        v
  IntegrateSystem ──(writes Position)──> next frame
```

Phase 1 rule systems only **read** `Position/Velocity` (the frame-start state) and
each write their own accumulator, so the scheduler runs them **fully in parallel**.
In phase 2, `UpdateVelocitySystem` reads the four accumulators and writes
`Velocity`; `IntegrateSystem` reads `Velocity` and writes `Position` — ordered by
the dependency chain.

Under the default dependency ordering, putting every system in one graph closes a loop. Position feeds the rules, the rules feed velocity, and integration writes position again. Two phases make the frame boundary explicit so rules read frame-start positions and integration produces the next positions.

> The spatial grid is rebuilt **synchronously** at the start of each frame and is
> read-only during the scheduler phase, so the parallel rule systems are race-free.

## Real-time viewer

**`ekit_boids_live`** opens a real-time window using **GLFW + OpenGL** (GPU
rendering; hundreds of FPS with `--vsync 0`, or locked to the monitor refresh rate
with the default `--vsync 1`).

The live viewer uses the project's GLFW fork (https://github.com/chnnasn/glfw) and is **not part of this
repository** — clone it outside the repo (e.g. `E:\Github\glfw`) and point CMake
at it with `-DEKIT_GLFW_ROOT`:

```powershell
# 1) clone GLFW once (outside the repo)
git clone --depth 1 https://github.com/chnnasn/glfw.git E:\Github\glfw

# 2) configure + build
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DEKIT_BUILD_BOIDS_LIVE=ON -DEKIT_GLFW_ROOT=E:/Github/glfw
cmake --build build --config Release --target ekit_boids_live

# 3) run
.\build\examples\boids\Release\ekit_boids_live.exe --boids 220
```

The window stays open until **you** close it (ESC or the window X button);
it never auto-quits by default. Pass `--frames N` to make it close after N
simulation steps (useful for automated testing).

**Resize / maximize the window and the flock follows**: the world bounds, the
spatial grid and the GL projection all track the current window size, and the
boids' positions are scaled proportionally, so the flock always roams the whole
window instead of a fixed 800x600 region.

In-window controls:

| Input | Action |
|---|---|
| mouse move | the flock follows the cursor |
| left button held | shoo the flock away from the cursor (repel) |
| `SPACE` | pause / resume |
| `R` | reset the flock (random respawn) |
| `UP` / `DOWN` | speed up / slow down (simulation steps per rendered frame) |
| `ESC` | quit |

The window title bar shows **boid count / flock count / FPS / speed multiplier**
in real time. Default movement speed is intentionally calm (max ~1.6 px/frame);
speed up with the `UP` key if you want more action.

## Headless mode (frames / animation)

```bash
cmake --build build --config Release --target ekit_boids
./build/Release/ekit_boids.exe --boids 220 --frames 180 --width 800 --height 600
```

Writes `frames/frame_0000.ppm ... frame_0179.ppm` and prints final stats (boid
count, average speed, flock count).

### Command-line options

```
--boids N       number of boids (default 220)
--frames N      frames to run (default 180; live mode: steps before auto-quit, 0 = infinite)
--width N       world/render width (default 800)
--height N      world/render height (default 600)
--seed N        random seed (default 20260810)
--threads N     scheduler threads, 0 = hardware concurrency (default 0)
--vsync 0|1     live mode: 1 = match monitor refresh, 0 = uncapped (default 1)
--out DIR       output directory for PPM frames (headless only, default frames)
--help          show help
```

### Rendering an animation

Windows (uses built-in .NET drawing, no extra dependencies):

```powershell
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Dir frames -Fps 30 -Out boids.gif -PngDir png
```

Produces per-frame PNGs in `png/` and a `boids.gif` animation. Any PPM-capable
tool works too (ImageMagick / ffmpeg):

```bash
ffmpeg -framerate 30 -i frames/frame_%04d.ppm boids.gif
```

## Run a local benchmark

From the repository root, build in Release and use the commands below to measure 1,000 boids on one and four threads. `ekit_boids_bench` times the scheduler. `ekit_boids_bench_parallel` also checks the final-position hash for each configuration.

```powershell
cmake -S . -B build -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=OFF
cmake --build build --config Release --target ekit_boids_bench ekit_boids_bench_parallel
./build/examples/boids/Release/ekit_boids_bench.exe --boids 1000 --threads 1,4 --steps 120 --warmup 20
./build/examples/boids/Release/ekit_boids_bench_parallel.exe --boids 1000 --threads 1,4 --steps 120 --warmup 20
```

The charts express throughput in thousands of boid updates per second (flock size divided by ms/step). Speedup divides each path's single-thread median time by its median at the selected thread count. [Full matrices, EnTT build and plotting commands](../../benchmarks/README.md#reproduce)

## Files

- `boids.hpp` — components, config, spatial grid, six systems, `SpawnBoids` / `CountFlocks` (the core)
- `canvas.hpp` — minimal software rasterizer (triangles/circles + PPM output, used by the headless mode)
- `render_helpers.hpp` — boid coloring and triangle drawing
- `cli.hpp` — command-line parsing (shared by headless and live)
- `main.cpp` — headless mode: simulation + PPM frame export + stats
- `main_live.cpp` — live mode: GLFW + OpenGL window + interactive controls
- `render.ps1` — PPM → PNG / GIF conversion script
- GLFW (external dependency, **not in this repo**): `git clone https://github.com/chnnasn/glfw.git` outside the repository
