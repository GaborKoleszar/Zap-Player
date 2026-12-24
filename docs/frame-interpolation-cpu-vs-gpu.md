# Motion-compensated frame interpolation: CPU vs GPU

Status: decided and built. The GPU engine recommended here is what Zap's smooth motion uses: the engine
is in `motion/`, presentation through the render API in `win/motion_presenter.cpp`. The rest of this
document is the comparison that led there, written before that work; the numbers are the prototype's.
Measured 2026-11-20 on this machine: Ryzen 7 5800X (8 cores / 16 threads), RTX 4070 SUPER (driver 617.42),
libmpv-2.dll shinchiro 20261111. The prototype is in `proto/mcfi/`, built on its own (see "Reproducing").

## Recommendation

**Use the GPU engine (D3D11 compute shaders), fed through libmpv's D3D11 render API.**

- Same output: both engines run the same integer algorithm and their output is **bit-identical**
  (max abs difference 0 on every frame tested), so the choice comes down to cost and risk, not quality.
- Cost: the GPU engine is 6–8× faster per operation, needs no copies, and uses 2–10 % of the GPU with
  about 0.02 CPU cores. The CPU engine is fast enough on its own at 1080p (1.6–1.9 busy cores). But at 4K
  30→160 it keeps 6–8 cores busy, and the transfers the render-API path forces on it add 0.3–0.8 s of
  copy work per second of video.
- Headroom: the GPU engine can grow (sub-pixel fetch, overlapped-block blending, finer refinement) almost
  for free. Every one of those multiplies the CPU engine's cost.
- Shared prerequisite: both engines need Zap to move from `wid` embedding to the render API (Phase 0).
  That move is the real work and the real risk to the first frame, and it is the same for both engines.

## Phase 0: frame access through libmpv

Zap embeds mpv with `wid`, so no code of ours runs between decode and present. To insert any engine, Zap
has to drive presentation itself through `mpv_render_context_*`. Probe: `proto/mcfi/src/probe_render_api.cpp`.

| API | `mpv_render_context_create` | Rendered a frame? | Notes |
|---|---|---|---|
| `"d3d11"`, no init params | **-4** (`MPV_ERROR_INVALID_PARAMETER`) | – | The backend exists. -4 rather than -19 (not implemented) means it only wants its parameters. |
| `"d3d11"` + `mpv_d3d11_init_params{device}` | **0** | **Yes**: 1080p into a BGRA render-target texture, `hwdec-current=d3d11va`, 0.07 ms CPU-side per render call | `render_d3d11.h` is missing from the dev package, but upstream's header is small: `mpv_d3d11_init_params { void *device; }`, `mpv_d3d11_fbo { void *tex; }`. Copy those two structs into Zap. |
| `"opengl"` (WGL 4.6 context) | **0** | Yes (`hwdec-current=nvdec`) | `WGL_NV_DX_interop` and `WGL_NV_DX_interop2` are both available, so a GL→D3D11 bridge would work. It is not needed now that the D3D11 backend works. |
| `"sw"` | **0** | Yes, 1080p `rgb0`, 5.6 ms | Frames come out in system memory, but already converted to RGB on the CPU. The decoder runs in copy-back mode. |

What this means for the pipeline:

- **The D3D11 render API is the path**, and it keeps hardware decoding zero-copy (`d3d11va`). mpv renders
  each frame, already scaled and colour-converted, into a texture we own. We interpolate between the last
  two textures and present from our own swap chain.
- Frames come out as **RGB (BGRA)**, not NV12. The render API never hands out the decoder's NV12 surfaces.
  That suits the GPU engine (it reads any texture format). The CPU engine pays twice: it must read back
  4 bytes per pixel instead of 1.5, and its blend works on 2.7× more bytes.
- Interpolating needs the *next* frame before it shows the in-between ones, so either engine adds one
  source frame of latency. Audio has to be delayed by the same amount, and Zap takes over vsync timing
  (`mpv_render_context_report_swap`).

## The algorithm (identical in both engines)

Written from scratch for this comparison; no Splash code was used.

