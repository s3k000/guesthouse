# Ray tracing kernels in parts: shorter pauses at new places
State of 27 December 2026. Mesa branch `win-dxr-rt-parts`, commit `25422d21`, five commits on `ea2bffda`. On the fork github.com/s3k000/mesa.

**It has never run on a GPU.** It is off by default. A review found faults, and some are still open (below). Don't put it into a release as it is.

## What it is for
In Bright Memory: Infinite the picture stands for 25 to 40 s at each new place, on the first start. The game then asks for a new pipeline with a few hit shaders more. Our driver builds one kernel for each launched ray generation shader, with all hit shaders in it. So 2 new hit shaders mean four kernels of about 180,000 instructions, built from nothing.

## How it works
- A **head** has the ray generation shader, the traversal, and the any-hit and miss shaders. **Hit kernels** have only closest-hit shaders, and all heads share them. Only what is new gets built.
- A thread that needs a shader of another kernel saves its state in memory and ends. The kernel that has the shader goes on with it. They take turns until no ray waits.
- This is slower on the GPU, so it is only a bridge. The full kernel is built in the background and takes over.
- It uses loops and buffers, no real function calls. An earlier try with real calls hung the GPU, for a reason we never found.

## What it should bring: calculated, not measured
| Place in the game | Large kernels now | New kernels in parts | Metal's compile time |
|---|---|---|---|
| 1 and 5 | 4 | 8, up to 48,000 instructions | 16 to 25 s, then about 4 to 5 s |
| 2 and 4 | 4 | 1, 3,200 instructions | 16 to 19 s, then under 1 s |
| 3 | 4 | 1, 19,000 instructions | 19 s, then about 2 s |

The kernel sizes are counted from the game's shaders. The seconds assume 0.09 ms per instruction, from a run of the game. The driver's own work in Windows comes on top.

## What the review found
**Corrected, each with a test that failed before:**
- Hit kernels of one round had no barrier between them and could overwrite each other's data. This was the critical one.
- The head could pick the wrong hit shader when only hit shaders trace with a descriptor.
- A launch could stay in parts for good, although its full kernel was there.
- A hit kernel that Metal had refused was used again.

**Still open:**
| Fault | Effect |
|---|---|
| A return to a shader nobody has costs no step | on damaged memory, only the limit of 65,536 rounds ends the launch |
| That limit | can cut off a valid launch with a very large stack |
| The next round's size is read back from the GPU unchecked | damaged memory could start a huge dispatch |
| With `KK_KOSM_RT_SPLIT=1`, the kernel of all shaders is built in the urgent queue | the parts wait behind it |
| Neighbouring pixels don't stay in step | shaders with quad operations can give other results until the full kernel takes over |

The tests also have gaps: nothing checks the size of the scratch memory or all of the saved state.

## Try it in this order
1. **On the CPU:** `src/kosmickrisp/tests/rt_pipeline_cpu/run.py`, with `ONLY=parts` for the new cases. It can't show a missing barrier.
2. **On the GPU, small tests first, with someone watching.** Use Mesa's `rt_pipeline` test, one case at a time: `raygen-miss`, `triangle-hit`, `recursion`, then the rest. Set `KK_KOSM_RT_SPLIT=3`, `KK_KOSM_RT_PARTS=2`, `KK_KOSM_RT_INLINE=0`, `KK_KOSM_RT_STATS=1` and `KK_KOSM_RT_MAX_STEPS=65536`.
   - Stop when the GPU stays at 100 % for 5 s, or when `recoveryCount` in `ioreg` rises.
   - The log must say `runs in parts`. Otherwise the test proved nothing.
3. **The hand-over:** the same with `KK_KOSM_RT_PARTS=1`. That mode leaves small pipelines alone, so it needs one with over 256 KiB of hit shaders, and a Mac helper that reports finished kernels. Look for `has its own kernel now`.
4. **Then the game,** with `KK_KOSM_RT_SPLIT=3` and `KK_KOSM_RT_PARTS=1`.
