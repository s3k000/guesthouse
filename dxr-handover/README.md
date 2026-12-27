# Ray tracing in the Windows guest on the Mac: where it stands

27 December 2026. The four Direct3D fixes are in `main` since the evening (#1605 to #1608), but in no driver package yet. The other branches are on the forks github.com/s3k000/guesthouse and github.com/s3k000/mesa, without pull requests. Measured on an M6 with 32 GB, Windows 11 on ARM with 18 GB. What isn't measured is called a guess.

## What works now

DirectX Raytracing 1.1 runs in Windows in two ways. On both the benchmark of Bright Memory: Infinite runs through, at 1444x759 with ray tracing on low.

| | Path A, our D3D12 driver | Path B, vkd3d-proton on our Vulkan driver |
|---|---|---|
| Frame rate the game shows, passes 1 and 2 | 10 and 11 | 13 and 14 |
| Frames in pass 2 by the clock | 760 in 72 s | 941 in 73 s |
| Start until the menu | 24 s | 70 to 90 s the first time, then 25 to 29 s |
| Pass 1 with its pauses for shaders | 2 min 35 s | 3 min 43 s the first time, later 1 min 47 s |
| Pause at each new place, first time | 14 to 24 s | 28 to 38 s |

- **Before**, path B showed 5 to 6 frames a second, the first start took 13 min 35 s and pass 1 20 min 41 s. The step came from one kernel for each ray generation shader, not one for a whole pipeline.
- **Path A leaves out some shadows of point lights:** draws with tessellation and a geometry shader, and those whose geometry shader needs over 16 MiB. With them it would cost more. By eye the pictures look the same.

## The two ways

**Path A** (DXMT, airconv, winemetal)
- Goes from Direct3D straight to Metal. Offers ray tracing only with `RUXN_RAYTRACING=1`.
- Passes 34 of 34 ray tracing tests on ARM64 and x64. Feature level 12_1.
- One test of views into a volume reads wrong values, cause unknown.

**Path B** (vkd3d-proton 3.2, DXVK 3.2.1, our Vulkan driver)
- Their DLLs lie beside the game, one program at a time.
- Passes 33 of 34 tests, the last is a gap in vkd3d-proton. Feature level 11_1 with the released Mac app, 12_1 with a changed helper.
- The fast way needs `KK_KOSM_RT_SPLIT=3`. Value 4 can lose a launch. Keep `KK_KOSM_PASS_PREP=0`.

**Outside the game**, with earlier builds, plain ray speed is the same within 2 %, and ChameleonRT takes 27.9 ms a frame on A and 31.6 ms on B. Why A is slower in the game isn't known.

## Branches, in the order they would go in

| | Branch | State |
|---|---|---|
| 1 | Guesthouse `pr-d3d12-texture-sizes`, `-heap-memory`, `-shader-reads`, `-copy-slices` | **Merged: #1605, #1606, #1607, #1608.** Faults of 0.4.6 outside ray tracing. Tested together in Windows on ARM64, x64 and x86, not in a game |
| 2 | Mesa `kosm-host-next`, `aaa60e41` | The Mac helper, stores finished shaders. Ran with the game on path B. Six small pull requests are proposed in `nick-mac-helper.md`, two of them are there as `kosm-host-small-fixes` |
| 3 | Mesa `win-dxr-rt-next`, `272e475a` | Path B, 146 commits, ran the game. Conflicts with 2 in eight files |
| 4 | Guesthouse `win-a-system22`, `53a26abe9` | Path A, 172 commits. The game ran two commits earlier, on `046264265`. Conflicts with 1 in 13 files, as it has older forms of the same fixes |

- All of it was read a second time on our side, nobody outside has looked at it. 3 is only fit with the two switches as above, and 4 with `RUXN_RAY_KNOWN` off, as the reading found a lock-up there. The last two commits of 4, that default and a test, came after the reading.
- 3 and 4 have to be cut into small pieces first.
- Also on the forks: Mesa `kosm-host-small-fixes` and `win-dxr-rt-parts`, Guesthouse `win-dxr-bench`, `win-dxr-geo-tess`, `win-dxmt-progress` and `mac-gpuarchiver-cleanup`. Other branches the pages name are earlier steps and lie on the Mac they were made on.
- After 2, Guesthouse needs the new Mesa commit and header copies together, and a new Mac app, which path B's driver needs.
- The tests are on Guesthouse `win-dxr-bench`. Please don't send any of our DXMT patches to DXMT: that project takes no contributions AI had a part in, and that is the case here.

## What is open, the largest first

Where a frame of 72 ms goes on path B, in pass 2:

| | ms |
|---|---|
| Rays, three launches | 24.5 |
| Shadows of point lights with a geometry shader, 189 passes | 20.3 |
| The game's own compute | 10.3 |
| All other render passes | 7.7 |
| The driver's other compute and copies | 4.1 |
| Waiting for an answer before a launch, and the rest | 5.2 |

The table explains 96 % of the measured time. Path A has no such table.

1. **The shadow passes.** Metal has no geometry shaders, so on both paths each such draw cuts its render pass. The time grows evenly with the number of pieces, so up to about 18 of the 20.3 ms come with the cuts. That includes the drawing in each piece, which isn't separated. Begin with `nick-pass-cuts.md`. Mesh stages would end the cuts and bring path A's missing shadows back, but that is a design without code: `nick-geometry-mesh.md`
2. **The rays.** Two shaders take 24 ms, the cause is unknown. `nick-frame-time.md` Calculated, not measured: without the cuts and the waiting a frame would take about 50 ms at best, some 20 frames a second. For more, the rays have to get cheaper.
3. **Pauses at new places.** A cure for path B has open faults and has never run on a GPU: `nick-rt-parts.md`
4. **Two GPU hangs without a proven cause.** WickedEngine on path A left work on the GPU that never ended, perhaps from the wrong texture sizes that branch 1 cures. It hasn't run there since. On path B real function calls in ray tracing shaders did it, so they are off.
5. **Texture sizes on an M1 to M5.** Measured on the M6 only, they may be too small elsewhere. `tests/tex_sizes.m` on the first branch tells in seconds, without a VM.
6. **Linux.** Verified on Fedora (`nick-linux-comparison.md`): a balanced 3-driver KWin comparison proved the KWin context loss is pre-existing on released `0.1.27` and untouched `d388e9df` at the same rate (~1 per 10–13 min, identical 4 s multi-queue freeze and `AGX: Channel error 2`), not a regression of `272e475a`. On `272e475a`, all Linux Vulkan ray tracing and feature suites pass (0 refused pipelines, 0 context losses), and Bright Memory: Infinite RTX Benchmark completes 2 full passes via Steam + FEX + Proton Experimental at 14 FPS (937 and 975 frames, 0 refused pipelines, `recoveryCount` `9 -> 9`). The underlying pre-existing KWin/AGX timeout remains open separately.
7. **Breadth.** One game, one Mac, no 32-bit game.

Switches, faults and next steps of each path: `nick-path-A.md`, `nick-path-B.md`.

## How to repeat the measurement

1. Install the benchmark from Steam (app 1409670). **Path A:** install the driver, set `RUXN_RAYTRACING=1` and `RUXN_LEAVE_OUT_GEO_TESS=1`. Without the second the game ends when the benchmark starts. **Path B:** put the six files named in `nick-path-B.md` beside `BMIBenchMark-Win64-Shipping.exe`, set `VK_DRIVER_FILES` to `ruxnvk_icd.json` there and `KK_KOSM_RT_SPLIT=3`, and don't run it as administrator. Remove the files before a run on path A.
2. Start it with `-windowed -ResX=1280 -ResY=720 -nothreadtimeout`. Without the last one Unreal gives up after 120 s.
3. Set RTX to low and start. At the end `B` writes a CSV with a row for each frame and `C` leads back to the menu, where **RTX is on high again**.
4. **Count the second pass**, the first has the pauses. Divide the rows by the seconds of the pass. The rates in it never go below 8, so their mean is too good.
5. Note whether shaders were stored from an earlier start. A new driver makes them anew. The game crashes when it quits, on both paths.

**Save your work on the Mac first.** A shader that never ends stops the graphics of the whole Mac. `recoveryCount` in `ioreg -r -d 1 -c AGXAccelerator` must be the same before and after a run.