- **Motion estimation** per source-frame pair, in both directions (A→B forward, B→A backward), 16×16 blocks:
  1. 1/4-resolution full search, ±12 coarse pixels (±48 luma) with an 8×8 coarse window.
  2. Pass 1 tests these candidates: zero, temporal (same block in the previous field, plus its right and
     lower neighbours), coarse (own plus 4 neighbours), the most common coarse vector, and the most common
     vector of the previous field. Then a ±1 refinement.
  3. Pass 2 tests its own and its 4 neighbours' pass-1 vectors, then a ±1 refinement.
  4. Cost = SAD + 4·|v|. Both passes are Jacobi-style (each block reads only the previous pass), so they
     parallelise identically on threads and GPU thread groups.
- **Per output frame at phase t** (1/256 steps), per block:
  - Occlusion: if the forward cost > 2× backward + 1024, A's content is being covered, so take A only. In
    the reverse case B's content is uncovered, so take B only. Otherwise use both frames and pick, of the
    forward vector and the negated backward vector, the one with the lower bilateral SAD.
  - Fetch A at `p − d` and B at `p + v − d`, where `d = (v·t + 128) >> 8`. If one fetch falls outside the
    picture, use the other side only. Blend is `(a + b + 1) >> 1`, as with `pavgb`. Chroma uses the halved
    displacement.
  - Scene cut: when more than half the forward blocks have SAD > 30/pixel, the whole frame becomes a plain
    weighted cross-fade.
- Integer-pel vectors, as in Splash.

**Engine A (CPU):** NV12 in system memory. A persistent thread pool hands out block rows. SAD uses
`psadbw` (SSE2) or `vpsadbw` (AVX2), compensation uses `pavgb` on 16-byte rows, and edge cases fall back to
clamped scalar code. AVX2 vs SSE2 made no measurable difference (4.18 vs 4.25 ms ME at 1080p): the cost is
in memory access, not arithmetic.

**Engine B (GPU):** D3D11 `cs_5_0` compute shaders on `R8_UINT` / `R8G8_UINT` textures. One thread group
per block, block SADs reduced in groupshared memory, a histogram with argmax for the global candidates, and
the scene-cut counter in a UAV. Nothing returns to the CPU between frames.

**Verification:** `mcfi_bench verify` compares CPU-AVX2-16-threads, CPU-SSE2-1-thread and GPU at six
phases per pair on the pan and occlusion clips. Every pixel matched (max abs diff 0). The quality runs
also checked CPU against GPU on every held-out frame: 0 difference.

## Phase 2: measurements

Test material:
- `bench/media/sample.mkv` (testsrc2, 1080p30).
- A fast pan that accelerates from 0 to ~64 px/frame and also moves vertically.
- An occlusion-heavy scene: a panning background with three textured objects crossing it and each other.

The last two are synthetic 1080p60 clips made with ffmpeg from fractal images with static grain (recipe
under "Reproducing"). 720p and 4K versions for the speed runs are lanczos-scaled from the 1080p pan.

### Interpolation time

"ME" is paid once per source frame. "comp" (compensation) is paid once per interpolated output frame.
"amortised" is (ME + comp) spread over every output frame, including the ones that land exactly on a
source frame. GPU times come from D3D11 timestamp queries over a continuous run.

| Res | Rate | CPU ME ms/src | CPU comp ms/out | **CPU amortised ms/out** | GPU ME ms/src | GPU comp ms/out | **GPU amortised ms/out** |
|---|---|---|---|---|---|---|---|
| 720p | 24→60 | 1.90 | 0.18 | **0.91** | 0.40 | 0.021 | **0.18** |
| 720p | 30→160 | 1.90 | 0.17 | **0.52** | 0.37 | 0.022 | **0.09** |
| 1080p | 24→60 | 4.18 | 0.25 | **1.87** | 0.68 | 0.038 | **0.30** |
| 1080p | 30→160 | 3.92 | 0.23 | **0.95** | 0.69 | 0.040 | **0.17** |
| 4K | 24→60 | 14.98 | 1.07 | **6.85** | 2.54 | 0.157 | **1.14** |
| 4K | 30→160 | 15.03 | 0.91 | **3.67** | 2.45 | 0.153 | **0.60** |

CPU with 8 threads instead of 16: ME takes 1.7× longer (1080p 7.2 ms, 4K 26 ms) and compensation about
1.2× longer. With SMT the extra 8 threads help but do not double throughput.

Note the 4K CPU ME time: 15 ms per source frame. At 160 Hz a vsync comes every 6.25 ms, so ME has to run
asynchronously one frame ahead, which is exactly what the one-frame latency above already provides.

### Load and end-to-end cost on the realistic path

