# What a frame of Bright Memory is made of, and how to find the rest
State: 27 December 2026. Bright Memory: Infinite Ray Tracing Benchmark (Unreal 4.25), 1280 x 720, lowest settings, in Windows 11 ARM64 through vkd3d-proton 3.2 and our Vulkan driver, on an M6 with 32 GB.

**In one line:** a frame takes 72 ms of GPU time. **One third is rays, more than a quarter is one kind of shadow map**, and that shadow map is the first thing to work on.

## The measured frame
Driver `272e475a`, `KK_KOSM_RT_SPLIT=3`, second pass of the benchmark, 394 frames, mean:

| ms | Share | Times a frame | Step |
|---:|---:|---:|---|
| **24.5** | 34 % | 3 | **rays**: shader `ec2aaeb7` 14.3, `45f95d8a` 9.7, a small third one 0.6 |
| **20.3** | 28 % | 189 | **shadows of point lights**: passes on cubes of 1024 x 1024 x 6, D16, about one draw each |
| 10.3 | 14 % | 104 | the game's dispatches. Four of them take 7.8: `f40d7c59` 2.6, `75f220be` 2.3, `9f8c74d4` 1.6, `6e87671b` 1.3 |
| 7.7 | 11 % | 157 | all other render passes |
| 4.1 | 6 % | 254 | the driver's own compute, geometry shaders among it, and copies |
| **3.9** | 5 % | | **nothing to do: the GPU waits before a launch of rays**, as the driver asks it for the shader |
| 1.0 | 1 % | | nothing to do between submissions |
| 0.3 | 0.4 % | 3 | builds of acceleration structures |
| **72.2** | | | |

- **Can it be trusted?** Measured frames took 75.1 ms by the clock, so the table explains 96 % of them. Render passes have a second reading, and it agrees: 27.4 against 28.1 ms.
- **Measuring costs 2.8 ms a frame** (75.1 with, 72.3 without).

**The table says that 23.5 % of the command buffers are not measured. That is a fault of the tool's counting, not lost work.** vkd3d-proton makes one command buffer with nothing but a barrier for each queue and submits it again and again. The tool leaves it out, as it may run twice at a time, and counts it each time. In the whole run 16,747 were left out, and 16,774 submissions were such repeats. So there was enough room, and more would change nothing. **What is really lost:** the waiting just before the submission behind it, so "between submissions" is too small, by about 3 ms at most. To cure it, `kk_gpu_time_submit` should pass over such a command buffer without counting it and without starting anew.

## Also measured
| What | Result |
|---|---|
| One kernel for all ray generation shaders | 204 to 212 ms a frame |
| **A small kernel for each** | **about 72 ms: the large kernel cost some 130 ms a frame** |
| Who limits | the GPU, 92 to 95 % busy. Compiling and present play no part in the second pass |
| Render passes cut in two | about 220 a frame, 96 % by geometry shaders, the rest by tessellation |
| What these cuts store and load again | about 1,170 million texels a frame |

## Not separated, or guessed
| What | What is known |
|---|---|
| **How much of the 20.3 ms is the cutting** | The time grows evenly with the number of pieces: 2.0 ms and 0.096 ms for each (18 windows of 2 s, r 0.91). Nearly all pieces come from cuts, so **the cuts cost up to about 18 ms.** Each piece also has its own draw, and this run cannot tell the two apart. My guess is that most of it is storing and loading. See `nick-pass-cuts.md` |
| What the two ray shaders are | `ec2aaeb7` runs on a list of 983,040 = 1280 x 768, after a small launch of 1280 x 768. That looks like Unreal's reflections sorted by material. Guessed from the sizes |

## What did not help
**Smaller stacks and inlined shaders in the small kernels** (`win-dxr-rt-fast4`): 74 and 75 ms, before 73 and 72. The branch is right by its tests and stays, but the ray kernels' stacks are not what limits this game.

## The tool
**1. Run the game** with these in its environment, and nothing else that profiles:
```
KK_KOSM_RT_SPLIT=3
KK_KOSM_GPU_TIME=4
KK_KOSM_PASS_FILE=C:\frame.txt
```
`4` measures for 4 seconds and leaves out 4 seconds in turn, so one run also shows what the measuring costs. `1` measures all the time, `0` is off and changes nothing.

**2. Make the table** (Python 3, in the Mesa tree):
```
python3 src/kosmickrisp/tools/frame_time.py frame.txt           # the frame time every 10 s, to choose a stretch
python3 src/kosmickrisp/tools/frame_time.py frame.txt 224 300   # the table of that stretch
```

**3. Read it.** One row for each step, sorted by milliseconds a frame:
| Row | Meaning |
|---|---|
| `pass 1024x1024x6, 0 colours, depth D16_UNORM` | a render pass: size, layers, formats |
| `rays d92def88, 1280x720x1, pipeline of 247 stages` | a launch, by the number of its ray generation shader. The same number stands in the driver's log |
| `dispatch 1a2b3c4d, 160x90x1` | a dispatch of the game, by its shader |
| `builds of top level structures` | acceleration structures |
| `other compute, copies` | the driver's own compute, **the work for geometry shaders and tessellation among it**, and copies |
| `compute for the draws of a pass, before it` | what the driver already runs before a pass, today very little |
| `(nothing to do: a cut before a launch of rays)` | **the GPU waits for the driver, which waits for its answer** |
| `(nothing to do: between submissions)` | the GPU waits for the game |

**How the time is counted:** steps overlap on the GPU. Each step gets the time by which the queue is done later because of it. So all rows together are the whole frame, and nothing counts twice.

**Look at the last two lines first:**
- Render passes have a second reading from their fragment stage. If the two are far apart, do not trust the split between passes and compute.
- What measuring costs. A stamp makes the GPU finish the work before it, so a frame may get longer.

**If it says `NOT ALL IS MEASURED`:** with vkd3d-proton it always does, see above. It is real when the share is much larger than the share of submissions, or when "with measuring" is far above the sum of the rows. The driver has room for 16,384 time stamps. The number of heaps for them is `KK_GPU_TIME_HEAPS` in `kk_gpu_time.h`; Metal gives a process only few, and the device is lost when it refuses one.

**Limits:** launches in parts, which run only while kernels are being compiled, are not exact. A frame is a pass onto the window's image; a program that draws several of them counts too many frames.

## A switch that answers a question at once
| Switch | Question |
|---|---|
| `KK_KOSM_RT_SKIP=1` | What does a frame cost without any rays? The driver leaves out every launch, whatever the game's settings say; the picture is wrong. `N` turns it on and off every N seconds |

## What I would do first now
1. **The point light shadows, 20.3 ms.** The largest single row, and the cause is known: about 185 of 189 passes exist only because a geometry shader's compute work cuts them. There are two ways, both in `nick-pass-cuts.md`: finish the branch that moves this work before the pass, or draw with mesh stages. **Begin with the faults of the branch:** they are listed with file and line, and one run with both ways in turn then shows what the cutting costs.
2. **The waiting before launches, 3.9 ms,** 1.3 ms for each launch. `KK_KOSM_RT_SPLIT=4` was made to end it, but **it lost a launch in a GPU test, so not before that is found** (`nick-path-B.md`). This time does not get shorter with a faster GPU, so on an M5 Ultra it should be a larger share.
3. **The two ray shaders, 24 ms.** The largest part, but I know no cause yet. Look at `ec2aaeb7` in a capture before changing anything. Smaller stacks did not help.

**What to expect:** without the cuts and the waiting, at best about 50 ms or 20 frames a second instead of 13 to 14. More than that has to come from the rays.

**First measure again on your Mac:** the shares will be different there.
