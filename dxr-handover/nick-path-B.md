# DirectX Raytracing in Windows, path B: vkd3d-proton on our Vulkan driver
State: 27 December 2026. On the fork github.com/s3k000/mesa, no pull request yet. Tested on an M6 with 32 GB, macOS 27.3, Windows 11 ARM64.

**In one line:** Bright Memory: Infinite Ray Tracing Benchmark runs through with ray tracing. It went from 5 to 13 or 14 frames a second, and the first start no longer takes over 13 minutes to the menu. **Now we know where the 72 ms of a frame go:** a third are the rays, over a quarter are point light shadows with a geometry shader.

**Take `win-dxr-rt-next` with `KK_KOSM_RT_SPLIT=3`.** More on single parts: `nick-frame-time.md`, `nick-pass-cuts.md`, `nick-rt-parts.md`, `nick-geometry-mesh.md`, `nick-mac-helper.md`, `nick-linux-comparison.md`.

## Branches in Mesa, in the order they build on each other
All start at `d388e9df` (`pvg-air`). `win-dxr-rt-next` contains all rows above it.

| Branch | Tip | What it cures | Shown by |
|---|---|---|---|
| `win-dxr-vkd3d-mesa` | `67c852b3` | ray tracing pipelines, window output and ExecuteIndirect as vkd3d-proton needs them | ray tracing tests against WARP: 33 cases, 21 of 21 pictures |
| `win-dxr-fl12-clean` | `627b2b7d` | feature level 12_1: tiled resources, ordered views, conservative raster. Needs the Mac side, too | vkd3d-proton reports 12_1 by itself |
| `win-dxr-rt-split`, `win-dxr-rt-first` | `7a845845`, `ea2bffda` | **one kernel for each ray generation shader instead of one for all.** The large one took Metal's compiler minutes and made each launch slow | guarded GPU tests; the game: 5 to 13 frames a second |
| `win-dxr-rt-fast4` | `8c8c5bd2` | small kernels without a stack in memory, a bound on all loops, own stack sizes | guarded GPU tests. **No gain in this game**; kept because it is right by its tests |
| `win-dxr-rt-fast5` | `32dd5b51` | one missing barrier between tessellation and geometry shader; compare-exchange on textures. **Also in it, not fit for a game, and on by default in this branch:** geometry shader work before the render pass, so that the pass is not cut. Set `KK_KOSM_PASS_PREP=0` | CPU only. A second reader: the first two can go to GPU tests, the third cannot |
| `win-dxr-rt-rule` | `4457a78d` | small kernels without waiting for the GPU at each launch. **An experiment, not for use:** see "The rule" below | GPU tests: `raygen-miss`, `recursion` and `rt_sbt_rewrite` pass, **`indirect` fails, the launch writes nothing**. A second reader: no launch gets a wrong kernel, nothing waits for ever, but launches can be lost |
| **`win-dxr-rt-next`** | `272e475a` | **all of the above merged, and time stamps that say what each step of a frame costs the GPU. Take this one** | **The game ran through twice with it** (value 3). GPU tests, time stamps on: 14 of 14 for ray tracing pipelines, 10 of 10 for ray queries, 33 of 34 in D3D12 (`rt_indirect_nested` is a gap in vkd3d-proton), 21 of 21 pictures. On the CPU: 89 of 89 in the suite, 32 of 32 and 24 of 24 end to end with stand-ins for the old and the new Mac side |
| `kosm-host-next` | `aaa60e41` | the Mac side, see below | read by a second person, tests with sanitizers, and the game run of `win-dxr-rt-next` |
| `win-dxr-rt-parts` | `25422d21` | **not ready for a GPU.** At a new place in a game only the new hit shaders are compiled, instead of 25 to 35 s of waiting. A second reader found missing barriers and more. The worst are corrected, some are open: see `nick-rt-parts.md` | CPU only |
| `win-dxr-rt-next-parts` | `1780b2be` | `win-dxr-rt-next` with those parts as they were before the corrections (`69012c6d`), off by default, without the time stamps. `KK_KOSM_PASS_PREP` is still on by default here: set it to 0. The place to go on: merge the corrected parts into it | CPU only |
| `win-dxr-rt-compile` | `607da0e2` | **do not run.** Shaders as called functions: compiles in seconds, but hung the GPU on a 2-stage pipeline. Cause not found | |