Hardware decoding leaves frames on the GPU. The GPU engine reads them where they are. The CPU engine has
to read every source frame back and upload every output frame. Transfer costs below are per *second of
video*: readback of each source frame plus upload of each output frame (map, copy, `CopyResource`).

| Res | Rate | CPU engine: busy cores | + NV12 transfers (best case) | **+ BGRA transfers (what the render API gives)** | GPU engine: GPU busy | GPU engine: CPU |
|---|---|---|---|---|---|---|
| 720p | 24→60 | 0.66 | 30 ms/s | **40 ms/s** | 1.1 % | ~0.01 core |
| 720p | 30→160 | 0.85 | 70 ms/s | **225 ms/s** | 1.4 % | ~0.02 core |
| 1080p | 24→60 | 1.63 | 43 ms/s | **81 ms/s** | 1.8 % | ~0.02 core |
| 1080p | 30→160 | 1.86 | 102 ms/s | **186 ms/s** | 2.7 % | ~0.02 core |
| 4K | 24→60 | 6.05 | 144 ms/s | **595 ms/s** | 6.8 % | ~0.06 core |
| 4K | 30→160 | 8.09 | 289 ms/s | **785 ms/s** | 9.6 % | ~0.09 core |

"Busy cores" is process CPU time per second of video (16 threads; 1.0 = one core fully busy). It includes
the main thread spinning while it waits for workers.

These CPU-engine figures still understate its real cost on the render-API path. They are for NV12 data;
on BGRA the compensation step touches 2.7× more bytes, and ME needs an extra luma-extraction pass. The 4K
30→160 case would come out at roughly 8–10 busy cores plus about 0.8 s of copy work per second of video.
That can only be hidden by running copies on separate threads, and it competes with the decoder for PCIe
bandwidth. The GPU engine's numbers exclude mpv's own rendering, which is the same for both engines.

### Quality

Every other frame is dropped from a 60 fps source (30 fps for `sample.mkv`), interpolated back at t = ½,
and compared with the real frame. Y PSNR in dB, averaged over all held-out frames (YUV PSNR in brackets).
CPU and GPU are identical, so there is one prototype column.

| Clip | Repeat | Plain blend | **Prototype** | ffmpeg `minterpolate` (mci, aobmc, bidir) |
|---|---|---|---|---|
| Fast pan, 89 frames | 26.04 | 28.05 | **31.37** (31.31) | 30.28 |
| Occlusion scene, 89 frames | 21.23 | 22.70 | **29.51** (29.70) | 30.35 |
| `bench/media/sample.mkv`, 59 frames | 26.47 | 27.75 | **29.02** (27.36) | 32.94 |

How to read these:

- Both synthetic clips move by whole pixels per 60 fps frame. When a frame pair moves an odd number of
  pixels (for example 3 + 4 = 7), the held-out frame sits at 3 or 4 px while any interpolator has to land
  at 3.5. On grainy texture a ±1 px miss scores no better than a blend. On the occlusion clip this hits
  every third pair: those score ~21 dB, the others 32–35 dB. Real camera motion is sub-pixel and has no
  such pattern.
- `minterpolate` beats the prototype on testsrc2 (rotating, non-translational elements) and slightly on
  the occlusion scene, thanks to overlapped-block motion compensation. It loses on the fast pan, where it
  ghosts.
- Overlapped blocks and half-pel fetch are the obvious next quality steps. On the GPU they are close to
  free (a bilinear sampler and a few more texture reads). On the CPU they multiply the compensation cost.

Stills: 960×540 crops at 1080p. Top left real frame, top right plain blend, bottom left prototype,
bottom right minterpolate.

Fast pan, ~42 px/frame (blend 25.65 dB, prototype 27.60 dB):

![Fast pan](images/mcfi/pan.jpg)

Occlusion scene (blend 22.17 dB, prototype 32.57 dB). Note the few wrong blocks at the uncovered edge of
the yellow patch:

![Occlusion](images/mcfi/occl.jpg)

`bench/media/sample.mkv` (blend 28.43 dB, prototype 29.58 dB). The prototype tears the moving
checkerboard (bottom right): on a repeating pattern several vectors match equally well. This is the
classic block-matching failure. Here `minterpolate` falls back to a blend, and the small moving square
(left) ghosts in both blend and minterpolate.

![Sample](images/mcfi/sample.jpg)

