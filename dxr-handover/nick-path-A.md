# Path A: ray tracing in our own Direct3D 12 driver

State of 27 December 2026. Branch `win-a-system22`, tip `53a26abe9`, 172 commits on Guesthouse `326c0cdbb`. On the fork github.com/s3k000/guesthouse, no pull request yet. Measured on one M6. "On the CPU" means our tests ran the converted code on the Mac without a GPU.

Path A goes from Direct3D straight to Metal: DXMT (`ruxnd3d12.dll`), its shader converter airconv, `winemetal.dll`, and the Mac helper. Ray tracing is **off** unless a program gets `RUXN_RAYTRACING=1`.

## What works

- DXR 1.1: 34 of 34 test cases on ARM64 and x64, pictures the same as in earlier versions (build `052903190`, repeated with `8f42a141b`).
- The tests of `046264265` in Windows: 34 of 34 on ARM64 and x64, 35 of 35 pictures on both, all dispatch guard tests. `slices.exe` fails with three wrong values in each of three views of a volume, see 6 under "What is open". They ran with `RUXN_RAY_ASK=1`, which does what the tip does by default.
- **Bright Memory: Infinite runs its whole benchmark, two passes one after the other** (`046264265`, on the game's screen, 1444x759, ray tracing low). No GPU restart, no launch met a wrong record, no kernel was refused. Reflections and shadows are there. By eye the pictures look the same as path B's.

| | Path A | Path B, small kernels, asks as well |
|---|---|---|
| Frames a second, pauses left out | 10 and 11 | 13 and 14 |
| Pass 1 with its pauses | 2:35 min | 3:43 min |
| Pauses in pass 1, before a new place | 14 to 24 s | 28 to 38 s |

Pass 2 had no pause and took 72 s, so kept kernels work. The menu came 24 s after the start. The game crashes when it quits, on path B as well.

The switches for this run were `RUXN_RAYTRACING=1`, `RUXN_RAY_ASK=1` and `RUXN_LEAVE_OUT_GEO_TESS=1`. The tip differs from `046264265` in two commits: branch 9 is off by default, and `slices.exe` has two more cases. The tip itself has not run.

## Branches, in the order they build on each other

All are contained in `win-a-system22`. (`win-d3d12-slices` has one commit more, a test, which is there as `582858e6c`.)

| | Branch, tip | What it cures | How it was shown |
|---|---|---|---|
| 1 | `win-dxr-dxmt` `9e1d8185b` | Ray tracing itself, MSAA, typed buffers, placed textures, bounded dispatches, and a lost GPU that is reported instead of waited for | GPU |
| 2 | `win-dxr-raygen` `3371d8588` | A game's ray pipeline has over 130 ray generation shaders. One kernel for all was over 3 million instructions, too large to make. **Now each has its own kernel, made when it is first launched** | GPU |
| 3 | `win-dxmt-locks` `17b150bbd` | Threads waited for each other during long shader builds. Memory was freed under textures, or never | CPU, then GPU as part of 5 |
| 4 | `win-d3d12-slices` `0a11d576e` | Copies of all slices, copies between depth and colour, views of some of a volume's slices | GPU, but one read in `slices.exe` is wrong, see 6 under "What is open" |
| 5 | `win-a-system20` `8f42a141b` | 1 to 4 together. Kernels are found again in any order of their shaders, and kept when the game drops its pipelines. With the game's calls the second pass makes 0 instead of 40 | GPU |
| 6 | `win-dxr-wake` `60c4cd78d`, in 5 | A program that only waits is woken when the GPU is lost | GPU |
| 7 | `win-a-system21` `9b924db8b` | Compare and exchange on textures tries again when Metal's weak one fails. Probably never needed, but allowed for by Metal. Arguments of indirect rays are read once | GPU: no wrong value, indirect rays pass |
| 8 | `win-dxr-game-shaders` `ae2d8e2e8` | The geometry shader pipeline that ended the game | GPU, the game runs through |
| 9 | `win-dxr-known` `fa9d49827` | The driver knows at submission which shader a launch names, instead of asking the GPU each time. **Unfinished and off by default** (`5d71b9f5c`), see below | CPU |

**9 has never been switched on on a GPU.**

Not in it: `win-a-system20-progress` `d993ccb38`, which lets shaders load beside a long build. It needs the new Mac helper (`nick-mac-helper.md`).

It is a laboratory branch. Cut it into small pull requests before it goes in, and expect conflicts with the four `pr-d3d12-` branches: they hold newer forms of some of the same fixes.

## Switches, in the program's environment

| Switch | Effect |
|---|---|
| `RUXN_RAYTRACING=1` | offers ray tracing |
| `RUXN_RAY_STATS=1` | the log names each kernel that is made and counts launches |
| `RUXN_RAY_KNOWN=1` | switches branch 9 on. **Not for daily use: it can lock up** |
| `RUXN_LEAVE_OUT_GEO_TESS=1` | leaves out draws with tessellation and a geometry shader. Without it such a pipeline is an error |
| `DXMT_LOG_PATH=folder` | where the Direct3D log goes. Without it: into the program's working folder |
| `RUXNUMD_LOG=file` | log of the user-mode driver, with every failed call |
| `RUXNUMD_SHADER_DUMP=folder` | writes every shader |

## Build, install, test

**Build:** `guest/drivers/windows-pvg/BUILDING.md`, steps 1 to 3. After a change to the airconv patches use a fresh build folder. Sign as described there. The version in the INF must be higher than the installed one, or Windows keeps the old driver.

**Tests without a GPU,** from `guest/drivers/windows-pvg`, after step 1 for the Mac and step 3:

    sh dxmt-win/tests/check-dxr.sh ROOT OUT
    python3 dxmt-win/tests/check-pipelines.py ROOT OUT
    python3 dxmt-win/tests/check-volumes.py ROOT OUT
    sh dxmt-win/tests/lock-wait.sh ROOT/build/dxmt-win/src OUT          # and with "thread" at the end
    sh ../../../tests/windows-pvg/check-driver-sources.sh

`lock-wait.sh` can fail on a busy Mac, as its clock runs 40 times as fast.

**In Windows,** in this order: `d3d12rt.exe system all` (branch `win-dxr-bench`), `slices.exe system`, `d3d12guard.exe system counts`, `submit` and `wait`, then a game. In the Direct3D log look for `rays: made the kernel` and `rays: asked`. These lines mean a fault of ours: `met the record of another shader`, `no kernel for ray generation shader`.

**Save your work first.** A shader that never ends stops the graphics of the whole Mac.

## What is open

1. **Speed.** Path A is slower than path B, and I don't know why. The driver asks the GPU before nearly every launch, 9,000 times for 9,082 launches, and waits for the answer. The last 4,000 questions took 74 s together, about as long as pass 2. **That is not all lost time:** a question also waits for the GPU's work before it, and the GPU was 96 % busy in pass 2. How much is lost only a profile can show. Branch 9 is meant to end the asking.
2. **Geometry shaders cut render passes**, as on path B, and here they cost pictures as well. The log says `the geometry shader does not fold ... has control flow` for several pairs of shaders. Those run in compute, with memory for all their output. At least one draw needed 18 MB there, and the log names only the first. The limit is 16 MiB, so such draws are **left out, and large meshes can lose their point light shadows.** Mesh stages need no such memory. The way there is small, as DXMT has it already: `nick-geometry-mesh.md`.
3. **Tessellation with a geometry shader** is not possible yet. Same page.
4. **Waits for a signal still to come are not held.** Windows keeps them in a queue our work doesn't pass through, so work behind such a wait runs too early. The game waits before every submission. By reading, that is harmless there, as it only waits for memory that never leaves. A cure needs a thread for submissions, because the driver itself may wait for the GPU inside a submission.
5. **A hang with WickedEngine** on 27 December left work on the GPU that never ended. Best explanation: textures in a heap were reported smaller than Metal makes them, so their last tiles lay over other data, the engine's dispatch counts among them. The sizes are right now and dispatches have a bound. WickedEngine has not run here since.
6. **One read in `slices.exe` gives 0, cause unknown.** Three old cases read a volume through a view of some of its slices. The view's first slice is right, the others give 0. Sizes, writes, adds and exchanges through the same view are right, and so is the texture afterwards. **Two new cases read right** (`53a26abe9`): a whole volume and slices 5 to 8, after a clear, after a shader's writes and through a shader resource view. So ordinary reads work.
   - **By reading and on the CPU** the converted shader, the range of the view and the barriers are right.
   - **What the failing cases have and the new ones don't:** the shader also asks for the size and stores four values at once, the volume has two levels, and three clears come before.
   - **Next:** change the old case step by step. Take `GetDimensions` out of its shader first, then the second level, then the first two clears.
   - The released driver has no views of some slices. Whether it has this fault is not known.
7. **Other Macs.** The texture sizes are measured on an M6 only. Run `dxmt-win/tests/tex_sizes.m` on yours first, it takes seconds. The driver also tells DXMT that every Mac is an M4.
8. **In the released driver, too:** two threads on one Direct3D 12 queue can take the same place for a command buffer. Rare. Corrected in branch 2, commit `3bc5b946e`.
9. **Smaller:**
   - Local root signatures with static samplers are never found again as kernels.
   - Ray payloads of less than 4 bytes' alignment are read as if they had it.
   - Time stamps around a launch include the driver's own waiting.
   - Looking up a buffer by its address gives back a bare pointer (`LookupBufferByVA`). If another thread frees that buffer at once, it is stale. Return a counted reference.
   - A launch that met the wrong record is reported only when its command allocator is reset. A program that never resets it hears nothing.
   - `convert_tessellation_domain_kernel` has the mismatch that branch 8 cured in two other places: it is declared with outputs and returns none. Nothing calls it at present.

## Branch 9: what is wrong and how I would cure it

The idea: programs fill their shader tables with copies from upload memory, and those stand in the submitted lists in order. So the driver can follow them, encode a known launch at once and make missing kernels side by side. **A wrong guess can never run a wrong shader.** The kernel checks its record, does nothing, and the log says so. The launch is lost.

A second reading found these, each shown on the CPU or in the code:

| Fault | Proposal |
|---|---|
| **Lock-up:** a submission holds the records' lock and looks for a buffer, a buffer that goes does it the other way round | find the source buffer before taking the records' lock, and call `gone()` after the device's lock is let go |
| **A freed buffer comes back:** `restore()` puts back the state from before, with records of buffers that went meanwhile. Handles are used again | plan on a copy and take it over only when the call is handed over. Drop what went in between. Forget the handle when a buffer is made, too |
| **Two queues, a kernel made in the middle of a call:** copies still to come are not followed again | follow each copy when it is encoded, under the hand-over lock, not all at the start |
| **Two queues, no record yet:** a call with copies but no rays leaves early, without the lock | leave early only if the call has neither rays nor copies |
| **Custom and readback heaps:** the processor can write them unseen | follow default heaps only |

Then three smaller ones: the list of kernels that could not be made only grows, a size near 2^64 is not handled, and a copy of no bytes makes a record unknown.

**Look at the gain first.** The user-mode driver puts buffers of a multiple of 64 KiB into a heap, and tables there are always asked for. If a game's tables are such buffers, branch 9 brings nothing before that is changed. `RUXN_RAY_STATS=1` counts known and asked launches.

## What I would do next

1. Run the tests above on your Mac, `tex_sizes.m` first. `slices.exe` fails in its three old volume cases, see open point 6.
2. Profile a frame of a real scene. Before that, any order of the rest is a guess.
3. Geometry shaders on mesh stages, step 1. A small change, and it should bring the missing shadows back.
4. Branch 9, if the profile shows that the questions cost much. On a faster GPU the waiting may weigh more.