## The game, 1280 x 720, lowest settings
| Driver | Until the menu | First pass | Second pass, no compiling |
|---|---|---|---|
| one kernel for all | 13.5 min | 20:41 min | 5 frames a second |
| `win-dxr-rt-first` | 25 s | 3:43 min | 13 to 14 |
| `win-dxr-rt-fast4` | | 4:08 min | 12 to 13 |
| `win-dxr-rt-next`, value 3, kernels already stored | 29 s | 1:47 min | 13 to 14 |

- **1:47 and 3:43 min are not the same case:** the 3:43 were with new kernels, the 1:47 with kernels stored by earlier runs.
- **Frames:** 916 in the first pass and 941 in the second. The second had no pause.

## Where a frame of 72 ms goes
Second pass with `win-dxr-rt-next` and value 3, mean of 394 frames. How it was measured and how to repeat it: `nick-frame-time.md`.

| ms | Share | Times a frame | Step |
|---:|---:|---:|---|
| **24.5** | 34 % | 3 | **rays**: shader `ec2aaeb7` 14.3, `45f95d8a` 9.7, a small third one 0.6 |
| **20.3** | 28 % | 189 | **shadows of point lights**: passes on cubes of 1024 x 1024 x 6, D16, about one draw each |
| 10.3 | 14 % | 104 | the game's dispatches |
| 7.7 | 11 % | 157 | all other render passes |
| 4.1 | 6 % | 254 | the driver's own compute, geometry shaders among it, and copies |
| **3.9** | 5 % | | the GPU waits before a launch of rays, as the driver asks it for the shader |
| 1.0 | 1 % | | nothing to do between submissions |
| 0.3 | 0.4 % | 3 | builds of acceleration structures |
| **72.2** | | | |

- **It can be trusted:** the clock says 75.1 ms for these frames, so the table explains 96 %. Without measuring a frame takes 72.3 ms.
- **The shadows are the first thing to work on.** A geometry shader's compute work cuts the pass at nearly each draw. **Up to about 18 of the 20.3 ms come with these cuts;** how much of that is the draws themselves is not separated.
- **Not asking the GPU (value 4) could win at most about 4 ms here.** That is not worth a lost launch.

## Switches (environment of the program)
| Switch | Default | Meaning |
|---|---|---|
| `KK_KOSM_RT_SPLIT` | 0 | 0: one kernel for all. **3: small kernels, asks the GPU before each launch. The safe way.** 4: the rule, small kernels, asks only when the driver does not know the shader. **An experiment that lost a launch in a GPU test: do not use it for games.** 5: as 4 for every pipeline, for tests |
| `KK_KOSM_PASS_PREP` | 0 in `win-dxr-rt-next`, 1 in the older branches | **Keep it at 0.** 1: the compute work of geometry shaders and tessellation goes before the render pass. It can write beyond its heap, and lacks the table of samplers in command buffers that begin with a render pass |
| `KK_KOSM_RT_STATS` | 0 | 1: log lines about pipelines, launches and waits. Does not change a kernel |
| `KK_KOSM_PASS_PROFILE` | 0 | 1: why render passes are cut |
| `KK_KOSM_GPU_TIME` | 0 | 1: the GPU's time of each pass, dispatch and launch, into the file named by `KK_KOSM_PASS_FILE`; N: on and off every N seconds, which shows what the measuring costs. Table: `src/kosmickrisp/tools/frame_time.py`. With vkd3d-proton the table always says `NOT ALL IS MEASURED`. That is a fault of its counting, see `nick-frame-time.md` |
| `KK_KOSM_RT_SKIP` | 0 | 1: no launch of rays does anything; N: on and off every N seconds. The picture is wrong, the frame time says what rays cost |