Limitations: no real camera footage was tested (no suitable clip was available without downloading one).
PSNR also misses temporal artefacts such as block flicker. Both points matter more for tuning the algorithm
than for choosing between CPU and GPU, because the engines produce identical output.

## Implementation complexity and risk to the fast first frame

Prototype size: CPU engine 370 lines; GPU engine 290 lines of C++ plus 275 of HLSL; shared harness about
700 lines.

| | CPU engine | GPU engine |
|---|---|---|
| Shared work: switch Zap from `wid` to the D3D11 render API (own swap chain, present timing, `report_swap`, one frame of latency, audio delay, resize and fullscreen, OSD stays in mpv) | Needed | Needed |
| Extra plumbing | Staging-texture readback ring, upload ring, worker threads that keep copies off the render thread, BGRA→luma pass | None: shaders read mpv's output texture directly |
| New failure modes | CPU starvation (decoder, audio and UI share the cores), PCIe contention, frame drops when the CPU throttles | GPU feature level 11.0 (already required by `gpu-api=d3d11`); driver bugs in compute paths |
| Debuggability | Easy: plain C++, deterministic | Harder: needs PIX or the D3D debug layer. The CPU engine stays useful as a bit-exact reference for tests (doctest can compare on small frames) |
| First-frame cost if done right | ~0 (thread pool started lazily) | ~0: shaders precompiled with `fxc` at build time; `CreateComputeShader` took **0.75–0.9 ms** for all six |
| First-frame cost if done naively | – | **~590 ms** for runtime `D3DCompile`: never compile at startup |

Fast first frame (~350 ms today, `bench/run.ps1`): the engine itself can stay off the startup path in
both cases. It is created only when smooth motion is on, and lazily after the first frame. The real risk is
the render-API switch. Zap would create its own D3D11 device (about 190 ms here, the same cost mpv pays
today, so share one device rather than creating two) and its own swap chain. Done carefully that is
neutral, but it has to be guarded with `bench/run.ps1` from the first commit. A safe rollout keeps the
current `wid` path whenever smooth motion is off, and switches to render-API presentation only when it is on.

## What was built

- Render-API presentation behind the `I` toggle / `Settings::smooth_motion`. mpv keeps drawing into its own
  window (`wid`) when smooth motion is off, until the engine is ready, and when Direct3D setup fails.
- The GPU engine on mpv's RGB output texture, with shaders precompiled by `fxc`. The device is created after
  the first frame, so start-up does not pay for it. `VP_MOTION_LOG` replaces the planned trace file.
- No audio delay and no `report_swap`: mpv hands each frame over about one frame before it is due, which is
  the look-ahead interpolation needs.
- The CPU engine survives as the reference in `motion/src/reference.cpp`; a test compares the two bit for bit.

## The plan before it was built

1. Render-API presentation behind the existing `I` toggle / `Settings::smooth_motion`, falling back to
   `wid` when off. Measure first-frame time first.
2. GPU engine on mpv's BGRA output texture (luma derived in-shader), precompiled shaders, timestamp
   instrumentation in `zap-trace.txt`.
3. Quality work: half-pel fetch, overlapped-block blend, then tuning on real footage.
4. Keep the CPU engine as a test oracle only (bit-exact comparison in doctest), not as a runtime path.

## Reproducing

```powershell
cmake -S proto/mcfi -B build/mcfi -G "Visual Studio 17 2022" -A x64
cmake --build build/mcfi --config Release
build/mcfi/Release/probe_render_api.exe bench/media/sample.mkv
```

Test clips (written to `build/mcfi/media`, which git ignores):

- Fractal source images: ffmpeg `mandelbrot` (7680×2160, and a 4096×1600 zoom), with
  `noise=alls=14:allf=u` grain baked in.
- Pan: `crop=1920:1080:x='min(5760,640*t*t)':y='540+400*sin(t*1.7)'` at 60 fps for 3 s.
- Occlusion: three `overlay`s of textured crops moving at 600–900 px/s over a background panning at
  200 px/s.
- Dump each clip to raw NV12 with `-f rawvideo -pix_fmt nv12`.

```powershell
build/mcfi/Release/mcfi_bench.exe verify  build/mcfi/media/pan_1080.nv12 1920 1080 30
build/mcfi/Release/mcfi_bench.exe quality build/mcfi/media/occl_1080.nv12 1920 1080 180
build/mcfi/Release/mcfi_bench.exe speed   build/mcfi/media/pan_2160.nv12 3840 2160 30 30 160 16 3
```