## Build, stage, test
1. **Windows driver:** `guest/drivers/windows-pvg/BUILDING.md`, step 4, with `win-dxr-rt-next` checked out as `ROOT/.tools/src/mesa`: `vk-win/mesa-tools-build.sh ROOT`, then `vk-win/build.sh ROOT`. Result: `ROOT/build/vk-win/stick/ruxnvk.dll`.
2. **Beside a game, never in System32:** put `d3d12.dll` and `d3d12core.dll` of vkd3d-proton 3.2, `dxgi.dll` of DXVK 3.2.1, a Vulkan loader `vulkan-1.dll`, `ruxnvk.dll` and `ruxnvk_icd.json` into the folder of the game's exe. Set `VK_DRIVER_FILES` to that json. Start it **without** administrator rights, else the loader ignores the variable. Take the files out again afterwards.
3. **Bright Memory:** `-windowed -ResX=1280 -ResY=720 -nothreadtimeout`. The last one matters: without it Unreal ends the game while kernels are being compiled. Its crash at quit is its own.
4. **Tests on a Mac without giving the GPU work:** `src/kosmickrisp/tests/rt_pipeline_cpu/README.md` runs the real kernels on the CPU. `rt_rule_cpu`, `rt_split_cpu`, `rt_table_cpu`, `rt_stack_cpu`, `rt_ids_cpu`, `queue_waits_cpu` are single C files with stand-ins.
5. **First run of any changed shader on the GPU:** a small test first, and something that ends the program when the GPU stands at 100 % for some seconds. An endless kernel takes the whole Mac down.

## What the Mac side needs: `kosm-host-next`
- **It says when a kernel is ready** (bit 3 of `features2`). It also says when Metal refuses one. Without it the small kernels work, too, but the commands wait for them on the Mac, and a refused one goes unnoticed (F2).
- **Kernels that somebody waits for are compiled first** (bit 4): 10 instead of 14 to 23 s in a test.
- **The store of compiled kernels holds more** (it lost most of them at each start before).
- **To solve when merging:** `kosm-host-next` and `win-dxr-rt-next` conflict in eight files of `bridge/remote`, mostly because both add to the protocol. The records themselves are the same on both sides.

## What is open
| | Best explanation | Next step |
|---|---|---|
| **Point light shadows, 20 ms a frame** | the geometry shader runs as compute work, which cuts the render pass at nearly each draw: about 1.2 billion texels are stored and loaded again | geometry shaders on Metal's mesh stages (`nick-geometry-mesh.md`, a design), or cure the faults of `KK_KOSM_PASS_PREP=1` (`nick-pass-cuts.md`). The second is nearer: it is written, and its faults are listed |
| **The rays, 24.5 ms a frame** | not looked into | the two large launches, `ec2aaeb7` and `45f95d8a` in the log |
| **First pass with stored kernels: still 5 pauses of 6 to 10 s**, 38 s in all | not known. Metal compiled nothing meanwhile | see what the driver and the game do in Windows in these seconds |
| 25 to 35 s before each new place, first start | six new small kernels with 100 to 200 hit shaders each | `win-dxr-rt-parts`, estimate 1 to 8 s a place. First the open findings in `nick-rt-parts.md` |
| With value 4 a launch can be left out | the driver expects a shader from what the CPU can see of the table, and it does not see everything | the next section |
| Memory | small kernels are kept until the device goes | a limit, once a second game shows what is needed |
| Linux guest | 3-driver KWin comparison proved KWin context loss is pre-existing on released `0.1.27` and untouched `d388e9df` at the same rate (~1 per 10–13 min), not a regression of `272e475a`; all Linux Vulkan RT/feature suites pass on `272e475a`, and Bright Memory: Infinite RTX Benchmark completes 2 full passes via Steam + FEX + Proton Experimental at 14 FPS (937/975 frames, 0 refused pipelines, `recoveryCount` `9 -> 9`) | see `nick-linux-comparison.md`; pre-existing KWin/AGX 4 s multi-queue timeout remains open separately |

## The rule (value 4): what is missing before it can be the default
**What it does:** the driver reads which shader a launch is for, puts that kernel in its place and does not wait. The GPU checks it. If the driver was wrong and the right kernel was not offered beside, the launch is left out, and an effect is missing for some frames. The log says "was left out", and from then on the driver asks before each launch of that pipeline.

**F0, first of all: the GPU test `indirect` fails, and the cause is not proven.** Run with `e6b84f72`, `KK_KOSM_RT_SPLIT=5`, `KK_KOSM_RT_INLINE=0`. The launch writes nothing, without an error or a hang.

| GPU test, value 5 | Launches that did not wait | Result |
|---|---|---|
| `raygen-miss`, `recursion` | 1 each | pass |
| `rt_sbt_rewrite` (D3D12) | 8 in a row, all with the same size and the same ray generation shader | pass |
| `indirect` | an empty one, then one with rays and a huge stack | **fails**; passes with value 3 |

- **So launches after the first are not lost in general.**
- `indirect` checks its picture twice with the same line of code, so the log does not say which launch failed. Most likely it is the first one with rays, as in the table.
- **On the CPU** the shader, the kernel, the launch's size and the barrier between the step and the launch are all sent as they should be.
- **The difference to value 3:** there the driver waits until the step before the launch has run. With 4 and 5 both are handed over together.
- **Possible cause 1, not proven:** the test's huge stack, 256 MB of new memory that is used at once.
- **Possible cause 2, not ruled out:** the GPU uses an old copy of the launch's command, here the zeros of the empty launch before. `rt_sbt_rewrite` cannot show this: all its launches have the same command, so an old copy would be right as well. In a game sizes and shaders change.
- **What would decide it:** `indirect` without its line `cmd_set_rt_stack_size`. If it passes, it is the stack. If it still fails, look at the old copy: an event between the two parts on the GPU's queue, or memory for the command that no launch has read before.

**Value 3 stays the recommendation.**

**In Bright Memory** the driver knew the shader for 1064 of 1064 launches (an earlier driver, counted). Other programs may do one of the following. F1 and F3 to F8 were each reproduced on the CPU as a lost launch, F2 as a skipped one.

| | How a launch gets lost | Proposal |
|---|---|---|
| F1 | A command writes into a table in memory that the CPU can read. The driver still reads the old bytes there | mark such a place as unknown until that work is done, and ask |
| F2 | **Today's Mac app only:** Metal refuses a small kernel. The driver takes it for finished and that shader never runs again, **without a word in the log**. By reading, value 3 has the same gap there | require `kosm-host-next`, which reports it. Or compare the helper's counter `refusals` before and after |
| F3 | The program submits, changes the table and only then signals the semaphore that the work waits for | do not trust readable memory while the queue waits for such a signal; take the kernel of all shaders there |
| F4 | Several queues: the driver follows the order of submission, the GPU the order of the semaphores | trust a record only if the same queue wrote it and no other wrote since; else ask |
| F5 | Sparse buffers: a page is bound anew or the buffer goes, and the old record stays | register these buffers, too, and forget their records at each bind |
| F6 | Copies recorded before the first ray tracing pipeline are not followed when they are submitted later | with value 4, note copies from the start: 24 bytes each |
| F7 | More than 256 buffers in front of the address: the driver stops looking and takes an old record over | treat "not found" as unknown, or search by the buffers' ends |
| F8 | A table that only shaders write: after the GPU gave the same answer three times the driver stops asking | never trust what only the GPU has said |

**Smaller:** a few rare commands that write buffers are not followed; the flag "submitted" is read without a lock when commands run on two queues at once; two words that the GPU writes for the log may arrive in the wrong order. The tests need cases for F1 to F8, and nine of ten further faults planted by the reader slipped past them.

**F1 to F8 end in a launch left out, never in a wrong kernel.** With F2 cured, the simplest safe step is value 3 as the default and value 4 only for programs that were tried with it.

## What I would do next
1. Release driver and app together, with `KK_KOSM_RT_SPLIT=3`. Leave it at 0 on an older app.
2. Stop cutting the point light shadows' passes: the largest gain in sight, up to about 18 ms.
3. Look at the two large ray launches.
4. Repair the parts, for the pauses at the first start.
5. Try a second game, and measure this one on a faster Mac. Only if the waiting for answers is a large part there: find the cause of F0, cure F1 to F8 and go on with value 4.
6. Split `kk_rt_pipeline.c` and, with the parts, `kk_rt_split.c`: about 1,300 lines each.
